// Flow Mic v4 device identity, ECDSA P-256 and ECDH helpers.
// See identity.h and docs/protocol-v4.md for the wire formats and NVS layout.

#include "identity.h"

#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/entropy.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

static const char *TAG = "identity";

#define NVS_NS             "flowmic"
#define NVS_KEY_DEV_PRIV   "dev_priv"
#define NVS_KEY_MAC_PUB    "mac_pub"
#define NVS_KEY_MAC_PAIRED "mac_paired"

#define PRIV_LEN IDENTITY_PRIV_LEN
#define PUB_LEN  IDENTITY_PUB_LEN
#define SIG_LEN  IDENTITY_SIG_LEN
#define HASH_LEN 32
// Max DER length after the 1-byte length prefix in the 72-byte sig field.
#define MAX_DER_LEN (SIG_LEN - 1)

static bool s_ready;
static bool s_paired;
static uint8_t s_dev_pub[PUB_LEN];
static uint8_t s_mac_pub[PUB_LEN];
static portMUX_TYPE s_pin_mux = portMUX_INITIALIZER_UNLOCKED;
static mbedtls_ecp_group s_grp;
static mbedtls_mpi s_half_n;
static mbedtls_ecdsa_context s_dev_key;

// Crypto-quality RNG for mbedtls (used for key generation, blinding, and ECDSA nonces).
static int identity_rng(void *p_rng, unsigned char *output, size_t output_size)
{
    (void)p_rng;
    if (output == NULL || output_size == 0) {
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    esp_fill_random(output, output_size);
    return 0;
}

static bool all_zero(const uint8_t *buf, size_t len)
{
    uint8_t acc = 0;
    for (size_t i = 0; i < len; i++) {
        acc |= buf[i];
    }
    return acc == 0;
}

static bool sha256(const uint8_t *msg, size_t len, uint8_t out[HASH_LEN])
{
    static const uint8_t empty = 0;
    if (msg == NULL) {
        if (len != 0) {
            return false;
        }
        msg = &empty;
    }
    return mbedtls_sha256(msg, len, out, 0) == 0;
}

// Import a 65-byte uncompressed point and verify it is a valid on-curve public key.
static bool point_read(const mbedtls_ecp_group *grp, const uint8_t pub[PUB_LEN],
                       mbedtls_ecp_point *Q)
{
    if (pub == NULL || pub[0] != 0x04) {
        return false;
    }
    if (mbedtls_ecp_point_read_binary(grp, Q, pub, PUB_LEN) != 0) {
        return false;
    }
    return mbedtls_ecp_check_pubkey(grp, Q) == 0;
}

// Strict DER parse of ECDSA-Sig-Value into r and s. Accepts only canonical short-form DER
// (lengths here are always < 128): SEQUENCE { INTEGER r, INTEGER s } with minimal positive
// integers. Rejects trailing bytes and non-canonical encodings.
static bool der_parse(const uint8_t *der, size_t len, mbedtls_mpi *r, mbedtls_mpi *s)
{
    if (der == NULL || len < 8 || len > 72) {
        return false;
    }
    if (der[0] != 0x30 || der[1] != (uint8_t)(len - 2)) {
        return false;
    }
    size_t pos = 2;
    mbedtls_mpi *vals[2] = {r, s};
    for (size_t k = 0; k < 2; k++) {
        if (pos + 2 > len || der[pos] != 0x02) {
            return false;
        }
        const size_t ilen = der[pos + 1];
        pos += 2;
        if (ilen == 0 || ilen > 33 || pos + ilen > len) {
            return false;
        }
        const uint8_t *v = der + pos;
        if ((v[0] & 0x80) != 0) {
            return false;  // negative INTEGER
        }
        if (ilen == 33 && v[0] != 0x00) {
            return false;  // does not fit a P-256 component
        }
        if (ilen > 1 && v[0] == 0x00 && (v[1] & 0x80) == 0) {
            return false;  // non-minimal leading zero
        }
        if (mbedtls_mpi_read_binary(vals[k], v, ilen) != 0) {
            return false;
        }
        pos += ilen;
    }
    return pos == len;
}

// DER-encode one positive INTEGER from an MPI (< 2^256). Returns bytes written or 0 on error.
static size_t der_encode_int(const mbedtls_mpi *x, uint8_t out[35])
{
    uint8_t raw[32];
    if (mbedtls_mpi_write_binary(x, raw, sizeof(raw)) != 0) {
        return 0;
    }
    size_t start = 0;
    while (start < sizeof(raw) && raw[start] == 0) {
        start++;
    }
    if (start == sizeof(raw)) {
        return 0;  // zero is never a valid ECDSA component
    }
    const size_t vlen = sizeof(raw) - start;
    const bool pad = (raw[start] & 0x80) != 0;
    out[0] = 0x02;
    out[1] = (uint8_t)(vlen + (pad ? 1 : 0));
    size_t pos = 2;
    if (pad) {
        out[pos++] = 0x00;
    }
    memcpy(out + pos, raw + start, vlen);
    return pos + vlen;
}

// DER-encode SEQUENCE { INTEGER r, INTEGER s }.
static bool der_encode(const mbedtls_mpi *r, const mbedtls_mpi *s, uint8_t *der, size_t cap,
                       size_t *der_len)
{
    uint8_t ibuf[2][35];
    const size_t rlen = der_encode_int(r, ibuf[0]);
    const size_t slen = der_encode_int(s, ibuf[1]);
    if (rlen == 0 || slen == 0) {
        return false;
    }
    const size_t content = rlen + slen;
    if (content > 127 || content + 2 > cap) {
        return false;
    }
    der[0] = 0x30;
    der[1] = (uint8_t)content;
    memcpy(der + 2, ibuf[0], rlen);
    memcpy(der + 2 + rlen, ibuf[1], slen);
    *der_len = content + 2;
    return true;
}

bool identity_init(void)
{
    if (s_ready) {
        return true;
    }

    mbedtls_ecp_keypair kp;
    mbedtls_ecp_keypair_init(&kp);
    mbedtls_ecp_group_init(&s_grp);
    mbedtls_mpi_init(&s_half_n);
    mbedtls_ecdsa_init(&s_dev_key);

    bool ok = false;
    nvs_handle_t nvs = 0;
    bool nvs_opened = false;
    uint8_t priv[PRIV_LEN];
    memset(priv, 0, sizeof(priv));
    uint8_t dev_pub[PUB_LEN];
    uint8_t mac_pub[PUB_LEN];
    bool paired = false;

    if (mbedtls_ecp_group_load(&s_grp, MBEDTLS_ECP_DP_SECP256R1) != 0) {
        ESP_LOGE(TAG, "secp256r1 group load failed");
        goto cleanup;
    }
    if (mbedtls_mpi_copy(&s_half_n, &s_grp.N) != 0 || mbedtls_mpi_shift_r(&s_half_n, 1) != 0) {
        ESP_LOGE(TAG, "curve order init failed");
        goto cleanup;
    }

    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs open failed: %s", esp_err_to_name(err));
        goto cleanup;
    }
    nvs_opened = true;

    // Device identity: reuse a valid persisted scalar, else generate and persist a fresh one.
    size_t priv_len = sizeof(priv);
    err = nvs_get_blob(nvs, NVS_KEY_DEV_PRIV, priv, &priv_len);
    bool have_key = false;
    if (err == ESP_OK && priv_len == PRIV_LEN && !all_zero(priv, PRIV_LEN) &&
        mbedtls_ecp_read_key(MBEDTLS_ECP_DP_SECP256R1, &kp, priv, PRIV_LEN) == 0 &&
        mbedtls_ecp_keypair_calc_public(&kp, identity_rng, NULL) == 0) {
        have_key = true;
    }
    if (!have_key) {
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGI(TAG, "generating device key");
        } else if (err != ESP_OK) {
            ESP_LOGW(TAG, "device key load error: %s", esp_err_to_name(err));
        } else {
            ESP_LOGW(TAG, "device key invalid, regenerating");
        }
        mbedtls_ecp_keypair_free(&kp);
        mbedtls_ecp_keypair_init(&kp);
        if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, &kp, identity_rng, NULL) != 0) {
            ESP_LOGE(TAG, "device key generation failed");
            goto cleanup;
        }
        size_t olen = 0;
        if (mbedtls_ecp_write_key_ext(&kp, &olen, priv, sizeof(priv)) != 0 || olen != PRIV_LEN) {
            ESP_LOGE(TAG, "device key export failed");
            goto cleanup;
        }
        err = nvs_set_blob(nvs, NVS_KEY_DEV_PRIV, priv, PRIV_LEN);
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "device key persist failed: %s", esp_err_to_name(err));
            goto cleanup;
        }
    }

    size_t pub_len = 0;
    if (mbedtls_ecp_write_public_key(&kp, MBEDTLS_ECP_PF_UNCOMPRESSED, &pub_len, dev_pub,
                                     sizeof(dev_pub)) != 0 ||
        pub_len != PUB_LEN) {
        ESP_LOGE(TAG, "device pubkey export failed");
        goto cleanup;
    }
    {
        mbedtls_ecp_point Q;
        mbedtls_ecp_point_init(&Q);
        const bool valid = point_read(&s_grp, dev_pub, &Q);
        mbedtls_ecp_point_free(&Q);
        if (!valid) {
            ESP_LOGE(TAG, "device pubkey validation failed");
            goto cleanup;
        }
    }
    if (mbedtls_ecdsa_from_keypair(&s_dev_key, &kp) != 0) {
        ESP_LOGE(TAG, "signing context init failed");
        goto cleanup;
    }

    // Pinned computer identity; only trusted when mac_paired == 1 and the key is on-curve.
    uint8_t paired_flag = 0;
    err = nvs_get_u8(nvs, NVS_KEY_MAC_PAIRED, &paired_flag);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "mac_paired read error: %s", esp_err_to_name(err));
    }
    if (err == ESP_OK && paired_flag == 1) {
        size_t mac_len = sizeof(mac_pub);
        const esp_err_t perr = nvs_get_blob(nvs, NVS_KEY_MAC_PUB, mac_pub, &mac_len);
        if (perr == ESP_OK && mac_len == PUB_LEN) {
            mbedtls_ecp_point Q;
            mbedtls_ecp_point_init(&Q);
            paired = point_read(&s_grp, mac_pub, &Q);
            mbedtls_ecp_point_free(&Q);
        }
        if (!paired) {
            ESP_LOGW(TAG, "pinned computer key invalid, treating as unpaired");
        }
    } else if (err == ESP_OK && paired_flag != 0) {
        ESP_LOGW(TAG, "unexpected mac_paired=%u, treating as unpaired", (unsigned)paired_flag);
    }

    memcpy(s_dev_pub, dev_pub, PUB_LEN);
    s_paired = paired;
    if (paired) {
        memcpy(s_mac_pub, mac_pub, PUB_LEN);
    }
    s_ready = true;
    ok = true;

    char fp[IDENTITY_FP_LEN];
    identity_fingerprint(s_dev_pub, fp);
    ESP_LOGI(TAG, "device %s paired=%d", fp, s_paired ? 1 : 0);

cleanup:
    mbedtls_platform_zeroize(priv, sizeof(priv));
    mbedtls_ecp_keypair_free(&kp);
    if (nvs_opened) {
        nvs_close(nvs);
    }
    if (!ok) {
        mbedtls_ecdsa_free(&s_dev_key);
        mbedtls_ecp_group_free(&s_grp);
        mbedtls_mpi_free(&s_half_n);
        s_paired = false;
        memset(s_dev_pub, 0, sizeof(s_dev_pub));
        memset(s_mac_pub, 0, sizeof(s_mac_pub));
    }
    return ok;
}

const uint8_t *identity_device_pub(void)
{
    return s_ready ? s_dev_pub : NULL;
}

bool identity_is_paired(void)
{
    taskENTER_CRITICAL(&s_pin_mux);
    const bool paired = s_ready && s_paired;
    taskEXIT_CRITICAL(&s_pin_mux);
    return paired;
}

bool identity_mac_pub(uint8_t out[PUB_LEN])
{
    if (out == NULL) {
        return false;
    }
    taskENTER_CRITICAL(&s_pin_mux);
    const bool paired = s_ready && s_paired;
    if (paired) {
        memcpy(out, s_mac_pub, PUB_LEN);
    }
    taskEXIT_CRITICAL(&s_pin_mux);
    return paired;
}

bool identity_mac_matches(const uint8_t mac_pub[PUB_LEN])
{
    if (mac_pub == NULL) {
        return false;
    }
    taskENTER_CRITICAL(&s_pin_mux);
    const bool paired = s_ready && s_paired;
    const bool match = paired && mbedtls_ct_memcmp(s_mac_pub, mac_pub, PUB_LEN) == 0;
    taskEXIT_CRITICAL(&s_pin_mux);
    return match;
}

bool identity_pair_mac(const uint8_t mac_pub[PUB_LEN])
{
    if (!s_ready || mac_pub == NULL) {
        return false;
    }
    mbedtls_ecp_point Q;
    mbedtls_ecp_point_init(&Q);
    const bool valid = point_read(&s_grp, mac_pub, &Q);
    mbedtls_ecp_point_free(&Q);
    if (!valid) {
        ESP_LOGW(TAG, "pair rejected: invalid computer pubkey");
        return false;
    }
    taskENTER_CRITICAL(&s_pin_mux);
    const bool already_pinned = s_paired && mbedtls_ct_memcmp(s_mac_pub, mac_pub, PUB_LEN) == 0;
    taskEXIT_CRITICAL(&s_pin_mux);
    if (already_pinned) {
        return true;
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &nvs);
    if (err == ESP_OK) {
        err = nvs_set_blob(nvs, NVS_KEY_MAC_PUB, mac_pub, PUB_LEN);
        if (err == ESP_OK) {
            err = nvs_set_u8(nvs, NVS_KEY_MAC_PAIRED, 1);
        }
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "pair persist failed: %s", esp_err_to_name(err));
        return false;
    }
    taskENTER_CRITICAL(&s_pin_mux);
    memcpy(s_mac_pub, mac_pub, PUB_LEN);
    s_paired = true;
    taskEXIT_CRITICAL(&s_pin_mux);

    char fp[IDENTITY_FP_LEN];
    identity_fingerprint(mac_pub, fp);
    ESP_LOGI(TAG, "paired with computer %s", fp);
    return true;
}

bool identity_ecdh_keygen(uint8_t priv[PRIV_LEN], uint8_t pub[PUB_LEN])
{
    if (!s_ready || priv == NULL || pub == NULL) {
        return false;
    }
    mbedtls_ecp_keypair kp;
    mbedtls_ecp_keypair_init(&kp);
    bool ok = false;
    uint8_t raw[PRIV_LEN];
    memset(raw, 0, sizeof(raw));
    if (mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, &kp, identity_rng, NULL) != 0) {
        ESP_LOGE(TAG, "ephemeral key generation failed");
        goto cleanup;
    }
    size_t olen = 0;
    size_t plen = 0;
    if (mbedtls_ecp_write_key_ext(&kp, &olen, raw, sizeof(raw)) != 0 || olen != PRIV_LEN ||
        mbedtls_ecp_write_public_key(&kp, MBEDTLS_ECP_PF_UNCOMPRESSED, &plen, pub, PUB_LEN) != 0 ||
        plen != PUB_LEN) {
        ESP_LOGE(TAG, "ephemeral key export failed");
        goto cleanup;
    }
    {
        mbedtls_ecp_point Q;
        mbedtls_ecp_point_init(&Q);
        const bool valid = point_read(&s_grp, pub, &Q);
        mbedtls_ecp_point_free(&Q);
        if (!valid) {
            goto cleanup;
        }
    }
    memcpy(priv, raw, PRIV_LEN);
    ok = true;

cleanup:
    mbedtls_platform_zeroize(raw, sizeof(raw));
    mbedtls_ecp_keypair_free(&kp);
    return ok;
}

bool identity_ecdh_shared(const uint8_t priv[PRIV_LEN], const uint8_t peer_pub[PUB_LEN],
                          uint8_t out[32])
{
    if (!s_ready || priv == NULL || peer_pub == NULL || out == NULL) {
        return false;
    }
    mbedtls_ecp_point Q;
    mbedtls_mpi d, z;
    mbedtls_ecp_point_init(&Q);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&z);
    bool ok = false;
    if (!point_read(&s_grp, peer_pub, &Q)) {
        goto cleanup;
    }
    if (mbedtls_mpi_read_binary(&d, priv, PRIV_LEN) != 0 ||
        mbedtls_ecp_check_privkey(&s_grp, &d) != 0 ||
        mbedtls_ecdh_compute_shared(&s_grp, &z, &Q, &d, identity_rng, NULL) != 0) {
        goto cleanup;
    }
    if (mbedtls_mpi_write_binary(&z, out, 32) != 0) {
        goto cleanup;
    }
    ok = true;

cleanup:
    mbedtls_mpi_free(&z);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_point_free(&Q);
    return ok;
}

bool identity_sign(const uint8_t *msg, size_t len, uint8_t sig[SIG_LEN])
{
    if (!s_ready || sig == NULL) {
        return false;
    }
    uint8_t hash[HASH_LEN];
    if (!sha256(msg, len, hash)) {
        return false;
    }

    unsigned char der[MBEDTLS_ECDSA_MAX_LEN];
    size_t der_len = 0;
    const int rc = mbedtls_ecdsa_write_signature(&s_dev_key, MBEDTLS_MD_SHA256, hash, sizeof(hash),
                                                 der, sizeof(der), &der_len, identity_rng, NULL);
    if (rc != 0) {
        ESP_LOGW(TAG, "sign failed: -0x%04x", (unsigned)-rc);
        return false;
    }

    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    bool ok = false;
    if (der_parse(der, der_len, &r, &s)) {
        bool norm_ok = true;
        // Low-S normalization: s <= n/2 cannot need a leading 0x00, so DER <= 71 bytes.
        if (mbedtls_mpi_cmp_mpi(&s, &s_half_n) > 0) {
            mbedtls_mpi low_s;
            mbedtls_mpi_init(&low_s);
            norm_ok = mbedtls_mpi_sub_mpi(&low_s, &s_grp.N, &s) == 0 &&
                      mbedtls_mpi_copy(&s, &low_s) == 0;
            mbedtls_mpi_free(&low_s);
        }
        uint8_t out_der[MAX_DER_LEN];
        size_t out_len = 0;
        if (norm_ok && der_encode(&r, &s, out_der, sizeof(out_der), &out_len) &&
            out_len >= 1 && out_len <= MAX_DER_LEN) {
            memset(sig, 0, SIG_LEN);
            sig[0] = (uint8_t)out_len;
            memcpy(sig + 1, out_der, out_len);
            ok = true;
        }
    }
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    if (!ok) {
        ESP_LOGW(TAG, "signature encode failed");
    }
    return ok;
}

bool identity_verify(const uint8_t pub[PUB_LEN], const uint8_t *msg, size_t len,
                     const uint8_t sig[SIG_LEN])
{
    if (pub == NULL || sig == NULL) {
        return false;
    }
    const size_t der_len = sig[0];
    if (der_len < 1 || der_len > MAX_DER_LEN) {
        return false;
    }
    for (size_t i = 1 + der_len; i < SIG_LEN; i++) {
        if (sig[i] != 0) {
            return false;  // padding must be zero
        }
    }

    uint8_t hash[HASH_LEN];
    if (!sha256(msg, len, hash)) {
        return false;
    }

    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    mbedtls_ecp_point Q;
    mbedtls_ecp_point_init(&Q);
    mbedtls_ecp_group local_grp;
    bool local_loaded = false;
    mbedtls_ecp_group *grp = &s_grp;
    bool ok = false;

    if (!der_parse(sig + 1, der_len, &r, &s)) {
        goto cleanup;
    }
    if (!s_ready) {
        mbedtls_ecp_group_init(&local_grp);
        if (mbedtls_ecp_group_load(&local_grp, MBEDTLS_ECP_DP_SECP256R1) != 0) {
            mbedtls_ecp_group_free(&local_grp);
            goto cleanup;
        }
        local_loaded = true;
        grp = &local_grp;
    }
    if (point_read(grp, pub, &Q) &&
        mbedtls_ecdsa_verify(grp, hash, sizeof(hash), &Q, &r, &s) == 0) {
        ok = true;
    }

cleanup:
    mbedtls_ecp_point_free(&Q);
    if (local_loaded) {
        mbedtls_ecp_group_free(&local_grp);
    }
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    return ok;
}

bool identity_verify_mac(const uint8_t mac_pub[PUB_LEN], const uint8_t *msg, size_t len,
                         const uint8_t sig[SIG_LEN])
{
    return identity_verify(mac_pub, msg, len, sig);
}

void identity_fingerprint(const uint8_t pub[PUB_LEN], char out[IDENTITY_FP_LEN])
{
    if (out == NULL) {
        return;
    }
    if (pub == NULL) {
        out[0] = '\0';
        return;
    }
    uint8_t hash[HASH_LEN];
    if (mbedtls_sha256(pub, PUB_LEN, hash, 0) != 0) {
        out[0] = '\0';
        return;
    }
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 8; i++) {
        out[i * 2] = hex[hash[i] >> 4];
        out[i * 2 + 1] = hex[hash[i] & 0x0f];
    }
    out[16] = '\0';
}
