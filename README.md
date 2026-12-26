# Flow Mic

Turns a **Waveshare ESP32-S3-Touch-LCD-1.54** into a wireless push-to-talk microphone for a Mac.
It also works as a remote button for [Wispr Flow](https://wisprflow.ai).

- Hold the left **BOOT** button on the device: it streams its microphones over Wi-Fi, and the Mac
  sees the audio as a normal input device called **Flow Mic**.
- With Wispr Flow running, holding BOOT also holds Wispr's push-to-talk key (Fn). Release to paste
  the text. Double-click for Wispr's hands-free mode, then click once to stop.
- Tap the right **PLUS** button to press Return (Enter/submit) on the Mac; say **"hey rick"**
  (when enabled) for hands-free wake dictation.
- It runs on the device's battery and needs no cable once flashed.

```mermaid
flowchart LR
    subgraph Device["Waveshare ESP32-S3 (firmware/)"]
        B["Buttons: left BOOT talk, right PLUS Enter"] --> A[ES7210 mics]
        A -->|48 kHz mono, 10 ms UDP packets| W[Wi-Fi]
        B -.->|ENTER packet| W
    end
    subgraph Mac
        R["flowmic receiver (mac/receiver)"] -->|audio| F["Flow Mic Feed (hidden output)"]
        F -->|loopback| M["Flow Mic (input device)"]
        R -->|Fn key events| X[Wispr Flow]
        R -->|Return key| Y[focused app]
        M --> X
    end
    W <-->|"UDP 47800, Mac subscribes via flowmic.local (mDNS)"| R
```

The Mac always opens the connection, so this works even with the macOS firewall set to "block all
incoming connections".

## Requirements

| What | Notes |
|---|---|
| Waveshare ESP32-S3-Touch-LCD-1.54 | Other boards need different pins (see `firmware/main/main.c`) |
| A Mac (Apple Silicon or Intel) | Tested on macOS 26+; needs Command Line Tools (`xcode-select --install`), Xcode not needed |
| 2.4 GHz Wi-Fi | The ESP32-S3 has no 5 GHz radio. The Mac and the device must be on the same LAN, with no client isolation |
| ESP-IDF v5.5.7 | Espressif's official SDK (firmware requires ≥5.5, <5.6); installed below |
| Wispr Flow (optional) | Any app can use the "Flow Mic" input. Wispr just also gets the button |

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
./scripts/setup-wifi.sh                 # queues Wi-Fi + writes PSK to ~/.config/flowmic (outside repo)
./scripts/flash-firmware.sh --erase     # --erase wipes the device, flashes, and provisions Wi-Fi over USB
./mac/driver/build.sh && ./mac/driver/install.sh
./mac/install-receiver.sh
```

The firmware is built **per user** because the 32-byte PSK is compiled into it — never share a built
`.bin` or your `~/.config/flowmic` directory. Wi-Fi passwords are **not** compiled into the
firmware: they are sent over USB after flashing and stored only on the device, which remembers them
for future reflashes. The sections below explain each step, including how to install ESP-IDF and
grant the macOS permissions.

### 1. ESP-IDF (one time)

```sh
mkdir -p ~/esp && cd ~/esp
git clone -b v5.5.7 --recursive --depth 1 --shallow-submodules https://github.com/espressif/esp-idf.git
cd esp-idf && ./install.sh esp32s3
```

### 2. Back up the factory firmware (recommended)

Plug the device in over USB-C and find its port with `ls /dev/cu.usbmodem*`.

```sh
. ~/esp/esp-idf/export.sh
esptool.py --chip esp32s3 -p /dev/cu.usbmodemXXXX read_flash 0 0x1000000 ~/waveshare-factory-backup.bin
```

To restore the original firmware later:
`esptool.py --chip esp32s3 -p /dev/cu.usbmodemXXXX write_flash 0 ~/waveshare-factory-backup.bin`.

### 3. Wi-Fi credentials

```sh
./scripts/setup-wifi.sh
```

This writes `~/.config/flowmic/wifi_secrets.h` (only the PSK), `~/.config/flowmic/psk`, and a
pending queue in `~/.config/flowmic/wifi_networks` (all mode 0600, dir 0700), outside the repo.
`psk` is a random 32-byte pre-shared key (64 hex chars) shared by the firmware and the receiver for
encrypting the link; re-running the script keeps an existing `psk`. The firmware build reads the
header from that directory, or from `$FLOWMIC_SECRETS_DIR`. Never put credentials in the repo. For
unattended setup, pass `FLOWMIC_WIFI_SSID` and `FLOWMIC_WIFI_PASS` in the environment instead of
typing them.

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

The helper script handles ESP-IDF loading, port detection and (optionally) wiping the device:

```sh
./scripts/flash-firmware.sh                  # build, flash, provision queued Wi-Fi if any
./scripts/flash-firmware.sh --erase          # wipe flash first (new/blank or factory reset), then provision Wi-Fi
./scripts/flash-firmware.sh /dev/cu.usbmodemXXXX   # pick the port explicitly
```

If you flash directly with `idf.py`, run `./scripts/provision-wifi.sh <serial-port>` afterwards to
send any queued Wi-Fi credentials to the device.

Or run ESP-IDF directly:

```sh
cd firmware
. ~/esp/esp-idf/export.sh
idf.py set-target esp32s3   # only needed on a fresh checkout without firmware/sdkconfig
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash
```

To watch the device log, run `idf.py -p /dev/cu.usbmodemXXXX monitor` (Ctrl-] exits). Opening the
serial port resets the board. If you flash over a previously built firmware and changed
`sdkconfig.defaults`, delete `firmware/sdkconfig` so the defaults are applied again.

Firmware and receiver speak protocol v3 only (mutual pinned handshake); they are not compatible
with v2. Update and reflash both together.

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

The receiver needs the PSK from `~/.config/flowmic/psk` (or `FLOWMIC_PSK=<64 hex>`); it logs a clear
error and exits if the key is missing or malformed.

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

- Settings → Microphone → **Flow Mic**.
- Keep the push-to-talk shortcut at its default (**Fn**).

To use the device as a plain microphone without Wispr, run the receiver with
`FLOWMIC_PTT_KEY=none`; Fn is then never pressed (the right PLUS button still sends Return).

## Using it

| Action | Effect |
|---|---|
| Buttons (screen facing you) | Left = **BOOT** (talk), middle = **PWR** (power/wake toggle), right = **PLUS** (Enter/submit) |
| Hold **left BOOT** | Stream while held. Wispr dictates and pastes on release |
| Double-click **left BOOT** | Hands-free: streams until the next click (10 min safety cap) |
| Tap **right PLUS** while recording | Cancel the recording: stops the stream (PTT, hands-free, or wake session) and the receiver taps **Escape** to cancel Wispr Flow's active recording, then releases Fn. Authenticated; requires Accessibility permission |
| Tap **right PLUS** while idle | Tap Enter on the Mac (submit / newline in the focused app). Authenticated; requires Accessibility permission. If a dictation session is still active (or just ended), the Return is deferred until Fn is released plus `FLOWMIC_ENTER_DELAY` (default 0.4 s) so Wispr Flow finishes pasting first |
| Say **"hey rick"** (when `HEY RICK ON`) | Hands-free dictation that stops itself after ~1.5 s of silence (25 s max) |
| Tap screen or short-press **middle PWR** (while idle) | Toggle wake word `HEY RICK ON` / `HEY RICK OFF` (persisted in NVS) |
| Hold **middle PWR** 3 s | Power off (on battery) |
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

## Wake word: "hey rick"

The firmware listens locally for the wake phrase **"hey rick"** using a small CNN running on the
ESP32-S3 itself (~8.9k parameters / ~36 KB of weights in flash, ~93 KB working buffers in the
8 MB PSRAM). No audio is streamed or recorded until the wake word triggers; then the mic opens in
hands-free mode (so Wispr Flow starts, pastes on the auto-stop) and the device closes the mic
itself after ~1.5 s of silence. Detection runs locally while idle; a trigger only opens the mic
when an authenticated receiver session exists (the session is re-checked before streaming).

- **Toggle on/off:** tap the screen or short-press middle PWR while idle. The footer badge shows
  `HEY RICK ON` (inverse) or `HEY RICK OFF`; the choice persists in NVS. Default is ON
  (`FLOWMIC_WAKE_WORD_DEFAULT` in `menuconfig`); erasing NVS resets it to on. Boards that saved the
  temporary OFF default are switched on once by the `wake_default_v3` NVS migration; later toggles
  persist normally.
- **How it behaves:** while idle the device scores every 50 ms (one CNN inference takes ~32 ms on
  this board; the I2S DMA holds 80 ms so capture survives the stall). A score at or above
  `WW_THRESHOLD` (0.50; `WW_TRIGGER_COUNT` = 1 in `firmware/main/wakeword_model.h`) and a recent
  input peak of at least 1500 (~-27 dBFS) starts a hands-free session that ends on ~1.5 s silence,
  4 s with no speech, peer loss, button press,
  or 25 s max, followed by a 1 s cooldown. Wake is ignored for the first 10 s after boot (Wi-Fi
  connection/first-subscribe transients produced near-silence high scores), and the FFT/mel front
  end + CNN inference only run while audio is active (peak >= 1500), using a 512 ms pre-roll ring
  flushed at activity onset, so an idle quiet room leaves the UI at full speed.
  Button push-to-talk still works normally at any time.
  The screen toggle needs a real touch (two consecutive finger-down polls; first 1.2 s after boot
  ignored); a short middle-PWR press toggles immediately.
- **Limitations (experimental):** the model is trained from synthetic macOS TTS voices plus
  augmentation. On the held-out synthetic-TTS validation at the earlier 0.97 / N=1 operating
  point, `eval_ref.py` measures recall 0.8137 (83/102), 29 false triggers over 928.3 s of
  negative streams (~112 false triggers/hour), and 11/72 hard-negative clips triggered.
  Synthetic TTS only. On the device (2026-12-26), real attempts scored mostly 0.31–0.73 with one
  0.97 trigger, so the threshold was lowered to 0.50/N=1. Near-silence/boot transients produced
  0.98 at peak 693 and 0.62 at peak 538; a deliberate soft "hey rick" at ~7.8 s after boot
  produced 0.85 at peak 1744 (confirmed speech; the 10 s boot guard ignores it). With the 1500
  peak gate, 10 s boot guard, and activity-gated front end, a deliberate "hey rick" at 109 s
  logged score 0.71 / peak 3714 and opened hands-free (`6.7 s, 670 packets, 0 lost, peak -2.8
  dBFS`); the 109 s idle before it had no false triggers. Touch toggle was verified live; the
  PWR short-press toggle was not separately exercised. Real-room false-trigger rate at 0.50 and
  accents/distance recall remain lightly measured, and synthetic false-trigger rate at 0.97 is
  high, so wake is on by default but not reliable enough for always-on use—toggle it off in noisy
  rooms or re-tune first. A sweep on held-out data (`tools/wakeword/eval_ref.py`) gives safer
  points, e.g. threshold 0.991 / N=2: recall 0.6275, 2 false triggers (~7.8/hour); threshold
  0.999 / N=1: recall 0.5098, 2 false triggers (~7.8/hour). It detects the phrase "hey rick" only.
- **Retrain:** `tools/wakeword/` contains the synthetic TTS data generator,
  training/calibration script and a host parity test; running `train.py` regenerates
  `firmware/main/wakeword_model.h` (needs macOS `say` and Python with `numpy`/`torch`). See
  `tools/wakeword/README.md`.

## Using another board

The firmware defaults to the Waveshare ESP32-S3-Touch-LCD-1.54 pinout. To port it:

1. Run `idf.py menuconfig` → **Flow Mic board configuration** (`CONFIG_FLOWMIC_PIN_*` plus
   `CONFIG_FLOWMIC_BAT_ADC_CHANNEL`) and set the GPIOs (and the battery ADC channel) for your
   board. Defaults:

   | Signal | GPIO | Signal | GPIO |
   |---|---|---|---|
   | Power latch | 2 | I2S MCLK | 8 |
   | Battery ADC (ADC1_CH0) | 1 | I2S BCLK | 9 |
   | Charging (active low) | 3 | I2S WS | 10 |
   | PWR button (middle) | 5 | I2S DIN | 11 |
   | PLUS/Enter button (right) | 4 | Speaker PA | 7 |
   | BOOT talk button (left) | 0 | LCD CS | 21 |
   | I2C SDA | 42 | LCD MOSI | 39 |
   | I2C SCL | 41 | LCD CLK | 38 |
   | LCD DC | 45 | LCD RST | 40 |
   | LCD BL | 46 | Touch RST | 47 |
   | Touch INT | 48 (unused) | | |

2. Hardware assumptions in `firmware/main/main.c`: an ES7210 I2S microphone ADC on I2C (the two mics
   are mixed to mono), an ST7789 240×240 SPI LCD, three active-low buttons (left BOOT = talk,
   right PLUS = Enter/submit, middle PWR = power + wake toggle), a CST816S capacitive touch panel
   on the shared I2C bus (tap toggles the wake word), a charging-status input, and a Li-ion
   battery on a 1/3 divider on ADC1. If your board has a different mic codec, display, or divider
   ratio, adapt `mic_init()`, `lcd_init()`, `touch_init()`, and `battery_task()`.
3. The mDNS name defaults to `flowmic.local`. If you run several devices on one LAN, change
   **mDNS hostname** in `menuconfig` and start the Mac receiver with `FLOWMIC_HOST=<host>.local`
   (or pass `FLOWMIC_HOST=<ip>` to `mac/install-receiver.sh` when mDNS is blocked across subnets).
   Wake-word buffers need PSRAM (`CONFIG_SPIRAM=y` in `sdkconfig.defaults`; the Waveshare board
   has 8 MB octal PSRAM). Without PSRAM the wake word is unavailable but push-to-talk still works;
   disable `CONFIG_SPIRAM` for boards without it.
4. The Mac side (`mac/driver` uses a BlackHole-derived HAL plug-in and `mac/receiver` is Swift) is
   macOS-only; the firmware itself only needs ESP-IDF ≥ 5.5, < 5.6 and the components pinned in
   `firmware/main/idf_component.yml` (`esp_codec_dev`, `mdns`).

## Troubleshooting

- **Status says `AWAITING HOST`.** Check that the receiver is running (`tail -f ~/Library/Logs/flowmic.log`)
  and that `ping flowmic.local` works. Guest networks often isolate clients from each other.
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
- **Wispr records the wrong mic.** Select **Flow Mic** in Wispr's settings.
- **Silence in recordings.** Run `system_profiler SPAudioDataType | grep -A5 "Flow Mic"`. If
  nothing shows, re-run `mac/driver/install.sh`.
- **Bench test without pressing buttons.** `idf.py -DFLOWMIC_SELFTEST=1 build flash` simulates a
  button hold for 8 s out of every 12 s (the Mac presses Fn on every simulated talk, so stop the
  receiver first if you don't want Wispr triggered). Rebuild with `-DFLOWMIC_SELFTEST=0` afterwards.
- **Receiver after a device reboot drops audio silently.** Fixed: a new device nonce/session resets
  the audio and ENTER replay windows. If you see `dropped N replayed/out-of-order audio packet(s)` in
  the log, check for Wi-Fi packet reordering or a duplicate sender.
- **`subscribe rejected: unpaired computer` on the device, or `rejected: unknown device` in the receiver log.**
  The Mac's `mac_key` or the device's NVS pairing no longer matches. Re-pair by erasing the device
  NVS (`./scripts/flash-firmware.sh --erase`) and deleting `~/.config/flowmic/device_pub` on the Mac
  (erasing NVS also resets the wake-word setting to its default).
- **PLUS button doesn't press Enter.** The receiver logs `enter key: Accessibility permission
  missing` if PostEvent access was revoked (see above). On the device, `enter ignored: no session`
  means the receiver is not connected/authenticated; a successful tap logs `enter sent` on the
  device and `enter` in the receiver log.
- **Wake word doesn't trigger.** Check the idle footer says `HEY RICK ON`; tap the screen or
  short-press middle PWR to toggle (badge updates). The receiver must be connected (`SYSTEM NOMINAL`).
  Speak "hey rick" clearly from ~0.5-1 m; the synthetic-trained model may miss some voices/accents.
  See `tools/wakeword/README.md` to retrain.

## Security model

Full byte layout: `docs/protocol-v3.md`. Local-audit notes: `SECURITY.md`.

The link uses protocol v3: a mutually authenticated handshake with pinned P-256 identities on top
of the 32-byte PSK (`~/.config/flowmic/psk`, compiled into firmware from `wifi_secrets.h`).

- **Identities:** the device generates a P-256 key once and keeps it in NVS; the Mac generates one
  in `~/.config/flowmic/mac_key` (0600). On the first valid handshake the device pins the
  computer's public key (NVS) and the Mac pins the device's public key
  (`~/.config/flowmic/device_pub`, 0600). This is automatic (no button press); it is safe because
  the handshake still requires the PSK.
- **SUBSCRIBE** (Mac → device): 197 bytes = header (12) ‖ client nonce (16) ‖ Mac pubkey (65) ‖
  HMAC-SHA256(32, key PSK, `"ESPMSUB3"‖header‖nonce‖mac_pub`) ‖ ECDSA P-256 signature (72-byte
  field, over `"ESPMHELLO3"‖header‖nonce‖mac_pub`). The device verifies HMAC, signature, pin (or
  auto-pairs the first computer) and replay sequence.
- **Session key:** HKDF-SHA256(ikm = PSK, salt = client nonce ‖ device nonce, info =
  `"flowmic v3 session"`). The device nonce is fresh per boot.
- **ACK** (device → Mac): 197 bytes = header (12) ‖ client nonce (16) ‖ device nonce (16) ‖
  device pubkey (65) ‖ ECDSA P-256 signature (72, over
  `"ESPMACK3"‖header‖nonce‖dn‖dev_pub‖mac_pub`) ‖ AES-256-GCM tag (16, empty plaintext,
  AAD = bytes 0..180). The Mac verifies the tag, the signature, and the pinned device key — a
  different device, even one that knows the PSK, is rejected and cannot replace the session.
- **AUDIO** (device → Mac): 988 bytes = header (12) ‖ AES-256-GCM ciphertext (960 = 10 ms 48 kHz
  mono) ‖ tag (16, AAD = header). IV = stream prefix (`AC` / `AU`) ‖ 2 zeros ‖ uint64 LE sequence.
  The device only sends audio to the authenticated, pinned computer.
- **ENTER** (device → Mac): 28 bytes = header (12, type 4) ‖ AES-256-GCM tag (16, empty plaintext,
  AAD = header). IV = `gcm_iv('A','E', seq)`. Sent when the right PLUS button is tapped while idle
  during an authenticated session. Pressing PLUS while a dictation session is still active queues
  the Return until Fn is released + `FLOWMIC_ENTER_DELAY`. The Mac verifies the tag and a strictly
  newer sequence, then synthesizes a Return key tap (keycode 36, no modifiers). Without a
  peer/session the device does not send it.
- **CANCEL** (device → Mac): 28 bytes = header (12, type 5) ‖ AES-256-GCM tag (16, empty plaintext,
  AAD = header). IV = `gcm_iv('A','C', seq)`. Sent when the right PLUS button is tapped while
  recording (hold-to-talk, hands-free, or wake word). The device stops streaming immediately and
  ignores a held talk button until release; the receiver verifies the tag and a strictly newer
  sequence, cancels any queued Return, taps Escape (keycode 53) to cancel Wispr Flow's recording,
  and releases Fn / hands-free.
- The receiver accepts only exact packet sizes, verifies every tag/signature (ACK signature;
  ACK/audio/ENTER/CANCEL GCM tags), and enforces strictly newer sequence numbers per stream (replays are
  dropped and logged).

**Re-pairing:** if you replace the Mac's `mac_key` or want to pair a different computer/device,
erase the device NVS (`./scripts/flash-firmware.sh --erase` and reflash, or
`esptool.py --chip esp32s3 -p PORT erase_region 0x9000 0x6000`) and delete
`~/.config/flowmic/device_pub` (and optionally `mac_key`) on the Mac, then let them connect once.

Bounds are enforced on the Mac, which never trusts the device:

| Limit | Default | Override |
|---|---|---|
| Hold-to-talk cap (releases Fn) | 120 s | `FLOWMIC_HOLD_CAP_S` |
| Hands-free cap | 600 s | `FLOWMIC_HANDSFREE_CAP_S` |
| Talk starts per rolling minute | 20 | `FLOWMIC_START_LIMIT` |
| Audio-loss release (Fn released after silence) | 1.5 s | — |

The receiver only injects Fn (dictation for Wispr Flow), Return (authenticated ENTER packet
from the right PLUS button), and Escape (authenticated CANCEL packet while recording), never
arbitrary keystrokes. Other environment knobs: `FLOWMIC_HOST`
(default `flowmic.local`), `FLOWMIC_SECRETS_DIR`, `FLOWMIC_PSK`, `FLOWMIC_PTT_KEY=none` (disable Fn;
Return stays enabled), `FLOWMIC_ENTER_DELAY` (seconds to wait after Fn release before Return;
default 0.4). `FLOWMIC_HOST`, `FLOWMIC_PTT_KEY` and `FLOWMIC_ENTER_DELAY` are captured into the
LaunchAgent plist by `mac/install-receiver.sh` when set in its environment, e.g.
`FLOWMIC_HOST=192.168.1.50 ./mac/install-receiver.sh` when the device is on a different subnet
than the Mac (mDNS does not cross subnets). Reinstalling without `FLOWMIC_HOST` resets the agent
to `flowmic.local`. On a routed subnet UDP loss can be high; for reliable audio put the device on
the same Wi-Fi as the Mac.

Residual limits: the PSK is compiled into the firmware, and both the PSK and provisioned Wi-Fi
passwords are stored in plaintext in device NVS, so anyone with physical access to the device can
read them from flash; treat `~/.config/flowmic` as secret (it holds `mac_key` and `device_pub`, and
temporarily holds pending Wi-Fi credentials until provisioning succeeds). Pairing is gated by the PSK: anyone who
knows the PSK before the device is paired could pair first; erase NVS to reset pairing. The device
is always the audio sender, so its nonce freshness is per boot; the receiver still rejects replays
and invalid tags. A paired, connected device can request Return key taps (ENTER packets) at any
time; they are authenticated and replay-protected but not rate-limited.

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
  main/main.c                 buttons, wake session, protocol v3, UI, touch/PWR
  main/identity.c, identity.h P-256 device/computer identity and pairing (NVS)
  main/wakeword.c, wakeword.h streaming log-mel + CNN detector
  main/wakeword_model.h       generated weights/constants (tools/wakeword/train.py)
mac/driver/       builds and installs the Flow Mic virtual device (BlackHole, pinned)
mac/receiver/     Swift receiver: UDP -> virtual device, left BOOT -> Fn, right PLUS -> Return
mac/install-receiver.sh
scripts/setup-wifi.sh        writes ~/.config/flowmic secrets (outside repo)
scripts/flash-firmware.sh    one-command build + erase/flash
scripts/uninstall.sh
tools/wakeword/   features.py, gen_data.py, train.py, infer_ref.py, test_host.c, README.md
docs/             protocol-v3.md (wire protocol v3, including the ENTER packet)
SECURITY.md       local/LAN exposure audit and notes
REQUESTS.md       recent operator requests and status
```

## License

GPL-3.0 (`LICENSE`), matching the BlackHole virtual audio driver built by `mac/driver/build.sh`.
