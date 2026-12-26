// Flow Mic v4 device identity, ECDSA P-256 and ECDH helpers (see docs/protocol-v4.md).
//
// Wire formats:
//   pub: 65 bytes 0x04 || X(32) || Y(32) (uncompressed P-256 point).
//   sig: 72 bytes; sig[0] = L (1..71), sig[1..L] = strict ASN.1 DER ECDSA-SHA256 signature,
//        remaining bytes zero. identity_sign() normalizes s to low-S so the DER always fits
//        after the length byte (a raw DER signature may be 72 bytes, one too many).
//   fp:  16 lowercase hex chars = hex(SHA256(pub)[0..8]).
//
// NVS namespace "flowmic":
//   "dev_priv"   32-byte big-endian private scalar (generated + persisted on first boot)
//   "mac_pub"    65-byte pinned computer public key
//   "mac_paired" u8 == 1 when a computer is pinned; absent/0 = unpaired
//
// Call identity_init() once after nvs_flash_init(). Signing/verify/ECDH use shared mbedtls
// contexts from the net task; pin updates from the USB provisioning task are synchronized.
// Do not free the returned pointers.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IDENTITY_PUB_LEN  65
#define IDENTITY_PRIV_LEN 32
#define IDENTITY_SIG_LEN  72
#define IDENTITY_FP_LEN   17  // 16 hex chars + NUL

// Load/generate the device key, derive and validate the device pubkey, and load the pinned
// computer key. Logs `identity: device <fp> paired=<0/1>` (never key bytes). Returns false on
// a fatal NVS/mbedtls failure; safe to call again after success.
bool identity_init(void);

// 65-byte device public key, valid for the process lifetime; NULL if identity_init() failed.
const uint8_t *identity_device_pub(void);

// true iff a computer pubkey is pinned and loaded.
bool identity_is_paired(void);

// Copy the pinned computer pubkey into `out`; false if unpaired or `out` is NULL.
bool identity_mac_pub(uint8_t out[IDENTITY_PUB_LEN]);

// Constant-time compare of `mac_pub` against the pinned computer key; false if unpaired.
bool identity_mac_matches(const uint8_t mac_pub[IDENTITY_PUB_LEN]);

// Validate `mac_pub` is a point on P-256, persist "mac_pub" + "mac_paired"=1 (with commit),
// update RAM, and log `paired with computer <fp>`. Replaces any previously pinned key: only
// called from the trusted physical USB console (FLOWMIC_PAIR), so another computer with the
// device in hand can pair it without exposing the old computer's private data. False on
// invalid key or persist failure (RAM is left unchanged).
bool identity_pair_mac(const uint8_t mac_pub[IDENTITY_PUB_LEN]);

// ECDSA-SHA256 sign `msg`, writing the 72-byte length-prefixed low-S DER field into `sig`.
// Requires a successful identity_init(). False on error.
bool identity_sign(const uint8_t *msg, size_t len, uint8_t sig[IDENTITY_SIG_LEN]);

// Validate `pub` is on P-256, parse the strict length-prefixed DER field `sig`, and verify
// ECDSA-SHA256 over `msg`. Works before identity_init() too (loads a local group if needed).
bool identity_verify(const uint8_t pub[IDENTITY_PUB_LEN], const uint8_t *msg, size_t len,
                     const uint8_t sig[IDENTITY_SIG_LEN]);

// Convenience wrapper: verify `sig` over `msg` using the supplied computer pubkey `mac_pub`.
// Does not check the pin; use identity_mac_matches() for that.
bool identity_verify_mac(const uint8_t mac_pub[IDENTITY_PUB_LEN], const uint8_t *msg, size_t len,
                         const uint8_t sig[IDENTITY_SIG_LEN]);

// Generate an ephemeral P-256 keypair in RAM (not persisted): 32-byte big-endian private
// scalar and 65-byte uncompressed public point. Requires identity_init(). For per-session
// ECDH so the device holds no computer secret and captured sessions cannot be decrypted
// from long-term keys later.
bool identity_ecdh_keygen(uint8_t priv[IDENTITY_PRIV_LEN], uint8_t pub[IDENTITY_PUB_LEN]);

// Compute the 32-byte P-256 ECDH shared secret (x-coordinate) from our ephemeral private
// scalar and a peer ephemeral public point. Validates the peer point. Requires identity_init().
bool identity_ecdh_shared(const uint8_t priv[IDENTITY_PRIV_LEN],
                          const uint8_t peer_pub[IDENTITY_PUB_LEN],
                          uint8_t out[32]);

// Write NUL-terminated hex(SHA256(pub)[0..8]) (lowercase) into `out` (17 bytes). Writes an
// empty string if `pub` is NULL or hashing fails.
void identity_fingerprint(const uint8_t pub[IDENTITY_PUB_LEN], char out[IDENTITY_FP_LEN]);
