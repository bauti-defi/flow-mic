"""Log-mel features shared by wake-word training and the firmware (must match wakeword.c).

16 kHz mono PCM -> 30 ms Hann windows, 10 ms hop, 512-point FFT, 40 mel bands (20-7600 Hz),
natural log. The float log-mel is standardized with the dataset mean/std and quantized to
uint8 (norm * 40 + 128), which is what the firmware stores and what the model consumes.
"""

import numpy as np

SR = 16000
WIN = 480          # 30 ms
HOP = 160          # 10 ms
NFFT = 512
MELS = 40
FRAMES = 80        # 0.8 s of context per inference
FMIN = 20.0
FMAX = 7600.0
EPS = 1e-6
Q_SCALE = 40.0     # uint8 feature = clamp(round(norm * Q_SCALE + 128), 0, 255)


def mel_matrix() -> np.ndarray:
    """(MELS, NFFT//2+1) triangular mel filterbank in the power domain."""
    def hz_to_mel(hz):
        return 2595.0 * np.log10(1.0 + hz / 700.0)

    def mel_to_hz(mel):
        return 700.0 * (10.0 ** (mel / 2595.0) - 1.0)

    pts = mel_to_hz(np.linspace(hz_to_mel(FMIN), hz_to_mel(FMAX), MELS + 2))
    freqs = np.linspace(0.0, SR / 2.0, NFFT // 2 + 1)
    fb = np.zeros((MELS, NFFT // 2 + 1), dtype=np.float32)
    for m in range(MELS):
        lo, ce, hi = pts[m], pts[m + 1], pts[m + 2]
        up = (freqs - lo) / max(ce - lo, 1e-9)
        dn = (hi - freqs) / max(hi - ce, 1e-9)
        fb[m] = np.maximum(0.0, np.minimum(up, dn))
    return fb


def hann() -> np.ndarray:
    n = np.arange(WIN)
    return (0.5 - 0.5 * np.cos(2.0 * np.pi * n / (WIN - 1))).astype(np.float32)


def logmel(audio: np.ndarray) -> np.ndarray:
    """audio: int16 or float32 mono at 16 kHz. Returns (T, MELS) float32 natural-log mel."""
    x = np.asarray(audio, dtype=np.float32)
    if len(x) < WIN:
        x = np.pad(x, (0, WIN - len(x)))
    n_frames = 1 + (len(x) - WIN) // HOP
    idx = np.arange(WIN)[None, :] + HOP * np.arange(n_frames)[:, None]
    frames = x[idx] * hann()[None, :]
    spec = np.fft.rfft(frames, n=NFFT, axis=1).astype(np.complex64)
    power = (spec.real ** 2 + spec.imag ** 2).astype(np.float32)
    mel = power @ mel_matrix().T
    return np.log(mel + EPS).astype(np.float32)


def quantize(lm: np.ndarray, mean: float, std: float) -> np.ndarray:
    q = np.rint((lm - mean) / std * Q_SCALE + 128.0)
    return np.clip(q, 0, 255).astype(np.uint8)


def dequantize(q: np.ndarray) -> np.ndarray:
    return ((q.astype(np.float32) - 128.0) / Q_SCALE)


def read_wav16(path: str) -> np.ndarray:
    import wave
    with wave.open(path, "rb") as w:
        assert w.getframerate() == SR and w.getnchannels() == 1 and w.getsampwidth() == 2, path
        return np.frombuffer(w.readframes(w.getnframes()), dtype=np.int16).copy()


def write_wav16(path: str, samples: np.ndarray) -> None:
    import wave
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(SR)
        w.writeframes(np.asarray(np.clip(samples, -32768, 32767), dtype=np.int16).tobytes())
