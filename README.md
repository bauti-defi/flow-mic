# esp-mic

Turns a **Waveshare ESP32-S3-Touch-LCD-1.54** into a wireless push-to-talk microphone for a Mac.
It also works as a remote button for [Wispr Flow](https://wisprflow.ai).

- Hold the button on the device: it streams its microphones over Wi-Fi, and the Mac sees the audio
  as a normal input device called **Waveshare Mic**.
- With Wispr Flow running, holding the button also holds Wispr's push-to-talk key (Fn). Release
  to paste the text. Double-click for Wispr's hands-free mode, then click once to stop.
- It runs on the device's battery and needs no cable once flashed.

```mermaid
flowchart LR
    subgraph Device["Waveshare ESP32-S3 (firmware/)"]
        B[Button] --> A[ES7210 mics]
        A -->|48 kHz mono, 10 ms UDP packets| W[Wi-Fi]
    end
    subgraph Mac
        R["espmic receiver (mac/receiver)"] -->|audio| F["Waveshare Mic Feed (hidden output)"]
        F -->|loopback| M["Waveshare Mic (input device)"]
        R -->|Fn key events| X[Wispr Flow]
        M --> X
    end
    W <-->|"UDP 47800, Mac subscribes via espmic.local (mDNS)"| R
```

The Mac always opens the connection, so this works even with the macOS firewall set to "block all
incoming connections".

## Requirements

| What | Notes |
|---|---|
| Waveshare ESP32-S3-Touch-LCD-1.54 | Other boards need different pins (see `firmware/main/main.c`) |
| A Mac (Apple Silicon or Intel) | Tested on macOS 26+; needs Command Line Tools (`xcode-select --install`), Xcode not needed |
| 2.4 GHz Wi-Fi | The ESP32-S3 has no 5 GHz radio. The Mac and the device must be on the same LAN, with no client isolation |
| ESP-IDF v5.5.7 | Espressif's official SDK, installed below |
| Wispr Flow (optional) | Any app can use the "Waveshare Mic" input. Wispr just also gets the button |

## Install

Fresh device (or one you wiped)? From a clean machine, the whole path is:

```sh
git clone https://github.com/bauti-defi/esp-mic.git
cd esp-mic
./scripts/setup-wifi.sh                 # writes your Wi-Fi + PSK to ~/.config/espmic (outside repo)
./scripts/flash-firmware.sh --erase     # optional --erase wipes a used/new device first
./mac/driver/build.sh && ./mac/driver/install.sh
./mac/install-receiver.sh
```

The firmware is built **per user** because your Wi-Fi password and PSK are compiled into it — never
share a built `.bin` or your `~/.config/espmic` directory. The sections below explain each step,
including how to install ESP-IDF and grant the macOS permissions.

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

This writes `~/.config/espmic/wifi_secrets.h` and `~/.config/espmic/psk` (both mode 0600, dir 0700),
outside the repo. `psk` is a random 32-byte pre-shared key (64 hex chars) shared by the firmware and
the receiver for encrypting the link; re-running the script keeps an existing `psk`. The firmware
build reads the files from there, or from `$ESPMIC_SECRETS_DIR`. Never put credentials in the repo.
For unattended setup, pass `ESPMIC_WIFI_SSID` and `ESPMIC_WIFI_PASS` in the environment instead of
typing them.

### 4. Build and flash the firmware

The helper script handles ESP-IDF loading, port detection and (optionally) wiping the device:

```sh
./scripts/flash-firmware.sh                  # build and flash
./scripts/flash-firmware.sh --erase          # wipe flash first (new/blank or factory reset)
./scripts/flash-firmware.sh /dev/cu.usbmodemXXXX   # pick the port explicitly
```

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

This adds an input device called **Waveshare Mic**. It is built from
[BlackHole](https://github.com/ExistentialAudio/BlackHole) v0.7.3 (GPL-3.0), and `build.sh`
verifies the exact upstream commit.

### 6. Install the receiver (Mac)

```sh
./mac/install-receiver.sh
```

This builds `mac/receiver/main.swift` and installs it as a login agent (`com.espmic.receiver`),
which starts at login and restarts if it crashes. Logs go to `~/Library/Logs/espmic.log`.

The receiver needs the PSK from `~/.config/espmic/psk` (or `ESPMIC_PSK=<64 hex>`); it logs a clear
error and exits if the key is missing or malformed.

On first run, macOS asks for two permissions:

- **Local Network**: allow it, otherwise the receiver can't reach the device.
- **Accessibility** (System Settings → Privacy & Security → Accessibility): turn on `espmic`. It
  is only needed to press Fn for Wispr Flow. If `espmic` isn't listed, click **+**, press
  Cmd-Shift-G and enter `~/Library/Application Support/espmic/espmic`. After granting, restart it
  with `launchctl kickstart -k gui/$(id -u)/com.espmic.receiver`.

Rebuilding the receiver changes its code signature, so macOS may ask for Accessibility again
(see Troubleshooting).

### 7. Wispr Flow

- Settings → Microphone → **Waveshare Mic**.
- Keep the push-to-talk shortcut at its default (**Fn**).

To use the device as a plain microphone without Wispr, run the receiver with
`ESPMIC_PTT_KEY=none`; Fn is then never pressed.

## Using it

| Action | Effect |
|---|---|
| Hold **KEY** (or BOOT) | Stream while held. Wispr dictates and pastes on release |
| Double-click KEY | Hands-free: streams until the next click (10 min safety cap) |
| Hold **PWR** 3 s | Power off (on battery) |
| Press PWR | Power on |

The screen is a green phosphor CRT scope: live waveform with fading trails, grid and centreline,
segmented VU meter, frequency / amplitude / dB readouts and battery.

Microphone-open state is unmistakable while staying in green: while streaming (the button is held
or hands-free is active) a tall pulsing inverse-video `REC` / `MIC OPEN` banner replaces the header,
a thick pulsing border wraps both the screen and the scope, and a solid inverse footer reads
`MIC OPEN` with the current mode (`PUSH-TO-TALK` or `HANDS-FREE`). Idle, it shows `SIGNAL INPUT`
and a dim `STANDBY` footer, plus the link state:
`SYSTEM NOMINAL` (ready), `AWAITING HOST` (receiver not running or unreachable), `NO CARRIER`
(button held without a Mac), or `LINK DOWN`. With no audio it shows a faint idle sine and `--- HZ`.

## Using another board

The firmware defaults to the Waveshare ESP32-S3-Touch-LCD-1.54 pinout. To port it:

1. Run `idf.py menuconfig` → **ESP-Mic board configuration** and set the GPIOs (and the battery ADC
   channel) for your board. Defaults:

   | Signal | GPIO | Signal | GPIO |
   |---|---|---|---|
   | Power latch | 2 | I2S MCLK | 8 |
   | Battery ADC (ADC1_CH0) | 1 | I2S BCLK | 9 |
   | Charging (active low) | 3 | I2S WS | 10 |
   | PWR button | 5 | I2S DIN | 11 |
   | KEY button | 4 | Speaker PA | 7 |
   | BOOT button | 0 | LCD CS | 21 |
   | I2C SDA | 42 | LCD MOSI | 39 |
   | I2C SCL | 41 | LCD CLK | 38 |
   | LCD DC | 45 | LCD RST | 40 |
   | LCD BL | 46 | | |

2. Hardware assumptions in `firmware/main/main.c`: an ES7210 I2S microphone ADC on I2C (the two mics
   are mixed to mono), an ST7789 240×240 SPI LCD, two active-low buttons (KEY and BOOT both act as
   push-to-talk), a charging-status input, and a Li-ion battery on a 1/3 divider on ADC1. If your
   board has a different mic codec, display, or divider ratio, adapt `mic_init()`, `lcd_init()`,
   and `battery_task()`.
3. The mDNS name defaults to `espmic.local`. If you run several devices on one LAN, change
   **mDNS hostname** in `menuconfig` and start the Mac receiver with `ESPMIC_HOST=<host>.local`.
4. The Mac side (`mac/driver` uses a BlackHole-derived HAL plug-in and `mac/receiver` is Swift) is
   macOS-only; the firmware itself only needs ESP-IDF ≥ 5.5, < 5.6 and the components pinned in
   `firmware/main/idf_component.yml` (`esp_codec_dev`, `mdns`).

## Troubleshooting

- **Status says `AWAITING HOST`.** Check that the receiver is running (`tail -f ~/Library/Logs/espmic.log`)
  and that `ping espmic.local` works. Guest networks often isolate clients from each other.
- **Wispr doesn't react to the button (audio still streams).** macOS ties Accessibility/PostEvent
  permission to the exact binary hash of the receiver, so it breaks silently after a receiver
  rebuild. In System Settings → Privacy & Security → Accessibility, remove `espmic` (select it,
  press minus), then restart the receiver:
  ```sh
  launchctl kickstart -k gui/$(id -u)/com.espmic.receiver
  ```
  It requests access again and adds `espmic` to the list; toggle it on. The log must not say
  `Accessibility permission missing` after that.
- **Wispr records the wrong mic.** Select **Waveshare Mic** in Wispr's settings.
- **Silence in recordings.** Run `system_profiler SPAudioDataType | grep -A5 "Waveshare Mic"`. If
  nothing shows, re-run `mac/driver/install.sh`.
- **Bench test without pressing buttons.** `idf.py -DESPMIC_SELFTEST=1 build flash` simulates a
  button hold for 8 s out of every 12 s (the Mac presses Fn on every simulated talk, so stop the
  receiver first if you don't want Wispr triggered). Rebuild with `-DESPMIC_SELFTEST=0` afterwards.
- **Receiver after a device reboot drops audio silently.** Fixed: a new device nonce/session resets
  the audio replay window. If you see `dropped N replayed/out-of-order audio packet(s)` in the log,
  check for Wi-Fi packet reordering or a duplicate sender.

## Security model

The link is authenticated and encrypted with protocol v2 using the 32-byte PSK stored in
`~/.config/espmic/psk` (compiled into the firmware from `wifi_secrets.h`):

- **SUBSCRIBE** (Mac → device): 60 bytes = header (12) ‖ client nonce (16) ‖ HMAC-SHA256 (32, key
  PSK). The device rejects wrong-HMAC packets and ignores stale replays of the current client nonce.
- **Session key**: HKDF-SHA256(ikm = PSK, salt = client nonce ‖ device nonce, info =
  `"espmic v2 session"`). The device nonce is fresh per boot.
- **ACK** (device → Mac): 44 bytes = header (12) ‖ device nonce (16) ‖ AES-256-GCM tag (16, empty
  plaintext, AAD = header ‖ device nonce).
- **AUDIO** (device → Mac): 988 bytes = header (12) ‖ AES-256-GCM ciphertext (960 = 10 ms 48 kHz
  mono) ‖ tag (16, AAD = header). IV = stream prefix (`AC` / `AU`) ‖ 2 zeros ‖ uint64 LE sequence.
- The receiver accepts only exact packet sizes, verifies every tag, and enforces strictly newer
  sequence numbers per stream (replays are dropped and counted in the log).

Bounds are enforced on the Mac, which never trusts the device:

| Limit | Default | Override |
|---|---|---|
| Hold-to-talk cap (releases Fn) | 120 s | `ESPMIC_HOLD_CAP_S` |
| Hands-free cap | 600 s | `ESPMIC_HANDSFREE_CAP_S` |
| Talk starts per rolling minute | 20 | `ESPMIC_START_LIMIT` |
| Audio-loss release (Fn released after silence) | 1.5 s | — |

The receiver only ever injects the Fn key, never arbitrary keystrokes. Other environment knobs:
`ESPMIC_HOST` (default `espmic.local`), `ESPMIC_SECRETS_DIR`, `ESPMIC_PSK`, `ESPMIC_PTT_KEY=none`
(disable Fn).

Residual limits: the PSK and Wi-Fi password are compiled into the firmware, so anyone with physical
access to the device can read them from flash; treat `~/.config/espmic` as secret. The device is
always the audio sender, so its freshness is per boot; the receiver still rejects replays and
invalid tags.

## Uninstall

```sh
./scripts/uninstall.sh                # receiver + driver + secrets + build output (asks for admin password)
./scripts/uninstall.sh --keep-secrets # keep ~/.config/espmic
```

This stops and removes the `com.espmic.receiver` login agent, its binary and log, removes the
`EspMic.driver` virtual audio device (restarting Core Audio), deletes `~/.config/espmic` unless
`--keep-secrets` is given, and removes local build directories. The firmware on the device is
untouched. macOS may keep a stale `espmic` entry in System Settings → Privacy & Security →
Accessibility; select it and press minus to remove it. `./mac/install-receiver.sh --uninstall`
removes only the receiver agent.

## Layout

```
firmware/         ESP-IDF project (main/main.c, wakeword.c, identity.c); dependencies pinned in dependencies.lock
mac/driver/       builds and installs the Waveshare Mic virtual device (BlackHole, pinned)
mac/receiver/     Swift receiver: UDP -> virtual device, button -> Fn
mac/install-receiver.sh
scripts/setup-wifi.sh        writes ~/.config/espmic secrets (outside repo)
scripts/flash-firmware.sh    one-command build + erase/flash
scripts/uninstall.sh
tools/wakeword/   TTS data generator, training script, host inference parity test
docs/             protocol v3 spec
SECURITY.md       local/LAN exposure audit and notes
REQUESTS.md       recent operator requests and status
```
