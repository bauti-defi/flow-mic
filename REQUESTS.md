# Recent requests

Status of the operator's requests, newest first. Updated as work lands (all code lives on `main`).

| # | Request | Status | Where |
|---|---|---|---|
| 1 | Fix Wispr Flow not triggering again | Done | receiver resets audio replay window on new device session (`mac/receiver/main.swift`) |
| 2 | Clearer visual feedback when the mic is open, keeping green phosphor (no red) | Done | tall inverse `REC` / `MIC OPEN` banner, thick pulsing border, inverse `MIC OPEN` footer with mode (`firmware/main/main.c`) |
| 3 | Voice wake word `hey rick`, hardcoded phrase, on/off toggle, non-invasive | In progress | `tools/wakeword/` + `firmware/main/wakeword*.c` + touchscreen toggle |
| 4 | Repo easily portable; a buddy can download and flash a new or wiped device | In progress | Kconfig board pins/mDNS host, README "Using another board" + flashing new device, public repo |
| 5 | Keep everything uploaded to GitHub properly as we go | In progress | commits pushed to `bauti-defi/esp-mic`; history audited free of secrets |
| 6 | Keep a list of all recent requests | Done | this file |
| 6a | No open ports / local-machine security risks from the project | Done | `SECURITY.md` (audit: outbound UDP only, no listeners, secrets 0600, auth on all packets) |
| 6b | Mutual handshake so computer only listens to the paired device (pinned identity, device only accepts paired computer) | In progress | `docs/protocol-v3.md` (ECDSA P-256 identity keys + physical pairing approval + pinning) |
| 7 | Straightforward uninstall script | Done | `scripts/uninstall.sh` |
| 8 | Receiver limits (exact packet sizes, replay protection, hold/hands-free caps, rate limit) | Done | `mac/receiver/main.swift` |
| 9 | Protocol v2 encrypted/authenticated link (PSK, HKDF, AES-GCM) | Done | `firmware/main/main.c`, `mac/receiver/main.swift`, `README.md` |
| 10 | Auto-regrant Accessibility/PostEvent after receiver rebuild (no manual toggling) | Done | fixed cdhash-pinned TCC flow documented in README/install scripts |

### Open notes

- Firmware contains per-user Wi-Fi credentials and PSK compiled in from `~/.config/espmic/wifi_secrets.h`;
  never share a built `.bin` — each user runs `scripts/setup-wifi.sh` and builds their own.
- Wake-word model: small on-device CNN (8.9k params, ~36 KB weights in flash, ~45 KB PSRAM buffers)
  trained from synthetic TTS; template in `tools/wakeword/`.
