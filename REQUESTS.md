# Recent requests

Status of the operator's requests, newest first. Updated as work lands (all code lives on `main`).

| # | Request | Status | Where |
|---|---|---|---|
| 0a | Physical buttons with screen facing you: left = talk (PTT), right = Enter/submit (not middle); middle keeps power + wake toggle | Done (flashed + live press tests) | `firmware/main/main.c` left BOOT GPIO0 PTT, right PLUS GPIO4 ENTER packet (type 4); `firmware/main/Kconfig.projbuild` `ESPMIC_PIN_BTN_TALK`/`ESPMIC_PIN_BTN_ENTER`/`ESPMIC_PIN_BTN_PWR`; `mac/receiver/main.swift` injects Return (deferred while dictation is active + `ESPMIC_ENTER_DELAY`); `docs/protocol-v3.md` ENTER section |
| 1 | Fix Wispr Flow not triggering again | Done | receiver resets audio replay window on new device session (`mac/receiver/main.swift`) |
| 2 | Clearer visual feedback when the mic is open, keeping green phosphor (no red) | Done | tall inverse `REC` / `MIC OPEN` banner, thick pulsing border, inverse `MIC OPEN` footer with mode (`firmware/main/main.c`) |
| 3 | Voice wake word `hey rick`, hardcoded phrase, on/off toggle, non-invasive | Partial (device detects and opens hands-free live; synthetic-TTS held-out recall ~0.45; real-voice/FPR + physical touch/PWR toggle validation pending) | `tools/wakeword/` + `tools/wakeword/README.md` (50 ms cadence, threshold 0.97, N=1), `firmware/main/wakeword_model.h`, `firmware/main/wakeword.c/.h` (`-O3`, PSRAM buffers), wake session + touch (2-poll debounce)/PWR toggle in `firmware/main/main.c`, `ESPMIC_WAKE_WORD_DEFAULT` in `firmware/main/Kconfig.projbuild` |
| 4 | Repo easily portable; a buddy can download and flash a new or wiped device | Done (fresh public clone + clean-checkout builds verified; docs/scripts fixed; topics set; no LICENSE yet) | Kconfig board pins/mDNS host, README "Using another board" + install/flash steps, `scripts/flash-firmware.sh`, `scripts/setup-wifi.sh`, remote `bauti-defi/esp-mic` |
| 5 | Keep everything uploaded to GitHub properly as we go | Done (all slices committed and pushed to `main`; secrets kept out of git, history audited) | remote `bauti-defi/esp-mic` |
| 6 | Keep a list of all recent requests | Done | this file |
| 6a | No open ports / local-machine security risks from the project | Done | `SECURITY.md` (audit: outbound UDP only, no listeners, secrets 0600, protocol v3 auth on ACK/audio/ENTER, wake word on-device) |
| 6b | Mutual handshake so computer only listens to the paired device (pinned identity, device only accepts paired computer) | Done (46 host checks + live pairing, reconnect, re-pair after NVS erase, and bad-HMAC/bad-signature/unknown-computer probes rejected) | `docs/protocol-v3.md`, `README.md` Security model, `firmware/main/identity.c`, `mac/receiver/main.swift` (ECDSA P-256 identities, PSK-authenticated auto TOFU pairing, pinning; no button press) |
| 7 | Straightforward uninstall script | Done | `scripts/uninstall.sh` |
| 8 | Receiver limits (exact packet sizes, replay protection, hold/hands-free caps, rate limit) | Done | `mac/receiver/main.swift` |
| 9 | Protocol v2 encrypted/authenticated link (PSK, HKDF, AES-GCM) | Done (superseded by protocol v3, see 6b) | `firmware/main/main.c`, `mac/receiver/main.swift`, `README.md` |
| 10 | Auto-regrant Accessibility/PostEvent after receiver rebuild (no manual toggling) | Partial: unchanged rebuild keeps binary + permissions; changed binary still needs manual remove/re-add in System Settings (documented) | README Troubleshooting, `mac/install-receiver.sh`, `SECURITY.md` Permissions |

### Open notes

- Firmware contains per-user Wi-Fi credentials and PSK compiled in from `~/.config/espmic/wifi_secrets.h`;
  never share a built `.bin` — each user runs `scripts/setup-wifi.sh` and builds their own.
- Wake-word model: small on-device CNN (8.9k params, ~36 KB weights in flash, ~93 KB PSRAM buffers)
  trained from synthetic TTS; pipeline and usage in `tools/wakeword/` and `tools/wakeword/README.md`,
  exported to `firmware/main/wakeword_model.h`.
- Protocol v3 only: firmware and Mac receiver must be updated together; first handshake after
  flashing/reinstalling auto-pairs (no HITL). Reset = erase device NVS + delete `device_pub`
  (and optionally `mac_key`). ENTER is wire packet type 4 (28 bytes, GCM-authenticated).
- Live device tests observed: right PLUS ENTER tap -> receiver `enter`; left BOOT PTT -> audio
  accepted; protocol v3 pairing/reconnect/re-pair and all three negative probes rejected; wake
  word opened a hands-free session live. Still pending: physical touch/PWR wake toggle verification,
  real-voice/ambient false-trigger testing, and Enter-during-dictation paste timing check.
- Network note (2026-12-26): Mac Wi-Fi moved to 192.168.1.107 while the device still joins
  `[redacted-network]` at [redacted-ip]. mDNS does not cross subnets, so the receiver was
  installed with `ESPMIC_HOST=[redacted-ip]` and works over the routed path, but UDP loss during
  wake/wake sessions was ~40%. To fix audio reliability, update the device Wi-Fi to the Mac's
  current 2.4 GHz network via `scripts/setup-wifi.sh` + rebuild/flash, then reinstall the receiver
  without `ESPMIC_HOST` so it uses `espmic.local`.
- Wake-word cadence note: on-device CNN inference takes ~32 ms; firmware scores every 50 ms
  (I2S DMA 80 ms), uses threshold 0.97 / N=1, opens hands-free only with an authenticated session,
  and auto-stops on silence/no-speech/peer loss/button/25 s. Real-voice accuracy is unverified.
