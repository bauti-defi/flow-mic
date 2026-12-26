# Security notes

Audit date: 2026-12-26. What the project exposes on the Mac and on the LAN, and what to check.

## Local machine (Mac receiver)

- **No open ports.** The receiver only opens outbound connected UDP sockets to each paired device
  (`flowmic-<id>.local:47800`, IPv4; legacy `flowmic.local:47800` or `FLOWMIC_HOST`). Check with
  `lsof -nP -iUDP -a -c flowmic` (one connected UDP endpoint per active pair) and
  `lsof -nP -iTCP -sTCP:LISTEN -a -c flowmic` → zero listening TCP/UDP ports. No HTTP server, no
  shell endpoint, no inbound daemon.
- **LaunchAgent:** `~/Library/LaunchAgents/com.flowmic.receiver.plist` runs
  `~/Library/Application Support/flowmic/flowmic-receiver` at login with `KeepAlive`. It is user-level
  (`gui/<uid>`), not a system LaunchDaemon. Uninstall with `scripts/uninstall.sh`.
- **Pinned identities and pairing (protocol v4):** the receiver generates a P-256 computer key in
  `~/.config/flowmic/mac_key` (0600); the private key never leaves the Mac. `scripts/pair-device.sh`
  sends its public key to each device over trusted USB (`FLOWMIC_PAIR <hex(mac_pub)>`), and saves
  each returned device public key to `~/.config/flowmic/devices/<id>/device_pub` (0600, with host
  and optional board metadata; legacy `~/.config/flowmic/device_pub` is still read). Both pins
  therefore come from physical USB; there is no trust-on-first-use over Wi-Fi and no shared secret.
  The receiver refuses to run without at least one pinned device, runs one session per device, and
  rejects any ACK whose device public key differs from **that session's** pinned key. Each device
  pins the computer public key in NVS (`FLOWMIC_PAIR` replaces a previous computer and immediately
  clears any active audio session) and rejects any `SUBSCRIBE` from another key or from an unpaired
  device.
- **No computer secrets on the device:** device NVS stores only its own private key, the computer's
  **public** key, and Wi-Fi credentials required to remember networks. There is no PSK, password,
  audio, or dictated text. Another Mac can plug the device in over USB and pair it without
  extracting any data from this Mac (pairing replaces the device's computer pin; this Mac then
  cannot authenticate until re-paired).
- **Forward-secret session keys:** the receiver creates a fresh `client_nonce` and ephemeral P-256
  keypair per device session, and each device creates one ephemeral keypair per boot; session key =
  HKDF-SHA256(ikm = ECDH(ephemerals), salt = client_nonce ‖ device_nonce,
  info = `"flowmic v4 session"`). Sessions for different devices never share a key. A passive
  Wi-Fi sniffer sees only fixed-size headers, public keys, signatures, and ciphertext (no plaintext
  audio/commands).
- **Packet validation:** every accepted SUBSCRIBE/ACK/audio/ENTER/CANCEL packet must pass
  exact-size, version, signature, GCM tag, pinned-key, and strictly-newer sequence checks. The ACK
  GCM tag is verified before fields are trusted; the AUDIO/ENTER/CANCEL tags use the session key
  derived from verified ephemeral ECDH. The pairing transcript signatures (`FMICHELLO4` /
  `FMICACK4`) bind both static identities, both ephemeral keys, and both nonces. Wrong size,
  version, tag, signature, unknown key, or replayed/out-of-order sequence numbers are dropped and
  logged (`rejected N unauthenticated/invalid packet(s)`, replay-drop summaries,
  `rejected: unknown device <fp> (pinned <fp>)`). No packet payload is acted on before
  authentication.
- **Crypto:** P-256 ECDSA (low-S DER, 72-byte field), P-256 ECDH, HKDF-SHA256, AES-256-GCM.
  GCM IV prefixes are distinct per stream: ACK `'A','C'`, audio `'A','U'`, enter `'A','E'`, cancel
  `'A','X'` (previous v3 reused the ACK prefix for CANCEL; fixed in v4).
- **Permissions / code signing:** Receiver requests only Accessibility + PostEvent (to synthesize
  Fn for Wispr Flow, Return for the PLUS/Enter button, and Escape for CANCEL). macOS TCC pins these
  to the binary's designated requirement (a cdhash for ad-hoc binaries). `mac/install-receiver.sh`
  signs every receiver build with a persistent local self-signed identity in
  `~/Library/Application Support/flowmic/signing/`: a dedicated keychain (`identity.keychain-db`,
  0600) with its password file (`keychain-password`, 0600), not added to the keychain search list
  and used without prompting the login keychain. The designated requirement is
  `identifier "com.flowmic.receiver" and certificate leaf = H"<cert SHA-1>"`, independent of the
  code hash, so rebuilding and replacing the receiver keeps the Accessibility/PostEvent grant.
  Unchanged builds are detected (same CDHash, or byte-identical raw build for a pre-existing
  ad-hoc binary) and the installed binary is left untouched. Upgrading an existing ad-hoc install,
  or deleting the `signing` directory, changes the requirement and needs one manual remove/re-add
  in System Settings. Only the local user account can replace the binary (it lives in
  `~/Library/Application Support/`), and anyone who can run as that user can also read the
  signing keychain and password. At runtime it also changes the macOS default input device via
  CoreAudio — to Flow Mic while an authenticated device is connected, restoring the saved previous
  input UID after 8 s without device packets or on shutdown (no TCC grant required; this affects
  all apps that follow the system default input).
- **Secrets on disk:** `~/.config/flowmic/mac_key` (32-byte computer private identity key),
  `~/.config/flowmic/devices/<id>/device_pub` (pinned public device keys; `devices/` and each
  device directory are `0700`, files `0600`), legacy `~/.config/flowmic/device_pub` (read-only
  compatibility), and a transient `~/.config/flowmic/wifi_networks` pending queue (deleted after
  successful USB provisioning) are mode `0600` inside a `0700` directory. Optional
  `devices/<id>/host` and `board` files are public metadata. Wi-Fi passwords are sent over trusted
  USB serial and stored in device NVS; none are compiled into firmware. No PSK exists. Secrets are
  never logged or committed to git (history audited). The transient
  `~/.config/flowmic/input_restore_uid` records the previous default input UID while the receiver
  has Flow Mic selected; it is deleted on restore.
- **Logs:** `~/Library/Logs/flowmic.log` contains event logs only (no keys, Wi-Fi credentials, or
  audio). Per-device logs include the device label and host.

## LAN / device (ESP32-S3)

- **Device socket:** the firmware binds a single UDP socket on port **47800**, IPv4 any, and
  advertises `_flowmic._udp` via mDNS. The hostname is `flowmic-<fp8>.local` (first 8 hex chars of
  SHA-256 of the device public key; legacy firmware used `flowmic.local`), with TXT records
  `board=touch_lcd_154|epaper_154` and `proto=4`. There is no TCP listener, no AP mode, no
  cloud/internet connection; the device joins your Wi-Fi as a station only.
- **Authentication (protocol v4):** the device ignores any packet that is not exactly 230 bytes,
  `FMIC` v4 `SUBSCRIBE`; it verifies the computer ECDSA signature over
  `"FMICHELLO4"‖header‖nonce‖mac_eph_pub‖mac_pub`, requires an existing USB-paired computer key
  (constant-time compare; unpaired devices reject everything; no auto-pair over Wi-Fi), and
  checks the replay sequence. It derives the session key by ECDH with its per-boot ephemeral key.
  ACKs are 262 bytes and carry `dev_eph_pub`, `dev_pub`, an ECDSA signature over
  `"FMICACK4"‖…`, and an AES-256-GCM tag over AAD bytes 0..245 (IV `'A','C'`). Audio, ENTER, and
  CANCEL are AES-256-GCM with the per-session key and distinct IV prefixes. The device sends
  ACK/audio/ENTER/CANCEL only to the authenticated peer address; ENTER is sent only when the right
  PLUS button is tapped with a live peer and session. Replayed/forged packets are dropped. Device
  private key lives in NVS and never leaves the device.
- **Wi-Fi:** credentials are runtime-provisioned over trusted USB (`FLOWMIC_WIFI`, hex-encoded, no
  password compiled in), stored in NVS namespace `wifi` (up to 8 networks), and remembered across
  normal reflashes. Only WPA2/WPA3 networks (8–63 char password) are accepted; driver sets
  `WIFI_AUTH_WPA2_PSK` threshold and PMF capable. `--erase` wipes NVS (Wi-Fi, pairing, device
  identity, wake setting). Wi-Fi traffic is still treated as untrusted: all UDP payloads are
  end-to-end encrypted.
- **Residual risk:** physical USB access is trusted by design — it can re-pair the device (replace
  the pinned computer key), reflash it, and read device flash. Device flash contains the device's
  own private key, the paired computer's **public** key, and provisioned Wi-Fi passwords (plaintext
  in NVS because the device must remember them); it contains no computer private key, audio,
  dictated text, or PSK. An attacker who extracts the device's flash could impersonate the device
  to the paired Mac and read Wi-Fi credentials; rotate Wi-Fi if the device is lost. Without USB
  access, an on-path Wi-Fi attacker can only drop/duplicate/reorder UDP packets (DoS); USB pins and
  signatures prevent MITM, and ephemeral ECDH + GCM prevent decryption.
- **Wake word:** classified on-device (small CNN, weights in flash, buffers in PSRAM); no audio
  leaves the device unless a push-to-talk, hands-free, or wake-word session is active. Wake-word
  detection runs only when enabled (toggle 350–1200 ms Touch-LCD screen press or short PWR press on
  either board; persisted in NVS) while idle;
  a trigger starts a talk session only if an authenticated receiver session exists, so it cannot
  open the mic without a connected host.
- **No inbound surface beyond port 47800:** unauthenticated packets are dropped; they can only
  consume a tiny amount of CPU (plus one P-256 ECDH on validly-signed but unpaired/unknown
  packets only after signature verification succeeds — rejected before ECDH). mDNS advertises the
  hostname and service on the local subnet.

## Quick audit commands

```sh
lsof -nP -i -a -c flowmic                         # only outbound connected UDP
lsof -nP -iTCP -sTCP:LISTEN | grep -i flowmic     # empty
launchctl print gui/$(id -u)/com.flowmic.receiver | grep -E 'state =|program ='
stat -f '%Sp %N' ~/.config/flowmic ~/.config/flowmic/devices ~/.config/flowmic/devices/*
tail -20 ~/Library/Logs/flowmic.log
```

## Out of scope / by design

- The receiver synthesizes Fn key events (needed for Wispr Flow hands-free) only while a
  GCM-authenticated talk session from a paired device is active (kept held while any paired
  device talks; mixed audio for concurrent talkers). It also synthesizes a Return key tap
  (keycode 36, no modifiers) only for a GCM-authenticated ENTER packet from a paired device with a
  strictly newer sequence, and Escape (keycode 53) only for a GCM-authenticated CANCEL packet while
  recording (stops all active talkers). ENTER is not rate-limited beyond the button press on the
  device. No other keys are injected.
- The wake-word detector runs entirely on the device; no audio leaves the device unless a talk
  session (button, hands-free, or wake word) is active.
