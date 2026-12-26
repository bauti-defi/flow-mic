# ESP-Mic wire protocol v3 — mutually authenticated, pinned handshake

v3 replaces v2. Goal: the computer only accepts the **paired device**, and the device only accepts
the **paired computer**, even though the UDP port and mDNS name are visible on the LAN. The PSK still
protects the session key and transport; ECDSA P-256 identity keys provide explicit pinning and
pairing approval. All integers little-endian. All multi-byte fields are fixed-size as below.

## Identities (P-256 ECDSA, SHA-256)

- **Uncompressed public key `pub`**: 65 bytes `0x04 || X(32) || Y(32)`.
- **Signature field `sig`**: 72 bytes: `sig[0]` = DER length `L` (1..72), `sig[1..L]` = ASN.1 DER
  ECDSA signature, remaining bytes zero. Signing is ECDSA-selected with SHA-256 over the transcript
  bytes (i.e. `mbedtls_ecdsa_write_signature(MBEDTLS_MD_SHA256, sha256(transcript))` and Swift
  `P256.Signing.PrivateKey.signature(for: transcript)`).
- **Fingerprint**: `hex(SHA256(pub)[0..8])`, 16 lowercase hex characters (first 8 bytes).
- **Device identity**: generated on first boot, private scalar 32 bytes stored in NVS namespace
  `"espmic"` key `"dev_priv"` (never leaves the device). Public key derived on boot.
- **Computer identity**: private scalar 32 bytes stored on the Mac at
  `${ESPMIC_SECRETS_DIR:-$HOME/.config/espmic}/mac_key` (mode 0600); generated if absent.
- **Pinning**:
  - Device: NVS `"espmic"` key `"mac_pub"` (65 bytes) + `"mac_paired"` (u8 = 1). Absent/0 = unpaired.
  - Mac: `${ESPMIC_SECRETS_DIR:-$HOME/.config/espmic}/device_pub` (65 bytes, mode 0600). Absent =
    not pinned yet (first pairing). Once written, only an ACK signed by this key is accepted.

## Handshake

Session key remains `HKDF-SHA256(ikm=PSK(32), salt=client_nonce(16)||device_nonce(16),
info="espmic v3 session")` → 32 bytes. `client_nonce` is 16 random bytes chosen once per receiver
process; `device_nonce` is 16 random bytes chosen once per device boot (after Wi-Fi/RNG init).

### 1. SUBSCRIBE / HELLO (Mac → device), 197 bytes, UDP port 47800

| offset | size | field |
|---|---|---|
| 0 | 12 | header: `"EMIC"`, version=3, type=1 (SUBSCRIBE), flags=0, battery=0, seq(u32 LE) |
| 12 | 16 | client_nonce |
| 28 | 65 | mac_pub |
| 93 | 32 | `hmac_psk` = HMAC-SHA256(key=PSK, msg=`"ESPMSUB3" || header || client_nonce || mac_pub`) |
| 125 | 72 | `sig_mac` over transcript `"ESPMHELLO3" || header || client_nonce || mac_pub` |

Device processing:
1. Require length 197, magic/version/type. Verify `hmac_psk` constant-time; verify `sig_mac`
   against `mac_pub` (valid P-256 point on curve). Any failure → drop; count/log bad auth once per
   burst.
2. If paired (`mac_paired == 1`): require `mac_pub == pinned mac_pub` (constant-time). Other key →
   drop and log `subscribe rejected: unpaired computer <fp>` once per burst. No prompt, no ACK.
3. If unpaired: enter pairing pending state, remember this request's `client_nonce`, `mac_pub`,
   `seq` and sender address. Show a visible prompt on the device screen containing `mac_pub`
   fingerprint. Wait up to 30 s for a physical **KEY button press** (edge after the prompt appears).
   - Approved: persist `mac_pub` + `mac_paired=1`, log `paired with computer <fp>`, continue to ACK.
   - Timeout: clear pending, log `pairing request timed out`; a later valid HELLO retries.
   - While pending, repeated identical HELLOs refresh the pending request (keep original prompt
     deadline rolling) without clearing it; a different `mac_pub` replaces the pending request only
     if no press happened yet? (Implementations: first pending request stays until timeout or
     approval; ignore other keys while pending.)
4. Paired (or just approved) and verified: derive session key with this `client_nonce` + device
   nonce, remember sender as the peer, bump session generation, send ACK. Replay guard: for the same
   `(client_nonce, mac_pub)`, `seq` must be strictly newer than the last accepted seq.

### 2. ACK (device → Mac), 197 bytes

| offset | size | field |
|---|---|---|
| 0 | 12 | header: `"EMIC"`, version=3, type=2 (ACK), flags, battery, seq = ACK seq (u32 LE) |
| 12 | 16 | client_nonce (echo) |
| 28 | 16 | device_nonce |
| 44 | 65 | dev_pub |
| 109 | 72 | `sig_dev` over transcript `"ESPMACK3" || header || client_nonce || device_nonce || dev_pub || mac_pub` |
| 181 | 16 | GCM tag (AES-256-GCM, empty plaintext; key = session key; IV = `gcm_iv('A','C', ack_seq)`; AAD = bytes 0..180) |

`gcm_iv(a,b,seq)` = `[a, b, 0, 0, seq as u64 LE (8 bytes)]`.

Receiver processing:
1. Require length 197, magic/version/type; `client_nonce` equals this receiver's current
   `client_nonce`; else reject.
2. Derive session key from PSK + `client_nonce || device_nonce`.
3. Verify the GCM tag over AAD bytes 0..180. Then verify `sig_dev` over the transcript using
   `dev_pub` (valid P-256 point) and this receiver's `mac_pub`.
4. Pinning:
   - If `device_pub` file exists: require exact match (constant-time); otherwise drop, increment
     `rejectedPackets`, log `rejected: unknown device <fp> (pinned <fp>)` once per burst. Never
     replace an established session with another device.
   - If absent: write `dev_pub` to `device_pub` (0600) and log `paired with device <fp>`.
5. Duplicate ACK guard for the same `device_nonce`: require strictly newer ACK `seq`; otherwise
   ignore. A new `device_nonce` means a device reboot/new session: install new session key, reset
   `lastAudioSeq`, end any active talk, reset jitter (same behavior as v2). Keep the pinned device
   key check on every session.
6. Log `device connected`/`session authenticated` and battery state as in v2.

### 3. AUDIO (device → Mac), 988 bytes — unchanged from v2

Header 12 || AES-256-GCM ciphertext 960 (10 ms 48 kHz mono s16le) || tag 16; key = v3 session key;
IV = `gcm_iv('A','U', seq)`; AAD = header. The device only sends audio to the address of the
authenticated peer; the receiver only decrypts with a session key installed by a pinned-device ACK
as above.

## Pairing reset

If the computer key changes (new machine/key file) the device rejects it. Re-pair by erasing the
device's NVS partition (e.g. `esptool.py --chip esp32s3 --port <port> erase_region 0x9000 0x6000`)
and reflashing/rebooting; delete `device_pub` on the Mac to pair anew. Document in README.

## Tests required (host, temporary secrets dir)

- Paired device ACK with correct key → session authenticated, audio accepted, `device_pub` pinned.
- ACK signed by a different device key while a pinned key exists → rejected, no session change.
- ACK with bad GCM tag / wrong client_nonce / wrong length → rejected.
- SUBSCRIBE with bad PSK HMAC or bad signature → device-side reject (firmware/host test).
- Fire-and-replay of old ACK seq → ignored.
- Receiver logs fingerprints for pairing diagnostics.
