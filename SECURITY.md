# Security notes

Audit date: 2026-12-26. What the project exposes on the Mac and on the LAN, and what to check.

## Local machine (Mac receiver)

- **No open ports.** The receiver only opens an outbound connected UDP socket to the device
  (`flowmic.local:47800`, IPv4). Verified with `lsof -nP -iUDP -a -c flowmic` and
  `lsof -nP -iTCP -sTCP:LISTEN -a -c flowmic` → only one connected UDP endpoint, zero listening
  TCP/UDP ports. No HTTP server, no shell endpoint, no inbound daemon.
- **LaunchAgent:** `~/Library/LaunchAgents/com.flowmic.receiver.plist` runs
  `~/Library/Application Support/flowmic/flowmic-receiver` at login with `KeepAlive`. It is user-level
  (`gui/<uid>`), not a system LaunchDaemon. Uninstall with `scripts/uninstall.sh`.
- **Mutual identity pinning (protocol v3):** the receiver generates a P-256 computer key in
  `~/.config/flowmic/mac_key` (0600) and pins the first device it successfully authenticates in
  `~/.config/flowmic/device_pub` (0600). After pinning it accepts ACKs only from that pinned device
  key, and accepts audio/ENTER only with the session key installed by such an ACK: a different
  device — even one holding the PSK — is rejected and cannot replace the session. Handshake
  requires HMAC-SHA256 with the PSK plus an ECDSA P-256 signature from the computer; the ACK
  requires a device ECDSA signature and AES-256-GCM authentication tag.
- **Packet validation:** every accepted ACK/audio/ENTER packet must pass exact-size, version,
  GCM tag, ECDSA signature (ACK), and pinned-key checks with the session key (HKDF-SHA256 of the
  shared PSK and fresh per-boot nonces); ENTER also requires a strictly newer enter sequence
  (reset on a new device nonce). Wrong size, version, tag, signature, unknown device key, or
  replayed/out-of-order sequence numbers are dropped and logged (`rejected N
  unauthenticated/invalid packet(s)`, replay-drop summaries, and `rejected: unknown device <fp>
  (pinned <fp>)` in `~/Library/Logs/flowmic.log`). No packet payload is acted on before
  authentication.
- **Permissions / code signing:** Receiver requests only Accessibility + PostEvent (to synthesize
  Fn for Wispr Flow and Return for the PLUS/Enter button). macOS TCC pins these to the binary's
  designated requirement (a cdhash for ad-hoc binaries). `mac/install-receiver.sh` signs every
  receiver build with a persistent local self-signed identity in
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
  signing keychain and password.
- **Secrets on disk:** `~/.config/flowmic/psk` (64 hex), `~/.config/flowmic/mac_key` (32-byte computer
  identity key), `~/.config/flowmic/device_pub` (pinned device key), `~/.config/flowmic/wifi_secrets.h`
  (PSK only), and a transient `~/.config/flowmic/wifi_networks` pending queue are mode `0600` inside a
  `0700` directory. Only the PSK is compiled into firmware; Wi-Fi passwords are sent over USB serial
  after flashing and stored in device NVS, and the local pending queue is deleted after successful
  provisioning. Secrets are never logged and never committed to git (history audited).
- **Logs:** `~/Library/Logs/flowmic.log` contains event logs only (no PSK, keys, or audio).

## LAN / device (ESP32-S3)

- **Device socket:** the firmware binds a single UDP socket on port **47800**, IPv4 any, and
  advertises `_flowmic._udp` via mDNS. There is no TCP listener, no AP mode, no cloud/internet
  connection; the device joins your Wi-Fi as a station only.
- **Authentication (protocol v3):** the device ignores any packet that is not exactly 197 bytes,
  `FMIC` v3 `SUBSCRIBE`; it verifies HMAC-SHA256(PSK) and an ECDSA P-256 signature from the
  computer's `mac_pub` (on-curve), and requires the paired computer key when already paired
  (other keys are dropped and logged once per burst). The first valid
  authenticated HELLO auto-pairs the computer key into NVS (trust-on-first-use, no button press;
  an attacker without the PSK cannot pass HMAC/signature). A repeated client nonce must use a
  strictly newer sequence number. ACKs carry the device P-256 public key, an ECDSA signature,
  and an AES-256-GCM tag; audio and ENTER are AES-256-GCM with per-boot session keys. The device
  sends ACK/audio/ENTER only to the authenticated peer address; ENTER is sent only when the right
  PLUS button is tapped with a live peer and session. Replayed/forged packets are dropped. Device
  private key lives in NVS and never leaves the device.
- **Residual risk:** anyone with physical access to the device can read flash (Wi-Fi credentials,
  PSK, and device private key) and the USB port allows reflashing; erasing NVS resets pairing.
  Pairing is trust-on-first-use gated by the PSK: anyone who knows the PSK before the device is
  paired could pair first. Use a dedicated/guest IoT Wi-Fi if that matters; rotate the PSK by
  regenerating `~/.config/flowmic/psk`, updating `FLOWMIC_PSK` in `wifi_secrets.h`, and reflashing
  the device (also erase NVS / delete `device_pub` to reset pinned identities).
- **Wake word:** classified on-device (small CNN, weights in flash, buffers in PSRAM); no audio
  leaves the device unless a push-to-talk, hands-free, or wake-word session is active. Wake-word
  detection runs only when enabled (toggle tap / short PWR press; persisted in NVS) while idle;
  a trigger starts a talk session only if an authenticated receiver session exists, so it cannot
  open the mic without a connected host.
- **No inbound surface beyond port 47800:** unauthenticated packets are dropped; they can only
  consume a tiny amount of CPU. mDNS advertises the hostname and service on the local subnet;
  disable mDNS in `menuconfig` only if you use a static IP and change the receiver host.

## Quick audit commands

```sh
lsof -nP -i -a -c flowmic                         # only outbound connected UDP
lsof -nP -iTCP -sTCP:LISTEN | grep -i flowmic     # empty
launchctl print gui/$(id -u)/com.flowmic.receiver | grep -E 'state =|program ='
stat -f '%Sp %N' ~/.config/flowmic ~/.config/flowmic/*
tail -20 ~/Library/Logs/flowmic.log
```

## Out of scope / by design

- The receiver synthesizes Fn key events (needed for Wispr Flow hands-free) only while a
  GCM-authenticated talk session from the paired device is active. It also synthesizes a Return
  key tap (keycode 36, no modifiers) only for a GCM-authenticated ENTER packet from the paired
  device with a strictly newer sequence; ENTER is not rate-limited beyond the button press on the
  device. No other keys are injected.
- The wake-word detector runs entirely on the device; no audio leaves the device unless a talk
  session (button, hands-free, or wake word) is active.
