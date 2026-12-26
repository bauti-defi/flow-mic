# Wake-word pipeline ("hey rick")

Host-side tools for the on-device wake-word detector in `firmware/main/wakeword.c` /
`firmware/main/wakeword_model.h`.

| File | Role |
|---|---|
| `features.py` | Log-mel front end shared with the firmware: 16 kHz mono PCM, 30 ms Hann window, 10 ms hop, 512-point FFT, 40 mel bands (20–7600 Hz), natural log, dataset mean/std, uint8 quantization (`norm * 40 + 128`). Must stay numerically in sync with `wakeword.c`. |
| `gen_data.py` | Generates synthetic positives (`"hey rick"` phrase variants) and negative / hard-negative speech with macOS `say`, plus `manifest.json`. |
| `train.py` | Trains the small CNN, calibrates threshold and consecutive-trigger count on held-out TTS voices, writes `<data>/metrics.txt`, and exports `firmware/main/wakeword_model.h`. |
| `infer_ref.py` | NumPy reference inference from the exported header; prints streaming scores for 16 kHz mono WAVs. |
| `eval_ref.py` | Held-out validation of the exported header using `infer_ref.py` and `train.py`'s streaming protocol; reports recall, false triggers/hour, and hard-negative hits. |
| `test_host.c` | Host harness for the real `wakeword.c`; feeds a 16 kHz mono WAV in 160-sample chunks and prints total log-mel frames and max score. |

There is no `requirements.txt` and no pinned Python dependency list. The scripts import
`numpy` (`features.py`, `gen_data.py`, `infer_ref.py`, `eval_ref.py`, `train.py`) and `torch`
(`train.py` only). `gen_data.py` also requires macOS `say` with the voices listed in `VOICES` installed.
For example: `python3 -m pip install numpy torch`.

## 1. Generate synthetic data (macOS)

```sh
python3 tools/wakeword/gen_data.py --out /tmp/flowmic-ww-data
```

- Writes 16 kHz mono 16-bit WAVs under `<out>/pos/` and `<out>/neg/` plus `<out>/manifest.json`
  (`kind`, `voice`, `rate`, `text`, `path`, `seconds`).
- Uses `say --data-format=LEI16@16000` across `VOICES` and several speech rates. Positives are
  five `"hey rick"` variants; negatives mix `HARD_NEG` near-misses and `NEG_SENTENCES`.
- Defaults: `--out /tmp/flowmic-ww-data`, `--workers 8`.
- Re-running reuses existing WAVs larger than 1000 bytes. Missing voices or synth failures are
  skipped (only clips that succeed appear in the manifest and final counts).

`train.py`'s default `--data` is a different path (`/tmp/emq/ww/data`), so pass `--data`
explicitly as shown below (or move the generated directory).

## 2. Train, calibrate, and export the firmware header

```sh
python3 tools/wakeword/train.py --data /tmp/flowmic-ww-data
```

- Defaults: `--steps 8000`, `--seed 1337`, `--pos-aug 7`, `--neg-aug 2`.
- Splits by voice: `HOLDOUT_VOICES` never appear in training and are used only for validation.
- Waveform augmentation: speed 0.82–1.2×, gain, synthetic reverb, white/pink/babble noise,
  random leading/trailing context (silence, low-level noise, or babble), plus SpecAugment.
  Positive windows are aligned to the active speech span of each clip.
- Validation simulates the firmware stream: one inference every 50 ms (`STREAM_STRIDE=5`
  frames), a 1 s cooldown after a trigger (`COOLDOWN_STEPS=20`), and a trigger when
  `WW_TRIGGER_COUNT` consecutive scores reach the threshold (currently 1: on-device inference
  takes ~32 ms and the high-score plateau is ~40-50 ms, so only one 50 ms sample is reliable).
  It scores held-out positive clips and long raw/white/pink negative streams, plus individual
  hard-negative clips. Threshold is swept from 0.20 to 0.995 in 0.005 steps to maximize recall
  subject to `TARGET_FPH=0.5` false triggers per hour, falling back to looser caps and reporting
  the actual operating point. These are synthetic-TTS metrics only; real-voice recall and
  real-room false-trigger rates are not measured.
- Exports `firmware/main/wakeword_model.h` by default (override with `--out`): constants
  (`WW_FEAT_MEAN`, `WW_FEAT_STD`, `WW_Q_SCALE`, `WW_THRESHOLD`, `WW_TRIGGER_COUNT`, feature and
  architecture macros), float32 weights, and the silence frame `WW_SIL_FRAME`. The header is
  generated — do not edit it by hand; rebuild/reflash the firmware after retraining.
- Writes `<data>/metrics.txt` with threshold, trigger count, recall, false triggers/hour,
  per-variant counts, and a note that real-microphone performance is unmeasured. The script uses
  MPS when available, otherwise CPU, and prints `FINAL: ...` metrics to stdout.

## 3. Host parity check

Compile the host harness against the real detector and run it on a 16 kHz mono 16-bit WAV:

```sh
cc -O2 -I firmware/main tools/wakeword/test_host.c firmware/main/wakeword.c -lm -o /tmp/flowmic-ww-test
/tmp/flowmic-ww-test /path/to/16k-mono.wav
```

`test_host` prints `frames=<n> max_score=<p>`. It feeds 160-sample (10 ms) chunks and calls
`ww_score()` after each chunk, reporting the maximum score over the stream.

Compare with the NumPy reference on the same WAV and header:

```sh
python3 tools/wakeword/infer_ref.py /path/to/16k-mono.wav --scores
```

`infer_ref.py` reads weights and constants from `firmware/main/wakeword_model.h` by default
(`--header PATH` overrides), computes no-padding streaming log-mel features, and prints
`frames`, `max_score`, and `inferences`; `--scores` prints every window score. Inputs must be
16 kHz mono 16-bit PCM (for example a clip from `gen_data.py`, or
`say -v Samantha --data-format=LEI16@16000 -o /tmp/heyrick.wav "hey rick"`). The two max scores
should agree closely. Note that both report a raw max score, not the device's consecutive-window
trigger, cooldown, or peer/session check. These are host-side tests, not live microphone/device
validation.

## 4. Held-out validation of the exported header

`eval_ref.py` scores the shipped header (weights + constants parsed by `infer_ref.py`) on the
held-out validation split from `manifest.json`:

```sh
python3 tools/wakeword/eval_ref.py --data /tmp/emq/ww/data
```

Defaults come from the header and match the device; the metrics below were recorded at the earlier
`WW_THRESHOLD` (0.97), `WW_TRIGGER_COUNT`
(1), one inference every 5 frames / 50 ms (`--stride 5`), and a 1 s cooldown
(`--cooldown-s 1.0`, 20 steps). `--header`, `--threshold`, `--trigger-count`, `--stride`,
`--cooldown-s`, and `--seed` override the defaults.

Method (mirrors `train.py`'s validation protocol):
- Held-out set = manifest entries whose `voice` is in `HOLDOUT_VOICES` (6 TTS voices: Daniel,
  Moira, Tessa, Rishi, Eddy (English (UK)), Sandy (English (US))): 102 positive clips and 150
  negative clips (72 of them hard negatives).
- Positives: each clip is padded with 0.4 s silence before/after and quantized with the header's
  `WW_FEAT_MEAN`/`WW_FEAT_STD`; windows end at frames 79 + 5k (50 ms cadence). A trigger is one
  score ≥ threshold with `trigger_count` = 1, followed by a 1 s (20-step) cooldown; recall is the
  fraction of clips with ≥ 1 trigger. Positive max-score range: min 0.5046, median 0.9990, max
  1.0000.
- Negatives: the 150 held-out negatives are concatenated with 0.25 s gaps into three streams
  (`raw`, `white15`, `pink12`, using train.py's seed 1337+99 RNG and noise functions), 309.4 s
  each (928.3 s total). Triggers are counted with the same threshold/N/stride/cooldown state
  machine; FPH = triggers × 3600 / total stream seconds.
- Hard negatives: the 72 individual held-out near-miss clips are padded like positives; reported
  as clips with ≥ 1 trigger.

Measured on the earlier `firmware/main/wakeword_model.h` operating point (model_v3 weights, 8893 params,
`WW_THRESHOLD` 0.97 / `WW_TRIGGER_COUNT` 1) on 2026-12-26; shipped firmware now uses 0.50 / 1:

| Metric | Result |
|---|---|
| Recall (held-out synthetic TTS, 50 ms cadence, N=1) | **83/102 = 0.8137** |
| False triggers (928.3 s, raw/white15/pink12) | **29 total** (raw 10, white15 8, pink12 11) |
| False triggers per hour | **112.46** |
| Hard negatives triggered | **11/72** |

These are synthetic TTS numbers from the desktop NumPy reference, not live-device or real-voice
measurements. The harness was cross-checked against the archived training logs at their original
100 ms stride (stored under `/tmp/emq/ww/`):

```sh
python3 tools/wakeword/eval_ref.py --data /tmp/emq/ww/data --header /tmp/emq/ww/model_v3.h --threshold 0.99 --trigger-count 2 --stride 10
python3 tools/wakeword/eval_ref.py --data /tmp/emq/ww/data --header /tmp/emq/ww/model_v4.h --threshold 0.96 --trigger-count 3 --stride 10
```

`model_v3.h` at 0.99 / N=2 reproduces recall 0.4510 (46/102), 0 false triggers, 1/72 hard
negatives; `model_v4.h` at 0.96 / N=3 reproduces recall 0.3725 (38/102), 0 false triggers, 0/72.
(`/tmp/emq/ww/data/metrics.txt` is from that older 100 ms v4 run, not the shipped 0.97 / N=1
header.)

## 5. Run on the device

`firmware/main/main.c` downsamples 48 kHz microphone audio to 16 kHz (average of 3 samples),
feeds `ww_push_16k()`, and scores every 50 ms while idle, enabled, not in a wake session, and
past the 1 s cooldown. One inference takes ~32 ms on the ESP32-S3 (`-O3` in `wakeword.c`); the
I2S DMA buffer is raised to 80 ms so capture survives the stall, and audio streaming pauses
scoring. It starts a hands-free wake session when `WW_TRIGGER_COUNT` consecutive scores reach
`WW_THRESHOLD` (0.50), at least 150 ms of speech-level audio (peak >= 700) is present in the
800 ms model window, and an authenticated receiver peer/session exists. The activity gate is
intended to reject short handling/knocks such as setting the device down on a table; real-world
confirmation is pending. Wake sessions end on ~1.5 s of silence after speech, 4 s with no speech,
peer loss, a button gesture, or 25 s max, then enter a 1 s cooldown. Wake-word working buffers
(~93 KB) come from PSRAM; without PSRAM `ww_init()` fails, the detector is forced off, and
push-to-talk still works. The shipped header is the `model_v3` CNN weights (8893 params) with
constants hand-tuned to threshold 0.50 / N=1 for the 50 ms device cadence; on held-out
synthetic-TTS voices at that operating point it measures recall 1.0000 (102/102), 227 false
triggers over 928.3 s of negative streams (880.3/hour), and 29/72 hard-negative clips triggered.
The firmware activity gate leaves that 102/102 held-out recall unchanged. The earlier 0.97 / N=1
operating point measured recall 0.8137 (83/102) and 112.46 false triggers/hour. Retraining with
`train.py` calibrates at 50 ms / N=1 and exports matching constants. After regenerating
`wakeword_model.h`, rebuild and flash:

```sh
./scripts/flash-firmware.sh
```

## Limitations

- Training and validation use synthetic macOS TTS voices only; held-out voices are also TTS. At
  the shipped 0.50 / N=1 / 50 ms operating point the held-out synthetic-TTS validation shows 227
  false triggers in 928.3 s (880.3/hour) and 29/72 hard-negative clips triggered, with recall
  1.0000 (102/102); the firmware's 150 ms activity gate leaves that recall unchanged and is
  intended to reject short handling transients, pending real-world confirmation. The earlier
  0.97 / N=1 operating point measured 29 false triggers (112.46/hour), 11/72 hard-negative clips,
  and recall 0.8137 (83/102). False positives and false negatives on real microphones, accents,
  room noise, and the device's 48→16 kHz path are lightly measured (`metrics.txt` notes this
  explicitly); keep it off in noisy rooms.
- Detection is fixed to the phrase `"hey rick"`. The hard-negative list is finite synthetic
  speech, so real conversation can still trigger false positives; keep it off in noisy rooms and
  toggle with a ~0.4 s screen press-and-hold or short middle-PWR press.
- Changing the phrase, voices, hard negatives, or model architecture requires editing the
  Python scripts and matching the firmware (`wakeword.c` has compile-time checks against the
  exported architecture).
- `gen_data.py` silently skips voices that fail to synthesize, which can shrink the corpus
  without an error.
