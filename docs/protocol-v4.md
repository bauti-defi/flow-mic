# Flow Mic protocol v4

Flow Mic streams mono 48 kHz s16le microphone audio over UDP port **47800** per device and
advertises `_flowmic._udp.local` with a unique hostname `flowmic-<fp8>.local` (first 8 hex chars
of SHA-256 of `dev_pub`; legacy firmware used `flowmic.local`). TXT records advertise
`board=touch_lcd_154|epaper_154` and `proto=4`. Only the paired computer can authenticate to a
device, and all audio/command packets are encrypted and authenticated end to end. A Mac receiver
can run independent protocol-v4 sessions with multiple paired devices at once, mixing their audio
into one virtual input; the wire protocol is unchanged per device.

## Trust model and keys

- **Computer identity:** P-256 keypair `~/.config/flowmic/mac_key` (32-byte scalar, mode 0600,
  private key never leaves the Mac). Public key `mac_pub` is 65 bytes uncompressed.
- **Device identity:** P-256 keypair generated on first boot in NVS namespace `"flowmic"`
  (`dev_priv`); public key `dev_pub` is 65 bytes uncompressed. Not a computer secret.
- **Pairing (trusted physical USB):** `FLOWMIC_PAIR <hex(mac_pub)>` pins the computer public
  key in NVS (`mac_pub`, `mac_paired=1`; replaces any previous computer) and immediately clears
  any active audio session so the previous computer stops receiving audio. The device replies
  `FLOWMIC_PAIR_OK <hex(dev_pub)>`; `scripts/pair-device.sh` stores `dev_pub` in
  `~/.config/flowmic/devices/<id>/device_pub` (mode 0600), where `<id>` = first 8 hex chars of
  SHA-256 of `dev_pub`, plus a `host` (default `flowmic-<id>.local`) and optional `board`.
  Legacy `~/.config/flowmic/device_pub` (host `flowmic.local`) is still loaded when not a duplicate.
  Both pins are established out-of-band over USB: there is no trust-on-first-use over Wi-Fi and no
  shared secret. Unpaired devices reject every `SUBSCRIBE`.
- **No computer secrets on the device:** the device stores only its own private key, the
  computer's **public** key, and Wi-Fi credentials (required to remember networks). There is no
  PSK or other shared secret in firmware or NVS. Plugging the device into another Mac lets that
  Mac pair it over USB (replacing the pin) without exposing this computer's key or data.
- **Ephemeral ECDH (forward secrecy):** the receiver generates a fresh ephemeral P-256 keypair
  `mac_eph` and `client_nonce` per device session in RAM; the device generates a per-boot
  ephemeral P-256 keypair `dev_eph` in RAM. Session key = `HKDF-SHA256(ikm =
  ECDH(mac_eph_priv, dev_eph_pub), salt = client_nonce || device_nonce,
  info = "flowmic v4 session")` → 32 bytes. Static identities sign the ephemeral public keys and
  nonces, so an attacker cannot MITM the handshake or decrypt captured traffic later from
  long-term keys. Different devices never share a session key.
- **Transport:** Wi-Fi WPA2 or better is enforced (`authmode >= WPA2_PSK`, password 8–63
  chars, PMF capable); the UDP payload is encrypted regardless of LAN access. The device only
  sends audio to the last authenticated peer.

## Packets

Common 12-byte header:

| offset | size | field |
|---|---|---|
| 0 | 4 | magic `"FMIC"` |
| 4 | 1 | version = 4 |
| 5 | 1 | type (1 SUBSCRIBE, 2 ACK, 3 AUDIO, 4 ENTER, 5 CANCEL) |
| 6 | 1 | flags (AUDIO: `START=1`, `END=2`, `CHARGING=4`, `HANDSFREE=8`) |
| 7 | 1 | battery percent (255 = unknown) |
| 8 | 4 | little-endian `seq` (per packet-type stream) |

### 1. SUBSCRIBE (Mac → device), 230 bytes

| offset | size | field |
|---|---|---|
| 0 | 12 | header, type 1, flags 0, seq = subscribe seq |
| 12 | 16 | `client_nonce` (random per receiver device session) |
| 28 | 65 | `mac_eph_pub` (ephemeral P-256 public key, uncompressed) |
| 93 | 65 | `mac_pub` (static computer identity public key) |
| 158 | 72 | `sig_mac` = ECDSA-SHA256 over `"FMICHELLO4" ‖ header ‖ client_nonce ‖ mac_eph_pub ‖ mac_pub` |

`sig_mac` uses the 72-byte signature field: byte 0 is DER length `L` (1..71), bytes 1..L are
strict DER low-S ECDSA, remaining bytes are zero.

Device verification, in order:

1. Exact length 230, `"FMIC"`, version 4, type 1, flags 0.
2. `mac_pub` is a valid P-256 point and `sig_mac` verifies the transcript above.
3. Device is paired over USB and `mac_pub` equals the pinned key (constant-time); otherwise
   reject (`subscribe rejected: device not paired` / `unpaired computer <fp>`).
4. Replay guard: if `client_nonce` repeats, `seq` must be strictly newer.
5. `mac_eph_pub` is a valid P-256 point; compute ECDH shared secret with `dev_eph_priv`.
6. Derive the session key; store it with the peer address; build ACK.

### 2. ACK (device → Mac), 262 bytes

| offset | size | field |
|---|---|---|
| 0 | 12 | header, type 2, seq = ACK seq |
| 12 | 16 | `client_nonce` (echo) |
| 28 | 16 | `device_nonce` (fresh random per boot) |
| 44 | 65 | `dev_eph_pub` (ephemeral P-256 public key) |
| 109 | 65 | `dev_pub` (static device identity public key) |
| 174 | 72 | `sig_dev` = ECDSA-SHA256 over `"FMICACK4" ‖ header ‖ client_nonce ‖ device_nonce ‖ mac_eph_pub ‖ dev_eph_pub ‖ dev_pub ‖ mac_pub` |
| 246 | 16 | AES-256-GCM tag over empty plaintext, AAD = bytes 0..245, IV = `gcm_iv('A','C', ack_seq)` |

Receiver verification:

1. Exact length 262, echoed `client_nonce` matches.
2. `dev_eph_pub` is a valid P-256 point; compute ECDH with `mac_eph_priv`; derive the session
   key from `client_nonce ‖ device_nonce`.
3. Verify the GCM tag over the AAD before touching other fields.
4. Verify `dev_pub` is on P-256 and `sig_dev` verifies the transcript; then require
   `dev_pub` equals that session's USB-pinned `devices/<id>/device_pub` (or legacy
   `~/.config/flowmic/device_pub`) in constant time.
5. Reset sequence state on a new `device_nonce`; accept a duplicate ACK only if its `seq` is
   strictly newer. The session key is only used after all checks pass. A new session for one
   device resets/ends only that device's talk; other paired devices keep their sessions.

### 3. AUDIO (device → Mac), 988 bytes

Header 12 ‖ AES-256-GCM ciphertext 960 (10 ms 48 kHz mono s16le) ‖ tag 16. Key = session key;
IV = `gcm_iv('A','U', seq)`; AAD = header. The device only sends audio to the authenticated
peer; the receiver only decrypts with the session key from a fully verified ACK. Audio `seq`
must be strictly newer (replays dropped).

### 4. ENTER (device → Mac), 28 bytes

Header 12 (type 4, seq = enter seq) ‖ GCM tag 16 (empty plaintext; IV = `gcm_iv('A','E', seq)`;
AAD = header). Sent when Touch-LCD right PLUS is tapped (or ePaper BOOT is tapped <250 ms) while
**not** recording during an authenticated session; with no peer/session the device sends nothing.
On ePaper, a single BOOT tap during hands-free/wake recording sends CANCEL (Escape + end stream);
a double BOOT tap ends the stream without Escape so the receiver drains audio and pastes. An
idle single BOOT tap is sent as ENTER after `CLICK_GAP_US` (~250 ms) so it can be distinguished
from a double-click starting hands-free. On Touch-LCD, BOOT single/double tap has the same
cancel/submit behavior while hands-free; right PLUS still cancels while recording and sends
ENTER while idle.
Receiver requires a valid tag and strictly newer enter seq, then synthesizes a Return key tap
(keycode 36). If a dictation session is still active, the Return is queued until Fn is released
plus `FLOWMIC_ENTER_DELAY` (default 0.4 s). If any paired device has an active talk, ENTER is
treated as cancel. Missing Accessibility logs `enter key: Accessibility permission missing`.

### 5. CANCEL (device → Mac), 28 bytes

Header 12 (type 5, seq = cancel seq) ‖ GCM tag 16 (empty plaintext; IV = `gcm_iv('A','X', seq)`;
AAD = header). Sent when Touch-LCD right PLUS is tapped while recording (hold-to-talk, hands-free,
or wake session), when either board's BOOT is single-tapped during hands-free/wake recording (after
~250 ms tap decision; double-tap submits instead), or when ePaper short-presses PWR while recording.
The device stops streaming
immediately (next AUDIO carries `FLAG_END`; a held talk button is ignored until release). Receiver
requires a valid tag and strictly newer cancel seq, clears any queued Return, stops all active
peer-device talkers, taps Escape (keycode 53) to cancel Wispr Flow's recording, and releases Fn /
hands-free (`cancel (Escape)`). Safety net: ENTER arriving while a talk is active is treated as
cancel.

**IV uniqueness:** prefixes are `'A','C'` = ACK, `'A','U'` = audio, `'A','E'` = enter,
`'A','X'` = cancel; each stream has its own sequence. This prevents GCM nonce reuse. The
sender uses a fresh session key if its peer/session changes; `--erase` or a receiver restart
also changes nonces and ephemeral keys.

## Wi-Fi provisioning

Trusted USB serial console commands (no Wi-Fi password is compiled into firmware):

- `FLOWMIC_WIFI <hex(ssid)> <hex(password)>` → stores up to 8 networks in NVS namespace
  `"wifi"`; replies `FLOWMIC_WIFI_OK` or `FLOWMIC_WIFI_ERR`. Wi-Fi connects after provisioning
  and remembers the network across normal reflashes; `--erase` wipes it. Only WPA2/WPA3
  (8–63 char password) is accepted; the driver enforces `WIFI_AUTH_WPA2_PSK` threshold and
  enables PMF capability.
- `FLOWMIC_PAIR <hex(mac_pub)>` → pins/replaces the computer public key; replies
  `FLOWMIC_PAIR_OK <hex(dev_pub)>` or `FLOWMIC_PAIR_ERR`.
- `FLOWMIC_WAKE <0|1>` → disables/enables the local "hey rick" wake word and persists it in
  NVS; replies `FLOWMIC_WAKE_OK on|off` or `FLOWMIC_WAKE_ERR`.

## Storage summary

- Device NVS `"flowmic"`: `dev_priv` (device private key), `mac_pub` (public), `mac_paired`,
  wake-word setting. No computer private key or shared secret.
- Device NVS `"wifi"`: SSID/password (required to remember networks). Not in firmware.
- Mac `~/.config/flowmic` (0700; files 0600): `mac_key` (private), `devices/<id>/device_pub`
  (pinned public keys, one per paired device; `devices/` and subdirectories 0700), optional public
  `devices/<id>/host` and `board`, legacy `device_pub`, transient `wifi_networks` pending queue
  (deleted after USB provisioning), and transient `input_restore_uid` fallback UID (deleted when
  the system input is restored). No PSK.

## Reset and re-pairing

- `./scripts/flash-firmware.sh --board <touch-lcd|epaper> --erase` erases that device's flash
  (Wi-Fi, pairing, device identity), then re-provisions Wi-Fi. Delete that device's
  `~/.config/flowmic/devices/<id>/` directory (or legacy `~/.config/flowmic/device_pub`) if this
  Mac previously paired with it; install the receiver, run `./scripts/pair-device.sh --board ...`,
  then restart the receiver if needed. Another Mac can pair the same device over USB without
  reading any data from the old Mac; its `FLOWMIC_PAIR` replaces the computer pin, and
  `pair-device.sh` saves the device key locally. Other paired devices on this Mac are unaffected.
- Changing `mac_key` requires pairing every device again; changing a device pin or erasing a
  device requires `./scripts/pair-device.sh` for that device.
