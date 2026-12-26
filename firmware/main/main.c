// esp-mic: push-to-talk wireless microphone for a Mac.
// Board: Waveshare ESP32-S3-Touch-LCD-1.54.
//
// While +/KEY or BOOT/- is held, the two-mic ES7210 array is mixed to mono
// 48 kHz s16le and streamed over UDP to the Mac that most recently sent a
// SUBSCRIBE packet. The Mac finds the device as espmic.local (mDNS) and
// initiates the flow, so the Mac's "block all incoming" firewall still
// admits the replies.

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "es7210_adc.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_event.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/constant_time.h"
#include "mbedtls/gcm.h"
#include "mbedtls/md.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "wifi_secrets.h"  // WIFI_SSID / WIFI_PASS / ESPMIC_PSK, outside the repo

static const char *TAG = "espmic";

// ---- Board pins ----
// Defaults match the Waveshare ESP32-S3-Touch-LCD-1.54; change them with
// `idf.py menuconfig` -> "ESP-Mic board configuration" (main/Kconfig.projbuild).
#define PIN_POWER_LATCH ((gpio_num_t)CONFIG_ESPMIC_PIN_POWER_LATCH)  // high keeps battery power on
#define PIN_BAT_ADC     ((gpio_num_t)CONFIG_ESPMIC_PIN_BAT_ADC)      // battery voltage / 3
#define PIN_CHARGING    ((gpio_num_t)CONFIG_ESPMIC_PIN_CHARGING)     // low while charging
#define PIN_BTN_PWR     ((gpio_num_t)CONFIG_ESPMIC_PIN_BTN_PWR)
#define PIN_BTN_KEY     ((gpio_num_t)CONFIG_ESPMIC_PIN_BTN_KEY)
#define PIN_BTN_BOOT    ((gpio_num_t)CONFIG_ESPMIC_PIN_BTN_BOOT)
#define PIN_I2C_SDA     ((gpio_num_t)CONFIG_ESPMIC_PIN_I2C_SDA)
#define PIN_I2C_SCL     ((gpio_num_t)CONFIG_ESPMIC_PIN_I2C_SCL)
#define PIN_I2S_MCLK    ((gpio_num_t)CONFIG_ESPMIC_PIN_I2S_MCLK)
#define PIN_I2S_BCLK    ((gpio_num_t)CONFIG_ESPMIC_PIN_I2S_BCLK)
#define PIN_I2S_WS      ((gpio_num_t)CONFIG_ESPMIC_PIN_I2S_WS)
#define PIN_I2S_DIN     ((gpio_num_t)CONFIG_ESPMIC_PIN_I2S_DIN)
#define PIN_SPK_PA      ((gpio_num_t)CONFIG_ESPMIC_PIN_SPK_PA)
#define PIN_LCD_CS      ((gpio_num_t)CONFIG_ESPMIC_PIN_LCD_CS)
#define PIN_LCD_MOSI    ((gpio_num_t)CONFIG_ESPMIC_PIN_LCD_MOSI)
#define PIN_LCD_CLK     ((gpio_num_t)CONFIG_ESPMIC_PIN_LCD_CLK)
#define PIN_LCD_DC      ((gpio_num_t)CONFIG_ESPMIC_PIN_LCD_DC)
#define PIN_LCD_RST     ((gpio_num_t)CONFIG_ESPMIC_PIN_LCD_RST)
#define PIN_LCD_BL      ((gpio_num_t)CONFIG_ESPMIC_PIN_LCD_BL)
#define BAT_ADC_CHANNEL ((adc_channel_t)CONFIG_ESPMIC_BAT_ADC_CHANNEL)

// ---- Audio / protocol ----
#define SAMPLE_RATE      48000
#define FRAME_SAMPLES    480  // 10 ms
#define MIC_GAIN_DB      30.0f
#define UDP_PORT         47800
#define PEER_TIMEOUT_US  (4 * 1000 * 1000LL)
// Button gestures (mirrors Wispr Flow's Fn semantics):
//   hold          -> talk while held
//   double-click  -> hands-free: stream until the next click
#define TAP_MAX_US       (350 * 1000LL)       // a press shorter than this counts as a click
#define CLICK_GAP_US     (250 * 1000LL)       // second click must start within this after release
#define HANDSFREE_MAX_US (10 * 60 * 1000000LL) // safety stop for a forgotten hands-free session
#define PWR_HOLD_OFF_US  (3 * 1000 * 1000LL)

// Wire protocol v2 (shared secret = ESPMIC_PSK, 32 bytes):
//   SUBSCRIBE (Mac -> device)  12-byte header || client_nonce(16) || HMAC-SHA256(32)
//     HMAC key PSK, message "ESPMSUB" || header || client_nonce.
//   ACK (device -> Mac)        12-byte header || device_nonce(16) || AES-GCM tag(16)
//   AUDIO (device -> Mac)      12-byte header || AES-GCM ciphertext(960) || tag(16)
//   session key = HKDF-SHA256(ikm=PSK, salt=client_nonce||device_nonce, info="espmic v2 session")
//   GCM IV = ('A','C') or ('A','U') || 2 zero bytes || uint64 LE seq; header is the AAD.
//   ACK plaintext is empty (device_nonce is in the AAD alongside the header).
#define PROTO_VERSION    2
#define PSK_LEN          32
#define CLIENT_NONCE_LEN 16
#define DEVICE_NONCE_LEN 16
#define SUB_HMAC_LEN     32
#define GCM_TAG_LEN      16
#define AUDIO_PLAIN_LEN  (FRAME_SAMPLES * (int)sizeof(int16_t))

enum { PKT_SUBSCRIBE = 1, PKT_ACK = 2, PKT_AUDIO = 3 };
enum { FLAG_START = 1 << 0, FLAG_END = 1 << 1, FLAG_CHARGING = 1 << 2, FLAG_HANDSFREE = 1 << 3 };

typedef struct __attribute__((packed)) {
    char magic[4];    // "EMIC"
    uint8_t version;  // PROTO_VERSION
    uint8_t type;     // PKT_*
    uint8_t flags;    // FLAG_*
    uint8_t battery;  // percent, 255 = unknown
    uint32_t seq;     // little endian, per packet type stream
} pkt_hdr_t;

#define SUBSCRIBE_PACKET_LEN (sizeof(pkt_hdr_t) + CLIENT_NONCE_LEN + SUB_HMAC_LEN)
#define ACK_PACKET_LEN       (sizeof(pkt_hdr_t) + DEVICE_NONCE_LEN + GCM_TAG_LEN)
#define AUDIO_PACKET_LEN     (sizeof(pkt_hdr_t) + AUDIO_PLAIN_LEN + GCM_TAG_LEN)

static uint8_t s_psk[PSK_LEN];
static uint8_t s_device_nonce[DEVICE_NONCE_LEN];  // fresh per boot; makes session keys unique
static uint8_t s_session_key[PSK_LEN];            // guarded by s_peer_lock
static bool s_session_valid;                      // guarded by s_peer_lock
static atomic_uint s_session_gen;                 // bumped whenever the session key changes
// One lock serializes hardware AES use between net_task (ACKs) and audio_task (frames);
// each stream keeps its own context so setkey for one never clobbers the other's key.
static SemaphoreHandle_t s_gcm_lock;
static mbedtls_gcm_context s_gcm_ack;
static mbedtls_gcm_context s_gcm_audio;

#define LCD_W  240
#define LCD_H  240
#define BAND_H 20

// RGB565
#define C_AMBER  0xFC00
#define C_BLACK  0x0000

// ---- CRT scope UI ----
#define SCOPE_SAMPLES 2048          // 43 ms of audio per frame
#define WAVE_X0   16
#define WAVE_W    208
#define WAVE_YC   95                // scope centre line
#define WAVE_HALF 56                // vertical half-range of the trace

static int16_t s_ring[SCOPE_SAMPLES * 2];  // recent mono samples (audio task writes)
static atomic_uint s_ring_w;
static uint8_t *s_lum;      // current frame intensity (HUD + grid)
static uint8_t *s_persist;  // phosphor trail of the waveform, decays every frame
static uint16_t s_pal[2][64];  // [0] green standby, [1] red mic-open, panel byte order
static int16_t s_scope[SCOPE_SAMPLES];

static atomic_bool s_wifi_up;
static atomic_bool s_talking;
static atomic_bool s_ptt;
static atomic_bool s_handsfree;
static atomic_int s_battery = 255;
static atomic_bool s_charging;

static SemaphoreHandle_t s_peer_lock;
static struct sockaddr_in s_peer;
static int64_t s_peer_seen_us;
static int s_sock = -1;

static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_lcd_done;
static uint16_t *s_band;

static esp_codec_dev_handle_t s_mic;

// ---------------------------------------------------------------- display

static bool lcd_trans_done(esp_lcd_panel_io_handle_t io, esp_lcd_panel_io_event_data_t *ev, void *ctx) {
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_lcd_done, &woken);
    return woken == pdTRUE;
}

// Fill [x0,x1) x [y0,y1); empty rects are a no-op (draw_bitmap rejects them).
// Waits for the previous transfer before touching the band buffer.
static void lcd_rect(int x0, int y0, int x1, int y1, uint16_t color) {
    if (x1 <= x0 || y1 <= y0) return;
    const uint16_t c = (uint16_t)((color >> 8) | (color << 8));  // panel wants big-endian
    const int w = x1 - x0;
    for (int y = y0; y < y1; y += BAND_H) {
        const int h = (y1 - y) < BAND_H ? (y1 - y) : BAND_H;
        xSemaphoreTake(s_lcd_done, portMAX_DELAY);
        for (int i = 0; i < w * h; i++) s_band[i] = c;
        const esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, x0, y, x1, y + h, s_band);
        if (err != ESP_OK) {  // a UI glitch must never reboot the microphone
            ESP_LOGE(TAG, "draw_bitmap: %s", esp_err_to_name(err));
            xSemaphoreGive(s_lcd_done);
            return;
        }
    }
}

static void lcd_init(void) {
    s_lcd_done = xSemaphoreCreateBinary();
    xSemaphoreGive(s_lcd_done);
    s_band = heap_caps_malloc(LCD_W * BAND_H * sizeof(uint16_t), MALLOC_CAP_DMA);
    assert(s_band);

    const spi_bus_config_t bus = {
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_LCD_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_W * BAND_H * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &bus, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io;
    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = PIN_LCD_CS,
        .dc_gpio_num = PIN_LCD_DC,
        .spi_mode = 3,
        .pclk_hz = 40 * 1000 * 1000,
        .trans_queue_depth = 4,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .on_color_trans_done = lcd_trans_done,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_cfg, &io));

    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_cfg, &s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(s_panel, true));
    lcd_rect(0, 0, LCD_W, LCD_H, C_AMBER);
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));

    gpio_set_direction(PIN_LCD_BL, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_LCD_BL, 1);
}

// ---------------------------------------------------------------- audio

static void mic_init(i2c_master_bus_handle_t i2c) {
    i2s_chan_handle_t rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 240;
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, NULL, &rx));

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = PIN_I2S_MCLK,
            .bclk = PIN_I2S_BCLK,
            .ws = PIN_I2S_WS,
            .dout = I2S_GPIO_UNUSED,
            .din = PIN_I2S_DIN,
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx, &std_cfg));

    audio_codec_i2s_cfg_t i2s_cfg = {.port = I2S_NUM_0, .rx_handle = rx};
    audio_codec_i2c_cfg_t i2c_cfg = {.port = I2C_NUM_0, .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = i2c};
    es7210_codec_cfg_t es_cfg = {
        .ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg),
        .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
    };
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = es7210_codec_new(&es_cfg),
        .data_if = audio_codec_new_i2s_data(&i2s_cfg),
    };
    s_mic = esp_codec_dev_new(&dev_cfg);
    assert(s_mic);
    esp_codec_dev_sample_info_t fs = {.bits_per_sample = 16, .channel = 2, .sample_rate = SAMPLE_RATE};
    ESP_ERROR_CHECK(esp_codec_dev_open(s_mic, &fs));
    ESP_ERROR_CHECK(esp_codec_dev_set_in_gain(s_mic, MIC_GAIN_DB));
}

// A peer is live if it subscribed within PEER_TIMEOUT_US. An ongoing talk keeps
// streaming to the last peer until release, so one late SUBSCRIBE never cuts speech.
static bool peer_get(struct sockaddr_in *out, bool in_talk) {
    bool ok;
    xSemaphoreTake(s_peer_lock, portMAX_DELAY);
    ok = s_peer_seen_us && (in_talk || esp_timer_get_time() - s_peer_seen_us < PEER_TIMEOUT_US);
    if (ok) *out = s_peer;
    xSemaphoreGive(s_peer_lock);
    return ok;
}

static void hdr_fill(pkt_hdr_t *h, uint8_t type, uint8_t flags, uint32_t seq) {
    memcpy(h->magic, "EMIC", 4);
    h->version = PROTO_VERSION;
    h->type = type;
    h->flags = flags | (atomic_load(&s_charging) ? FLAG_CHARGING : 0);
    h->battery = (uint8_t)atomic_load(&s_battery);
    h->seq = seq;
}

typedef enum {
    G_IDLE,       // not streaming
    G_HOLD,       // pressed: streaming
    G_GAP,        // released: still streaming, waiting to see if a second click follows
    G_LATCH_ARM,  // second click is down: hands-free, waiting for its release
    G_LATCHED,    // hands-free: streaming until the next press
    G_STOP,       // stop click is down: end on release
} gesture_t;

typedef struct {
    gesture_t state;
    int64_t press_us, release_us, latched_us;
} gesture_ctx_t;

// Advances the button gesture machine by one 10 ms sample.
static void gesture_step(gesture_ctx_t *g, bool pressed, int64_t now) {
    switch (g->state) {
    case G_IDLE:
        if (pressed) { g->state = G_HOLD; g->press_us = now; }
        break;
    case G_HOLD:
        if (!pressed) { g->state = G_GAP; g->release_us = now; }
        break;
    case G_GAP:
        if (pressed) {
            const bool was_click = g->release_us - g->press_us < TAP_MAX_US;
            g->state = was_click ? G_LATCH_ARM : G_HOLD;  // after a long hold: just a bounce
            if (was_click) g->latched_us = now;
        } else if (now - g->release_us >= CLICK_GAP_US) {
            g->state = G_IDLE;
        }
        break;
    case G_LATCH_ARM:
        if (!pressed) g->state = G_LATCHED;
        break;
    case G_LATCHED:
        if (pressed) g->state = G_STOP;
        else if (now - g->latched_us > HANDSFREE_MAX_US) g->state = G_IDLE;
        break;
    case G_STOP:
        if (!pressed) g->state = G_IDLE;
        break;
    }
}

static bool ptt_pressed(void) {
#ifdef ESPMIC_SELFTEST
    // Bench test build: simulate holding the button 8 s out of every 12 s, starting 10 s after boot.
    const int64_t s = esp_timer_get_time() / 1000000;
    if (s >= 10 && (s - 10) % 12 < 8) return true;
#endif
    return gpio_get_level(PIN_BTN_KEY) == 0 || gpio_get_level(PIN_BTN_BOOT) == 0;
}

static void gcm_iv(uint8_t iv[12], char stream0, char stream1, uint32_t seq);

static void audio_task(void *arg) {
    static int16_t in[FRAME_SAMPLES * 2];
    static int16_t pcm[FRAME_SAMPLES];
    static uint8_t pkt[AUDIO_PACKET_LEN];
    pkt_hdr_t *hdr = (pkt_hdr_t *)pkt;
    uint32_t seq = 0;
    bool was_talking = false;
    gesture_ctx_t gesture = {.state = G_IDLE};

    uint8_t session_key[PSK_LEN];
    uint32_t key_gen = 0;  // 0 means "no session key loaded yet"; s_session_gen starts at 0
    bool session_valid = false;

    for (;;) {
        if (esp_codec_dev_read(s_mic, in, sizeof(in)) != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            pcm[i] = (int16_t)(((int32_t)in[2 * i] + in[2 * i + 1]) / 2);
        }
        {
            const uint32_t w = atomic_load_explicit(&s_ring_w, memory_order_relaxed);
            for (int i = 0; i < FRAME_SAMPLES; i++) s_ring[(w + i) & (SCOPE_SAMPLES * 2 - 1)] = pcm[i];
            atomic_store_explicit(&s_ring_w, w + FRAME_SAMPLES, memory_order_release);
        }

        const bool pressed = ptt_pressed();
        gesture_step(&gesture, pressed, esp_timer_get_time());
        const bool handsfree = gesture.state >= G_LATCH_ARM;
        const bool ptt = gesture.state != G_IDLE;
        struct sockaddr_in dst;
        const bool have_peer = peer_get(&dst, was_talking);
        const bool talking = ptt && have_peer;
        if (!have_peer && !pressed) gesture.state = G_IDLE;  // nobody listening: don't latch
        atomic_store(&s_ptt, ptt);
        atomic_store(&s_handsfree, handsfree);

        if (talking != was_talking) {
            // Power save delays the radio; keep it awake only while streaming.
            esp_wifi_set_ps(talking ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
            ESP_LOGI(TAG, "talk %s", talking ? "start" : "end");
        }
        const uint32_t gen = atomic_load_explicit(&s_session_gen, memory_order_acquire);
        if (gen != key_gen) {
            xSemaphoreTake(s_peer_lock, portMAX_DELAY);
            memcpy(session_key, s_session_key, PSK_LEN);
            session_valid = s_session_valid;
            xSemaphoreGive(s_peer_lock);
            key_gen = gen;
            if (session_valid) {
                xSemaphoreTake(s_gcm_lock, portMAX_DELAY);
                // Re-init: IDF's HW GCM computes the GHASH key H only once per context
                // (gcm_state == INIT), so a re-keyed context would otherwise reuse the old H.
                mbedtls_gcm_init(&s_gcm_audio);
                mbedtls_gcm_setkey(&s_gcm_audio, MBEDTLS_CIPHER_ID_AES, session_key, PSK_LEN * 8);
                xSemaphoreGive(s_gcm_lock);
            }
        }
        if ((talking || was_talking) && have_peer && session_valid) {
            const uint8_t flags = (talking ? (was_talking ? 0 : FLAG_START) : FLAG_END) |
                                  (handsfree ? FLAG_HANDSFREE : 0);
            hdr_fill(hdr, PKT_AUDIO, flags, seq);
            uint8_t iv[12];
            gcm_iv(iv, 'A', 'U', seq);
            xSemaphoreTake(s_gcm_lock, portMAX_DELAY);
            const int rc = mbedtls_gcm_crypt_and_tag(&s_gcm_audio, MBEDTLS_GCM_ENCRYPT, AUDIO_PLAIN_LEN,
                                                     iv, sizeof(iv), pkt, sizeof(pkt_hdr_t),
                                                     (const uint8_t *)pcm, pkt + sizeof(pkt_hdr_t),
                                                     GCM_TAG_LEN, pkt + sizeof(pkt_hdr_t) + AUDIO_PLAIN_LEN);
            xSemaphoreGive(s_gcm_lock);
            if (rc == 0) {
                if (sendto(s_sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
                    ESP_LOGW(TAG, "audio sendto failed: errno %d", errno);
                }
            } else {
                ESP_LOGW(TAG, "audio gcm failed: -0x%04x", -rc);
            }
            seq++;
        }
        was_talking = talking;
        atomic_store(&s_talking, talking);
    }
}

// ---------------------------------------------------------------- crypto

static bool psk_load(void) {
    const char *hex = ESPMIC_PSK;
    if (strlen(hex) != PSK_LEN * 2) return false;
    for (int i = 0; i < PSK_LEN; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            const char c = hex[2 * i + k];
            const int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
                        : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            v = (v << 4) | d;
        }
        s_psk[i] = (uint8_t)v;
    }
    return true;
}

static const mbedtls_md_info_t *sha256_info(void) {
    return mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
}

static void hmac_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    mbedtls_md_hmac(sha256_info(), s_psk, PSK_LEN, data, len, out);
}

// HKDF-SHA256 producing 32 bytes: extract (salt = client||device nonce, ikm = PSK),
// then one expand block T(1) = HMAC(PRK, info || 0x01).
static bool session_key_derive(const uint8_t client_nonce[CLIENT_NONCE_LEN], uint8_t out[PSK_LEN]) {
    static const char info[] = "espmic v2 session";
    uint8_t salt[CLIENT_NONCE_LEN + DEVICE_NONCE_LEN];
    memcpy(salt, client_nonce, CLIENT_NONCE_LEN);
    memcpy(salt + CLIENT_NONCE_LEN, s_device_nonce, DEVICE_NONCE_LEN);
    const mbedtls_md_info_t *md = sha256_info();
    if (!md) return false;
    uint8_t prk[32];
    int rc = mbedtls_md_hmac(md, salt, sizeof(salt), s_psk, PSK_LEN, prk);
    if (rc != 0) return false;
    uint8_t expand[sizeof(info) - 1 + 1];
    memcpy(expand, info, sizeof(info) - 1);
    expand[sizeof(info) - 1] = 0x01;
    rc = mbedtls_md_hmac(md, prk, sizeof(prk), expand, sizeof(expand), out);
    memset(prk, 0, sizeof(prk));
    return rc == 0;
}

// 12-byte GCM IV: 2-char stream prefix ('A','C' ack / 'A','U' audio), 2 zeros, uint64 LE seq.
static void gcm_iv(uint8_t iv[12], char stream0, char stream1, uint32_t seq) {
    iv[0] = (uint8_t)stream0;
    iv[1] = (uint8_t)stream1;
    iv[2] = 0;
    iv[3] = 0;
    for (int i = 0; i < 4; i++) iv[4 + i] = (uint8_t)(seq >> (8 * i));
    memset(iv + 8, 0, 4);
}

// ---------------------------------------------------------------- network

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        atomic_store(&s_wifi_up, false);
        ESP_LOGW(TAG, "wifi disconnected, reason %d", ((wifi_event_sta_disconnected_t *)data)->reason);
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&((ip_event_got_ip_t *)data)->ip_info.ip));
        atomic_store(&s_wifi_up, true);
    }
}

static void wifi_init(void) {
    esp_netif_create_default_wifi_sta();
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, WIFI_SSID, sizeof(cfg.sta.ssid));
    strlcpy((char *)cfg.sta.password, WIFI_PASS, sizeof(cfg.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_ERROR_CHECK(mdns_init());
    ESP_ERROR_CHECK(mdns_hostname_set(CONFIG_ESPMIC_MDNS_HOST));
    ESP_ERROR_CHECK(mdns_instance_name_set("Waveshare Mic"));
    ESP_ERROR_CHECK(mdns_service_add(NULL, "_espmic", "_udp", UDP_PORT, NULL, 0));
}

static void net_task(void *arg) {
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(s_sock >= 0);
    const struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(UDP_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(s_sock, (const struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        ESP_LOGE(TAG, "udp bind failed: errno %d", errno);
        vTaskDelete(NULL);
        return;
    }

    uint32_t ack_seq = 0;
    int64_t last_sub_us = 0;
    uint8_t last_client[CLIENT_NONCE_LEN];
    bool have_client = false;
    uint32_t last_sub_seq = 0;
    bool rejected_logged = false;

    for (;;) {
        uint8_t buf[128];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(s_sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
        if (n != (int)SUBSCRIBE_PACKET_LEN) continue;
        const pkt_hdr_t *in = (const pkt_hdr_t *)buf;
        if (memcmp(in->magic, "EMIC", 4) != 0 || in->version != PROTO_VERSION || in->type != PKT_SUBSCRIBE) continue;

        const uint8_t *client_nonce = buf + sizeof(pkt_hdr_t);
        const uint8_t *tag = client_nonce + CLIENT_NONCE_LEN;
        uint8_t mac_input[7 + sizeof(pkt_hdr_t) + CLIENT_NONCE_LEN];
        memcpy(mac_input, "ESPMSUB", 7);
        memcpy(mac_input + 7, buf, sizeof(pkt_hdr_t));
        memcpy(mac_input + 7 + sizeof(pkt_hdr_t), client_nonce, CLIENT_NONCE_LEN);
        uint8_t mac[32];
        hmac_sha256(mac_input, sizeof(mac_input), mac);
        if (mbedtls_ct_memcmp(mac, tag, sizeof(mac)) != 0) {
            if (!rejected_logged) {
                ESP_LOGW(TAG, "subscribe rejected: bad auth");
                rejected_logged = true;
            }
            continue;
        }
        // Replay guard: same client nonce must use a strictly newer seq.
        if (have_client && memcmp(last_client, client_nonce, CLIENT_NONCE_LEN) == 0 && in->seq <= last_sub_seq) continue;
        rejected_logged = false;

        uint8_t key[PSK_LEN];
        if (!session_key_derive(client_nonce, key)) {
            ESP_LOGW(TAG, "session key derive failed");
            continue;
        }
        const int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_peer_lock, portMAX_DELAY);
        const bool changed = s_peer.sin_addr.s_addr != from.sin_addr.s_addr || s_peer.sin_port != from.sin_port;
        s_peer = from;
        s_peer_seen_us = now;
        memcpy(s_session_key, key, PSK_LEN);
        s_session_valid = true;
        atomic_fetch_add(&s_session_gen, 1);
        xSemaphoreGive(s_peer_lock);
        memcpy(last_client, client_nonce, CLIENT_NONCE_LEN);
        last_sub_seq = in->seq;
        have_client = true;
        if (changed) ESP_LOGI(TAG, "subscriber " IPSTR ":%u (authenticated)", IP2STR((esp_ip4_addr_t *)&from.sin_addr), ntohs(from.sin_port));
        if (last_sub_us && now - last_sub_us > 2500 * 1000) {
            ESP_LOGW(TAG, "subscribe gap %lld ms", (now - last_sub_us) / 1000);
        }
        last_sub_us = now;

        // ACK: header || device_nonce || GCM tag over empty plaintext, AAD = header || device_nonce.
        uint8_t ack[ACK_PACKET_LEN];
        pkt_hdr_t *ah = (pkt_hdr_t *)ack;
        hdr_fill(ah, PKT_ACK, 0, ack_seq);
        uint8_t *dn = ack + sizeof(pkt_hdr_t);
        memcpy(dn, s_device_nonce, DEVICE_NONCE_LEN);
        uint8_t aad[sizeof(pkt_hdr_t) + DEVICE_NONCE_LEN];
        memcpy(aad, ack, sizeof(pkt_hdr_t));
        memcpy(aad + sizeof(pkt_hdr_t), dn, DEVICE_NONCE_LEN);
        uint8_t iv[12];
        gcm_iv(iv, 'A', 'C', ack_seq);
        ack_seq++;
        uint8_t dummy = 0;
        xSemaphoreTake(s_gcm_lock, portMAX_DELAY);
        // Re-init before re-keying; see audio_task: HW GCM caches H per context until init.
        mbedtls_gcm_init(&s_gcm_ack);
        const int gcm_rc = mbedtls_gcm_setkey(&s_gcm_ack, MBEDTLS_CIPHER_ID_AES, key, PSK_LEN * 8) == 0
                               ? mbedtls_gcm_crypt_and_tag(&s_gcm_ack, MBEDTLS_GCM_ENCRYPT, 0, iv, sizeof(iv), aad, sizeof(aad),
                                                           &dummy, &dummy, GCM_TAG_LEN, dn + DEVICE_NONCE_LEN)
                               : -1;
        xSemaphoreGive(s_gcm_lock);
        if (gcm_rc == 0) {
            if (sendto(s_sock, ack, sizeof(ack), 0, (struct sockaddr *)&from, sizeof(from)) < 0) {
                ESP_LOGW(TAG, "ack sendto failed: errno %d", errno);
            }
        } else {
            ESP_LOGW(TAG, "ack gcm failed");
        }
    }
}

// ---------------------------------------------------------------- power / ui

static void battery_task(void *arg) {
    adc_oneshot_unit_handle_t adc;
    const adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &adc));
    const adc_oneshot_chan_cfg_t ch = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, BAT_ADC_CHANNEL, &ch));
    adc_cali_handle_t cali = NULL;
    const adc_cali_curve_fitting_config_t cc = {.unit_id = ADC_UNIT_1, .chan = BAT_ADC_CHANNEL, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    const bool calibrated = adc_cali_create_scheme_curve_fitting(&cc, &cali) == ESP_OK;

    for (;;) {
        int raw = 0, mv = 0;
        if (calibrated && adc_oneshot_read(adc, BAT_ADC_CHANNEL, &raw) == ESP_OK && adc_cali_raw_to_voltage(cali, raw, &mv) == ESP_OK) {
            const int bat_mv = mv * 3;  // on-board 1/3 divider
            int pct = (bat_mv - 3300) * 100 / (4200 - 3300);
            pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
            atomic_store(&s_battery, pct);
        }
        atomic_store(&s_charging, gpio_get_level(PIN_CHARGING) == 0);
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

// Hold PWR for 3 s to cut the battery latch. On USB power the board stays on.
static void power_off(void) {
    ESP_LOGI(TAG, "power off");
    gpio_set_level(PIN_LCD_BL, 0);
    lcd_rect(0, 0, LCD_W, LCD_H, C_BLACK);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(PIN_POWER_LATCH, 0);
    while (gpio_get_level(PIN_BTN_PWR) == 0) vTaskDelay(pdMS_TO_TICKS(50));  // still alive: USB powered
    gpio_set_level(PIN_POWER_LATCH, 1);
    gpio_set_level(PIN_LCD_BL, 1);
}

// ---------------------------------------------------------------- CRT scope UI
// Monochrome green phosphor terminal. Each frame:
//   1. decay the phosphor trail (s_persist)
//   2. stamp the live waveform (or a faint idle sine) into it
//   3. draw the HUD, grid, VU and readouts into s_lum
//   4. scan out in 20-row bands through a green ramp with scanlines,
//      vignette, barrel bow, analog noise and flicker

#define UI_Y_HDR     6
#define UI_SCOPE_T   20
#define UI_SCOPE_B   162
#define UI_LABEL_Y   24
#define UI_GRID_L    16
#define UI_GRID_R    224
#define UI_GRID_T    35
#define UI_GRID_B    156
#define UI_Y_SEP1    16
#define UI_VU_Y      170
#define UI_VU_H      8
#define UI_RD_LABEL_Y 187
#define UI_RD_VALUE_Y 198
#define UI_Y_SEP2    211
#define UI_FOOT_Y    219

static const char FONT_CHARS[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:/+%!?=<>#";
static const uint8_t FONT_DATA[][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00},  // space
    {0x7E, 0x11, 0x11, 0x11, 0x7E},  // A
    {0x7F, 0x49, 0x49, 0x49, 0x36},  // B
    {0x3E, 0x41, 0x41, 0x41, 0x22},  // C
    {0x7F, 0x41, 0x41, 0x22, 0x1C},  // D
    {0x7F, 0x49, 0x49, 0x49, 0x41},  // E
    {0x7F, 0x09, 0x09, 0x09, 0x01},  // F
    {0x3E, 0x41, 0x49, 0x49, 0x7A},  // G
    {0x7F, 0x08, 0x08, 0x08, 0x7F},  // H
    {0x00, 0x41, 0x7F, 0x41, 0x00},  // I
    {0x20, 0x40, 0x41, 0x3F, 0x01},  // J
    {0x7F, 0x08, 0x14, 0x22, 0x41},  // K
    {0x7F, 0x40, 0x40, 0x40, 0x40},  // L
    {0x7F, 0x02, 0x0C, 0x02, 0x7F},  // M
    {0x7F, 0x04, 0x08, 0x10, 0x7F},  // N
    {0x3E, 0x41, 0x41, 0x41, 0x3E},  // O
    {0x7F, 0x09, 0x09, 0x09, 0x06},  // P
    {0x3E, 0x41, 0x51, 0x21, 0x5E},  // Q
    {0x7F, 0x09, 0x19, 0x29, 0x46},  // R
    {0x46, 0x49, 0x49, 0x49, 0x31},  // S
    {0x01, 0x01, 0x7F, 0x01, 0x01},  // T
    {0x3F, 0x40, 0x40, 0x40, 0x3F},  // U
    {0x1F, 0x20, 0x40, 0x20, 0x1F},  // V
    {0x3F, 0x40, 0x38, 0x40, 0x3F},  // W
    {0x63, 0x14, 0x08, 0x14, 0x63},  // X
    {0x07, 0x08, 0x70, 0x08, 0x07},  // Y
    {0x61, 0x51, 0x49, 0x45, 0x43},  // Z
    {0x3E, 0x51, 0x49, 0x45, 0x3E},  // 0
    {0x00, 0x42, 0x7F, 0x40, 0x00},  // 1
    {0x42, 0x61, 0x51, 0x49, 0x46},  // 2
    {0x21, 0x41, 0x45, 0x4B, 0x31},  // 3
    {0x18, 0x14, 0x12, 0x7F, 0x10},  // 4
    {0x27, 0x45, 0x45, 0x45, 0x39},  // 5
    {0x3C, 0x4A, 0x49, 0x49, 0x30},  // 6
    {0x01, 0x71, 0x09, 0x05, 0x03},  // 7
    {0x36, 0x49, 0x49, 0x49, 0x36},  // 8
    {0x06, 0x49, 0x49, 0x29, 0x1E},  // 9
    {0x00, 0x60, 0x60, 0x00, 0x00},  // .
    {0x08, 0x08, 0x08, 0x08, 0x08},  // -
    {0x00, 0x36, 0x36, 0x00, 0x00},  // :
    {0x20, 0x10, 0x08, 0x04, 0x02},  // /
    {0x08, 0x08, 0x3E, 0x08, 0x08},  // +
    {0x23, 0x13, 0x08, 0x64, 0x62},  // %
    {0x00, 0x00, 0x5F, 0x00, 0x00},  // !
    {0x02, 0x01, 0x51, 0x09, 0x06},  // ?
    {0x14, 0x14, 0x14, 0x14, 0x14},  // =
    {0x08, 0x14, 0x22, 0x41, 0x00},  // <
    {0x41, 0x22, 0x14, 0x08, 0x00},  // >
    {0x14, 0x7F, 0x14, 0x7F, 0x14},  // #
};
_Static_assert(sizeof(FONT_DATA) / sizeof(FONT_DATA[0]) == sizeof(FONT_CHARS) - 1, "font table size");

static inline void lum_max(int x, int y, uint8_t v) {
    if ((unsigned)x < LCD_W && (unsigned)y < LCD_H) {
        uint8_t *p = s_lum + y * LCD_W + x;
        if (v > *p) *p = v;
    }
}

static inline void lum_set(int x, int y, uint8_t v) {
    if ((unsigned)x < LCD_W && (unsigned)y < LCD_H) s_lum[y * LCD_W + x] = v;
}

static void ui_hline(int y, int x0, int x1, uint8_t v) {
    for (int x = x0; x <= x1; x++) lum_max(x, y, v);
}

static void ui_vline(int x, int y0, int y1, uint8_t v) {
    for (int y = y0; y <= y1; y++) lum_max(x, y, v);
}

static void ui_frame(int x0, int y0, int x1, int y1, uint8_t v) {
    ui_hline(y0, x0, x1, v);
    ui_hline(y1, x0, x1, v);
    ui_vline(x0, y0, y1, v);
    ui_vline(x1, y0, y1, v);
}

static int ui_text_w(const char *s) {
    const int n = (int)strlen(s);
    return n > 0 ? n * 6 - 1 : 0;
}

static void ui_text(int x, int y, const char *s, uint8_t v) {
    for (; *s; s++) {
        const char *p = strchr(FONT_CHARS, *s);
        const uint8_t *g = FONT_DATA[p ? (size_t)(p - FONT_CHARS) : 0];
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (g[col] & (1 << row)) lum_max(x + col, y + row, v);
            }
        }
        x += 6;
    }
}

static void ui_text_right(int xr, int y, const char *s, uint8_t v) {
    ui_text(xr - ui_text_w(s), y, s, v);
}

// Dark-on-bright variant for inverse-video banners (writes instead of max-blending).
static void ui_text_set(int x, int y, const char *s, uint8_t v) {
    for (; *s; s++) {
        const char *p = strchr(FONT_CHARS, *s);
        const uint8_t *g = FONT_DATA[p ? (size_t)(p - FONT_CHARS) : 0];
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (g[col] & (1 << row)) lum_set(x + col, y + row, v);
            }
        }
        x += 6;
    }
}

static void ui_text_set_right(int xr, int y, const char *s, uint8_t v) {
    ui_text_set(xr - ui_text_w(s), y, s, v);
}

static int ui_text_scale_w(const char *s, int scale) {
    const int n = (int)strlen(s);
    return n > 0 ? n * 6 * scale - scale : 0;
}

// Scaled inverse-video text (2x for the REC banner).
static void ui_text_scale_set(int x, int y, const char *s, uint8_t v, int scale) {
    for (; *s; s++) {
        const char *p = strchr(FONT_CHARS, *s);
        const uint8_t *g = FONT_DATA[p ? (size_t)(p - FONT_CHARS) : 0];
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (!(g[col] & (1 << row))) continue;
                for (int dy = 0; dy < scale; dy++) {
                    for (int dx = 0; dx < scale; dx++) {
                        lum_set(x + col * scale + dx, y + row * scale + dy, v);
                    }
                }
            }
        }
        x += 6 * scale;
    }
}

static void ui_text_scale_right_set(int xr, int y, const char *s, uint8_t v, int scale) {
    ui_text_scale_set(xr - ui_text_scale_w(s, scale), y, s, v, scale);
}

static inline void persist_max(int x, int y, uint8_t v) {
    if ((unsigned)x < LCD_W && y >= WAVE_YC - WAVE_HALF && y <= WAVE_YC + WAVE_HALF) {
        uint8_t *p = s_persist + y * LCD_W + x;
        if (v > *p) *p = v;
    }
}

static const char *ui_status(void) {
    struct sockaddr_in dummy;
    if (atomic_load(&s_talking)) return "TX ACTIVE";
    if (atomic_load(&s_ptt)) return "NO CARRIER";
    if (!atomic_load(&s_wifi_up)) return "LINK DOWN";
    if (!peer_get(&dummy, false)) return "AWAITING HOST";
    return "SYSTEM NOMINAL";
}

static void ui_grid(void) {
    ui_frame(UI_GRID_L, UI_GRID_T, UI_GRID_R, UI_GRID_B, 30);
    static const uint8_t vx[] = {42, 68, 94, 120, 146, 172, 198};
    for (unsigned i = 0; i < sizeof(vx); i++) {
        ui_vline(vx[i], UI_GRID_T + 1, UI_GRID_B - 1, 20);
        ui_vline(vx[i], WAVE_YC - 4, WAVE_YC + 4, 80);  // tick at the centreline
    }
    static const uint8_t hy[] = {48, 62, 75, 115, 129, 142};
    for (unsigned i = 0; i < sizeof(hy); i++) ui_hline(hy[i], UI_GRID_L + 1, UI_GRID_R - 1, 20);
    ui_hline(WAVE_YC, UI_GRID_L + 1, UI_GRID_R - 1, 50);
    for (int x = UI_GRID_L + 3; x < UI_GRID_R - 3; x += 10) ui_hline(WAVE_YC, x, x + 4, 95);
}

static void ui_vu(int segs) {
    for (int i = 0; i < 24; i++) {
        const int x = 13 + i * 9;
        const uint8_t v = i < segs ? 210 : 36;
        for (int yy = UI_VU_Y; yy < UI_VU_Y + UI_VU_H; yy++) {
            for (int xx = x; xx < x + 7; xx++) lum_max(xx, yy, v);
        }
    }
}

static void ui_wave(const int16_t *buf, int n, int peak, float *env) {
    float e = *env;
    if ((float)peak > e) e = (float)peak;
    else e *= 0.985f;
    if (e < 250.0f) e = 250.0f;
    *env = e;
    const float scale = (float)WAVE_HALF * 0.92f / e;
    for (int x = 0; x < WAVE_W; x++) {
        const int i0 = x * n / WAVE_W;
        int i1 = (x + 1) * n / WAVE_W;
        if (i1 <= i0) i1 = i0 + 1;
        int mn = 32767, mx = -32768;
        for (int i = i0; i < i1; i++) {
            const int v = buf[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
        int y0 = WAVE_YC - (int)(mx * scale);
        int y1 = WAVE_YC - (int)(mn * scale);
        if (y0 > y1) { const int t = y0; y0 = y1; y1 = t; }
        if (y0 < WAVE_YC - WAVE_HALF) y0 = WAVE_YC - WAVE_HALF;
        if (y1 > WAVE_YC + WAVE_HALF) y1 = WAVE_YC + WAVE_HALF;
        const int xa = WAVE_X0 + x;
        for (int y = y0; y <= y1; y++) {
            persist_max(xa, y, 245);
            persist_max(xa, y - 1, 120);
            persist_max(xa, y + 1, 120);
            persist_max(xa, y - 2, 55);
            persist_max(xa, y + 2, 55);
            persist_max(xa - 1, y, 140);
            persist_max(xa + 1, y, 140);
        }
    }
}

static void ui_idle_wave(float *phase) {
    *phase += 0.14f;
    for (int x = 0; x < WAVE_W; x++) {
        const int y = WAVE_YC - (int)(10.0f * sinf(*phase + x * 0.078f));
        const int xa = WAVE_X0 + x;
        persist_max(xa, y, 150);
        persist_max(xa, y - 1, 45);
        persist_max(xa, y + 1, 45);
        persist_max(xa - 1, y, 60);
        persist_max(xa + 1, y, 60);
    }
}

// Scans the intensity buffers out to the panel: barrel bow, noise, flicker,
// vignette and scanlines, then the active 64-step phosphor ramp
// (green = idle, red = microphone open).
static void crt_present(uint32_t frame, bool mic_open) {
    static int dx2[LCD_W];
    static bool dx2_ready = false;
    if (!dx2_ready) {
        for (int x = 0; x < LCD_W; x++) dx2[x] = (x - LCD_W / 2) * (x - LCD_W / 2);
        dx2_ready = true;
    }
    const uint16_t *pal = s_pal[mic_open ? 1 : 0];
    uint32_t rng = frame * 2654435761u + 0x9E3779B9u;
    if (!rng) rng = 1;
    int flick = 246 + (int)((rng >> 8) % 10);  // 0.96..1.0, subtle uneven flicker
    if (((rng >> 16) & 0x3F) == 0) flick = 224;

    for (int yb = 0; yb < LCD_H; yb += BAND_H) {
        const int h = (LCD_H - yb) < BAND_H ? (LCD_H - yb) : BAND_H;
        xSemaphoreTake(s_lcd_done, portMAX_DELAY);
        for (int yy = 0; yy < h; yy++) {
            const int y = yb + yy;
            const int d = y - LCD_H / 2;
            const int shift = (d * d) / 2700;        // subtle barrel bow, up to 5 px
            const int dy2 = d * d;
            const int scan = (y & 1) ? 158 : 256;    // horizontal scanlines
            uint16_t *row = s_band + yy * LCD_W;
            for (int x = 0; x < LCD_W; x++) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                const int xs = x + shift;
                int v = 0;
                if ((unsigned)xs < LCD_W) {
                    const int i = y * LCD_W + xs;
                    const int l = s_lum[i] > s_persist[i] ? s_lum[i] : s_persist[i];
                    const int n = (int)((rng >> 12) & 7) - 3;
                    v = l ? l + n : (n > 1 ? n - 1 : 0);
                } else {
                    v = (int)((rng >> 14) & 1);      // faint noise in the dark edge
                }
                if (v < 0) v = 0;
                else if (v > 255) v = 255;
                int vig = 256 - (((dx2[x] + dy2) * 210) >> 15);
                if (vig < 48) vig = 48;
                v = v * flick >> 8;
                v = v * vig >> 8;
                v = v * scan >> 8;
                row[x] = pal[v >> 2];
            }
        }
        const esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, yb, LCD_W, yb + h, s_band);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "draw_bitmap: %s", esp_err_to_name(err));
            xSemaphoreGive(s_lcd_done);
        }
    }
}

static void ui_task(void *arg) {
    (void)arg;
    s_lum = heap_caps_malloc(LCD_W * LCD_H, MALLOC_CAP_8BIT);
    s_persist = heap_caps_calloc(LCD_W * LCD_H, 1, MALLOC_CAP_8BIT);
    assert(s_lum && s_persist);
    // 64-step ramps, gamma 1.55, panel big-endian:
    //   [0] green phosphor  #030B05 -> #72FF85 (standby / mic closed)
    //   [1] red phosphor    #120202 -> #FF4030 (microphone open)
    static const uint8_t pal_cfg[2][6] = {
        {3, 11, 5, 114, 255, 133},
        {18, 2, 2, 255, 64, 48},
    };
    for (int p = 0; p < 2; p++) {
        for (int i = 0; i < 64; i++) {
            const float t = (float)i / 63.0f;
            const float g = powf(t, 1.55f);
            const int r = (int)(pal_cfg[p][0] + (pal_cfg[p][3] - pal_cfg[p][0]) * g);
            const int gg = (int)(pal_cfg[p][1] + (pal_cfg[p][4] - pal_cfg[p][1]) * g);
            const int b = (int)(pal_cfg[p][2] + (pal_cfg[p][5] - pal_cfg[p][2]) * g);
            const uint16_t c = (uint16_t)(((r >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3));
            s_pal[p][i] = (uint16_t)((c >> 8) | (c << 8));
        }
    }

    bool pwr_armed = false;  // ignore the press that powered the board on
    int64_t pwr_down_since = 0;
    float env = 300.0f, idle_phase = 0.0f;
    uint32_t frame = 0;
    int64_t fps_t0 = esp_timer_get_time();
    uint32_t fps_frames = 0;

    for (;;) {
        const bool pwr = gpio_get_level(PIN_BTN_PWR) == 0;
        if (!pwr) {
            pwr_armed = true;
            pwr_down_since = 0;
        } else if (pwr_armed) {
            const int64_t now = esp_timer_get_time();
            if (!pwr_down_since) pwr_down_since = now;
            if (now - pwr_down_since > PWR_HOLD_OFF_US) {
                power_off();
                pwr_down_since = 0;
            }
        }

        // Snapshot the latest audio and measure it.
        const uint32_t w = atomic_load_explicit(&s_ring_w, memory_order_acquire);
        for (int i = 0; i < SCOPE_SAMPLES; i++) s_scope[i] = s_ring[(w - SCOPE_SAMPLES + i) & (SCOPE_SAMPLES * 2 - 1)];
        int peak = 0, crossings = 0, sign = 0;
        for (int i = 0; i < SCOPE_SAMPLES; i++) {
            const int v = s_scope[i], a = abs(v);
            if (a > peak) peak = a;
            if (sign <= 0 && v > 120) { sign = 1; crossings++; }
            else if (sign >= 0 && v < -120) { sign = -1; crossings++; }
        }
        const int freq = (peak >= 160 && crossings >= 2) ? (crossings * (SAMPLE_RATE / 2) + SCOPE_SAMPLES / 2) / SCOPE_SAMPLES : 0;
        float db = 20.0f * log10f((float)(peak > 1 ? peak : 1) / 32768.0f);
        if (db < -90.0f) db = -90.0f;
        const float amp = (float)peak / 32768.0f;
        int segs = (int)((db + 54.0f) * 24.0f / 54.0f + 0.5f);
        if (segs < 0) segs = 0;
        if (segs > 24) segs = 24;

        // Phosphor persistence: decay the trail, then stamp the new trace.
        for (int i = 0; i < LCD_W * LCD_H; i++) s_persist[i] = (uint8_t)((s_persist[i] * 178) >> 8);
        if (peak >= 120) ui_wave(s_scope, SCOPE_SAMPLES, peak, &env);
        else ui_idle_wave(&idle_phase);

        // Static HUD layer.
        const bool talking = atomic_load(&s_talking);
        const uint32_t fno = frame++;
        const bool flash = ((fno / 14) & 1) == 0;  // ~0.5 s blink at ~19 fps
        memset(s_lum, 0, LCD_W * LCD_H);
        if (talking) {
            // Microphone open: red palette, tall pulsing inverse REC/MIC OPEN banner,
            // thick outer border and scope frame so the state reads at a glance.
            const uint8_t bar = flash ? 235 : 180;
            for (int yy = 0; yy <= 18; yy++) {
                for (int xx = 0; xx < LCD_W; xx++) lum_set(xx, yy, bar);
            }
            ui_text_scale_set(7, 2, "REC", 0, 2);
            ui_text_scale_right_set(232, 2, "MIC OPEN", 0, 2);
            for (int t = 0; t < 3; t++) {
                ui_frame(t, t, LCD_W - 1 - t, LCD_H - 1 - t, t == 0 ? 250 : 205);
            }
            for (int t = 0; t < 3; t++) {
                ui_frame(8 + t, UI_SCOPE_T + t, 231 - t, UI_SCOPE_B - t, flash ? 255 : 205);
            }
        } else {
            ui_text(8, UI_Y_HDR, "SIGNAL INPUT", 200);
            ui_text_right(232, UI_Y_HDR, ui_status(), 160);
            ui_hline(UI_Y_SEP1, 8, 232, 60);
            ui_frame(8, UI_SCOPE_T, 231, UI_SCOPE_B, 44);
        }
        ui_text(12, UI_LABEL_Y, "ACOUSTIC MONITOR", 120);
        ui_text_right(228, UI_LABEL_Y, "GAIN 30DB", 120);
        ui_grid();
        ui_vu(segs);

        char v1[24], v2[24], v3[24], batt[24];
        if (freq > 0) snprintf(v1, sizeof v1, "%d HZ", freq);
        else snprintf(v1, sizeof v1, "--- HZ");
        snprintf(v2, sizeof v2, "%.2f", amp);
        snprintf(v3, sizeof v3, "%.1f DB", db);
        ui_text(12, UI_RD_LABEL_Y, "FREQUENCY", 110);
        ui_text(92, UI_RD_LABEL_Y, "AMPLITUDE", 110);
        ui_text(172, UI_RD_LABEL_Y, "LEVEL", 110);
        ui_text(12, UI_RD_VALUE_Y, v1, 215);
        ui_text(92, UI_RD_VALUE_Y, v2, 215);
        ui_text(172, UI_RD_VALUE_Y, v3, 215);
        ui_hline(UI_Y_SEP2, 8, 232, 45);

        if (talking) {
            // Full-width inverse footer band: MIC OPEN left, gesture mode right.
            for (int yy = UI_FOOT_Y - 2; yy <= UI_FOOT_Y + 8; yy++) {
                for (int xx = 0; xx < LCD_W; xx++) lum_set(xx, yy, 232);
            }
            ui_text_set(8, UI_FOOT_Y, "MIC OPEN", 0);
            ui_text_set_right(232, UI_FOOT_Y, atomic_load(&s_handsfree) ? "HANDS-FREE" : "PUSH-TO-TALK", 0);
        } else {
            const uint8_t ind = flash ? 170 : 28;
            for (int yy = UI_FOOT_Y + 1; yy < UI_FOOT_Y + 6; yy++) {
                for (int xx = 8; xx < 13; xx++) lum_max(xx, yy, ind);
            }
            ui_text(18, UI_FOOT_Y, "STANDBY", 130);
            const int b = atomic_load(&s_battery);
            if (b == 255) snprintf(batt, sizeof batt, "BAT --%%");
            else snprintf(batt, sizeof batt, "BAT %d%%%s", b, atomic_load(&s_charging) ? " CHG" : "");
            ui_text_right(232, UI_FOOT_Y, batt, 140);
        }

        crt_present(fno, talking);

        ++fps_frames;
        const int64_t now = esp_timer_get_time();
        if (now - fps_t0 >= 5000 * 1000LL) {
            ESP_LOGI(TAG, "ui: %u fps", (unsigned)(fps_frames * 1000000LL / (now - fps_t0)));
            fps_t0 = now;
            fps_frames = 0;
        }
        vTaskDelay(1);  // yield; keeps IDLE fed
    }
}

// ---------------------------------------------------------------- main

void app_main(void) {
    // Latch battery power first, before anything slow.
    gpio_set_direction(PIN_POWER_LATCH, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_POWER_LATCH, 1);

    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << PIN_BTN_PWR) | (1ULL << PIN_BTN_KEY) | (1ULL << PIN_BTN_BOOT) | (1ULL << PIN_CHARGING),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&inputs));
    gpio_set_direction(PIN_SPK_PA, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_SPK_PA, 0);  // speaker amp unused

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_peer_lock = xSemaphoreCreateMutex();
    s_gcm_lock = xSemaphoreCreateMutex();
    mbedtls_gcm_init(&s_gcm_ack);
    mbedtls_gcm_init(&s_gcm_audio);
    if (!psk_load()) {
        ESP_LOGE(TAG, "ESPMIC_PSK in wifi_secrets.h must be 64 hex characters");
        abort();
    }

    lcd_init();

    i2c_master_bus_handle_t i2c;
    const i2c_master_bus_config_t i2c_cfg = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_cfg, &i2c));
    mic_init(i2c);

    wifi_init();
    // Fresh per-boot nonce; filled after Wi-Fi init so the RNG has true entropy.
    esp_fill_random(s_device_nonce, sizeof(s_device_nonce));

    xTaskCreate(net_task, "net", 6144, NULL, 5, NULL);
    xTaskCreatePinnedToCore(audio_task, "audio", 6144, NULL, 6, NULL, 1);
    xTaskCreate(ui_task, "ui", 8192, NULL, 3, NULL);
    xTaskCreate(battery_task, "battery", 3072, NULL, 2, NULL);
}
