# Security notes

Audit date: 2026-12-26. What the project exposes on the Mac and on the LAN, and what to check.

## Local machine (Mac receiver)

- **No open ports.** The receiver only opens an outbound connected UDP socket to the device
  (`espmic.local:47800`, IPv4). Verified with `lsof -nP -iUDP -a -c espmic` and
  `lsof -nP -iTCP -sTCP:LISTEN -a -c espmic` → only one connected UDP endpoint, zero listening
  TCP/UDP ports. No HTTP server, no shell endpoint, no inbound daemon.
- **LaunchAgent:** `~/Library/LaunchAgents/com.espmic.receiver.plist` runs
  `~/Library/Application Support/espmic/espmic` at login with `KeepAlive`. It is user-level
  (`gui/<uid>`), not a system LaunchDaemon. Uninstall with `scripts/uninstall.sh`.
- **Packet validation:** every accepted ACK/audio packet must pass AES-256-GCM authentication
  with the session key (HKDF-SHA256 of the shared PSK and fresh per-boot nonces). Wrong size,
  version, tag, or replayed/out-of-order sequence numbers are dropped (`rejected`/`replayDrops`
  counters in `~/Library/Logs/espmic.log`). No packet payload is acted on before authentication.
- **Permissions:** Receiver requests only Accessibility + PostEvent (to tap Fn for Wispr Flow).
  macOS pins these to the binary's cdhash; rebuilding the receiver invalidates them until
  re-granted by `mac/install-receiver.sh`. Only the local user account can replace the binary
  (it lives in `~/Library/Application Support/`).
- **Secrets on disk:** `~/.config/espmic/psk` (64 hex) and
  `~/.config/espmic/wifi_secrets.h` are mode `0600` inside a `0700` directory. Secrets are
  compiled into the firmware; they are never logged and never committed to git (history audited).
- **Logs:** `~/Library/Logs/espmic.log` contains event logs only (no PSK, keys, or audio).

## LAN / device (ESP32-S3)

- **Device socket:** the firmware binds a single UDP socket on port **47800**, IPv4 any, and
  advertises `_espmic._udp` via mDNS. There is no TCP listener, no AP mode, no cloud/internet
  connection; the device joins your Wi-Fi as a station only.
- **Authentication:** the device ignores any packet that is not exactly 60 bytes, `EMIC` v2
  `SUBSCRIBE`; the HMAC-SHA256 tag over header+client nonce is checked in constant time against
  the shared PSK before a peer is registered. Bad auth is logged once per burst. A repeated
  client nonce must use a strictly newer sequence number. Audio and ACKs are AES-256-GCM with
  per-boot nonces; replayed/forged packets are dropped.
- **Residual risk:** anyone with physical access to the device can read flash (Wi-Fi credentials
  and PSK are compiled in) and the USB port allows reflashing. Use a dedicated/guest IoT Wi-Fi
  if that matters; rotate the PSK by regenerating `~/.config/espmic/psk`, updating
  `ESPMIC_PSK` in `wifi_secrets.h`, and reflashing the device.
- **No inbound surface beyond port 47800:** unauthenticated packets are dropped; they can only
  consume a tiny amount of CPU. mDNS advertises the hostname and service on the local subnet;
  disable mDNS in `menuconfig` only if you use a static IP and change the receiver host.

## Quick audit commands

```sh
lsof -nP -i -a -c espmic                         # only outbound connected UDP
lsof -nP -iTCP -sTCP:LISTEN | grep -i espmic     # empty
launchctl print gui/$(id -u)/com.espmic.receiver | grep -E 'state =|program ='
stat -f '%Sp %N' ~/.config/espmic ~/.config/espmic/*
tail -20 ~/Library/Logs/espmic.log
```

## Out of scope / by design

- The receiver synthesizes Fn key events (needed for Wispr Flow hands-free). It does this only
  while a GCM-authenticated talk session from the paired device is active.
- The wake-word detector runs entirely on the device; no audio leaves the device unless a talk
  session (button, hands-free, or wake word) is active.
