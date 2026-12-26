"""Held-out validation of the exported wake-word header with the NumPy reference.

Mirrors train.py's validation protocol using infer_ref.py (header weights + constants):
- held-out clips are manifest entries whose voice is in HOLDOUT_VOICES;
- positives: each clip padded with 0.4 s silence before/after, scored like the device stream
  (one inference every ``stride`` frames, default 5 = 50 ms), trigger when ``trigger_count``
  consecutive scores reach ``threshold`` followed by a cooldown (default 1 s);
- negatives: held-out negative clips concatenated with 0.25 s gaps as raw / white15 / pink12
  streams (928 s total), same streaming trigger logic -> false triggers and FPH;
- hard negatives: individual held-out near-miss clips padded like positives, count of clips
  with at least one trigger.

Usage:
  python3 tools/wakeword/eval_ref.py [--data /tmp/emq/ww/data] [--header PATH]
"""

import argparse
import json
import os

import numpy as np

from features import SR, HOP, FRAMES, read_wav16
import infer_ref

# Must match train.py HOLDOUT_VOICES (kept here so this script needs only numpy).
HOLDOUT_VOICES = {
    "Daniel", "Moira", "Tessa", "Rishi", "Eddy (English (UK))", "Sandy (English (US))",
}
PRE_PAD_S = 0.4
POST_PAD_S = 0.4
GAP_S = 0.25


def rms(x):
    return float(np.sqrt(np.mean(np.square(x), dtype=np.float64)) + 1e-9)


def pink_noise(n, rng):
    white = rng.standard_normal(n).astype(np.float32)
    spec = np.fft.rfft(white)
    f = np.maximum(np.arange(len(spec)), 1.0)
    spec /= np.sqrt(f)
    y = np.fft.irfft(spec, n=n).astype(np.float32)
    return y / (rms(y) + 1e-9)


def noisy_wave(wav, rng, snr_db, kind):
    """Must match train.py noisy_wave (same RNG call order for reproducible streams)."""
    x = wav.astype(np.float32) / 32768.0
    n = len(x)
    if kind == "white":
        noise = rng.standard_normal(n).astype(np.float32)
    else:
        noise = pink_noise(n, rng)
    noise = noise / (rms(noise) + 1e-9) * rms(x) / (10.0 ** (snr_db / 20.0))
    return (np.clip(x + noise, -1.0, 1.0) * 32767.0).astype(np.int16)


def padded_wave(wav, pre_s, post_s):
    pre = np.zeros(int(round(pre_s * SR)), dtype=np.int16)
    post = np.zeros(int(round(post_s * SR)), dtype=np.int16)
    return np.concatenate([pre, wav, post])


def stream_window_scores(wav, macros, arrays, stride):
    """Scores at windows ending at FRAMES-1 + k*stride frames (train.py stream_ends)."""
    q = infer_ref.stream_logmel_quant(wav, macros)
    if len(q) < FRAMES:
        return np.zeros(0, dtype=np.float32)
    ends = range(FRAMES - 1, len(q), stride)
    return np.array(
        [infer_ref.forward(q[e - FRAMES + 1:e + 1], macros, arrays) for e in ends],
        dtype=np.float32,
    )


def triggers(scores, threshold, trigger_count, cooldown_steps):
    consec = 0
    cool = 0
    n = 0
    for s in scores:
        if cool > 0:
            cool -= 1
            consec = 0
            continue
        if s >= threshold:
            consec += 1
            if consec >= trigger_count:
                n += 1
                consec = 0
                cool = cooldown_steps
        else:
            consec = 0
    return n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default="/tmp/emq/ww/data")
    ap.add_argument("--header", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware", "main",
        "wakeword_model.h"))
    ap.add_argument("--threshold", type=float, default=None)
    ap.add_argument("--trigger-count", type=int, default=None)
    ap.add_argument("--stride", type=int, default=5, help="frames between inferences (5 = 50 ms)")
    ap.add_argument("--cooldown-s", type=float, default=1.0)
    ap.add_argument("--seed", type=int, default=1337)
    args = ap.parse_args()

    from gen_data import HARD_NEG

    macros, arrays = infer_ref.parse_header(args.header)
    threshold = args.threshold if args.threshold is not None else float(macros["WW_THRESHOLD"])
    trigger_count = (args.trigger_count if args.trigger_count is not None
                     else int(macros["WW_TRIGGER_COUNT"]))
    step_s = HOP * args.stride / SR
    cooldown_steps = int(round(args.cooldown_s / step_s))

    with open(os.path.join(args.data, "manifest.json")) as f:
        manifest = json.load(f)
    val_clips = [r for r in manifest if r["voice"] in HOLDOUT_VOICES]
    val_pos_clips = [r for r in val_clips if r["kind"] == "pos"]
    val_neg_clips = [r for r in val_clips if r["kind"] == "neg"]
    hard_neg_texts = set(HARD_NEG)

    pos_scores = []
    pos_max = []
    for r in val_pos_clips:
        w = padded_wave(read_wav16(r["path"]), PRE_PAD_S, POST_PAD_S)
        sc = stream_window_scores(w, macros, arrays, args.stride)
        pos_scores.append(sc)
        pos_max.append(float(sc.max()) if len(sc) else 0.0)

    raw_wavs = [read_wav16(r["path"]) for r in val_neg_clips]
    gap = np.zeros(int(round(GAP_S * SR)), dtype=np.int16)

    def concat_stream(wavs):
        parts = []
        for w in wavs:
            parts.append(w)
            parts.append(gap)
        return np.concatenate(parts)

    neg_variants = {"raw": concat_stream(raw_wavs)}
    rng_eval = np.random.default_rng(args.seed + 99)
    neg_variants["white15"] = concat_stream(
        [noisy_wave(w, rng_eval, 15.0, "white") for w in raw_wavs])
    neg_variants["pink12"] = concat_stream(
        [noisy_wave(w, rng_eval, 12.0, "pink") for w in raw_wavs])

    neg_scores = {}
    neg_dur = {}
    for k, w in neg_variants.items():
        neg_scores[k] = stream_window_scores(w, macros, arrays, args.stride)
        neg_dur[k] = len(w) / SR

    val_hard = [r for r in val_neg_clips if r["text"] in hard_neg_texts]
    hard_hits = 0
    for r in val_hard:
        w = padded_wave(read_wav16(r["path"]), PRE_PAD_S, POST_PAD_S)
        sc = stream_window_scores(w, macros, arrays, args.stride)
        if triggers(sc, threshold, trigger_count, cooldown_steps) > 0:
            hard_hits += 1

    pos_trig = [triggers(s, threshold, trigger_count, cooldown_steps) for s in pos_scores]
    recall = float(np.mean([n > 0 for n in pos_trig])) if pos_trig else 0.0
    fp_by = {k: triggers(s, threshold, trigger_count, cooldown_steps)
             for k, s in neg_scores.items()}
    fp_total = sum(fp_by.values())
    neg_seconds = sum(neg_dur.values())
    fph = fp_total * 3600.0 / neg_seconds if neg_seconds > 0 else 0.0

    print(f"header={args.header}")
    print(f"operating_point: threshold={threshold:.4f} trigger_count={trigger_count} "
          f"stride_frames={args.stride} ({step_s * 1000:.0f} ms) "
          f"cooldown_steps={cooldown_steps} ({cooldown_steps * step_s:.2f} s)")
    print(f"val_voices={len(set(r['voice'] for r in val_clips))} "
          f"pos_clips={len(val_pos_clips)} neg_clips={len(val_neg_clips)} "
          f"hard_neg_clips={len(val_hard)}")
    print(f"recall={recall:.4f} ({sum(n > 0 for n in pos_trig)}/{len(pos_trig)} clips) "
          f"pos_max_score_min={min(pos_max):.4f} median={float(np.median(pos_max)):.4f} "
          f"max={max(pos_max):.4f}")
    print(f"false_triggers={fp_total} fph={fph:.3f} over neg_stream_seconds={neg_seconds:.1f} "
          f"[" + ", ".join(f"{k}={v}" for k, v in sorted(fp_by.items())) + "]")
    print(f"neg_stream_seconds_by_variant: " +
          ", ".join(f"{k}={v:.1f}" for k, v in sorted(neg_dur.items())))
    print(f"hard_neg_triggers={hard_hits}/{len(val_hard)}")
    print("note=held-out synthetic TTS voices only; real-microphone performance unmeasured")


if __name__ == "__main__":
    main()
