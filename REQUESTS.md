# Recent requests

Status of the operator's requests. All code lives on `main`; personal credentials, keys, Wi-Fi
names, and local machine paths are intentionally not recorded here.

| # | Request | Status | Where |
|---|---|---|---|
| 0a | Physical buttons: left = talk (PTT), right = Enter/submit, middle = power/wake toggle | Done | `firmware/main/main.c` (left BOOT PTT, right PLUS ENTER), `firmware/main/Kconfig.projbuild`, `mac/receiver/main.swift` (Return injection, deferred while dictation is active) |
| 1 | Fix Wispr Flow not triggering again | Done | receiver resets the audio replay window on a new device session (`mac/receiver/main.swift`) |
| 2 | Clear visual feedback when the mic is open, keeping the green phosphor look | Done | inverse `REC` / `MIC OPEN` banner, pulsing border, and footer mode in `firmware/main/main.c` |
| 3 | Voice wake word `hey rick` with an on/off toggle | Done | local CNN in `firmware/main/wakeword_model.h` + `wakeword.c`; threshold 0.50 / N=1, 1500 peak gate, 150 ms sustained-activity gate, 10 s boot guard, activity-gated front end with pre-roll; ~0.4 s screen press (on release, loud-audio guard) or short-press PWR toggles it; `tools/wakeword/` |
| 4 | Portable repo; someone can clone and flash a new or wiped device | Done | `README.md`, `scripts/setup-wifi.sh`, `scripts/flash-firmware.sh`, `mac/driver/*`, `mac/install-receiver.sh`, `LICENSE` (GPL-3.0); clean clone and clean-device dogfood tracked below |
| 5 | Keep everything uploaded to GitHub | Done | `bauti-defi/flow-mic`, branch `main`; secrets never committed |
| 6 | Keep a list of recent requests | Done | this file |
| 6a | No open ports or avoidable local-machine security risks | Done | `SECURITY.md` |
| 6b | Mutual handshake so each side only accepts the paired identity | Done | protocol v4 USB-pinned P-256 identities + ephemeral ECDH in `firmware/main/identity.c`, `mac/receiver/main.swift`, `docs/protocol-v4.md` |
| 7 | Straightforward uninstall script | Done | `scripts/uninstall.sh` |
| 8 | Receiver limits: packet sizes, replay protection, hold/hands-free caps, rate limit | Done | `mac/receiver/main.swift` |
| 9 | Protocol v2 encrypted/authenticated link | Done (superseded by v3/v4) | `firmware/main/main.c`, `mac/receiver/main.swift` |
| 10 | Stable Accessibility/PostEvent permission across receiver rebuilds | Done | persistent local signing identity in `mac/install-receiver.sh`; fresh grant at the installed path, rebuilt binary keeps it |
| 11 | Animated Yes Man-style face while idle, waveform while talking | Done | original procedural face in `firmware/main/main.c`; instant cut between face and waveform |
| 12 | Remember multiple Wi-Fi networks on the device | Done | NVS namespace `wifi` (up to 8), local `wifi_networks` list, strongest-in-range reconnect, `scripts/setup-wifi.sh` |
| 13 | Header icon showing the authenticated link to the computer | Done | `ui_link_icon` in `firmware/main/main.c` |
| 14 | Rename the project to a clearer non-confusing name; keep local machine/device state minimal | Done | Flow Mic / `flowmic` / `flow-mic` across firmware, receiver, driver, scripts, docs, LaunchAgent, mDNS, and config paths; clean clone/install dogfood |
| 15 | Standard network security (encrypted link, no MITM/sniffing) and device stores no sensitive Mac data | Done | protocol v4: USB-pinned identities (`scripts/pair-device.sh`), ephemeral P-256 ECDH + HKDF-SHA256, AES-256-GCM all packets, distinct IV prefixes (CANCEL `'A','X'`), WPA2+ threshold/PMF; device stores only its own key, computer public key, and Wi-Fi creds; no PSK |
| 16 | Select Flow Mic automatically in Wispr Flow when the device is synced, connected, and on | Done | `mac/receiver/main.swift` switches the macOS default input to `Flow Mic` on an authenticated session/device connect and restores the previous input after 8 s without packets or on shutdown; `README.md` documents Wispr Flow Auto-detect |
| 17 | Tune `hey rick` wake word to stop random false triggers (e.g. setting device on table) | Deployed, pending real-world confirmation | `firmware/main/main.c`: 150 ms speech-level activity gate in the 800 ms model window; logs accepted/rejected candidates with score, peak, and activity count; hardened touch toggle (`TOUCH_TOGGLE_MIN_US` 350 ms / max 1200 ms, 500 ms loud-audio guard) after live serial logged an unexpected `wake word: enabled (touch)` during loud TTS playback (cause unconfirmed); live TTS tested (accepted `score 0.89 peak 3720 active 41`; rejected `score 0.88 active 35; peak/peer/session` when receiver offline) with no touch toggle after the change; flashed and reconnected; held-out TTS recall 102/102 unchanged; deliberate press-hold, PWR toggle, and table set-down testing pending |

## Notes

- Firmware contains no secrets; Wi-Fi credentials are runtime-provisioned over trusted USB into
  device NVS (`scripts/setup-wifi.sh` → `scripts/flash-firmware.sh`). Keep `~/.config/flowmic`
  private (it holds `mac_key`); never commit credentials.
- Protocol v4: flash firmware and install the receiver together. Pair over trusted USB with
  `scripts/pair-device.sh` (pins computer public key on device and device public key on Mac);
  erase device NVS with `--erase` and re-pair to reset. No PSK or shared secret exists.
- Wake word: small on-device CNN (model_v3, 8893 params, ~36 KB weights, ~93 KB PSRAM buffers).
  Shipped operating point is 0.50 / N=1 with the 1500 peak gate, 10 s boot guard, and 150 ms
  speech-level activity gate in the 800 ms model window. Held-out synthetic-TTS metrics: recall
  102/102, 227 false triggers over 928.3 s (~880/h), 29/72 hard-negative clips; the 0.97 / N=1
  point measured recall 0.8137 (83/102) and 112.46 false triggers/h. Real-voice recall and
  real-room false-trigger rate are lightly measured. Live validation: deliberate "hey rick"
  logged `score 0.71 peak 3714 peer 1 sess 1`; TTS playback logged accepted `score 0.89 peak 3720
  active 41` and rejected `score 0.88 active 35; peak/peer/session` with the receiver offline.
  Touch toggle was changed from two-poll tap to a 350-1200 ms press-and-hold with a 500 ms
  loud-audio guard after serial logged an unexpected `wake word: enabled (touch)` during loud TTS
  playback (cause unconfirmed); the new gesture and table set-down case await physical confirmation.
- Buttons: holding BOOT logged `talk start` / `talk end: 3.9s, 387 packets, 0 lost, peak -2.0 dBFS`.
  PLUS during active dictation logged `enter queued (dictation active)` then `enter` after Fn
  release plus the 0.4 s delay; standalone PLUS logged `enter`.
- UI face/waveform switch is an instant cut on the next frame. An idle capture with wake word
  disabled still showed ~12 fps then ~5 fps after ~10 s; the post-10 s slowdown is not wake-word
  contention and its cause is not isolated.
- The idle face is original procedural geometry, not a ripped game texture.
- Device hardware: Waveshare ESP32-S3-Touch-LCD-1.54. Product/project name: **Flow Mic**.
