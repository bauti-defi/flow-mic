# Flow Mic

Turns either supported Waveshare board into a wireless push-to-talk microphone for a Mac:

- **Waveshare ESP32-S3-Touch-LCD-1.54** — 240×240 touch LCD, ES7210 dual-mic ADC, three buttons.
- **Waveshare ESP32-S3-ePaper-1.54 V2** — 200×200 e-paper, ES8311 mic codec, BOOT + PWR buttons.

A single Mac receiver can pair and connect to **multiple devices at once**; all of them play into
the same existing **Flow Mic** virtual input. It also works as a remote button for
[Wispr Flow](https://wisprflow.ai).

- Hold talk on the device (left **BOOT** on Touch-LCD; **BOOT** ≥250 ms on ePaper): it streams its
  microphone over Wi-Fi, and the Mac sees the audio as a normal input device called **Flow Mic**.
- With Wispr Flow running, holding talk also holds Wispr's push-to-talk key (Fn). Release to paste
  the text. Wake phrase **"hey rick"** opens hands-free dictation in builds that include it (off by
  default, see [Wake word](#wake-word-hey-rick)).
- A short **BOOT** tap while recording submits (ends the stream so Wispr pastes); **PLUS** on
  Touch-LCD or **PWR** on ePaper cancels. An idle **BOOT** tap sends Enter on ePaper; Touch-LCD
  uses **PLUS** for Enter while idle.
- It runs on the device's battery and needs no cable once flashed.

```mermaid
flowchart LR
    subgraph Devices["Paired devices (1..N)"]
        B["Touch-LCD: BOOT/PLUS; ePaper V2: BOOT/PWR"] --> A["ES7210 / ES8311 mic"]
        A -->|"48 kHz mono, 10 ms UDP packets"| W[Wi-Fi]
        B -.->|"ENTER / CANCEL packets"| W
    end
    subgraph Mac
        R["flowmic receiver (one session per paired device)"] -->|mixed audio| F["Flow Mic Feed (hidden output)"]
        F -->|loopback| M["Flow Mic (input device)"]
        R -->|Fn key events| X[Wispr Flow]
        R -->|Return / Escape keys| Y[focused app]
        M --> X
    end
    W <-->|"UDP 47800, Mac subscribes via flowmic-<id>.local (mDNS)"| R
```

The Mac always opens the connection, so this works even with the macOS firewall set to "block all
incoming connections".

## Requirements

| What | Notes |
|---|---|
| Waveshare ESP32-S3-Touch-LCD-1.54 | 16MB flash, 240×240 LCD + touch, ES7210 dual-mic (select `--board touch-lcd`) |
| Waveshare ESP32-S3-ePaper-1.54 V2 | 8MB flash, 200×200 e-paper, ES8311 mic (select `--board epaper`) |
| A Mac (Apple Silicon or Intel) | Tested on macOS 26+; needs Command Line Tools (`xcode-select --install`), Xcode not needed |
| 2.4 GHz Wi-Fi | The ESP32-S3 has no 5 GHz radio. The Mac and the device must be on the same LAN, with no client isolation |
| ESP-IDF v5.5.7 | Espressif's official SDK (firmware requires ≥5.5, <5.6); installed below |
| Wispr Flow (optional) | Any app can use the "Flow Mic" input. Wispr just also gets the buttons |

Only these two physical boards are supported. The board choice is compile-time
(`CONFIG_FLOWMIC_BOARD_*`); the flash helper refuses to write a 16MB Touch-LCD image to an 8MB
ePaper board (and vice versa).

## Install

Fresh device (or one you wiped)? From a clean machine, the whole path is below. Prerequisites:

- macOS Command Line Tools (`xcode-select --install`) — provides `git`, `clang`/`swiftc`, `codesign`
  and `plutil` (Xcode itself is not needed).
- ESP-IDF v5.5.x (≥5.5, <5.6), installed at `~/esp/esp-idf` or pointed to by `IDF_PATH` (step 1).
  `scripts/flash-firmware.sh` sources `$IDF_PATH/export.sh` or `~/esp/esp-idf/export.sh` when
  `idf.py` is not already on `PATH`; otherwise it uses the already-exported environment.
- A USB-C cable for flashing, the device itself, and 2.4 GHz Wi-Fi credentials.

```sh
git clone https://github.com/bauti-defi/flow-mic.git
cd flow-mic
./scripts/setup-wifi.sh                 # queues Wi-Fi in ~/.config/flowmic (outside repo)
./scripts/flash-firmware.sh --board touch-lcd --erase   # or --board epaper; wipes, flashes, provisions Wi-Fi
./mac/driver/build.sh && ./mac/driver/install.sh
./mac/install-receiver.sh               # installs the login agent (mac_key is created on first pair)
./scripts/pair-device.sh --board touch-lcd              # or --board epaper; repeat per device, passing the port when multiple are connected
```

The firmware contains **no secrets** (no PSK or Wi-Fi password compiled in) and can be rebuilt by
anyone. Wi-Fi passwords are sent over the trusted USB serial console after flashing and stored only
on the device, which remembers them for future reflashes. Pairing is also done over USB, so the
device never stores a computer private key or shared secret and another Mac can pair it later
without reading your data. The sections below explain each step, including how to install ESP-IDF
and grant the macOS permissions.

### 1. ESP-IDF (one time)

```sh
mkdir -p ~/esp && cd ~/esp
git clone -b v5.5.7 --recursive --depth 1 --shallow-submodules https://github.com/espressif/esp-idf.git
cd esp-idf && ./install.sh esp32s3
```

### 2. Back up the factory firmware (recommended)

Plug the device in over USB-C and find its port with `ls /dev/cu.usbmodem*`.
Use the board's flash size: **16MB** (`0x1000000`) for Touch-LCD, **8MB** (`0x800000`) for ePaper V2.

```sh
. ~/esp/esp-idf/export.sh
# Touch-LCD-1.54 (16MB):
esptool.py --chip esp32s3 -p /dev/cu.usbmodemXXXX read_flash 0 0x1000000 ~/waveshare-touch-factory-backup.bin
# ePaper-1.54 V2 (8MB):
esptool.py --chip esp32s3 -p /dev/cu.usbmodemXXXX read_flash 0 0x800000 ~/waveshare-epaper-factory-backup.bin
```

To restore the original firmware later:
`esptool.py --chip esp32s3 -p /dev/cu.usbmodemXXXX write_flash 0 ~/waveshare-<board>-factory-backup.bin`.

### 3. Wi-Fi credentials

```sh
./scripts/setup-wifi.sh
```

This writes a pending queue in `~/.config/flowmic/wifi_networks` (mode 0600, dir 0700), outside
the repo. There is no PSK or other compiled secret; if a legacy `psk`/`wifi_secrets.h` exists it is
unused and can be deleted. Never put credentials in the repo. For unattended setup, pass
`FLOWMIC_WIFI_SSID` and `FLOWMIC_WIFI_PASS` in the environment instead of typing them.

Wi-Fi passwords are provisioned at runtime, not compiled in: after flashing,
`scripts/flash-firmware.sh` sends the queued credentials over the USB serial console. The firmware
writes them to its own NVS namespace (`wifi`, up to 8 networks) and deletes the local pending
`wifi_networks` file on success. A clean/wiped device starts with **no** Wi-Fi passwords; it learns
them only when provisioned, then remembers them across normal reflashes and scans for the strongest
saved network on boot/disconnect. `--erase` wipes them again (the flash helper then prompts for
credentials and re-provisions). To add another network later, run `./scripts/setup-wifi.sh` with
that network's credentials and reflash without `--erase`: existing on-device networks are kept and
the new one is merged into NVS.

### 4. Build and flash the firmware

`--board` is required so the helper never guesses which pinout/flash-size image to write. Each
board builds in its own directory (`firmware/build/touch-lcd` or `firmware/build/epaper`) with its
own sdkconfig, and the script verifies the port reports the expected flash size before flashing.

```sh
./scripts/flash-firmware.sh --board touch-lcd              # build Touch-LCD, flash, provision queued Wi-Fi
./scripts/flash-firmware.sh --board epaper                 # build ePaper V2, flash, provision queued Wi-Fi
./scripts/flash-firmware.sh --board touch-lcd --erase      # wipe flash first (new/blank or factory reset)
./scripts/flash-firmware.sh --board epaper --port /dev/cu.usbmodemXXXX   # explicit port when several are connected
```

If you flash directly with `idf.py`, run `./scripts/provision-wifi.sh <serial-port>` afterwards to
send any queued Wi-Fi credentials to the device. Or run ESP-IDF directly per board:

```sh
cd firmware
. ~/esp/esp-idf/export.sh
# Touch-LCD (16MB):
SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/touch_lcd.defaults" \
  idf.py -B build/touch-lcd -DSDKCONFIG="$PWD/build/touch-lcd/sdkconfig" -DIDF_TARGET=esp32s3 build
idf.py -B build/touch-lcd -DSDKCONFIG="$PWD/build/touch-lcd/sdkconfig" -p /dev/cu.usbmodemXXXX flash
# ePaper V2 (8MB):
SDKCONFIG_DEFAULTS="sdkconfig.defaults;boards/epaper.defaults" \
  idf.py -B build/epaper -DSDKCONFIG="$PWD/build/epaper/sdkconfig" -DIDF_TARGET=esp32s3 build
idf.py -B build/epaper -DSDKCONFIG="$PWD/build/epaper/sdkconfig" -p /dev/cu.usbmodemXXXX flash
```

To watch the device log, run `idf.py -B build/<board> -DSDKCONFIG="$PWD/build/<board>/sdkconfig" -p /dev/cu.usbmodemXXXX monitor`
(Ctrl-] exits). Opening the serial port resets the board. Board selection is stored in the
per-board sdkconfig; if you change `boards/*.defaults`, remove `firmware/build/<board>` so the
defaults are applied again.

Firmware and receiver speak protocol v4 only (USB-pinned identities + ephemeral ECDH); they are
not compatible with v3. Update and reflash both together.

### 5. Install the virtual microphone (Mac)

```sh
./mac/driver/build.sh     # downloads BlackHole at a pinned commit and builds it with clang
./mac/driver/install.sh   # asks for your admin password, then restarts Core Audio
```

This adds an input device called **Flow Mic**. It is built from
[BlackHole](https://github.com/ExistentialAudio/BlackHole) v0.7.3 (GPL-3.0), and `build.sh`
verifies the exact upstream commit.

### 6. Install the receiver (Mac)

```sh
./mac/install-receiver.sh
```

This builds `mac/receiver/main.swift` and installs it as a login agent (`com.flowmic.receiver`),
which starts at login and restarts if it crashes. Logs go to `~/Library/Logs/flowmic.log`.

On first run or pairing it creates `~/.config/flowmic/mac_key` (the computer's P-256 identity key,
mode 0600). The receiver logs a fatal error and exits until at least one device is paired.
Run `./scripts/pair-device.sh` with each device plugged in over USB after installing the receiver
(it writes both pins, then restarts the receiver agent):

```sh
./scripts/pair-device.sh --board touch-lcd                       # auto-detects one USB serial port
./scripts/pair-device.sh --board epaper --port /dev/cu.usbmodemXXXX   # explicit port when several are connected
```

Pairing sends `FLOWMIC_PAIR <hex(mac_pub)>` over trusted USB; the device pins your computer's public
key and returns its own public key. The script saves each device under
`~/.config/flowmic/devices/<id>/` (mode 0700, files 0600), where `<id>` is the first 8 hex chars of
SHA-256 of the device public key — the same suffix the firmware uses in its mDNS hostname
`flowmic-<id>.local`:

- `device_pub` — the pinned 65-byte device public key
- `host` — default `flowmic-<id>.local` (override with `--host <name-or-ip>`, e.g. across subnets)
- `board` — optional metadata saved when `--board` is passed

The receiver loads **all** directories in `devices/` (up to 8 paired devices; more is fatal at
startup) and runs one concurrent session per device, mixing their audio into the single **Flow
Mic** virtual input. It also still reads a legacy `~/.config/flowmic/device_pub` (host
`flowmic.local` or `FLOWMIC_HOST`) when it is not a duplicate of a device in `devices/`, so an
existing single-device setup keeps working without re-pairing.
No computer private key or shared secret is stored on any device. Re-running the script re-pairs
the same computer for that device (e.g. after `--erase` or a new device identity), and another Mac
can pair a device over USB without extracting anything from this Mac.

To move a paired device to a different address, edit its `devices/<id>/host` file (or pair again
with `--host`). `FLOWMIC_HOST` still overrides the single legacy device, or the only loaded device,
when set on the receiver.

On first run, macOS asks for two permissions:

- **Local Network**: allow it, otherwise the receiver can't reach the device.
- **Accessibility** (System Settings → Privacy & Security → Accessibility): turn on
  `flowmic-receiver`. It is only needed to synthesize key events (Fn for Wispr Flow and Return for
  the PLUS/Enter button). If `flowmic-receiver` isn't listed, click **+**, press Cmd-Shift-G and
  enter `~/Library/Application Support/flowmic/flowmic-receiver`. After granting, restart it with
  `launchctl kickstart -k gui/$(id -u)/com.flowmic.receiver`.

The installer signs the receiver with a persistent local self-signed identity in
`~/Library/Application Support/flowmic/signing/` (a dedicated keychain outside the login keychain,
so there are no keychain prompts). macOS pins Accessibility/PostEvent to that identity's
designated requirement, so after the first grant, rebuilding the receiver preserves it. An
existing install that was previously ad-hoc signed needs one final remove/re-add when it first
switches to the stable identity (see Troubleshooting); deleting the `signing` directory creates a
new identity and requires granting again.

### 7. Wispr Flow

- Settings → Microphone → **Auto-detect**. The receiver switches the macOS default input to **Flow Mic** when any
  authenticated device connects and restores the previous default after 8 s without authenticated
  packets from any device or when the receiver stops, so auto-detect follows the devices on and off.
- Keep the push-to-talk shortcut at its default (**Fn**).
- **Multiple devices:** all paired devices feed the same Flow Mic input. Fn is held while at least
  one device is talking/hands-free and released once the last one ends; concurrent talkers are
  mixed. A CANCEL from any device cancels the shared recording and Escape is tapped once. An ENTER
  during any active talk is treated as cancel; otherwise it taps Return (queued if a dictation
  session is still finishing).

To use the device as a plain microphone without Wispr, run the receiver with
`FLOWMIC_PTT_KEY=none`; Fn is then never pressed (the right PLUS button still sends Return).

## Using it

### Touch-LCD-1.54

| Action | Effect |
|---|---|
| Buttons (screen facing you) | Left = **BOOT** (talk), middle = **PWR** (power/wake toggle), right = **PLUS** (Enter/submit) |
| Hold **left BOOT** | Stream while held. Wispr dictates and pastes on release |
| Double-click **left BOOT** | Hands-free: streams until the next click (10 min safety cap) |
| Tap **right PLUS** while recording | Cancel the recording: stops the stream (PTT, hands-free, or wake session) and the receiver taps **Escape** to cancel Wispr Flow's active recording, then releases Fn. Authenticated; requires Accessibility permission |
| Tap **right PLUS** while idle | Tap Enter on the Mac (submit / newline in the focused app). Authenticated; requires Accessibility permission. If a dictation session is still active (or just ended), the Return is deferred until Fn is released plus `FLOWMIC_ENTER_DELAY` (default 0.4 s) so Wispr Flow finishes pasting first |
| Say **"hey rick"** (when `HEY RICK ON`) | Hands-free dictation that stops itself after ~1.5 s of silence (25 s max) |
| Press and hold screen ~0.4 s (350–1200 ms, toggles on release) or short-press **middle PWR** (while idle) | Toggle wake word `HEY RICK ON` / `HEY RICK OFF` (persisted in NVS) |
| Hold **BOOT + PWR** together 3 s | Power off (on battery). If USB power remains, the latch restores after both buttons are released |
| Press **middle PWR** | Power on |

The screen is a green phosphor CRT scope: live waveform with fading trails, grid and centreline,
segmented VU meter, frequency / amplitude / dB readouts and battery. While the mic rests, the
screen below the header shows a large original animated Yes Man face (self-illumination waver,
blinking, drifting pupils, subtle smile motion and occasional CRT vertical-roll/tear glitches)
that fills the space where the scope frame, grid, VU meter and readouts normally sit. Pressing talk
or triggering wake switches the face to the scope grid/waveform and VU meter / frequency / amplitude /
dB readouts on the next rendered frame, and back to the face on the next frame when recording stops
(instant cut; no fade). With wake scoring active the idle face measured ~3 fps, so a switch can take
up to ~0.3 s; with wake scoring disabled it measured ~8–12 fps.
The header carries a small monitor + signal-bars icon next to the status text: bright when Wi-Fi
is up and an authenticated receiver session is live, dim with a slash when disconnected. The outer
status chrome and footer remain.

Microphone-open state is unmistakable while staying in green: while streaming (the button is held
or hands-free is active) a tall pulsing inverse-video `REC` / `MIC OPEN` banner replaces the header,
a thick pulsing border wraps both the screen and the scope, and a solid inverse footer reads
`MIC OPEN` with the current mode (`PUSH-TO-TALK` or `HANDS-FREE`). Idle, it shows `SIGNAL INPUT`
and a dim `STANDBY` footer, plus the link state:
`SYSTEM NOMINAL` (ready), `AWAITING HOST` (receiver not running or unreachable), `NO CARRIER`
(button held without a Mac), or `LINK DOWN`. With the mic open but no audio it shows a faint idle
sine and `--- HZ`.

### ePaper-1.54 V2

The 200×200 e-paper is a static status page with partial refreshes on state changes (full refresh
every 20 updates to limit ghosting): `FLOW MIC` header with battery percent (`BAT --` when
unknown), central state (`STANDBY`, `MIC OPEN`, `PTT`, `HANDS-FREE`), a coarse waveform snapshot
and blinking `REC` while talking, `WAKE ON` / `WAKE OFF`, `LINKED` / `NO MAC`, and state-aware
button instructions. E-paper refresh latency limits animation parity: it has no smooth CRT scope,
VU meter, sound effects, or Yes Man face, but state changes and the 700 ms talking refresh are
visible. The board has no touch panel and no charger-status GPIO, so charging state is not shown.
It uses the ES8311 mic codec and the same wake-word detector (8MB PSRAM).

| Action | Effect |
|---|---|
| Hold **BOOT** ≥250 ms | Push-to-talk: stream while held; release ends. A move that starts as a tap and stays down becomes PTT once it passes 250 ms |
| Tap **BOOT** <250 ms while idle | Press Return (Enter/submit) on the Mac (~250 ms delay so a double-click can be recognized) |
| Double-click **BOOT** <250 ms each, within 250 ms gap | Hands-free: streams until the next BOOT tap, or the 10 min cap; the pending Enter is cancelled |
| Tap **BOOT** <250 ms during a wake session | Submit: ends the wake stream without Escape; the receiver drains audio, releases Fn, and Wispr pastes normally |
| Tap **BOOT** <250 ms while push-to-talk is held | Not a tap while held; a held press remains PTT until release |
| Short-press **PWR** while idle | Toggle wake word `WAKE ON` / `WAKE OFF` (persisted in NVS) |
| Short-press **PWR** while recording | Cancel: stops the stream and the receiver taps **Escape**, then releases Fn |
| Hold **BOOT + PWR** together 3 s | Power off (on battery); the latch restores after release if USB power remains |
| Press **PWR** | Power on |
| Say **"hey rick"** (when `WAKE ON`) | Hands-free dictation that stops itself after ~1.5 s of silence (25 s max) |

Double-click hands-free latching works on ePaper too (feature parity with Touch-LCD), with a
~250 ms hold-off on idle BOOT taps so single-tap Enter and double-click hands-free can be told
apart. There is still no touch panel on ePaper.

## Wake word: "hey rick"

**Not included by default.** Standard builds leave out the detector, its model and buffers, touch
input, and every toggle, so a screen press, PWR tap or `FLOWMIC_WAKE` cannot turn it on; the
`HEY RICK` / `WAKE` labels are not shown. To include it, enable `FLOWMIC_WAKE_WORD` in `menuconfig`
and reflash. Everything about the wake word below and in the tables above applies only to such builds.

The firmware listens locally for the wake phrase **"hey rick"** using a small CNN running on the
ESP32-S3 itself (~8.9k parameters / ~36 KB of weights in flash, ~93 KB working buffers in the
8 MB PSRAM). No audio is streamed or recorded until the wake word triggers; then the mic opens in
hands-free mode (so Wispr Flow starts, pastes on the auto-stop) and the device closes the mic
itself after ~1.5 s of silence. Detection runs locally while idle; a trigger only opens the mic
when an authenticated receiver session exists (the session is re-checked before streaming).

- **Toggle on/off:** on Touch-LCD, press and hold the screen for ~0.4 s (350–1200 ms; toggles on
  release) or short-press middle PWR while idle. On ePaper V2, short-press PWR while idle (no touch
  panel). The screen shows `HEY RICK ON` / `HEY RICK OFF` (Touch-LCD footer) or `WAKE ON` /
  `WAKE OFF` (ePaper page); the choice persists in NVS. Default is ON
  (`FLOWMIC_WAKE_WORD_DEFAULT` in `menuconfig`); erasing NVS resets it to on. Boards that saved the
  temporary OFF default are switched on once by the `wake_default_v3` NVS migration; later toggles
  persist normally.
- **How it behaves:** while idle the device scores every 50 ms (one CNN inference takes ~32 ms on
  this board; the I2S DMA holds 80 ms so capture survives the stall). A trigger requires
  `WW_THRESHOLD` (0.50) with `WW_TRIGGER_COUNT` = 1, a recent input peak of at least 1500
  (~-27 dBFS), and at least 250 ms of speech-like frames in the 800 ms model window. A frame counts
  only when peak >= 700, RMS >= 180, and peak/RMS <= 12; short impulse frames (taps, knocks,
  handling) have a high peak but low RMS/high crest factor and are excluded. The sustained-activity
  gate is intended to reject short knocks/handling transients such as setting the device down on a
  table; real-world confirmation is pending. An accepted trigger
  starts a hands-free session that ends on ~1.5 s silence, 4 s with no speech, peer loss, a BOOT
  submit/auto-stop, a PWR cancel, or 25 s max, followed by a 1 s cooldown. On ePaper, BOOT tap
  during a wake session submits (ends the stream so the receiver releases Fn and pastes), while
  PWR tap cancels (Escape); the footer changes to `BOOT TAP SUBMIT` / `PWR TAP CANCEL`. Wake is
  ignored for the first 10 s after boot
  (Wi-Fi connection/first-subscribe transients produced near-silence high scores), and the FFT/mel
  front end + CNN inference only run while audio is active (peak >= 1500), using a 512 ms pre-roll
  ring flushed at activity onset, so an idle quiet room leaves the UI at full speed. Serial logs
  include `wake word: hey rick (... active N)` for accepted hits and a throttled
  `wake candidate rejected (... active N; reason)` for candidates that passed the model score but
  failed the activity, peak, or peer/session check. Button push-to-talk still works normally at
  any time.
  The Touch-LCD screen toggle requires a deliberate 350–1200 ms press (toggle on release), ignores
  the first 1.2 s after boot, and ignores contacts during/just after loud audio. A dedicated 20 ms
  touch task reads the CST816S independently of the LCD frame rate, I2C read errors are not treated
  as a release, and the loud-audio guard is checked at press start (500 ms window). Serial logs
  `touch toggle: held N ms` on acceptance and `touch rejected: N ms (loud guard|too short|too long|
  talking)` on rejection. Short-press middle PWR on Touch-LCD or PWR on ePaper toggles immediately.
  Physical confirmation of the revised touch gesture and of all ePaper hardware behaviour is still
  pending; the ePaper firmware has been built, flashed and verified to boot its panel/codec/mDNS.
- **Limitations (experimental):** the model is trained from synthetic macOS TTS voices plus
  augmentation. At the current 0.50 / N=1 operating point, `eval_ref.py` measures recall 102/102
  (1.0000), 227 false triggers over 928.3 s of synthetic negative streams (~880 false
  triggers/hour), and 29/72 hard-negative clips triggered; the earlier 0.97 / N=1 point measured
  recall 0.8137 (83/102), 29 false triggers (~112/hour), and 11/72 hard-negative clips.
  Synthetic TTS only. On the device (2026-12-26), real attempts scored mostly 0.31–0.73 with one
  0.97 trigger, so the threshold was lowered to 0.50/N=1. Near-silence/boot transients produced
  0.98 at peak 693 and 0.62 at peak 538; a deliberate soft "hey rick" at ~7.8 s after boot
  produced 0.85 at peak 1744 (confirmed speech; the 10 s boot guard ignores it). With the 1500
  peak gate, 10 s boot guard, and activity-gated front end, a deliberate "hey rick" at 109 s
  logged score 0.71 / peak 3714 and opened hands-free (`6.7 s, 670 packets, 0 lost, peak -2.8
  dBFS`); the 109 s idle before it had no false triggers. During a loud TTS playback test, serial
  logged an unexpected touch toggle (`wake word: enabled (touch)`; cause unconfirmed), so the
  touch path was hardened (see the toggle bullet); the new press-and-hold gesture and PWR
  short-press toggle still need deliberate live confirmation. User-reported random false triggers at
  0.50 (including a set-down on a table) motivated the activity gate (now 250 ms with RMS/crest
  impulse rejection). The previous 150 ms peak-only gate preserved recall 102/102 on held-out
  synthetic-TTS positives at threshold 0.50, while continuous negative speech/noise still scores
  high (~880 false triggers/hour before the gate), so the gate targets short transients and
  real-room false-trigger rate remains lightly measured. The new 250 ms/RMS/crest gate has not
  been re-measured on that dataset; only a live `say "hey rick"` test after flashing opened
  hands-free. Real-world confirmation of the tap/table case is pending; tuning should use the serial
  `wake word` / `wake candidate rejected` scores, peaks, and activity counts plus collected real
  positives/negatives. Toggle wake off in noisy rooms or retune first if it still misfires.
  A sweep on held-out data (`tools/wakeword/eval_ref.py`) gives safer points, e.g. threshold
  0.991 / N=2: recall 0.6275, 2 false triggers (~7.8/hour); threshold
  0.999 / N=1: recall 0.5098, 2 false triggers (~7.8/hour). It detects the phrase "hey rick" only.
- **Retrain:** `tools/wakeword/` contains the synthetic TTS data generator,
  training/calibration script and a host parity test; running `train.py` regenerates
  `firmware/main/wakeword_model.h` (needs macOS `say` and Python with `numpy`/`torch`). See
  `tools/wakeword/README.md`.

## Boards and ports

Only two boards are supported; choose one at build time with `CONFIG_FLOWMIC_BOARD_*` (and
`scripts/flash-firmware.sh --board <touch-lcd|epaper>`). The Kconfig **Flow Mic board configuration**
menu still exposes every pin and battery ADC channel for custom carriers.

| Signal | Touch-LCD-1.54 | ePaper-1.54 V2 |
|---|---|---|
| Power latch | GPIO 2 | GPIO 17 |
| Battery ADC | GPIO 1 / ADC1_CH0, ×3 divider | GPIO 4 / ADC1_CH3, ×2 divider |
| Charging (active low) | GPIO 3 | not wired (`-1`) |
| PWR button | GPIO 5 | GPIO 18 |
| PLUS/Enter button | GPIO 4 | not wired (`-1`; BOOT tap) |
| BOOT talk button | GPIO 0 | GPIO 0 |
| I2C SDA / SCL | GPIO 42 / 41 | GPIO 47 / 48 |
| I2S MCLK / BCLK / WS / DIN | GPIO 8 / 9 / 10 / 11 | GPIO 14 / 15 / 38 / 16 |
| Audio codec | ES7210 dual-mic ADC | ES8311 mic codec (`0x30`), audio power GPIO 42 active-low |
| Speaker PA | GPIO 7 | GPIO 46 (held off) |
| Display | ST7789 240×240 SPI LCD | 200×200 e-paper SPI2: CS 11, DC 10, RST 9, BUSY 8, SCLK 12, MOSI 13, power GPIO 6 active-low |
| Touch panel | CST816S on I2C, INT 48, RST 47 | none (`-1`) |

Hardware assumptions in `firmware/main/main.c`:

- **Touch-LCD:** ES7210 dual-mic ADC mixed to mono, ST7789 LCD, three active-low buttons, CST816S
  touch panel (350–1200 ms press toggles wake word), charging-status input, Li-ion battery on a
  1/3 divider.
- **ePaper V2:** ES8311 mic codec on I2S with MCLK, e-paper driver in `epaper.c` (2D framebuffer
  plus partial/full refresh), BOOT hold ≥250 ms = PTT, BOOT tap = submit during wake / Enter while
  idle, PWR short press = cancel while recording / wake toggle while idle, BOOT+PWR 3 s = power off,
  battery on a ×2 divider; charging status is unavailable.
- Both boards cut the power latch after BOOT+PWR is held 3 s (restoring it after release if USB
  power remains), detect PWR power-on, and keep the speaker PA disabled.

The firmware derives its mDNS hostname automatically as `flowmic-<id>.local`, where `<id>` is the
first 8 hex chars of SHA-256 of the device public key; the `_flowmic._udp` TXT records carry
`board=touch_lcd_154|epaper_154` and `proto=4`. Pair each device with
`./scripts/pair-device.sh`, which writes the same default host under `devices/<id>/host`. For a
subnet where mDNS is blocked, pass `--host <ip>` to `pair-device.sh` or edit the device's `host`
file. Loaded legacy `~/.config/flowmic/device_pub` uses `flowmic.local`, or `FLOWMIC_HOST` when
set (the env var also overrides the only loaded device). Wake-word buffers need PSRAM
(`CONFIG_SPIRAM=y` in `sdkconfig.defaults`; both boards have 8 MB octal PSRAM). Without PSRAM the
wake word is unavailable but push-to-talk still works; disable `CONFIG_SPIRAM` for boards without
it.

The Mac side (`mac/driver` uses a BlackHole-derived HAL plug-in and `mac/receiver` is Swift) is
macOS-only; the firmware itself only needs ESP-IDF ≥ 5.5, < 5.6 and the components pinned in
`firmware/main/idf_component.yml` (`esp_codec_dev`, `mdns`).

## Troubleshooting

- **Status says `AWAITING HOST` (Touch-LCD) or shows `NO MAC` (ePaper).** Check that the receiver
  is running (`tail -f ~/Library/Logs/flowmic.log`), that it logs the device under
  `flowmic-<id>.local`, and that `ping flowmic-<id>.local` works. For a legacy single-device setup
  the host is `flowmic.local` or `FLOWMIC_HOST`. Guest networks often isolate clients from each
  other. If the host is wrong, edit `~/.config/flowmic/devices/<id>/host` (or re-pair with
  `--host`) and restart the receiver.
- **Wispr doesn't react to BOOT, or PLUS doesn't press Enter (audio still streams).** The receiver
  logs `Accessibility permission missing` or `enter key: Accessibility permission missing` when
  its TCC grant no longer matches. `mac/install-receiver.sh` signs every build with a persistent
  local self-signed identity in `~/Library/Application Support/flowmic/signing/`, so
  Accessibility/PostEvent permission normally survives rebuilds. If it is still missing (first
  switch from the old ad-hoc binary, the `signing` directory was deleted/recreated, or the
  install script warned that stable signing was unavailable), remove the stale entry and add the
  current binary once:
  System Settings → Privacy & Security → Accessibility (`open "x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"`),
  select the old `flowmic` entry, press minus; to avoid toggling a stale row, the receiver now
  installs as `flowmic-receiver`, so remove any old `flowmic` row and turn on `flowmic-receiver`
  (restart the receiver if it does not appear, then click **+** and pick the path above):
  ```sh
  launchctl kickstart -k gui/$(id -u)/com.flowmic.receiver
  ```
  The log must not say `Accessibility permission missing` after that.
- **Wispr records the wrong mic.** In Wispr Flow → Settings → Microphone choose **Auto-detect**
  (the receiver selects Flow Mic as the system default input while the device is connected; the
  log shows `system input -> Flow Mic` / `system input restored`) or select **Flow Mic** explicitly.
- **Silence in recordings.** Run `system_profiler SPAudioDataType | grep -A5 "Flow Mic"`. If
  nothing shows, re-run `mac/driver/install.sh`.
- **Bench test without pressing buttons.** Build the chosen board with `-DFLOWMIC_SELFTEST=1`
  (via `idf.py -B build/<board> -DSDKCONFIG=build/<board>/sdkconfig ... build flash`) to simulate a
  button hold for 8 s out of every 12 s (the Mac presses Fn on every simulated talk, so stop the
  receiver first if you don't want Wispr triggered). The flag sticks in the CMake cache;
  `flash-firmware.sh` always builds with `-DFLOWMIC_SELFTEST=0`, so a normal flash restores it.
- **Flash script refuses a board.** `flash-firmware.sh` checks the port's reported flash size:
  `touch-lcd` expects 16MB and `epaper` expects 8MB. A mismatch means the wrong port or wrong
  `--board`; fix it rather than passing `--force`. If `firmware/build/<board>/sdkconfig` belongs
  to the other board, remove that build directory.
- **Receiver after a device reboot drops audio silently.** Fixed: a new device nonce/session resets
  the audio and ENTER replay windows. If you see `dropped N replayed/out-of-order audio packet(s)` in
  the log, check for Wi-Fi packet reordering or a duplicate sender.
- **`subscribe rejected: device not paired` / `subscribe rejected: unpaired computer` on the device,
  or `rejected: unknown device` in the receiver log.** The device is unpaired, erased, or paired
  with a different computer. Plug it in over USB and run `./scripts/pair-device.sh` (it updates or
  creates `~/.config/flowmic/devices/<id>/device_pub` and restarts the receiver). If the receiver
  log says `fatal: no paired device`, pairing has not been run since install or all device records
  were deleted. For `--erase`, re-provision Wi-Fi and pair that device again; erasing NVS also
  resets wake-word settings and generates a new device identity. With several devices, check the
  receiver log for the per-device label/host and ensure that device's `device_pub` matches.
- **Enter/Cancel doesn't work.** The receiver logs `enter key: Accessibility permission missing`
  if PostEvent access was revoked (see above). On the device, `enter ignored: no session` means the
  receiver is not connected/authenticated; a successful tap logs `enter sent` on the device and
  `enter` in the receiver log. On Touch-LCD tap **PLUS**; on ePaper V2 tap **BOOT** (<250 ms).
- **Idle tap toggles wake word unexpectedly on Touch-LCD.** A plain tap is ignored; toggle requires
  a deliberate 350–1200 ms press (or short-press PWR). Serial logs `touch rejected: ...` for ignored
  contacts and `touch toggle: held N ms` for accepted ones. If loud audio is playing, contacts in
  the 500 ms loud-guard window are rejected.
- **Wake word doesn't trigger.** Check the idle footer says `HEY RICK ON` (Touch-LCD) or the page
  says `WAKE ON` (ePaper); press and hold the screen ~0.4 s (350–1200 ms) on Touch-LCD or
  short-press **PWR** on either board to toggle. The receiver must be connected (`SYSTEM NOMINAL`
  on Touch-LCD, `LINKED` on ePaper). Speak "hey rick" clearly from ~0.5-1 m; the synthetic-trained
  model may miss some voices/accents. See `tools/wakeword/README.md` to retrain.

## Security model

Full byte layout: `docs/protocol-v4.md`. Local-audit notes: `SECURITY.md`.

The link uses protocol v4: USB-pinned P-256 identities authenticate **ephemeral ECDH** keys, and
AES-256-GCM encrypts every audio/command packet. There is **no PSK or shared secret** in firmware
or on the device. Without physical USB access, an attacker cannot pair, MITM, or decrypt traffic;
a Wi-Fi sniffer only sees ciphertext and fixed-size headers.

- **Identities and pairing:** each device generates a P-256 key once and keeps the private key in
  NVS; the Mac generates one in `~/.config/flowmic/mac_key` (0600). `./scripts/pair-device.sh`
  sends the computer's public key over trusted USB (`FLOWMIC_PAIR <hex(mac_pub)>`); the device pins
  it in NVS (replacing any previous computer) and returns its own public key
  (`FLOWMIC_PAIR_OK <hex(dev_pub)>`), which the script saves under
  `~/.config/flowmic/devices/<id>/device_pub` (0600; legacy `~/.config/flowmic/device_pub` is still
  read). There is no trust-on-first-use over Wi-Fi: an unpaired device rejects every `SUBSCRIBE`,
  and a receiver with no paired device records refuses to run. Each device stores only its own
  private key, the computer's **public** key, and Wi-Fi credentials — no computer private key or
  shared secret.
- **SUBSCRIBE** (Mac → device): 230 bytes = header (12) ‖ client nonce (16) ‖ ephemeral P-256
  `mac_eph_pub` (65) ‖ static `mac_pub` (65) ‖ ECDSA P-256 signature (72-byte field, over
  `"FMICHELLO4"‖header‖nonce‖mac_eph_pub‖mac_pub`). The device verifies the signature, requires
  the pinned computer key, checks the replay sequence, validates `mac_eph_pub`, and computes an
  ECDH shared secret.
- **Session key:** 32 bytes = HKDF-SHA256(ikm = ECDH(`mac_eph_priv`, `dev_eph_pub`), salt =
  client nonce ‖ device nonce, info = `"flowmic v4 session"`). Each receiver device session has its
  own fresh `client_nonce` and ephemeral `mac_eph` keypair; `dev_eph` and `device_nonce` are fresh
  per device boot — so captured sessions stay secret after long-term keys are compromised (forward
  secrecy), and two devices never share a session key.
- **ACK** (device → Mac): 262 bytes = header (12) ‖ client nonce (16) ‖ device nonce (16) ‖
  `dev_eph_pub` (65) ‖ `dev_pub` (65) ‖ ECDSA P-256 signature (72, over
  `"FMICACK4"‖header‖nonce‖dn‖mac_eph_pub‖dev_eph_pub‖dev_pub‖mac_pub`) ‖ AES-256-GCM tag (16,
  empty plaintext, AAD = bytes 0..245). The Mac derives the same session key with `mac_eph_priv`,
  verifies the GCM tag before using any field, verifies the signature, and requires `dev_pub` to
  match that session's USB-pinned device key (`devices/<id>/device_pub` or legacy `device_pub`) —
  a different device or relay is rejected.
- **AUDIO** (device → Mac): 988 bytes = header (12) ‖ AES-256-GCM ciphertext (960 = 10 ms 48 kHz
  mono) ‖ tag (16, AAD = header). IV = stream prefix (`AU`) ‖ 2 zeros ‖ uint64 LE sequence. The
  device only sends audio to the authenticated, pinned computer.
- **ENTER** (device → Mac): 28 bytes = header (12, type 4) ‖ AES-256-GCM tag (16, empty plaintext,
  AAD = header). IV = `gcm_iv('A','E', seq)`. Sent when the Touch-LCD **PLUS** button (or ePaper
  **BOOT** tap) is used while idle during an authenticated session. If any dictation session is
  active, the Return is queued until Fn is released + `FLOWMIC_ENTER_DELAY`; if a talk is active,
  ENTER is treated as Cancel. The Mac verifies the tag and a strictly newer sequence, then
  synthesizes a Return key tap (keycode 36, no modifiers). Without a peer/session the device does
  not send it.
- **CANCEL** (device → Mac): 28 bytes = header (12, type 5) ‖ AES-256-GCM tag (16, empty plaintext,
  AAD = header). IV = `gcm_iv('A','X', seq)` (distinct from ACK's `'A','C'` to avoid nonce reuse).
  Sent when Touch-LCD **PLUS** (or ePaper **PWR**) is used while recording (hold-to-talk,
  hands-free, or wake word). The device stops streaming immediately and ignores a held talk button
  until release; the receiver verifies the tag and a strictly newer sequence, cancels any queued
  Return, stops all active multi-device talkers, taps Escape (keycode 53) to cancel Wispr Flow's
  recording, and releases Fn / hands-free.
- **Wi-Fi:** runtime provisioning over trusted USB; device NVS remembers up to 8 networks across
  normal reflashes; only WPA2/WPA3 (8–63 char) accepted; driver enforces WPA2 threshold and enables
  PMF capability. Wi-Fi on the LAN is treated as untrusted; the UDP protocol is end-to-end
  encrypted.
- The receiver accepts only exact packet sizes, verifies every tag/signature (ACK signature;
  ACK/audio/ENTER/CANCEL GCM tags), and enforces strictly newer sequence numbers per stream
  (replays are dropped and logged).

**Re-pairing:** plug one device in over USB and run
`./scripts/pair-device.sh --board <board> --port <port>`. This replaces the computer pin on that
device and rewrites (or creates) its `~/.config/flowmic/devices/<id>/device_pub` and `host` on
this Mac, then restarts the receiver; other paired devices are untouched. To pair a different Mac,
run `./scripts/pair-device.sh` on that Mac (the device replaces its pinned computer key; the old
Mac can no longer authenticate to that device). To reset one device,
`./scripts/flash-firmware.sh --board <board> --erase` wipes device NVS (Wi-Fi, pairing, device
identity, wake-word setting), re-provisions Wi-Fi, and requires pairing again.

Bounds are enforced on the Mac, which never trusts the device:

| Limit | Default | Override |
|---|---|---|
| Hold-to-talk cap (releases Fn) | 120 s | `FLOWMIC_HOLD_CAP_S` |
| Hands-free cap | 600 s | `FLOWMIC_HANDSFREE_CAP_S` |
| Talk starts per rolling minute | 20 | `FLOWMIC_START_LIMIT` |
| Audio-loss release (Fn released after silence) | 1.5 s | — |

The receiver only injects Fn (dictation for Wispr Flow), Return (authenticated ENTER packet from
Touch-LCD PLUS / ePaper BOOT tap while idle), and Escape (authenticated CANCEL packet while recording), never
arbitrary keystrokes. Other environment knobs: `FLOWMIC_HOST` (legacy single-device host override,
or override when exactly one device is loaded; default hosts come from each device's `host` file),
`FLOWMIC_SECRETS_DIR`, `FLOWMIC_PTT_KEY=none` (disable Fn; Return stays enabled),
`FLOWMIC_ENTER_DELAY` (seconds to wait after Fn release before Return; default 0.4).
`FLOWMIC_HOST`, `FLOWMIC_PTT_KEY` and `FLOWMIC_ENTER_DELAY` are captured into the LaunchAgent
plist by `mac/install-receiver.sh` when set in its environment, e.g.
`FLOWMIC_HOST=192.168.1.50 ./mac/install-receiver.sh` for a single legacy device across subnets.
For multiple devices, use each device's `devices/<id>/host` file (or `pair-device.sh --host`).
Reinstalling without `FLOWMIC_HOST` removes that override. On a routed subnet UDP loss can be
high; for reliable audio put devices on the same Wi-Fi as the Mac.

Residual limits: physical USB access is trusted by design — it can re-pair the device (replacing
the pinned computer key), reflash it, and read device flash. Device flash contains the device's own
private key, the paired computer's **public** key, and provisioned Wi-Fi passwords (plaintext in
NVS because the device must remember them); it contains no computer private key, audio, dictated
text, or PSK. Anyone with the device can connect it to another Mac and pair it, which also stops
your Mac from authenticating until you re-pair. Treat `~/.config/flowmic` as secret (it holds
`mac_key`; each `devices/<id>/` holds only the public `device_pub`, host, and optional board
metadata, and the transient Wi-Fi queue and `input_restore_uid` fallback UID are not secrets). An
attacker with the
device's flash contents could impersonate the device to your Mac (device private key) and read
Wi-Fi credentials; rotate Wi-Fi if the device is lost. Without USB access, an on-path Wi-Fi
attacker can only drop/duplicate/reorder UDP packets (DoS); handshake signatures + USB pins prevent
MITM, and GCM + ECDH ephemeral keys prevent decryption. A paired, connected device can request
Return key taps (ENTER packets) at any time; they are authenticated and replay-protected but not
rate-limited.

## Uninstall

```sh
./scripts/uninstall.sh                # receiver + driver + secrets + build output (asks for admin password)
./scripts/uninstall.sh --keep-secrets # keep ~/.config/flowmic
```

This stops and removes the `com.flowmic.receiver` login agent, its binary and log, removes the
`FlowMic.driver` virtual audio device (restarting Core Audio), deletes `~/.config/flowmic` unless
`--keep-secrets` is given, removes the receiver's local signing keychain
(`~/Library/Application Support/flowmic/signing/`), and removes local build directories. The
firmware on the device is untouched. macOS may keep stale `flowmic`/`flowmic-receiver` entries in
  System Settings → Privacy & Security → Accessibility; select them and press minus to remove them.
`./mac/install-receiver.sh --uninstall` removes only the receiver agent, binary and signing
keychain.

## Layout

```
firmware/         ESP-IDF project; dependencies pinned in firmware/dependencies.lock
  main/main.c                 buttons, wake session, protocol v4, UI, touch/PWR
  main/identity.c, identity.h P-256 device/computer identity and pairing (NVS)
  main/wakeword.c, wakeword.h streaming log-mel + CNN detector
  main/wakeword_model.h       generated weights/constants (tools/wakeword/train.py)
mac/driver/       builds and installs the Flow Mic virtual device (BlackHole, pinned)
mac/receiver/     Swift receiver: UDP -> virtual device, left BOOT -> Fn, right PLUS -> Return
mac/install-receiver.sh
scripts/setup-wifi.sh        queues Wi-Fi credentials in ~/.config/flowmic (outside repo)
scripts/flash-firmware.sh    one-command build + erase/flash + Wi-Fi provisioning
scripts/pair-device.sh       trusted USB pairing (computer pubkey to device, device pubkey to Mac)
scripts/uninstall.sh
tools/wakeword/   features.py, gen_data.py, train.py, infer_ref.py, test_host.c, README.md
docs/             protocol-v4.md (wire protocol v4, including the ENTER/CANCEL packets)
SECURITY.md       local/LAN exposure audit and notes
REQUESTS.md       recent operator requests and status
```

## License

GPL-3.0 (`LICENSE`), matching the BlackHole virtual audio driver built by `mac/driver/build.sh`.
