"""NumPy reference for the exported wake-word model (firmware/main/wakeword_model.h).

Reads weights/constants from the generated header, computes streaming log-mel features
with features.py, and evaluates the model on the continuous stream exactly like the C
firmware: no padding, one inference for every window ending at frames FRAMES-1 .. T-1
(one per new frame = every HOP samples) once at least FRAMES frames exist.

Usage:
  python infer_ref.py WAV [WAV ...] [--header PATH] [--scores]
"""

import argparse
import os
import re
import sys

import numpy as np

from features import SR, WIN, HOP, NFFT, MELS, FRAMES, logmel, mel_matrix

FLOAT_ARRAY_RE = re.compile(
    r"static\s+const\s+float\s+(WW_[A-Z0-9_]+)\[(\d+)\]\s*=\s*\{([^}]*)\};", re.S)
U8_ARRAY_RE = re.compile(
    r"static\s+const\s+uint8_t\s+(WW_[A-Z0-9_]+)\[(\d+)\]\s*=\s*\{([^}]*)\};", re.S)
MACRO_RE = re.compile(r"^\s*#define\s+(WW_[A-Z0-9_]+)\s+([-+0-9.eEf]+)\s*$", re.M)


def parse_header(path):
    text = open(path, "r").read()
    macros = {}
    for name, val in MACRO_RE.findall(text):
        v = val.rstrip("f")
        try:
            macros[name] = int(v) if re.fullmatch(r"-?\d+", v) else float(v)
        except ValueError:
            pass
    arrays = {}
    for name, n, body in FLOAT_ARRAY_RE.findall(text):
        vals = [float(x.strip().rstrip("f")) for x in body.split(",") if x.strip()]
        assert len(vals) == int(n), (name, len(vals), n)
        arrays[name] = np.array(vals, dtype=np.float32)
    for name, n, body in U8_ARRAY_RE.findall(text):
        vals = [int(x.strip()) for x in body.split(",") if x.strip()]
        assert len(vals) == int(n), (name, len(vals), n)
        arrays[name] = np.array(vals, dtype=np.uint8)
    return macros, arrays


def stream_logmel_quant(wav, macros):
    """No-padding streaming frames + uint8 quantization using header constants."""
    x = np.asarray(wav, dtype=np.float32)
    if len(x) < WIN:
        return np.zeros((0, MELS), dtype=np.uint8)
    n_frames = 1 + (len(x) - WIN) // HOP
    idx = np.arange(WIN)[None, :] + HOP * np.arange(n_frames)[:, None]
    n = np.arange(WIN)
    hann = (0.5 - 0.5 * np.cos(2.0 * np.pi * n / (WIN - 1))).astype(np.float32)
    frames = x[idx] * hann[None, :]
    spec = np.fft.rfft(frames, n=NFFT, axis=1).astype(np.complex64)
    power = (spec.real ** 2 + spec.imag ** 2).astype(np.float32)
    mel = (power @ mel_matrix().T).astype(np.float32)
    lm = np.log(mel + macros.get("WW_EPS", 1e-6)).astype(np.float32)
    q = np.rint((lm - macros["WW_FEAT_MEAN"]) / macros["WW_FEAT_STD"]
                * macros["WW_Q_SCALE"] + 128.0)
    return np.clip(q, 0, 255).astype(np.uint8)


def conv2d(x, w, b):
    """x: (C,H,W), w: (O,C,3,3), b: (O,). stride 2, pad 1, ReLU."""
    c, h, wd = x.shape
    o, _, kh, kw = w.shape
    oh = (h + 2 - kh) // 2 + 1
    ow = (wd + 2 - kw) // 2 + 1
    xp = np.zeros((c, h + 2, wd + 2), dtype=np.float32)
    xp[:, 1:h + 1, 1:wd + 1] = x
    patches = np.lib.stride_tricks.sliding_window_view(xp, (kh, kw), axis=(1, 2))
    patches = patches[:, ::2, ::2, :, :][:, :oh, :ow, :, :]
    out = np.tensordot(w, patches, axes=([1, 2, 3], [0, 3, 4])).astype(np.float32)
    out += b.reshape(o, 1, 1)
    return np.maximum(out, 0.0)


def forward(window_q, macros, arrays):
    """window_q: (FRAMES, MELS) uint8 -> sigmoid probability."""
    x = ((window_q.astype(np.float32) - 128.0) / macros["WW_Q_SCALE"])[None, :, :]
    x = conv2d(x, arrays["WW_C1_W"].reshape(8, 1, 3, 3), arrays["WW_C1_B"])
    x = conv2d(x, arrays["WW_C2_W"].reshape(12, 8, 3, 3), arrays["WW_C2_B"])
    x = conv2d(x, arrays["WW_C3_W"].reshape(16, 12, 3, 3), arrays["WW_C3_B"])
    x = conv2d(x, arrays["WW_C4_W"].reshape(16, 16, 3, 3), arrays["WW_C4_B"])
    flat = x.reshape(-1)  # channel-major: matches PyTorch flatten(1)
    fc1_out = int(macros.get("WW_FC1_OUT", 16))
    h = flat @ arrays["WW_FC1_W"].reshape(fc1_out, -1).T + arrays["WW_FC1_B"]
    h = np.maximum(h, 0.0)
    logit = float(h @ arrays["WW_FC2_W"].reshape(-1) + arrays["WW_FC2_B"][0])
    return float(1.0 / (1.0 + np.exp(-logit)))


def stream_scores(wav, macros, arrays):
    """Scores for windows ending at frames FRAMES-1 .. T-1 (stride 1 frame)."""
    q = stream_logmel_quant(wav, macros)
    T = len(q)
    if T < FRAMES:
        return np.zeros(0, dtype=np.float32)
    scores = []
    for end in range(FRAMES - 1, T):
        win = q[end - FRAMES + 1:end + 1]
        scores.append(forward(win, macros, arrays))
    return np.array(scores, dtype=np.float32)


def main():
    ap = argparse.ArgumentParser()
    default_header = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                  "..", "..", "firmware", "main", "wakeword_model.h")
    ap.add_argument("wavs", nargs="+")
    ap.add_argument("--header", default=default_header)
    ap.add_argument("--scores", action="store_true", help="print every inference score")
    args = ap.parse_args()

    from features import read_wav16
    macros, arrays = parse_header(args.header)
    for path in args.wavs:
        wav = read_wav16(path)
        sc = stream_scores(wav, macros, arrays)
        mx = float(sc.max()) if len(sc) else 0.0
        frames = 1 + (len(wav) - WIN) // HOP if len(wav) >= WIN else 0
        print(f"{path}: frames={frames} max_score={mx:.6f} inferences={len(sc)}")
        if args.scores and len(sc):
            print("  scores: " + " ".join(f"{x:.5f}" for x in sc))


if __name__ == "__main__":
    main()
