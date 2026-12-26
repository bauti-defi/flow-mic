"""Train a small CNN wake-word detector for "hey rick" on synthetic `say` data.

- Voices in HOLDOUT_VOICES never appear in training (validation only).
- Waveform augmentation: speed, gain, synthetic reverb, white/pink/babble noise, plus
  random leading/trailing context (silence, low-level noise, or babble) so training
  windows cover realistic streaming positions (partial utterances, onset/offset, etc).
- Positive windows are aligned to the active speech span of each clip (full phrase in
  the 80-frame window, with a small +/-80 ms tolerance) instead of blindly ending at
  the clip boundary; windows ending far outside are not labelled positive.
- Validation simulates the real streaming detector: one inference every 100 ms, a
  trigger requires WW_TRIGGER_COUNT consecutive scores >= threshold, then a 1 s cooldown.
  False triggers per hour are measured over long held-out negative streams (raw + noisy).
- Exports firmware/main/wakeword_model.h (float32 weights + constants; the firmware
  computes the mel filterbank at runtime) and writes metrics to <data>/metrics.txt.
"""

import argparse
import json
import os
import sys
import time

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

from features import (
    SR, WIN, HOP, NFFT, MELS, FRAMES, EPS, Q_SCALE, FMIN, FMAX,
    logmel, quantize, mel_matrix, read_wav16,
)

HOLDOUT_VOICES = {
    "Daniel", "Moira", "Tessa", "Rishi", "Eddy (English (UK))", "Sandy (English (US))",
}

# Streaming evaluation parameters (must match the firmware integration).
STREAM_STRIDE = 5         # frames between inferences = 50 ms (firmware cadence; inference ~32 ms)
COOLDOWN_STEPS = 20       # 1.0 s cooldown is 20 stride steps
TARGET_FPH = 0.5          # false triggers per hour target
TRIGGER_COUNT = 1         # consecutive over-threshold scores required (exported)
PRE_PAD_S = 0.4           # silence before clips so the 0.8 s window fills naturally
POST_PAD_S = 0.4
GAP_S = 0.25              # silence between clips in held-out negative streams
POS_MARGIN_FRAMES = 8     # +/-80 ms tolerance in positive end-frame alignment
CTX_MAX_FRAMES = 40       # random leading/trailing context (0.4 s) during training


class Net(nn.Module):
    # Kept small so the firmware fits in PSRAM: 8/12/16/16 channels,
    # 80x40 input -> 40x20 -> 20x10 -> 10x5 -> 5x3, ~8.9k params, ~93 KB buffers.
    def __init__(self, fc1_out=16):
        super().__init__()
        self.c1 = nn.Conv2d(1, 8, 3, stride=2, padding=1)
        self.c2 = nn.Conv2d(8, 12, 3, stride=2, padding=1)
        self.c3 = nn.Conv2d(12, 16, 3, stride=2, padding=1)
        self.c4 = nn.Conv2d(16, 16, 3, stride=2, padding=1)
        self.fc1 = nn.Linear(16 * 5 * 3, fc1_out)
        self.fc2 = nn.Linear(fc1_out, 1)

    def forward(self, x):  # x: (B, 1, FRAMES, MELS)
        x = F.relu(self.c1(x))
        x = F.relu(self.c2(x))
        x = F.relu(self.c3(x))
        x = F.relu(self.c4(x))
        x = x.flatten(1)
        x = F.relu(self.fc1(x))
        return self.fc2(x).squeeze(1)


def rms(x):
    return float(np.sqrt(np.mean(np.square(x), dtype=np.float64)) + 1e-9)


def pink_noise(n, rng):
    white = rng.standard_normal(n).astype(np.float32)
    spec = np.fft.rfft(white)
    f = np.maximum(np.arange(len(spec)), 1.0)
    spec /= np.sqrt(f)
    y = np.fft.irfft(spec, n=n).astype(np.float32)
    return y / (rms(y) + 1e-9)


def add_noise(x, rng, snr_db, babble_pool=None):
    """x: float32 waveform in [-1,1]. Returns x + noise at the requested SNR."""
    sig_r = rms(x)
    choice = rng.random()
    if choice < 0.4:
        noise = rng.standard_normal(len(x)).astype(np.float32)
    elif choice < 0.75:
        noise = pink_noise(len(x), rng)
    elif babble_pool:
        b = babble_pool[rng.integers(0, len(babble_pool))]
        if len(b) < len(x):
            b = np.tile(b, int(np.ceil(len(x) / len(b))))
        off = rng.integers(0, max(1, len(b) - len(x) + 1))
        noise = (b[off:off + len(x)].astype(np.float32) / 32768.0)
    else:
        noise = np.zeros(len(x), dtype=np.float32)
    noise = noise / (rms(noise) + 1e-9) * sig_r / (10.0 ** (snr_db / 20.0))
    return x + noise


def augment_wave(wav, rng, babble_pool):
    """Returns (augmented int16 waveform, speed factor)."""
    x = wav.astype(np.float32) / 32768.0
    speed = float(rng.uniform(0.82, 1.2))
    if abs(speed - 1.0) > 0.015:
        n_new = max(1, int(len(x) / speed))
        x = np.interp(np.linspace(0, len(x) - 1, n_new), np.arange(len(x)), x).astype(np.float32)
    x *= 10.0 ** (rng.uniform(-12.0, 3.0) / 20.0)
    if rng.random() < 0.5:
        dur = int(rng.uniform(0.04, 0.18) * SR)
        rir = rng.standard_normal(dur).astype(np.float32) * np.exp(-np.linspace(0, 6, dur)).astype(np.float32)
        rir[0] = 1.0
        rir /= rms(rir)
        wet = 10.0 ** (rng.uniform(-22.0, -10.0) / 20.0)
        x = np.convolve(x, rir, mode="full")[: len(x)].astype(np.float32) + wet * x
    x = add_noise(x, rng, float(rng.uniform(8.0, 30.0)), babble_pool)
    x = np.clip(x, -1.0, 1.0) * 32767.0
    return x.astype(np.int16), speed


def noisy_wave(wav, rng, snr_db, kind):
    x = wav.astype(np.float32) / 32768.0
    n = len(x)
    if kind == "white":
        noise = rng.standard_normal(n).astype(np.float32)
    else:
        noise = pink_noise(n, rng)
    noise = noise / (rms(noise) + 1e-9) * rms(x) / (10.0 ** (snr_db / 20.0))
    return (np.clip(x + noise, -1.0, 1.0) * 32767.0).astype(np.int16)


def active_span(wav):
    """Speech-active frame range [a, b] (inclusive) of a clean TTS clip."""
    x = wav.astype(np.float32)
    nf = 1 + (len(x) - WIN) // HOP if len(x) >= WIN else 0
    if nf == 0:
        return 0, 0
    idx = np.arange(WIN)[None, :] + HOP * np.arange(nf)[:, None]
    e = np.sqrt(np.mean(x[idx] ** 2, axis=1))
    thr = max(float(e.max()) * 0.04, 80.0)
    act = np.where(e > thr)[0]
    if len(act) == 0:
        return 0, nf - 1
    return int(act[0]), int(act[-1])


def wrap_with_context(wav, rng, babble_pool):
    """Prepend/append random context (silence / low-level noise / babble) whose length
    is an exact multiple of HOP so active-frame indices shift by prefix_frames.
    Returns (int16 waveform, prefix_frames, suffix_frames)."""
    x = wav.astype(np.float32) / 32768.0
    sr = max(rms(x), 1e-4)
    pref_f = int(rng.integers(0, CTX_MAX_FRAMES + 1))
    suff_f = int(rng.integers(0, CTX_MAX_FRAMES + 1))

    def ctx(n):
        if n <= 0:
            return np.zeros(0, dtype=np.float32)
        c = rng.random()
        if c < 0.30:
            return np.zeros(n, dtype=np.float32)
        if c < 0.65:
            amp = sr * 10.0 ** (-rng.uniform(12.0, 35.0) / 20.0)
            return rng.standard_normal(n).astype(np.float32) * amp
        if babble_pool:
            b = babble_pool[rng.integers(0, len(babble_pool))].astype(np.float32) / 32768.0
            if len(b) < n:
                b = np.tile(b, int(np.ceil(n / len(b))))
            off = int(rng.integers(0, max(1, len(b) - n + 1)))
            seg = b[off:off + n]
            return seg / (rms(seg) + 1e-9) * sr * 10.0 ** (-rng.uniform(10.0, 25.0) / 20.0)
        return np.zeros(n, dtype=np.float32)

    pre = ctx(pref_f * HOP)
    post = ctx(suff_f * HOP)
    y = np.clip(np.concatenate([pre, x, post]), -1.0, 1.0) * 32767.0
    return y.astype(np.int16), pref_f, suff_f


def cfmt(x):
    """Format a float as a valid C float literal."""
    s = f"{float(x):.9g}"
    if "e" in s or "E" in s:
        return s + "f"
    if "." not in s:
        s += ".0"
    return s + "f"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", default="/tmp/emq/ww/data")
    ap.add_argument("--out", default=os.path.join(
        os.path.dirname(os.path.abspath(__file__)), "..", "..", "firmware", "main", "wakeword_model.h"))
    ap.add_argument("--steps", type=int, default=14000)
    ap.add_argument("--seed", type=int, default=1337)
    ap.add_argument("--pos-aug", type=int, default=5)
    ap.add_argument("--neg-aug", type=int, default=2)
    ap.add_argument("--hard-neg-aug", type=int, default=6)
    ap.add_argument("--fc1-out", type=int, default=32)
    ap.add_argument("--hard-weight", type=float, default=2.0)
    args = ap.parse_args()

    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from gen_data import HARD_NEG
    hard_neg_texts = set(HARD_NEG)

    torch.manual_seed(args.seed)
    rng = np.random.default_rng(args.seed)
    torch.set_num_threads(4)

    with open(os.path.join(args.data, "manifest.json")) as f:
        manifest = json.load(f)

    train_clips, val_clips = [], []
    for r in manifest:
        (val_clips if r["voice"] in HOLDOUT_VOICES else train_clips).append(r)
    print(f"clips: train={len(train_clips)} val={len(val_clips)}", flush=True)

    # ---- pass 1: raw log-mel for train, accumulate dataset stats ----
    t0 = time.time()
    train_raw = []
    s = s2 = cnt = 0.0
    for r in train_clips:
        wav = read_wav16(r["path"])
        lm = logmel(wav)
        train_raw.append((r, wav, lm))
        s += float(lm.sum(dtype=np.float64))
        s2 += float(np.square(lm, dtype=np.float64).sum())
        cnt += lm.size
    mean = s / cnt
    var = max(s2 / cnt - mean * mean, 1e-6)
    std = float(np.sqrt(var))
    print(f"features: {cnt/40:.0f} frames, mean={mean:.4f} std={std:.4f} ({time.time()-t0:.1f}s)", flush=True)

    def feat(wav):
        return quantize(logmel(wav), mean, std)

    q_sil = quantize(logmel(np.zeros(SR // 2, dtype=np.int16)), mean, std)[0]
    babble_pool = [read_wav16(r["path"]) for r in train_clips if r["kind"] == "neg"][:80]

    # active speech spans on clean clips (used for pos/hard-neg window alignment)
    spans = {}
    for r, wav, _ in train_raw:
        spans[r["path"]] = active_span(wav)

    # ---- build training pools: context-wrapped raw + augmented clips ----
    pos_pool = []     # list of (uint8 q (T,40), a_abs, b_abs)
    hard_pool = []    # list of (uint8 q, a_abs, b_abs) for HARD_NEG clips
    easy_pool = []    # list of uint8 q for ordinary negative sentences/noise/silence
    for r, wav, lm in train_raw:
        a0, b0 = spans[r["path"]]
        is_hard = r["kind"] == "neg" and r["text"] in hard_neg_texts
        if r["kind"] == "pos":
            n_variants = 1 + args.pos_aug
        elif is_hard:
            n_variants = 1 + args.hard_neg_aug
        else:
            n_variants = 1 + args.neg_aug
        for vi in range(n_variants):
            if vi == 0:
                w_i, speed = wav, 1.0
            else:
                w_i, speed = augment_wave(wav, rng, babble_pool)
            wrapped, pref_f, _ = wrap_with_context(w_i, rng, babble_pool)
            q = feat(wrapped)
            nf_i = 1 + (len(w_i) - WIN) // HOP if len(w_i) >= WIN else 1
            a = max(0, min(int(round(a0 / speed)), nf_i - 1))
            b = max(a, min(int(round(b0 / speed)), nf_i - 1))
            a_abs = pref_f + a
            b_abs = pref_f + b
            if b_abs >= len(q):
                b_abs = len(q) - 1
            if a_abs > b_abs:
                a_abs = b_abs
            if r["kind"] == "pos":
                pos_pool.append((q, a_abs, b_abs))
            elif is_hard:
                hard_pool.append((q, a_abs, b_abs))
            else:
                easy_pool.append(q)
    # extra pure-noise negatives across a wide level range (incl. very quiet floors)
    for _ in range(40):
        n = int(SR * (1.5 + rng.random() * 2.0))
        amp = float(10.0 ** rng.uniform(1.6, 3.7))  # ~40 .. 5000
        noise = (rng.standard_normal(n) * amp).astype(np.int16)
        easy_pool.append(feat(noise))
    easy_pool.append(np.tile(q_sil[None, :], (120, 1)))
    print(f"pools: pos={len(pos_pool)} hard_neg={len(hard_pool)} easy_neg={len(easy_pool)} "
          f"({time.time()-t0:.1f}s)", flush=True)

    def pad_window(seq, end):
        start = end - FRAMES
        out = np.empty((FRAMES, MELS), dtype=np.uint8)
        for i in range(FRAMES):
            j = start + i
            out[i] = seq[j] if 0 <= j < len(seq) else q_sil
        return out

    def sample_pos():
        q, a, b = pos_pool[rng.integers(0, len(pos_pool))]
        alen = b - a + 1
        if alen <= FRAMES:
            lo = max(FRAMES - 1, b - POS_MARGIN_FRAMES)
            hi = max(lo, a + FRAMES - 1 + POS_MARGIN_FRAMES)
        else:
            # Phrase too long for the 0.8 s window: label windows near phrase end positive.
            lo = max(FRAMES - 1, b - 10)
            hi = max(lo, b + 12)
        end = int(rng.integers(lo, hi + 1))
        return pad_window(q, end)

    def sample_easy_neg():
        q = easy_pool[rng.integers(0, len(easy_pool))]
        L = len(q)
        if L >= FRAMES:
            end = int(rng.integers(FRAMES - 1, L + 16))
        else:
            end = int(rng.integers(max(0, L - 1), FRAMES + 16))
        return pad_window(q, end), False

    def sample_hard_neg():
        q, a, b = hard_pool[rng.integers(0, len(hard_pool))]
        alen = b - a + 1
        u = rng.random()
        if u < 0.60:
            # whole near-miss phrase in the window (hardest: mirrors positive range)
            if alen <= FRAMES:
                lo = max(FRAMES - 1, b - POS_MARGIN_FRAMES - 2)
                hi = max(lo, a + FRAMES - 1 + POS_MARGIN_FRAMES + 2)
            else:
                lo = max(FRAMES - 1, b - 12)
                hi = max(lo, b + 12)
            hi = min(hi, len(q) - 1 + 5)
            if hi < lo:
                hi = lo
            end = int(rng.integers(lo, hi + 1))
        elif u < 0.80:
            # window ends during the phrase (partial onset like "hey")
            lo = max(FRAMES - 1, a + 8)
            hi = max(lo, b - 2)
            end = int(rng.integers(lo, hi + 1))
        else:
            # window cuts the phrase onset (e.g. tail "...ick")
            lo = a + FRAMES
            hi = lo + 24
            end = int(rng.integers(lo, hi + 1))
        return pad_window(q, end), True

    def sample_neg():
        u = rng.random()
        if u < 0.52:
            return sample_hard_neg()
        if u < 0.72:
            q = hard_pool[rng.integers(0, len(hard_pool))][0]
            L = len(q)
            if L >= FRAMES:
                end = int(rng.integers(FRAMES - 1, L + 16))
            else:
                end = int(rng.integers(max(0, L - 1), FRAMES + 16))
            return pad_window(q, end), True
        return sample_easy_neg()

    def to_tensor(qbatch):
        x = (qbatch.astype(np.float32) - 128.0) / Q_SCALE   # (B, FRAMES, MELS)
        return torch.from_numpy(x)[:, None, :, :]

    def freq_warp(qbatch):
        """Random +/-8% mel-axis warp (vocal-tract / accent augmentation)."""
        if rng.random() >= 0.5:
            return qbatch
        out = qbatch.copy()
        for b in range(len(out)):
            if rng.random() < 0.5:
                scale = float(rng.uniform(0.92, 1.08))
                src = np.clip((np.arange(MELS) - MELS / 2.0) / scale + MELS / 2.0, 0, MELS - 1)
                lo = np.floor(src).astype(int)
                hi = np.minimum(lo + 1, MELS - 1)
                frac = (src - lo).astype(np.float32)
                qb = out[b].astype(np.float32)
                warped = qb[:, lo] * (1.0 - frac) + qb[:, hi] * frac
                out[b] = np.clip(np.rint(warped), 0, 255).astype(out.dtype)
        return out

    def spec_aug(x):
        B = x.shape[0]
        for b in range(B):
            if rng.random() < 0.5:
                w = int(rng.integers(1, 4)); f0 = int(rng.integers(0, MELS - w))
                x[b, :, :, f0:f0 + w] = 0.0
            if rng.random() < 0.5:
                w = int(rng.integers(2, 9)); t0 = int(rng.integers(0, FRAMES - w))
                x[b, :, t0:t0 + w, :] = 0.0
        return x

    # ---- held-out validation streams (features extracted once) ----
    val_pos_clips = [r for r in val_clips if r["kind"] == "pos"]
    val_neg_clips = [r for r in val_clips if r["kind"] == "neg"]

    def padded_wave(wav, pre_s, post_s):
        pre = np.zeros(int(round(pre_s * SR)), dtype=np.int16)
        post = np.zeros(int(round(post_s * SR)), dtype=np.int16)
        return np.concatenate([pre, wav, post])

    def stream_ends(q, stride):
        return list(range(FRAMES - 1, len(q), stride))

    # Positive validation streams: 0.4 s silence before and after the clip.
    val_pos_q = []
    for r in val_pos_clips:
        w = padded_wave(read_wav16(r["path"]), PRE_PAD_S, POST_PAD_S)
        val_pos_q.append(feat(w))
    val_pos_ends = [stream_ends(q, STREAM_STRIDE) for q in val_pos_q]

    # Negative validation streams: held-out negatives concatenated with gaps, 3 variants.
    gap = np.zeros(int(round(GAP_S * SR)), dtype=np.int16)
    def concat_stream(wavs):
        parts = []
        for w in wavs:
            parts.append(w)
            parts.append(gap)
        return np.concatenate(parts) if parts else np.zeros(SR, dtype=np.int16)

    neg_variants = {}
    raw_wavs = [read_wav16(r["path"]) for r in val_neg_clips]
    neg_variants["raw"] = concat_stream(raw_wavs)
    rng_eval = np.random.default_rng(args.seed + 99)
    neg_variants["white15"] = concat_stream(
        [noisy_wave(w, rng_eval, 15.0, "white") for w in raw_wavs])
    neg_variants["pink12"] = concat_stream(
        [noisy_wave(w, rng_eval, 12.0, "pink") for w in raw_wavs])
    val_neg_q = {k: feat(w) for k, w in neg_variants.items()}
    val_neg_ends = {k: stream_ends(q, STREAM_STRIDE) for k, q in val_neg_q.items()}
    val_neg_dur = {k: len(w) / SR for k, w in neg_variants.items()}
    val_neg_seconds = sum(val_neg_dur.values())

    # Individual hard-negative clips padded like positives (per-clip false-trigger report).
    val_hard = [r for r in val_neg_clips if r["text"] in hard_neg_texts]
    val_hard_q = [feat(padded_wave(read_wav16(r["path"]), PRE_PAD_S, POST_PAD_S)) for r in val_hard]
    val_hard_ends = [stream_ends(q, STREAM_STRIDE) for q in val_hard_q]
    print(f"val streams: pos={len(val_pos_q)} neg={len(val_neg_q)} "
          f"neg_total={val_neg_seconds:.1f}s hard={len(val_hard)} ({time.time()-t0:.1f}s)", flush=True)

    def triggers(scores, th, n_cons=TRIGGER_COUNT, cooldown=COOLDOWN_STEPS):
        consec = 0
        cool = 0
        n = 0
        for s in scores:
            if cool > 0:
                cool -= 1
                consec = 0
                continue
            if s >= th:
                consec += 1
                if consec >= n_cons:
                    n += 1
                    consec = 0
                    cool = cooldown
            else:
                consec = 0
        return n

    def evaluate_model():
        def window_scores(q, ends, batch=256):
            model.eval()
            out = []
            with torch.no_grad():
                for i in range(0, len(ends), batch):
                    ee = ends[i:i + batch]
                    wins = np.stack([q[e - FRAMES + 1:e + 1] for e in ee])
                    sc = torch.sigmoid(model(to_tensor(wins).to(device))).cpu().numpy()
                    out.append(sc)
            model.train()
            return np.concatenate(out) if out else np.zeros(0, dtype=np.float32)

        pos_scores = [window_scores(q, e) for q, e in zip(val_pos_q, val_pos_ends)]
        neg_scores = {k: window_scores(q, val_neg_ends[k]) for k, q in val_neg_q.items()}
        hard_scores = [window_scores(q, e) for q, e in zip(val_hard_q, val_hard_ends)]

        def metrics_for(th, n_cons):
            rec = float(np.mean([triggers(s, th, n_cons) > 0 for s in pos_scores])) if pos_scores else 0.0
            fp_by = {k: triggers(s, th, n_cons) for k, s in neg_scores.items()}
            fp_total = sum(fp_by.values())
            dur = sum(val_neg_dur.values())
            fph = fp_total * 3600.0 / dur if dur > 0 else 0.0
            hard_hits = sum(int(triggers(s, th, n_cons) > 0) for s in hard_scores)
            return rec, fph, fp_total, hard_hits, fp_by

        thresholds = np.arange(0.20, 0.999, 0.005)
        candidates = []
        for n_cons in (1,):
            for th in thresholds:
                rec, fph, fp_total, hard_hits, fp_by = metrics_for(float(th), n_cons)
                candidates.append(dict(th=float(th), n=n_cons, recall=rec, fph=fph,
                                       fp_total=fp_total, hard_hits=hard_hits, fp_by=fp_by))

        # Maximize recall subject to FPH <= TARGET_FPH; if unattainable, fall back to
        # progressively looser caps and report the actual operating point honestly.
        chosen = None
        cap_used = None
        for cap in (TARGET_FPH, 1.0, 2.0, 5.0, 10.0, 20.0, 50.0, 1e9):
            pool = [c for c in candidates if c["fph"] <= cap + 1e-9 and c["recall"] > 0]
            if not pool:
                continue
            max_rec = max(c["recall"] for c in pool)
            pool = [c for c in pool if c["recall"] == max_rec]
            n_sel = 1
            pool = [c for c in pool if c["n"] == n_sel]
            ths = [c["th"] for c in pool]
            mid = (min(ths) + max(ths)) / 2.0
            th_chosen = min(thresholds, key=lambda t: abs(float(t) - mid))
            rec, fph, fp_total, hard_hits, fp_by = metrics_for(float(th_chosen), n_sel)
            chosen = dict(th=float(th_chosen), n=n_sel, recall=rec, fph=fph,
                          fp_total=fp_total, hard_hits=hard_hits, fp_by=fp_by)
            cap_used = cap
            break
        if chosen is None:
            th_chosen, n_sel = 0.97, 1
            rec, fph, fp_total, hard_hits, fp_by = metrics_for(th_chosen, n_sel)
            chosen = dict(th=th_chosen, n=n_sel, recall=rec, fph=fph,
                          fp_total=fp_total, hard_hits=hard_hits, fp_by=fp_by)
            cap_used = None
        chosen.update(pos_scores=pos_scores, neg_scores=neg_scores,
                      hard_scores=hard_scores, hard_total=len(hard_scores), cap_used=cap_used)
        return chosen

    model = Net(fc1_out=args.fc1_out)
    opt = torch.optim.Adam(model.parameters(), lr=2e-3, weight_decay=1e-4)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=args.steps, eta_min=2e-4)
    device = torch.device("mps" if torch.backends.mps.is_available() else "cpu")
    model.to(device)
    lossf = nn.BCEWithLogitsLoss()
    batch = 64

    model.train()
    t1 = time.time()
    for step in range(1, args.steps + 1):
        pb = np.stack([sample_pos() for _ in range(batch // 2)])
        neg_pairs = [sample_neg() for _ in range(batch // 2)]
        nb = np.stack([w for w, _ in neg_pairs])
        hard_flags = torch.tensor([f for _, f in neg_pairs], dtype=torch.bool)
        qb = freq_warp(np.concatenate([pb, nb], axis=0))
        xb = to_tensor(qb)
        yb = torch.cat([torch.ones(batch // 2), torch.zeros(batch // 2)])
        xb = spec_aug(xb).to(device)
        yb = yb.to(device)
        logits = model(xb)
        per = F.binary_cross_entropy_with_logits(logits, yb, reduction="none")
        w = torch.ones_like(yb)
        hw = torch.zeros_like(yb, dtype=torch.bool)
        hw[batch // 2:] = hard_flags.to(device)
        w = torch.where(hw, torch.full_like(w, args.hard_weight), w)
        loss = (per * w).mean()
        opt.zero_grad()
        loss.backward()
        opt.step()
        sched.step()
        if step % 250 == 0 or step == 1:
            print(f"step {step}: loss={loss.item():.4f} ({time.time()-t1:.0f}s)", flush=True)
        if step % 1000 == 0 or step == args.steps:
            info = evaluate_model()
            print(f"  eval @ {step}: recall={info['recall']:.3f} FPH={info['fph']:.2f} "
                  f"(cap {info['cap_used']}) hard={info['hard_hits']}/{info['hard_total']} "
                  f"N={info['n']} threshold={info['th']:.3f}", flush=True)

    final = evaluate_model()
    th = final["th"]
    n_cons = final["n"]
    rec = final["recall"]
    r_fph = final["fph"]
    hard_hits = final["hard_hits"]
    hard_total = final["hard_total"]

    pos_trig_counts = [triggers(s, th, n_cons) for s in final["pos_scores"]]
    pos_max_scores = [float(s.max()) if len(s) else 0.0 for s in final["pos_scores"]]
    fp_parts = ", ".join(f"{k}={v}" for k, v in sorted(final["fp_by"].items()))
    print(f"FINAL: threshold={th:.3f} N={n_cons} val_recall={rec:.3f} "
          f"val_FPH={r_fph:.3f} ({final['fp_total']} false triggers over {val_neg_seconds:.0f}s) "
          f"[{fp_parts}] hard_neg_triggers={hard_hits}/{hard_total} "
          f"pos_score_min={min(pos_max_scores):.3f} max={max(pos_max_scores):.3f} "
          f"pos_triggers_per_clip={np.mean(pos_trig_counts):.2f}")

    # export C header (weights + constants only; mel filterbank computed at firmware init)
    model.cpu().eval()
    def arr(name, t):
        v = t.detach().cpu().numpy().astype(np.float32).ravel()
        body = ", ".join(f"{x:.9g}f" for x in v)
        return f"static const float {name}[{v.size}] = {{ {body} }};\n"
    out = []
    out.append("// Auto-generated by tools/wakeword/train.py. Do not edit by hand.\n")
    out.append("#pragma once\n#include <stdint.h>\n\n")
    out.append(f"#define WW_FEAT_MEAN {cfmt(mean)}\n")
    out.append(f"#define WW_FEAT_STD {cfmt(std)}\n")
    out.append(f"#define WW_Q_SCALE {cfmt(Q_SCALE)}\n")
    out.append(f"#define WW_THRESHOLD {cfmt(th)}\n")
    out.append(f"#define WW_TRIGGER_COUNT {n_cons}\n")
    out.append(f"#define WW_SR {SR}\n#define WW_WIN {WIN}\n#define WW_HOP {HOP}\n#define WW_NFFT {NFFT}\n")
    out.append(f"#define WW_MELS {MELS}\n#define WW_FRAMES {FRAMES}\n#define WW_EPS {cfmt(EPS)}\n")
    out.append(f"#define WW_FMIN {cfmt(FMIN)}\n#define WW_FMAX {cfmt(FMAX)}\n")
    out.append(f"#define WW_C1_OUT {model.c1.out_channels}\n#define WW_C2_OUT {model.c2.out_channels}\n")
    out.append(f"#define WW_C3_OUT {model.c3.out_channels}\n#define WW_C4_OUT {model.c4.out_channels}\n")
    out.append(f"#define WW_FC1_IN {model.fc1.in_features}\n#define WW_FC1_OUT {model.fc1.out_features}\n\n")
    out.append(arr("WW_C1_W", model.c1.weight)); out.append(arr("WW_C1_B", model.c1.bias))
    out.append(arr("WW_C2_W", model.c2.weight)); out.append(arr("WW_C2_B", model.c2.bias))
    out.append(arr("WW_C3_W", model.c3.weight)); out.append(arr("WW_C3_B", model.c3.bias))
    out.append(arr("WW_C4_W", model.c4.weight)); out.append(arr("WW_C4_B", model.c4.bias))
    out.append(arr("WW_FC1_W", model.fc1.weight)); out.append(arr("WW_FC1_B", model.fc1.bias))
    out.append(arr("WW_FC2_W", model.fc2.weight)); out.append(arr("WW_FC2_B", model.fc2.bias))
    out.append(f"static const uint8_t WW_SIL_FRAME[{MELS}] = {{ " +
               ", ".join(str(int(x)) for x in q_sil) + " };\n")
    with open(args.out, "w") as f:
        f.write("".join(out))
    params = sum(p.numel() for p in model.parameters())
    print(f"exported {args.out} ({params} params)")

    with open(os.path.join(args.data, "metrics.txt"), "w") as f:
        f.write(f"threshold={th:.6f}\n")
        f.write(f"trigger_count={n_cons}\n")
        f.write(f"cooldown_steps={COOLDOWN_STEPS}\n")
        f.write(f"stream_stride_frames={STREAM_STRIDE}\n")
        f.write(f"recall={rec:.4f}\n")
        f.write(f"fph={r_fph:.4f}\n")
        f.write(f"fph_cap_used={final['cap_used']}\n")
        f.write(f"false_triggers={final['fp_total']}\n")
        f.write(f"neg_stream_seconds={val_neg_seconds:.1f}\n")
        f.write(f"hard_neg_triggers={hard_hits}/{hard_total}\n")
        f.write(f"pos_clips={len(val_pos_q)} pos_score_min={min(pos_max_scores):.4f} "
                f"pos_score_max={max(pos_max_scores):.4f}\n")
        f.write(f"fph_by_variant: {fp_parts}\n")
        f.write(f"val_neg_seconds_by_variant: " +
                ", ".join(f"{k}={v:.0f}" for k, v in sorted(val_neg_dur.items())) + "\n")
        f.write(f"note=held-out synthetic TTS voices only; fnr/fpr on real microphone audio unmeasured\n")


if __name__ == "__main__":
    main()
