# Recent requests

Status of the operator's requests, newest first. Updated as work lands (all code lives on `main`).

| # | Request | Status | Where |
|---|---|---|---|
| 0a | Physical buttons with screen facing you: left = talk (PTT), right = Enter/submit (not middle); middle keeps power + wake toggle | Done (flashed + live press tests) | `firmware/main/main.c` left BOOT GPIO0 PTT, right PLUS GPIO4 ENTER packet (type 4); `firmware/main/Kconfig.projbuild` `ESPMIC_PIN_BTN_TALK`/`ESPMIC_PIN_BTN_ENTER`/`ESPMIC_PIN_BTN_PWR`; `mac/receiver/main.swift` injects Return (deferred while dictation is active + `ESPMIC_ENTER_DELAY`); `docs/protocol-v3.md` ENTER section |
| 1 | Fix Wispr Flow not triggering again | Done | receiver resets audio replay window on new device session (`mac/receiver/main.swift`) |
| 2 | Clearer visual feedback when the mic is open, keeping green phosphor (no red) | Done | tall inverse `REC` / `MIC OPEN` banner, thick pulsing border, inverse `MIC OPEN` footer with mode (`firmware/main/main.c`) |
| 3 | Voice wake word `hey rick`, hardcoded phrase, on/off toggle, non-invasive | Partial (device detects and opens hands-free live; shipped header at threshold 0.97 / N=1 / 50 ms cadence on held-out synthetic-TTS voices: recall 0.8137 (83/102), 29 false triggers over 928.3 s (~112.46/h), 11/72 hard-negative clips triggered; real-voice/FPR + physical touch/PWR toggle validation pending) | `tools/wakeword/` + `tools/wakeword/README.md` (validation method + metrics, `eval_ref.py`), `firmware/main/wakeword_model.h`, `firmware/main/wakeword.c/.h` (`-O3`, PSRAM buffers), wake session + touch (2-poll debounce)/PWR toggle in `firmware/main/main.c`, `ESPMIC_WAKE_WORD_DEFAULT` in `firmware/main/Kconfig.projbuild` |
| 4 | Repo easily portable; a buddy can download and flash a new or wiped device | Done (fresh public clone + clean-checkout builds verified; docs/scripts fixed; topics set; GPL-3.0 LICENSE added) | Kconfig board pins/mDNS host, README "Using another board" + install/flash steps, `scripts/flash-firmware.sh`, `scripts/setup-wifi.sh`, `LICENSE`, remote `bauti-defi/esp-mic` |
| 5 | Keep everything uploaded to GitHub properly as we go | Done (all slices committed and pushed to `main`; secrets kept out of git, history audited) | remote `bauti-defi/esp-mic` |
| 6 | Keep a list of all recent requests | Done | this file |
| 6a | No open ports / local-machine security risks from the project | Done | `SECURITY.md` (audit: outbound UDP only, no listeners, secrets 0600, protocol v3 auth on ACK/audio/ENTER, wake word on-device) |
| 6b | Mutual handshake so computer only listens to the paired device (pinned identity, device only accepts paired computer) | Done (46 host checks + live pairing, reconnect, re-pair after NVS erase, and bad-HMAC/bad-signature/unknown-computer probes rejected) | `docs/protocol-v3.md`, `README.md` Security model, `firmware/main/identity.c`, `mac/receiver/main.swift` (ECDSA P-256 identities, PSK-authenticated auto TOFU pairing, pinning; no button press) |
| 7 | Straightforward uninstall script | Done | `scripts/uninstall.sh` |
| 8 | Receiver limits (exact packet sizes, replay protection, hold/hands-free caps, rate limit) | Done | `mac/receiver/main.swift` |
| 9 | Protocol v2 encrypted/authenticated link (PSK, HKDF, AES-GCM) | Done (superseded by protocol v3, see 6b) | `firmware/main/main.c`, `mac/receiver/main.swift`, `README.md` |
| 10 | Auto-regrant Accessibility/PostEvent after receiver rebuild (no manual toggling) | Implemented: persistent self-signed local code-signing identity keeps the TCC designated requirement stable across rebuilds; unchanged builds leave the installed binary untouched; first migration from an ad-hoc install requires one-time remove/re-add (observed 2026-12-26; re-grant verification after migration pending); install script now retries LaunchAgent bootstrap after the bootout race | `mac/install-receiver.sh` (dedicated keychain in `~/Library/Application Support/espmic/signing`), README install/Troubleshooting/Uninstall, `SECURITY.md` Permissions, `scripts/uninstall.sh` |
| 11 | Idle Yes Man face in the waveform rectangle (animated like New Vegas), switching to the existing wavelength while the mic is active; keep all surrounding frames/HUD | Implemented + flashed: original procedural pixel-art face fills the screen below the header (203x159 geometry, no ripped game bitmap), brightness waver, blink, drifting pupils, subtle smile motion, periodic CRT vertical-roll + row-tear glitch; idle hides acoustic-monitor frame/grid, VU meter, and frequency/amplitude/level readouts; top `ACOUSTIC MONITOR` and `GAIN 30DB` labels removed on all screens; PTT/wake/talking shows the wave + grid + readouts; faster ~0.2 s crossfade back to face, ~0.3 s into waveform; visual confirmation after resizing pending | `firmware/main/main.c` (`ui_grid(uint8_t alpha)`, `ui_vu(..., alpha)`, `face_draw_frame`, `ui_link_icon`, `ui_task` crossfade); `README.md` screen description |
| 12 | Remember Wi-Fi networks on the device so switching networks doesn't require logging in/rebuilding every time | Implemented: NVS namespace `wifi` holds up to 8 networks; `setup-wifi.sh` keeps a local `wifi_networks` list and compiles it into `wifi_secrets.h`; firmware merges compiled networks on boot, scans and joins the strongest saved network in range, auto-reconnects on disconnect; normal reflashes preserve NVS | `firmware/main/main.c` (`wifi_store_*`, `wifi_connect_best`, `wifi_mgr_task`, `wifi_init`), `scripts/setup-wifi.sh`, `README.md` Wi-Fi credentials/Security model |
| 13 | Visual header icon showing wireless connection to the local computer | Implemented: monitor + signal-bars icon in header; bright when Wi-Fi is up and authenticated receiver session is live, dim with slash otherwise | `firmware/main/main.c` (`ui_link_icon`), `README.md` screen description |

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
- Network note (2026-12-26, resolved): device is on the Mac's current 2.4 GHz Wi-Fi
  (`[redacted-network]`; `~/.config/espmic` updated via `scripts/setup-wifi.sh`, NVS pairing
  preserved). `espmic.local` = [redacted-ip], same subnet as Mac [redacted-ip]. Receiver runs without
  `ESPMIC_HOST`; it resolves `espmic.local`, session authenticated, device connected, no
  Accessibility re-grant needed.
- License: GPL-3.0 added (matches BlackHole driver build).
- Wake-word cadence note: on-device CNN inference takes ~32 ms; firmware scores every 50 ms
  (I2S DMA 80 ms), uses threshold 0.97 / N=1, opens hands-free only with an authenticated session,
  and auto-stops on silence/no-speech/peer loss/button/25 s. Shipped `wakeword_model.h`
  (model_v3 weights, 8893 params) validated with the NumPy reference on the held-out synthetic-TTS
  split at that exact operating point (stride 5 frames / 50 ms, 1 s cooldown): recall 0.8137
  (83/102 pos clips), 29 false triggers over 928.3 s of negative streams (raw 10 / white15 8 /
  pink12 11; 112.46 false triggers/hour), 11/72 hard-negative clips triggered. Synthetic TTS only;
  real-voice accuracy and real-room false-trigger rate remain unverified. Threshold/N sweep on the
  same held-out data: 0.990/N=1 0.7549 recall, 13 FT (50.4/h); 0.995/N=1 0.7255, 8 FT (31.0/h);
  0.998/N=1 0.6569, 5 FT (19.4/h); 0.999/N=1 0.5098, 2 FT (7.8/h); 0.990/N=2 0.6275, 4 FT
  (15.5/h); 0.991/N=2 0.6275, 2 FT (7.8/h); 0.997/N=2 0.4314, 1 FT (3.9/h); 0.998/N=2 0.3922,
  0 FT. Shipped point remains 0.97/N=1; per operator request wake is enabled by default
  (`ESPMIC_WAKE_WORD_DEFAULT=y`), and the `wake_default_v3` NVS migration switches boards carrying
  the temporary persisted-OFF setting on once; later toggles persist. Keep the synthetic
  false-trigger caveat in mind until a safer operating point is chosen.
- Wi-Fi memory note: credentials remain plaintext in device NVS as well as compiled in; saved list
  is capped at 8. `scripts/setup-wifi.sh` migrates the previous `wifi_secrets.h` into the local
  `wifi_networks` list on first run; old firmware header format still builds (single network seed).
- Header link icon: bright monitor+signal bars only while `s_wifi_up && peer_get(..., false)`; dim
  and slashed when Wi-Fi is down or the Mac receiver session is absent.
- Receiver hands-free fix (2026-12-26): end-of-talk no longer resets `handsFreeStarted` while the
  delayed key release is pending, and the cap check requires `talkActive`; previously every
  double-click logged a spurious `hands-free cap (600s)` and cut the release delay short.
- Installer race fix (2026-12-26): `mac/install-receiver.sh` retries `launchctl bootout` +
  `bootstrap` with short sleeps after seeing `Bootstrap failed: 5: Input/output error`; the
  unchanged-binary path was verified to keep the installed binary and restart the agent.
- Wake-word spotty report (2026-12-26): real-voice "hey rick" works but operator reports misses
  and better hit rate after an initial click; pending score/peer/session diagnostic capture once
  Accessibility is re-granted and the receiver is healthy.
- Live link/latency notes (2026-12-26): on [redacted-network], eight PTT sessions in the receiver log
  totalled 9,283 packets with 0 lost (1–5 underruns/session, peak -0.0 to -8.7 dBFS); idle
  powersave is `WIFI_PS_MIN_MODEM` (idle ping avg 81 ms, expected), `WIFI_PS_NONE` only while
  talking. Enter-during-active-dictation deferred-Return path still needs a live capture
  (`enter queued (dictation active)` then `enter` after release + 0.4 s).
- Yes Man UI license note: the face is original geometry drawn in `firmware/main/main.c`, not a
  ripped Fallout texture; the game reference was used only for visual style.
