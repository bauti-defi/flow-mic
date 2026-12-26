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

This writes `~/.config/espmic/wifi_secrets.h` with mode 0600, outside the repo. The firmware build
reads it from there, or from `$ESPMIC_SECRETS_DIR`. Never put credentials in the repo.

### 4. Build and flash the firmware

```sh
cd firmware
. ~/esp/esp-idf/export.sh
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash
```

To watch the device log, run `idf.py -p /dev/cu.usbmodemXXXX monitor` (Ctrl-] exits). Opening the
serial port resets the board.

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

On first run, macOS asks for two permissions:

- **Local Network**: allow it, otherwise the receiver can't reach the device.
- **Accessibility** (System Settings → Privacy & Security → Accessibility): turn on `espmic`. It
  is only needed to press Fn for Wispr Flow. If `espmic` isn't listed, click **+**, press
  Cmd-Shift-G and enter `~/Library/Application Support/espmic/espmic`. After granting, restart it
  with `launchctl kickstart -k gui/$(id -u)/com.espmic.receiver`.

Rebuilding the receiver changes its code signature, so macOS may ask for Accessibility again.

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

The screen is a monochrome green phosphor CRT scope: live waveform with fading trails, grid and
centreline, segmented VU meter, frequency / amplitude / dB readouts and battery. The header shows
`SIGNAL INPUT` and the link state: `SYSTEM NOMINAL` (ready), `TX ACTIVE` (streaming), `AWAITING
HOST` (receiver not running or unreachable), `NO CARRIER` (button held without a Mac), or `LINK
DOWN`. With no audio it shows a faint idle sine and `--- HZ`.

## Troubleshooting

- **Status says `AWAITING HOST`.** Check that the receiver is running (`tail -f ~/Library/Logs/espmic.log`)
  and that `ping espmic.local` works. Guest networks often isolate clients from each other.
- **Wispr doesn't react to the button (audio still streams).** macOS ties event-posting permission
  to the exact binary hash of the receiver, so it breaks silently after a receiver rebuild. Run:
  ```sh
  tccutil reset PostEvent
  launchctl kickstart -k gui/$(id -u)/com.espmic.receiver
  ```
  then in System Settings → Privacy & Security → Accessibility toggle `espmic` off and on again
  (or remove it and re-add `~/Library/Application Support/espmic/espmic`). The log must not say
  `Accessibility permission missing` after that.
- **Wispr records the wrong mic.** Select **Waveshare Mic** in Wispr's settings.
- **Silence in recordings.** Run `system_profiler SPAudioDataType | grep -A5 "Waveshare Mic"`. If
  nothing shows, re-run `mac/driver/install.sh`.
- **Bench test without pressing buttons.** `idf.py -DESPMIC_SELFTEST=1 build flash` simulates a
  button hold for 8 s out of every 12 s. Rebuild with `-DESPMIC_SELFTEST=0` afterwards.

## Known limitations (hardening planned)

- **Audio is plaintext UDP on the LAN.** Anyone on the same network can listen while you talk or
  spoof packets, including ones that trigger Fn.
- **Wi-Fi password storage.** The password is compiled into the firmware and stored in the device's
  flash and in `firmware/build/`, which is gitignored.

## Uninstall

```sh
./mac/install-receiver.sh --uninstall
sudo rm -rf /Library/Audio/Plug-Ins/HAL/EspMic.driver && sudo killall coreaudiod
rm -rf ~/.config/espmic
```

## Layout

```
firmware/         ESP-IDF project (main/main.c); dependencies pinned in dependencies.lock
mac/driver/       builds and installs the Waveshare Mic virtual device (BlackHole, pinned)
mac/receiver/     Swift receiver: UDP -> virtual device, button -> Fn
mac/install-receiver.sh
scripts/setup-wifi.sh
```
