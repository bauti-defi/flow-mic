// flow-mic: push-to-talk wireless microphone for a Mac.
// Boards: Waveshare ESP32-S3-Touch-LCD-1.54 and ESP32-S3-ePaper-1.54 V2.
//
// While push-to-talk is active, the microphone is mixed to mono 48 kHz s16le
// and streamed over UDP to the Mac that most recently sent a SUBSCRIBE packet.
// The Mac finds the device via mDNS (flowmic-<id>.local) and initiates the
// flow, so the Mac's "block all incoming" firewall still admits the replies.

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
#include "es7210_adc.h"
#endif
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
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
#include "mbedtls/platform_util.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "epaper.h"
#include "identity.h"
#include "wakeword.h"
#include "wakeword_model.h"

static const char *TAG = "flowmic";

// ---- Board pins ----
// Defaults match the Waveshare ESP32-S3-Touch-LCD-1.54; change them with
// `idf.py menuconfig` -> "Flow Mic board configuration" (main/Kconfig.projbuild).
#define PIN_POWER_LATCH ((gpio_num_t)CONFIG_FLOWMIC_PIN_POWER_LATCH)  // high keeps battery power on
#define PIN_BAT_ADC     ((gpio_num_t)CONFIG_FLOWMIC_PIN_BAT_ADC)
#define PIN_CHARGING    ((gpio_num_t)CONFIG_FLOWMIC_PIN_CHARGING)     // low while charging (-1 = none)
#define PIN_BTN_PWR     ((gpio_num_t)CONFIG_FLOWMIC_PIN_BTN_PWR)      // PWR: wake toggle; +BOOT 3 s = off
#define PIN_BTN_TALK    ((gpio_num_t)CONFIG_FLOWMIC_PIN_BTN_TALK)     // BOOT: push-to-talk
#define PIN_BTN_ENTER   ((gpio_num_t)CONFIG_FLOWMIC_PIN_BTN_ENTER)    // LCD PLUS: submit (Enter); -1 = none
#define PIN_AUDIO_PWR   ((gpio_num_t)CONFIG_FLOWMIC_PIN_AUDIO_PWR)    // low = codec power on (-1 = always on)
#define PIN_I2C_SDA     ((gpio_num_t)CONFIG_FLOWMIC_PIN_I2C_SDA)
#define PIN_I2C_SCL     ((gpio_num_t)CONFIG_FLOWMIC_PIN_I2C_SCL)
#define PIN_I2S_MCLK    ((gpio_num_t)CONFIG_FLOWMIC_PIN_I2S_MCLK)
#define PIN_I2S_BCLK    ((gpio_num_t)CONFIG_FLOWMIC_PIN_I2S_BCLK)
#define PIN_I2S_WS      ((gpio_num_t)CONFIG_FLOWMIC_PIN_I2S_WS)
#define PIN_I2S_DIN     ((gpio_num_t)CONFIG_FLOWMIC_PIN_I2S_DIN)
#define PIN_SPK_PA      ((gpio_num_t)CONFIG_FLOWMIC_PIN_SPK_PA)
#define PIN_LCD_CS      ((gpio_num_t)CONFIG_FLOWMIC_PIN_LCD_CS)
#define PIN_LCD_MOSI    ((gpio_num_t)CONFIG_FLOWMIC_PIN_LCD_MOSI)
#define PIN_LCD_CLK     ((gpio_num_t)CONFIG_FLOWMIC_PIN_LCD_CLK)
#define PIN_LCD_DC      ((gpio_num_t)CONFIG_FLOWMIC_PIN_LCD_DC)
#define PIN_LCD_RST     ((gpio_num_t)CONFIG_FLOWMIC_PIN_LCD_RST)
#define PIN_LCD_BL      ((gpio_num_t)CONFIG_FLOWMIC_PIN_LCD_BL)
#define PIN_TP_RST      ((gpio_num_t)CONFIG_FLOWMIC_PIN_TP_RST)
#define BAT_ADC_CHANNEL ((adc_channel_t)CONFIG_FLOWMIC_BAT_ADC_CHANNEL)
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
#define BOARD_NAME "Waveshare ESP32-S3-ePaper-1.54 V2"
#define BOARD_MDNS_TXT "epaper_154"
#define BAT_ADC_MULT 2  // V2 board uses a 1/2 battery divider
#define EPAPER_PTT_HOLD_US (250 * 1000LL)  // BOOT shorter press = tap (Enter/Cancel)
#else
#define BOARD_NAME "Waveshare ESP32-S3-Touch-LCD-1.54"
#define BOARD_MDNS_TXT "touch_lcd_154"
#define BAT_ADC_MULT 3  // LCD board uses a 1/3 battery divider
#endif
#define TOUCH_I2C_ADDR  0x15  // CST816S capacitive touch controller
#define TOUCH_TOGGLE_MIN_US (350 * 1000LL)  // deliberate hold; reject brief ghost touches
#define TOUCH_TOGGLE_MAX_US (1200 * 1000LL) // resting/held contact must not toggle
#define TOUCH_LOUD_GUARD_US (500 * 1000LL)  // ignore touches starting just after loud impacts
#define TOUCH_LOUD_PEAK     2500            // loud-only guard; room speech/handling stays below this
#define TOUCH_POLL_MS       20              // dedicated touch task cadence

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
// Wake-word session ("hey rick"): hands-free stream that stops itself when speech ends.
#define WAKE_SPEECH_PEAK   700                 // |sample| considered speech activity
#define WAKE_SPEECH_RMS    180                 // frame RMS floor; knocks have a high peak but low RMS
#define WAKE_TAP_CREST     12                  // reject impulse frames with peak/RMS above this (tap/knock)
#define WAKE_MIN_PEAK      1500                // reject near-silence hits; accept confirmed soft speech
#define WAKE_ACTIVITY_PEAK 1500                // only run wake front end above ambient noise
#define WAKE_MIN_ACTIVE_FRAMES 25              // require 250 ms of speech-like frames in the 800 ms model window
#define WAKE_HOLD_US       (600 * 1000LL)      // keep streaming ~0.6 s after loud audio
#define WAKE_PRE_N         8192                // 512 ms pre-roll at 16 kHz (power of two)
#define WAKE_BOOT_GUARD_US (10 * 1000 * 1000LL) // ignore boot/Wi-Fi transients
#define WAKE_SILENCE_US    (1500 * 1000LL)     // silence after speech ends the session
#define WAKE_NO_SPEECH_US  (4 * 1000 * 1000LL) // no speech at all after the wake word
#define WAKE_SESSION_MAX_US (25 * 1000 * 1000LL)

// Wire protocol v4 (docs/protocol-v4.md; mutual pinned identities + ephemeral P-256 ECDH):
//   SUBSCRIBE (Mac -> device)  12-byte header || client_nonce(16) || mac_eph_pub(65) ||
//                              mac_pub(65) || sig_mac(72, ECDSA P-256 over
//                              "FMICHELLO4" || header || client_nonce || mac_eph_pub || mac_pub)
//   ACK (device -> Mac)        12-byte header || client_nonce(16) || device_nonce(16) ||
//                              dev_eph_pub(65) || dev_pub(65) || sig_dev(72 over
//                              "FMICACK4" || header || client_nonce || device_nonce ||
//                              mac_eph_pub || dev_eph_pub || dev_pub || mac_pub) ||
//                              AES-GCM tag(16, AAD = bytes 0..245)
//   AUDIO (device -> Mac)      12-byte header || AES-GCM ciphertext(960) || tag(16)
//   session key = HKDF-SHA256(ikm = ECDH(mac_eph_priv, dev_eph_pub),
//                             salt = client_nonce || device_nonce, info = "flowmic v4 session")
//   GCM IV = stream prefix ('A','C' ACK, 'A','U' audio, 'A','E' enter, 'A','X' cancel)
//            || 2 zero bytes || uint64 LE seq; header is the AAD.
// The device stores no computer secret: only its own key, the computer's public key (pinned
// over trusted USB via FLOWMIC_PAIR), and Wi-Fi credentials.
#define PROTO_VERSION    4
#define SESSION_KEY_LEN  32
#define EPH_PRIV_LEN     32
#define CLIENT_NONCE_LEN 16
#define DEVICE_NONCE_LEN 16
#define MAC_PUB_LEN      65
#define SIG_FIELD_LEN    72
#define GCM_TAG_LEN      16
#define AUDIO_PLAIN_LEN  (FRAME_SAMPLES * (int)sizeof(int16_t))

enum { PKT_SUBSCRIBE = 1, PKT_ACK = 2, PKT_AUDIO = 3, PKT_ENTER = 4, PKT_CANCEL = 5 };
enum { FLAG_START = 1 << 0, FLAG_END = 1 << 1, FLAG_CHARGING = 1 << 2, FLAG_HANDSFREE = 1 << 3 };

typedef struct __attribute__((packed)) {
    char magic[4];    // "FMIC"
    uint8_t version;  // PROTO_VERSION
    uint8_t type;     // PKT_*
    uint8_t flags;    // FLAG_*
    uint8_t battery;  // percent, 255 = unknown
    uint32_t seq;     // little endian, per packet type stream
} pkt_hdr_t;

#define SUBSCRIBE_PACKET_LEN (sizeof(pkt_hdr_t) + CLIENT_NONCE_LEN + MAC_PUB_LEN + MAC_PUB_LEN + SIG_FIELD_LEN)
#define ACK_PACKET_LEN       (sizeof(pkt_hdr_t) + CLIENT_NONCE_LEN + DEVICE_NONCE_LEN + MAC_PUB_LEN + MAC_PUB_LEN + SIG_FIELD_LEN + GCM_TAG_LEN)
#define ACK_AAD_LEN          (ACK_PACKET_LEN - GCM_TAG_LEN)
#define AUDIO_PACKET_LEN     (sizeof(pkt_hdr_t) + AUDIO_PLAIN_LEN + GCM_TAG_LEN)
#define ENTER_PACKET_LEN     (sizeof(pkt_hdr_t) + GCM_TAG_LEN)
#define CANCEL_PACKET_LEN    (sizeof(pkt_hdr_t) + GCM_TAG_LEN)

static uint8_t s_device_nonce[DEVICE_NONCE_LEN];  // fresh per boot; makes session keys unique
static uint8_t s_session_key[SESSION_KEY_LEN];    // guarded by s_peer_lock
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
#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
static uint8_t *s_lum;      // current frame intensity (HUD + grid)
static uint8_t *s_persist;  // phosphor trail of the waveform, decays every frame
static uint16_t s_pal[64];  // green phosphor ramp, panel byte order
static int16_t s_scope[SCOPE_SAMPLES];
#endif

static atomic_bool s_wifi_up;
static atomic_bool s_talking;
static atomic_llong s_last_loud_us;
static atomic_bool s_ptt;
static atomic_bool s_handsfree;
static atomic_bool s_wake_on;
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
static atomic_bool s_cancel_request;  // ePaper PWR tap during a recording asks audio_task to cancel
#endif
static bool s_ww_ok;
static atomic_int s_battery = 255;
static atomic_bool s_charging;

static SemaphoreHandle_t s_peer_lock;
static struct sockaddr_in s_peer;
static int64_t s_peer_seen_us;
static int s_sock = -1;

#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_lcd_done;
static uint16_t *s_band;
#endif

static esp_codec_dev_handle_t s_mic;

// ---------------------------------------------------------------- display

#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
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
#endif  // !CONFIG_FLOWMIC_BOARD_EPAPER_154

// ---------------------------------------------------------------- audio

static void mic_init(i2c_master_bus_handle_t i2c) {
    i2s_chan_handle_t rx;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.dma_desc_num = 16;  // 80 ms: absorb wake-word inference stalls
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
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
    // ES8311 mono codec on the ePaper V2 board (I2C address 0x30 as expected by
    // esp_codec_dev). The codec still frames stereo I2S; audio_task averages
    // both slots, matching the LCD board's stereo input path.
    audio_codec_i2c_cfg_t i2c_cfg = {.port = I2C_NUM_0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = i2c};
    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg),
        .gpio_if = audio_codec_new_gpio(),
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_ADC,
        .pa_pin = -1,
        .use_mclk = true,
        .mclk_div = 256,
    };
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN,
        .codec_if = es8311_codec_new(&es_cfg),
        .data_if = audio_codec_new_i2s_data(&i2s_cfg),
    };
#else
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
#endif
    s_mic = esp_codec_dev_new(&dev_cfg);
    assert(s_mic);
    esp_codec_dev_sample_info_t fs = {.bits_per_sample = 16, .channel = 2, .sample_rate = SAMPLE_RATE};
    ESP_ERROR_CHECK(esp_codec_dev_open(s_mic, &fs));
    ESP_ERROR_CHECK(esp_codec_dev_set_in_gain(s_mic, MIC_GAIN_DB));
}

// ---- Touch (CST816S on the shared I2C bus; LCD board only) ----
#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
static i2c_master_dev_handle_t s_touch;

static bool touch_init(i2c_master_bus_handle_t bus) {
    gpio_set_direction(PIN_TP_RST, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_TP_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(PIN_TP_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(60));
    const i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = TOUCH_I2C_ADDR,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(bus, &cfg, &s_touch) != ESP_OK) {
        ESP_LOGW(TAG, "touch: i2c device add failed");
        s_touch = NULL;
        return false;
    }
    uint8_t reg = 0xA7, id = 0;
    if (i2c_master_transmit_receive(s_touch, &reg, 1, &id, 1, 50) != ESP_OK) {
        ESP_LOGW(TAG, "touch: CST816S not responding");
        return false;
    }
    ESP_LOGI(TAG, "touch: CST816S chip id 0x%02x", id);
    return true;
}

// CST816S register block 0x01..0x06: GestureID(0x01), FingerNum(0x02),
// XH(0x03), XL(0x04), YH(0x05), YL(0x06). Returns 1/0, or -1 on I2C error
// so a transient bus failure is not mistaken for a finger release.
static int touch_pressed_state(void) {
    if (!s_touch) return 0;
    uint8_t reg = 0x01;
    uint8_t d[6];
    if (i2c_master_transmit_receive(s_touch, &reg, 1, d, sizeof(d), 20) != ESP_OK) return -1;
    return d[1] > 0 ? 1 : 0;
}
#endif  // !CONFIG_FLOWMIC_BOARD_EPAPER_154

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

// USB re-pairing replaces the trusted computer key. Drop any active session immediately so the
// previous computer cannot keep receiving audio (peer_get() ignores timeout during a held talk).
static void session_invalidate(void) {
    xSemaphoreTake(s_peer_lock, portMAX_DELAY);
    s_session_valid = false;
    memset(s_session_key, 0, sizeof s_session_key);
    s_peer_seen_us = 0;
    memset(&s_peer, 0, sizeof s_peer);
    atomic_fetch_add(&s_session_gen, 1);
    xSemaphoreGive(s_peer_lock);
    ESP_LOGI("flowmic", "active session cleared by re-pair");
}

static void hdr_fill(pkt_hdr_t *h, uint8_t type, uint8_t flags, uint32_t seq) {
    memcpy(h->magic, "FMIC", 4);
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
    G_CANCEL,     // recording canceled by PLUS: ignore until the talk button is released
} gesture_t;

typedef struct {
    gesture_t state;
    int64_t press_us, release_us, latched_us;
    bool stop_pending, stop_submit, stop_cancel;
    int64_t stop_release_us;
} gesture_ctx_t;

#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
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
        if (pressed) {
            g->state = G_STOP;
            g->stop_pending = false;
            g->stop_submit = false;
            g->stop_cancel = false;
        } else if (now - g->latched_us > HANDSFREE_MAX_US) {
            g->state = G_IDLE;
        }
        break;
    case G_STOP:
        // One tap while hands-free = cancel; two taps = submit. Keep streaming
        // for CLICK_GAP_US so the second tap can be recognized.
        if (pressed) {
            if (g->stop_pending) {
                g->stop_pending = false;
                g->stop_submit = true;
            }
        } else if (g->stop_submit) {
            g->stop_submit = false;
            g->state = G_IDLE;
        } else if (g->stop_pending) {
            if (now - g->stop_release_us >= CLICK_GAP_US) {
                g->stop_pending = false;
                g->state = G_IDLE;
                g->stop_cancel = true;
            }
        } else {
            g->stop_pending = true;
            g->stop_release_us = now;
        }
        if (g->state == G_STOP && now - g->latched_us > HANDSFREE_MAX_US) {
            g->state = G_IDLE;
            g->stop_pending = false;
            g->stop_submit = false;
        }
        break;
    case G_CANCEL:
        g->stop_pending = false;
        g->stop_submit = false;
        if (!pressed) g->state = G_IDLE;
        break;
    }
}
#endif

#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
static bool ptt_pressed(void) {
#ifdef FLOWMIC_SELFTEST
    // Bench test build: simulate holding the button 8 s out of every 12 s, starting 10 s after boot.
    const int64_t s = esp_timer_get_time() / 1000000;
    if (s >= 10 && (s - 10) % 12 < 8) return true;
#endif
    return gpio_get_level(PIN_BTN_TALK) == 0;
}
#endif

static void gcm_iv(uint8_t iv[12], char stream0, char stream1, uint32_t seq);

static void audio_task(void *arg) {
    (void)arg;
    static int16_t in[FRAME_SAMPLES * 2];
    static int16_t pcm[FRAME_SAMPLES];
    static int16_t pcm16[FRAME_SAMPLES / 3];
    static uint8_t pkt[AUDIO_PACKET_LEN];
    pkt_hdr_t *hdr = (pkt_hdr_t *)pkt;
    uint32_t seq = 0;
    bool was_talking = false;
    gesture_ctx_t gesture = {.state = G_IDLE};

    uint8_t session_key[SESSION_KEY_LEN];
    uint32_t key_gen = 0;  // 0 means "no session key loaded yet"; s_session_gen starts at 0
    bool session_valid = false;

    // Wake-word session ("hey rick"): hands-free stream that stops itself on silence.
    bool wake_active = false;
    bool wake_speech = false;
    bool ww_streaming = false;
    static int16_t ww_pre[WAKE_PRE_N];
    int ww_pre_w = 0;
    int wake_hits = 0;
    int wake_peak = 0;
    int wake_tick = 0;
    int64_t ww_last_loud_us = 0;
    int64_t wake_start_us = 0, wake_last_speech_us = 0, wake_cooldown_until_us = 0;
    uint8_t ww_active_ring[WW_FRAMES] = {0};
    int ww_active_wr = 0;
    int ww_active_count = 0;
    int64_t last_wake_reject_log_us = 0;
    bool tap_pending = false;  // ePaper: first short BOOT tap waiting to see if a second follows
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
    bool talk_raw_prev = false;
    bool second_tap_down = false;
    int64_t talk_raw_press_us = 0;
    int64_t tap_release_us = 0;
#else
    bool enter_prev = false;
#endif
    uint32_t enter_seq = 0;
    uint32_t cancel_seq = 0;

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
        int frame_peak = 0;
        int64_t frame_sumsq = 0;
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            const int a = pcm[i] < 0 ? -pcm[i] : pcm[i];
            if (a > frame_peak) frame_peak = a;
            frame_sumsq += (int32_t)pcm[i] * (int32_t)pcm[i];
        }
        const int frame_rms = (int)sqrtf((float)frame_sumsq / (float)FRAME_SAMPLES);
        // 48 kHz -> 16 kHz for the wake-word front end (average of 3 samples).
        for (int i = 0; i < FRAME_SAMPLES / 3; i++) {
            pcm16[i] = (int16_t)(((int32_t)pcm[3 * i] + pcm[3 * i + 1] + pcm[3 * i + 2]) / 3);
        }

        const int64_t now = esp_timer_get_time();
        bool stop_cancel_event = false;
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
        bool tap_event = false;
        bool wake_submit_event = false;
#endif
        bool pressed;
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
        // BOOT: hold >=250 ms = PTT; short taps distinguish single (Enter/submit)
        // from double-click (hands-free latch). A single idle tap waits CLICK_GAP_US
        // so the second tap of a double-click can cancel the pending Enter.
        const bool raw_talk = gpio_get_level(PIN_BTN_TALK) == 0;
        const bool press_edge = raw_talk && !talk_raw_prev;
        const bool release_edge = !raw_talk && talk_raw_prev;
        if (press_edge) {
            talk_raw_press_us = now;
            if (gesture.state == G_LATCHED) {
                gesture.state = G_STOP;
                gesture.stop_pending = false;
                gesture.stop_submit = false;
                gesture.stop_cancel = false;
            } else if (gesture.state == G_STOP && gesture.stop_pending) {
                gesture.stop_pending = false;
                gesture.stop_submit = true;
            } else if (gesture.stop_pending && wake_active) {
                gesture.stop_pending = false;
                gesture.stop_submit = true;
            } else if (tap_pending && gesture.state == G_IDLE && !wake_active) {
                tap_pending = false;
                second_tap_down = true;
            }
        }
        if (raw_talk && gesture.state == G_IDLE && now - talk_raw_press_us >= EPAPER_PTT_HOLD_US) {
            second_tap_down = false;
            gesture.stop_pending = false;
            gesture.stop_submit = false;
            gesture.state = G_HOLD;
            gesture.press_us = talk_raw_press_us;
        }
        if (release_edge) {
            const int64_t held = now - talk_raw_press_us;
            if (gesture.state == G_HOLD || gesture.state == G_CANCEL) {
                gesture.state = G_IDLE;
            } else if (gesture.state == G_STOP) {
                if (gesture.stop_submit) {
                    gesture.stop_submit = false;
                    gesture.state = G_IDLE;  // double-tap while recording = submit
                    ESP_LOGI(TAG, "BOOT double-tap: submit");
                } else if (!gesture.stop_pending) {
                    gesture.stop_pending = true;
                    gesture.stop_release_us = now;
                }
            } else if (held < EPAPER_PTT_HOLD_US) {
                if (second_tap_down) {
                    second_tap_down = false;
                    gesture.state = G_LATCHED;
                    gesture.latched_us = now;
                    ESP_LOGI(TAG, "BOOT double-click: hands-free");
                } else if (wake_active) {
                    if (gesture.stop_submit) {
                        gesture.stop_submit = false;
                        wake_submit_event = true;  // double-tap during wake = submit
                    } else if (!gesture.stop_pending) {
                        gesture.stop_pending = true;
                        gesture.stop_release_us = now;
                    }
                } else if (gesture.state == G_IDLE) {
                    tap_pending = true;
                    tap_release_us = now;
                }
            }
            second_tap_down = false;
        }
        talk_raw_prev = raw_talk;
        pressed = raw_talk;
        if (tap_pending && !raw_talk && gesture.state == G_IDLE && !wake_active &&
            now - tap_release_us >= CLICK_GAP_US) {
            tap_pending = false;
            tap_event = true;
        }
        if (gesture.stop_pending && !raw_talk && now - gesture.stop_release_us >= CLICK_GAP_US) {
            gesture.stop_pending = false;
            gesture.stop_submit = false;
            if (wake_active) {
                stop_cancel_event = true;
            } else if (gesture.state == G_STOP) {
                gesture.state = G_IDLE;
                stop_cancel_event = true;
            }
        }
        if (gesture.state == G_LATCHED && now - gesture.latched_us > HANDSFREE_MAX_US) {
            gesture.state = G_IDLE;
            gesture.stop_pending = false;
            gesture.stop_submit = false;
        }
        if (gesture.state == G_CANCEL && !raw_talk) {
            gesture.state = G_IDLE;
            gesture.stop_pending = false;
            gesture.stop_submit = false;
        }
#else
        pressed = ptt_pressed();
        gesture_step(&gesture, pressed, now);
        if (gesture.stop_cancel) {
            gesture.stop_cancel = false;
            stop_cancel_event = true;
        }
#endif
        struct sockaddr_in dst;
        const bool have_peer = peer_get(&dst, was_talking);
        if (!have_peer && !pressed) gesture.state = G_IDLE;  // nobody listening: don't latch

        const uint32_t gen = atomic_load_explicit(&s_session_gen, memory_order_acquire);
        if (gen != key_gen) {
            xSemaphoreTake(s_peer_lock, portMAX_DELAY);
            memcpy(session_key, s_session_key, SESSION_KEY_LEN);
            session_valid = s_session_valid;
            xSemaphoreGive(s_peer_lock);
            key_gen = gen;
            if (session_valid) {
                xSemaphoreTake(s_gcm_lock, portMAX_DELAY);
                // Re-init: IDF's HW GCM computes the GHASH key H only once per context
                // (gcm_state == INIT), so a re-keyed context would otherwise reuse the old H.
                mbedtls_gcm_init(&s_gcm_audio);
                mbedtls_gcm_setkey(&s_gcm_audio, MBEDTLS_CIPHER_ID_AES, session_key, SESSION_KEY_LEN * 8);
                xSemaphoreGive(s_gcm_lock);
            }
        }

        // A button gesture takes over from an auto-started wake session.
        if (wake_active && gesture.state != G_IDLE) {
            ESP_LOGI(TAG, "wake session end (button)");
            wake_active = false;
            wake_cooldown_until_us = now + 1 * 1000 * 1000LL;
        }

        // Wake-word detection while idle, enabled and past the 1 s cooldown.
        // Quiet rooms skip the FFT/mel front end entirely; a 512 ms pre-roll is flushed
        // when audio becomes loud so the model still sees the full wake phrase.
        const bool wake_on = atomic_load(&s_wake_on);
        const bool wake_eligible = wake_on && gesture.state == G_IDLE && !wake_active && !tap_pending &&
                                   now >= wake_cooldown_until_us && now >= WAKE_BOOT_GUARD_US;
        for (int i = 0; i < FRAME_SAMPLES / 3; i++) {
            ww_pre[ww_pre_w] = pcm16[i];
            ww_pre_w = (ww_pre_w + 1) & (WAKE_PRE_N - 1);
        }
        wake_peak = (wake_peak * 127) >> 7;
        // Rolling 800 ms activity window (10 ms frames): a table knock / handling
        // transient is short and impulse-shaped (high peak, low RMS and high crest factor),
        // while "hey rick" sustains speech-level energy. Impulse frames do not count.
        const bool frame_active = frame_peak >= WAKE_SPEECH_PEAK &&
                                  frame_rms >= WAKE_SPEECH_RMS &&
                                  frame_peak <= WAKE_TAP_CREST * frame_rms;
        ww_active_count -= ww_active_ring[ww_active_wr];
        ww_active_ring[ww_active_wr] = frame_active ? 1 : 0;
        ww_active_count += frame_active ? 1 : 0;
        ww_active_wr++;
        if (ww_active_wr >= WW_FRAMES) ww_active_wr = 0;
        if (frame_peak >= TOUCH_LOUD_PEAK) atomic_store(&s_last_loud_us, now);
        if (wake_eligible) {
            if (frame_peak > wake_peak) wake_peak = frame_peak;
            if (frame_peak >= WAKE_ACTIVITY_PEAK) ww_last_loud_us = now;
        }
        const bool ww_active = wake_eligible && ww_last_loud_us &&
                               (now - ww_last_loud_us < WAKE_HOLD_US);
        if (ww_active) {
            if (!ww_streaming) {
                ww_streaming = true;
                ww_reset();
                const int first = WAKE_PRE_N - ww_pre_w;
                ww_push_16k(ww_pre + ww_pre_w, first);
                if (ww_pre_w) ww_push_16k(ww_pre, ww_pre_w);
            } else {
                ww_push_16k(pcm16, FRAME_SAMPLES / 3);
            }
            if (++wake_tick >= 5) {  // score every 50 ms: inference takes ~32 ms on this board
                wake_tick = 0;
                if (ww_ready() && wake_peak >= WAKE_ACTIVITY_PEAK) {
                    const float sc = ww_score();
                    if (sc >= WW_THRESHOLD) {
                        if (ww_active_count >= WAKE_MIN_ACTIVE_FRAMES) {
                            if (++wake_hits >= WW_TRIGGER_COUNT) {
                                wake_hits = 0;
                                if (wake_peak >= WAKE_MIN_PEAK && have_peer && session_valid) {
                                    const int hit_peak = wake_peak;
                                    wake_active = true;
                                    wake_speech = false;
                                    wake_start_us = now;
                                    wake_last_speech_us = now;
                                    wake_peak = 0;
                                    ww_last_loud_us = 0;
                                    ww_reset();
                                    ESP_LOGI(TAG, "wake word: hey rick (score %.2f peak %d active %d)", sc, hit_peak, ww_active_count);
                                } else if (now - last_wake_reject_log_us > 1000 * 1000LL) {
                                    last_wake_reject_log_us = now;
                                    ESP_LOGI(TAG, "wake candidate rejected (score %.2f peak %d active %d; peak/peer/session)", sc, wake_peak, ww_active_count);
                                }
                            }
                        } else {
                            if (now - last_wake_reject_log_us > 1000 * 1000LL) {
                                last_wake_reject_log_us = now;
                                ESP_LOGI(TAG, "wake candidate rejected (score %.2f peak %d active %d; activity)", sc, wake_peak, ww_active_count);
                            }
                            wake_hits = 0;
                        }
                    } else {
                        wake_hits = 0;
                    }
                } else {
                    wake_hits = 0;
                }
            }
        } else {
            if (ww_streaming) {
                ww_streaming = false;
                ww_reset();
            }
            wake_tick = 0;
            wake_hits = 0;
        }

        // Auto-stop the wake session: silence after speech, no speech at all, peer lost, max length.
        if (wake_active) {
            if (frame_peak >= WAKE_SPEECH_PEAK) {
                wake_speech = true;
                wake_last_speech_us = now;
            }
            const char *why = NULL;
            if (!have_peer) why = "peer lost";
            else if (!wake_speech && now - wake_start_us >= WAKE_NO_SPEECH_US) why = "no speech";
            else if (wake_speech && now - wake_last_speech_us >= WAKE_SILENCE_US) why = "silence";
            else if (now - wake_start_us >= WAKE_SESSION_MAX_US) why = "timeout";
            if (why && gesture.stop_pending) why = NULL;  // wait out BOOT tap decision
            if (why) {
                ESP_LOGI(TAG, "wake session end (%s)", why);
                wake_active = false;
                wake_cooldown_until_us = now + 1 * 1000 * 1000LL;
                ww_reset();
                ww_streaming = false;
            }
        }

        // Submit/Cancel: a single BOOT tap while recording cancels (Escape); a BOOT double-tap
        // while recording submits (ends stream so the receiver drains audio, releases Fn, and
        // Wispr pastes). Idle BOOT tap = Enter. LCD PLUS tap still cancels while recording and
        // taps Return while idle; ePaper PWR tap cancels while recording.
        const bool recording = gesture.state != G_IDLE || wake_active;
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
        const bool pwr_cancel = atomic_exchange(&s_cancel_request, false);
        const bool boot_submit = wake_submit_event && wake_active;
        const bool cancel_event = (pwr_cancel && recording) || stop_cancel_event;
        const bool enter_event = tap_event && !recording;
        if (tap_event) ESP_LOGI(TAG, "BOOT tap: enter");
        if (stop_cancel_event) ESP_LOGI(TAG, "BOOT tap: cancel");
        if (wake_submit_event) ESP_LOGI(TAG, "BOOT double-tap: submit");
        if (pwr_cancel) ESP_LOGI(TAG, "PWR tap: %s", recording ? "cancel" : "ignored");
        if (boot_submit) {
            wake_active = false;
            wake_speech = false;
            wake_cooldown_until_us = now + 1 * 1000 * 1000LL;
            ww_reset();
            ww_streaming = false;
            ESP_LOGI(TAG, "wake session end (BOOT submit)");
        }
#else
        const bool enter_down = gpio_get_level(PIN_BTN_ENTER) == 0;
        const bool enter_event = enter_down && !enter_prev;
        enter_prev = enter_down;
        const bool cancel_event = (enter_event && recording) || stop_cancel_event;
        const bool boot_submit = false;
        (void)boot_submit;
#endif
        if (cancel_event) {
            if (have_peer && session_valid) {
                uint8_t cpkt[CANCEL_PACKET_LEN];
                pkt_hdr_t *ch = (pkt_hdr_t *)cpkt;
                hdr_fill(ch, PKT_CANCEL, 0, cancel_seq);
                uint8_t civ[12];
                gcm_iv(civ, 'A', 'X', cancel_seq);
                uint8_t dummy = 0;
                xSemaphoreTake(s_gcm_lock, portMAX_DELAY);
                const int crc = mbedtls_gcm_crypt_and_tag(&s_gcm_audio, MBEDTLS_GCM_ENCRYPT, 0, civ, sizeof(civ),
                                                          cpkt, sizeof(pkt_hdr_t), &dummy, &dummy, GCM_TAG_LEN,
                                                          cpkt + sizeof(pkt_hdr_t));
                xSemaphoreGive(s_gcm_lock);
                if (crc == 0 && sendto(s_sock, cpkt, sizeof(cpkt), 0, (struct sockaddr *)&dst, sizeof(dst)) >= 0) {
                    ESP_LOGI(TAG, "cancel sent");
                    cancel_seq++;
                } else {
                    ESP_LOGW(TAG, "cancel send failed");
                }
            } else {
                ESP_LOGI(TAG, "cancel ignored: no session");
            }
            if (wake_active) {
                wake_active = false;
                wake_speech = false;
                wake_cooldown_until_us = now + 1 * 1000 * 1000LL;
                ww_reset();
                ww_streaming = false;
            }
            gesture.state = G_CANCEL;  // stop streaming immediately; wait out a held button
            gesture.stop_pending = false;
            gesture.stop_submit = false;
            ESP_LOGI(TAG, "recording canceled");
        } else if (enter_event) {
            if (have_peer && session_valid) {
                uint8_t epkt[ENTER_PACKET_LEN];
                pkt_hdr_t *eh = (pkt_hdr_t *)epkt;
                hdr_fill(eh, PKT_ENTER, 0, enter_seq);
                uint8_t eiv[12];
                gcm_iv(eiv, 'A', 'E', enter_seq);
                uint8_t dummy = 0;
                xSemaphoreTake(s_gcm_lock, portMAX_DELAY);
                const int erc = mbedtls_gcm_crypt_and_tag(&s_gcm_audio, MBEDTLS_GCM_ENCRYPT, 0, eiv, sizeof(eiv),
                                                          epkt, sizeof(pkt_hdr_t), &dummy, &dummy, GCM_TAG_LEN,
                                                          epkt + sizeof(pkt_hdr_t));
                xSemaphoreGive(s_gcm_lock);
                if (erc == 0 && sendto(s_sock, epkt, sizeof(epkt), 0, (struct sockaddr *)&dst, sizeof(dst)) >= 0) {
                    ESP_LOGI(TAG, "enter sent");
                    enter_seq++;
                } else {
                    ESP_LOGW(TAG, "enter send failed");
                }
            } else {
                ESP_LOGI(TAG, "enter ignored: no session");
            }
        }

        const bool handsfree = gesture.state == G_LATCH_ARM || gesture.state == G_LATCHED ||
                               gesture.state == G_STOP || wake_active;
        const bool ptt = (gesture.state != G_IDLE && gesture.state != G_CANCEL) || wake_active;
        const bool talking = ptt && have_peer;
        atomic_store(&s_ptt, ptt);
        atomic_store(&s_handsfree, handsfree);

        if (talking != was_talking) {
            // Power save delays the radio; keep it awake only while streaming.
            esp_wifi_set_ps(talking ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
            ESP_LOGI(TAG, "talk %s", talking ? "start" : "end");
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

// HKDF-SHA256 producing 32 bytes: extract (salt = client||device nonce, ikm = ECDH shared
// secret), then one expand block T(1) = HMAC(PRK, info || 0x01). Matches CryptoKit HKDF.
static bool session_key_derive(const uint8_t client_nonce[CLIENT_NONCE_LEN],
                               const uint8_t shared[32], uint8_t out[SESSION_KEY_LEN]) {
    static const char info[] = "flowmic v4 session";
    uint8_t salt[CLIENT_NONCE_LEN + DEVICE_NONCE_LEN];
    memcpy(salt, client_nonce, CLIENT_NONCE_LEN);
    memcpy(salt + CLIENT_NONCE_LEN, s_device_nonce, DEVICE_NONCE_LEN);
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md) return false;
    uint8_t prk[32];
    int rc = mbedtls_md_hmac(md, salt, sizeof(salt), shared, 32, prk);
    if (rc != 0) return false;
    uint8_t expand[sizeof(info) - 1 + 1];
    memcpy(expand, info, sizeof(info) - 1);
    expand[sizeof(info) - 1] = 0x01;
    rc = mbedtls_md_hmac(md, prk, sizeof(prk), expand, sizeof(expand), out);
    memset(prk, 0, sizeof(prk));
    return rc == 0;
}

// 12-byte GCM IV: 2-char stream prefix ('A','C' ACK, 'A','U' audio, 'A','E' enter,
// 'A','X' cancel), 2 zeros, uint64 LE seq. Prefixes must stay distinct per direction/key.
static void gcm_iv(uint8_t iv[12], char stream0, char stream1, uint32_t seq) {
    iv[0] = (uint8_t)stream0;
    iv[1] = (uint8_t)stream1;
    iv[2] = 0;
    iv[3] = 0;
    for (int i = 0; i < 4; i++) iv[4 + i] = (uint8_t)(seq >> (8 * i));
    memset(iv + 8, 0, 4);
}

// ---------------------------------------------------------------- network

// Saved Wi-Fi networks live in their own NVS namespace ("wifi"), so normal
// firmware reflashes keep them and pairing/identity NVS is never touched.
#define WIFI_MAX_NETS 8
typedef struct {
    char ssid[33];
    char pass[65];
} wifi_net_t;
typedef struct {
    uint32_t version;
    uint8_t count;
    uint8_t reserved[3];
    wifi_net_t nets[WIFI_MAX_NETS];
} wifi_store_t;

static wifi_store_t s_wifi_nets;
static TaskHandle_t s_wifi_mgr;

static bool wifi_store_upsert(const char *ssid, const char *pass) {
    if (!ssid || !pass || !ssid[0] || strlen(ssid) > 32 || strlen(pass) > 64) return false;
    for (unsigned i = 0; i < s_wifi_nets.count; i++) {
        if (strcmp(s_wifi_nets.nets[i].ssid, ssid) == 0) {
            if (strcmp(s_wifi_nets.nets[i].pass, pass) == 0) return false;
            strlcpy(s_wifi_nets.nets[i].pass, pass, sizeof s_wifi_nets.nets[i].pass);
            return true;
        }
    }
    if (s_wifi_nets.count >= WIFI_MAX_NETS) {
        memmove(&s_wifi_nets.nets[0], &s_wifi_nets.nets[1],
                sizeof(wifi_net_t) * (WIFI_MAX_NETS - 1));
        s_wifi_nets.count = WIFI_MAX_NETS - 1;
    }
    wifi_net_t *n = &s_wifi_nets.nets[s_wifi_nets.count++];
    strlcpy(n->ssid, ssid, sizeof n->ssid);
    strlcpy(n->pass, pass, sizeof n->pass);
    return true;
}

static bool wifi_store_valid(void) {
    if (s_wifi_nets.version != 1 || s_wifi_nets.count > WIFI_MAX_NETS) return false;
    for (unsigned i = 0; i < s_wifi_nets.count; i++) {
        if (!s_wifi_nets.nets[i].ssid[0] || s_wifi_nets.nets[i].ssid[32] || s_wifi_nets.nets[i].pass[64])
            return false;
    }
    return true;
}

static void wifi_store_save(void) {
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "wifi: nvs open failed");
        return;
    }
    esp_err_t err = nvs_set_blob(h, "nets", &s_wifi_nets, sizeof s_wifi_nets);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK) ESP_LOGW(TAG, "wifi: nvs save failed: %s", esp_err_to_name(err));
    nvs_close(h);
}

static void wifi_store_load(void) {
    memset(&s_wifi_nets, 0, sizeof s_wifi_nets);
    s_wifi_nets.version = 1;
    bool reset = false;
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) == ESP_OK) {
        wifi_store_t tmp;
        size_t sz = sizeof tmp;
        if (nvs_get_blob(h, "nets", &tmp, &sz) == ESP_OK && sz == sizeof tmp) {
            memcpy(&s_wifi_nets, &tmp, sizeof tmp);
            if (!wifi_store_valid()) {
                memset(&s_wifi_nets, 0, sizeof s_wifi_nets);
                s_wifi_nets.version = 1;
                reset = true;
            }
        } else {
            reset = true;
        }
        nvs_close(h);
    } else {
        reset = true;
    }
    if (reset) wifi_store_save();
    ESP_LOGI(TAG, "wifi: %u saved network(s)", (unsigned)s_wifi_nets.count);
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        atomic_store(&s_wifi_up, false);
        ESP_LOGW(TAG, "wifi disconnected, reason %d", ((wifi_event_sta_disconnected_t *)data)->reason);
        if (s_wifi_mgr) xTaskNotifyGive(s_wifi_mgr);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ESP_LOGI(TAG, "got ip " IPSTR, IP2STR(&((ip_event_got_ip_t *)data)->ip_info.ip));
        atomic_store(&s_wifi_up, true);
        if (s_wifi_mgr) xTaskNotifyGive(s_wifi_mgr);
    }
}

static bool wifi_connect_best(void) {
    if (s_wifi_nets.count == 0) return false;
    static wifi_ap_record_t recs[24];
    wifi_scan_config_t sc = {0};
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 30;
    sc.scan_time.active.max = 120;
    esp_err_t err = esp_wifi_scan_start(&sc, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi scan start failed: %s", esp_err_to_name(err));
        return false;
    }
    uint16_t total = 0;
    esp_wifi_scan_get_ap_num(&total);
    uint16_t n = total > 24 ? 24 : total;
    if (n == 0) {
        esp_wifi_clear_ap_list();
        ESP_LOGI(TAG, "wifi: no access points found");
        return false;
    }
    err = esp_wifi_scan_get_ap_records(&n, recs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi scan results failed: %s", esp_err_to_name(err));
        return false;
    }
    int best_net = -1, best_rssi = -128;
    for (uint16_t i = 0; i < n; i++) {
        for (unsigned j = 0; j < s_wifi_nets.count; j++) {
            if (recs[i].ssid[0] &&
                strcmp((const char *)recs[i].ssid, s_wifi_nets.nets[j].ssid) == 0 &&
                recs[i].authmode >= WIFI_AUTH_WPA2_PSK &&
                recs[i].rssi > best_rssi) {
                best_net = (int)j;
                best_rssi = recs[i].rssi;
                break;
            }
        }
    }
    if (best_net < 0) {
        ESP_LOGI(TAG, "wifi: none of %u saved networks in range", (unsigned)s_wifi_nets.count);
        return false;
    }
    wifi_config_t cfg = {0};
    strlcpy((char *)cfg.sta.ssid, s_wifi_nets.nets[best_net].ssid, sizeof cfg.sta.ssid);
    strlcpy((char *)cfg.sta.password, s_wifi_nets.nets[best_net].pass, sizeof cfg.sta.password);
    // Refuse open/WEP/WPA1 downgrade; accept WPA2/WPA3 and enable PMF when the AP supports it.
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi set_config failed: %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "wifi: connecting to \"%s\" (rssi %d)", s_wifi_nets.nets[best_net].ssid, best_rssi);
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi connect failed: %s", esp_err_to_name(err));
        return false;
    }
    return true;
}

static void wifi_mgr_task(void *arg) {
    (void)arg;
    for (;;) {
        if (atomic_load(&s_wifi_up)) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (!wifi_connect_best()) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000));
            continue;
        }
        for (int i = 0; i < 30 && !atomic_load(&s_wifi_up); i++) {
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500)) > 0 && !atomic_load(&s_wifi_up)) break;
        }
        if (!atomic_load(&s_wifi_up)) {
            esp_wifi_disconnect();
            vTaskDelay(pdMS_TO_TICKS(300));
        }
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool unhex_token(const char *hex, char *out, size_t cap) {
    const size_t n = strlen(hex);
    if (n == 0 || (n & 1) || n / 2 >= cap) return false;
    for (size_t i = 0; i < n / 2; i++) {
        const int hi = hex_val(hex[i * 2]);
        const int lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (char)((hi << 4) | lo);
    }
    out[n / 2] = '\0';
    return true;
}

static bool unhex_fixed(const char *hex, uint8_t *out, size_t len) {
    if (strlen(hex) != len * 2) return false;
    for (size_t i = 0; i < len; i++) {
        const int hi = hex_val(hex[i * 2]);
        const int lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static void hex_encode(const uint8_t *in, size_t len, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        out[i * 2] = digits[in[i] >> 4];
        out[i * 2 + 1] = digits[in[i] & 0x0f];
    }
    out[len * 2] = '\0';
}

static void wake_setting_save(bool on);

// Runtime provisioning over the trusted physical USB console:
//   FLOWMIC_WIFI <hex(ssid)> <hex(password)>   store Wi-Fi credentials in NVS ("wifi")
//   FLOWMIC_PAIR <hex(mac_pub)>                pin/replace the computer's P-256 public key
//   FLOWMIC_WAKE <0|1>                         disable/enable the wake word (persisted in NVS)
// The device stores no computer secret: only its own private key, the computer's public
// key, and Wi-Fi credentials. Wi-Fi and pairing survive normal reflashes; `--erase` wipes them.
static void wifi_provision_task(void *arg) {
    (void)arg;
    // The default USB Serial/JTAG VFS path drops console input until the interrupt-driven
    // driver is installed and selected; without this fgets(stdin) never sees provisioning lines.
    usb_serial_jtag_driver_config_t usj_cfg = {.rx_buffer_size = 1024, .tx_buffer_size = 1024};
    const esp_err_t usj_err = usb_serial_jtag_driver_install(&usj_cfg);
    if (usj_err == ESP_OK) {
        usb_serial_jtag_vfs_use_driver();
        ESP_LOGI(TAG, "usb provisioning console ready");
    } else {
        ESP_LOGW(TAG, "usb provisioning console unavailable: %s", esp_err_to_name(usj_err));
    }
    setvbuf(stdin, NULL, _IONBF, 0);
    char line[384];
    while (fgets(line, sizeof line, stdin)) {
        char *save = NULL;
        char *cmd = strtok_r(line, " \t\r\n", &save);
        char *arg1 = strtok_r(NULL, " \t\r\n", &save);
        char *arg2 = strtok_r(NULL, " \t\r\n", &save);
        if (!cmd) continue;
        if (strcmp(cmd, "FLOWMIC_WIFI") == 0) {
            char ssid[33] = {0};
            char pass[65] = {0};
            const bool ok = arg1 && arg2 &&
                            unhex_token(arg1, ssid, sizeof ssid) &&
                            unhex_token(arg2, pass, sizeof pass) &&
                            strlen(ssid) >= 1 && strlen(ssid) <= 32 &&
                            strlen(pass) >= 8 && strlen(pass) <= 63;
            if (!ok) {
                printf("FLOWMIC_WIFI_ERR\n");
                fflush(stdout);
                continue;
            }
            if (wifi_store_upsert(ssid, pass)) wifi_store_save();
            ESP_LOGI(TAG, "wifi: provisioned network (%u saved)", (unsigned)s_wifi_nets.count);
            printf("FLOWMIC_WIFI_OK\n");
            fflush(stdout);
            if (s_wifi_mgr) xTaskNotifyGive(s_wifi_mgr);
        } else if (strcmp(cmd, "FLOWMIC_PAIR") == 0) {
            uint8_t mac_pub[MAC_PUB_LEN] = {0};
            const uint8_t *dev_pub = identity_device_pub();
            if (!arg1 || arg2 || !dev_pub || !unhex_fixed(arg1, mac_pub, sizeof mac_pub) ||
                !identity_pair_mac(mac_pub)) {
                printf("FLOWMIC_PAIR_ERR\n");
                fflush(stdout);
                continue;
            }
            session_invalidate();
            char dev_hex[MAC_PUB_LEN * 2 + 1];
            hex_encode(dev_pub, MAC_PUB_LEN, dev_hex);
            printf("FLOWMIC_PAIR_OK %s\n", dev_hex);
            fflush(stdout);
        } else if (strcmp(cmd, "FLOWMIC_WAKE") == 0) {
            bool on;
            if (!arg1 || arg2 || (strcmp(arg1, "0") != 0 && strcmp(arg1, "1") != 0)) {
                printf("FLOWMIC_WAKE_ERR\n");
                fflush(stdout);
                continue;
            }
            on = strcmp(arg1, "1") == 0;
            atomic_store(&s_wake_on, on);
            wake_setting_save(on);
            ESP_LOGI(TAG, "wake word: %s (serial)", on ? "enabled" : "disabled");
            printf("FLOWMIC_WAKE_OK %s\n", on ? "on" : "off");
            fflush(stdout);
        }
    }
    vTaskDelete(NULL);
}

static void wifi_init(void) {
    wifi_store_load();
    esp_netif_create_default_wifi_sta();
    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
    wifi_config_t cfg = {0};
    cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    if (s_wifi_nets.count) {
        strlcpy((char *)cfg.sta.ssid, s_wifi_nets.nets[0].ssid, sizeof(cfg.sta.ssid));
        strlcpy((char *)cfg.sta.password, s_wifi_nets.nets[0].pass, sizeof(cfg.sta.password));
    }
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    xTaskCreate(wifi_mgr_task, "wifi_mgr", 6144, NULL, 4, &s_wifi_mgr);
    xTaskCreate(wifi_provision_task, "wifi_prov", 4096, NULL, 4, NULL);

    ESP_ERROR_CHECK(mdns_init());
    char host[64];
    char fp[IDENTITY_FP_LEN] = {0};
    const uint8_t *dev_pub = identity_device_pub();
    if (dev_pub) identity_fingerprint(dev_pub, fp);
    if (fp[0]) snprintf(host, sizeof host, "%s-%.8s", CONFIG_FLOWMIC_MDNS_HOST, fp);
    else snprintf(host, sizeof host, "%s", CONFIG_FLOWMIC_MDNS_HOST);
    ESP_ERROR_CHECK(mdns_hostname_set(host));
    ESP_ERROR_CHECK(mdns_instance_name_set("Flow Mic"));
    mdns_txt_item_t txt[] = {{"board", BOARD_MDNS_TXT}, {"proto", "4"}};
    ESP_ERROR_CHECK(mdns_service_add(NULL, "_flowmic", "_udp", UDP_PORT, txt, 2));
    ESP_LOGI(TAG, "mdns: %s.local (%s)", host, BOARD_NAME);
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
    bool bad_sig_logged = false;
    bool unknown_pc_logged = false;
    bool unpaired_logged = false;

    // Per-boot ephemeral ECDH key; private half stays in RAM only.
    uint8_t dev_eph_priv[EPH_PRIV_LEN];
    uint8_t dev_eph_pub[MAC_PUB_LEN];
    if (!identity_ecdh_keygen(dev_eph_priv, dev_eph_pub)) {
        ESP_LOGE(TAG, "ephemeral key init failed");
        vTaskDelete(NULL);
        return;
    }

    for (;;) {
        uint8_t buf[384];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(s_sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
        if (n != (int)SUBSCRIBE_PACKET_LEN) continue;
        const pkt_hdr_t *in = (const pkt_hdr_t *)buf;
        if (memcmp(in->magic, "FMIC", 4) != 0 || in->version != PROTO_VERSION ||
            in->type != PKT_SUBSCRIBE || in->flags != 0) {
            continue;
        }

        const uint8_t *client_nonce = buf + sizeof(pkt_hdr_t);
        const uint8_t *mac_eph_pub = client_nonce + CLIENT_NONCE_LEN;
        const uint8_t *mac_pub = mac_eph_pub + MAC_PUB_LEN;
        const uint8_t *sig_mac = mac_pub + MAC_PUB_LEN;

        // sig_mac over "FMICHELLO4" || header || client_nonce || mac_eph_pub || mac_pub.
        uint8_t hello_t[10 + sizeof(pkt_hdr_t) + CLIENT_NONCE_LEN + MAC_PUB_LEN + MAC_PUB_LEN];
        size_t hello_off = 0;
        memcpy(hello_t + hello_off, "FMICHELLO4", 10); hello_off += 10;
        memcpy(hello_t + hello_off, buf, sizeof(pkt_hdr_t) + CLIENT_NONCE_LEN + MAC_PUB_LEN + MAC_PUB_LEN);
        hello_off += sizeof(pkt_hdr_t) + CLIENT_NONCE_LEN + MAC_PUB_LEN + MAC_PUB_LEN;
        if (!identity_verify(mac_pub, hello_t, hello_off, sig_mac)) {
            if (!bad_sig_logged) {
                ESP_LOGW(TAG, "subscribe rejected: bad signature");
                bad_sig_logged = true;
            }
            continue;
        }
        bad_sig_logged = false;

        // Pairing is established out-of-band over trusted USB (FLOWMIC_PAIR); never TOFU
        // over Wi-Fi. Only the pinned computer key is accepted.
        if (!identity_is_paired()) {
            if (!unpaired_logged) {
                ESP_LOGW(TAG, "subscribe rejected: device not paired (run scripts/pair-device.sh over USB)");
                unpaired_logged = true;
            }
            continue;
        }
        if (!identity_mac_matches(mac_pub)) {
            if (!unknown_pc_logged) {
                char fp[IDENTITY_FP_LEN];
                identity_fingerprint(mac_pub, fp);
                ESP_LOGW(TAG, "subscribe rejected: unpaired computer %s", fp);
                unknown_pc_logged = true;
            }
            continue;
        }
        unknown_pc_logged = false;
        unpaired_logged = false;

        // Replay guard: same client nonce must use a strictly newer seq.
        if (have_client && memcmp(last_client, client_nonce, CLIENT_NONCE_LEN) == 0 && in->seq <= last_sub_seq) continue;

        uint8_t shared[32];
        if (!identity_ecdh_shared(dev_eph_priv, mac_eph_pub, shared)) {
            ESP_LOGW(TAG, "subscribe rejected: invalid ephemeral key");
            continue;
        }
        uint8_t key[SESSION_KEY_LEN];
        const bool derived = session_key_derive(client_nonce, shared, key);
        mbedtls_platform_zeroize(shared, sizeof(shared));
        if (!derived) {
            ESP_LOGW(TAG, "session key derive failed");
            continue;
        }
        const int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_peer_lock, portMAX_DELAY);
        const bool changed = s_peer.sin_addr.s_addr != from.sin_addr.s_addr || s_peer.sin_port != from.sin_port;
        s_peer = from;
        s_peer_seen_us = now;
        memcpy(s_session_key, key, SESSION_KEY_LEN);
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

        // ACK: header || client_nonce || device_nonce || dev_eph_pub || dev_pub || sig_dev || GCM tag.
        uint8_t ack[ACK_PACKET_LEN];
        pkt_hdr_t *ah = (pkt_hdr_t *)ack;
        hdr_fill(ah, PKT_ACK, 0, ack_seq);
        uint8_t *ack_cn = ack + sizeof(pkt_hdr_t);
        uint8_t *ack_dn = ack_cn + CLIENT_NONCE_LEN;
        uint8_t *ack_dev_eph = ack_dn + DEVICE_NONCE_LEN;
        uint8_t *ack_devpub = ack_dev_eph + MAC_PUB_LEN;
        uint8_t *ack_sig = ack_devpub + MAC_PUB_LEN;
        uint8_t *ack_tag = ack_sig + SIG_FIELD_LEN;
        memcpy(ack_cn, client_nonce, CLIENT_NONCE_LEN);
        memcpy(ack_dn, s_device_nonce, DEVICE_NONCE_LEN);
        memcpy(ack_dev_eph, dev_eph_pub, MAC_PUB_LEN);
        const uint8_t *dev_pub = identity_device_pub();
        if (!dev_pub) {
            ESP_LOGE(TAG, "ack failed: device identity unavailable");
            continue;
        }
        memcpy(ack_devpub, dev_pub, MAC_PUB_LEN);

        // sig_dev over "FMICACK4" || header || client_nonce || device_nonce ||
        // mac_eph_pub || dev_eph_pub || dev_pub || mac_pub.
        uint8_t ack_t[8 + sizeof(pkt_hdr_t) + CLIENT_NONCE_LEN + DEVICE_NONCE_LEN +
                      MAC_PUB_LEN + MAC_PUB_LEN + MAC_PUB_LEN + MAC_PUB_LEN];
        size_t off = 0;
        memcpy(ack_t + off, "FMICACK4", 8); off += 8;
        memcpy(ack_t + off, ack, sizeof(pkt_hdr_t)); off += sizeof(pkt_hdr_t);
        memcpy(ack_t + off, client_nonce, CLIENT_NONCE_LEN); off += CLIENT_NONCE_LEN;
        memcpy(ack_t + off, s_device_nonce, DEVICE_NONCE_LEN); off += DEVICE_NONCE_LEN;
        memcpy(ack_t + off, mac_eph_pub, MAC_PUB_LEN); off += MAC_PUB_LEN;
        memcpy(ack_t + off, dev_eph_pub, MAC_PUB_LEN); off += MAC_PUB_LEN;
        memcpy(ack_t + off, dev_pub, MAC_PUB_LEN); off += MAC_PUB_LEN;
        memcpy(ack_t + off, mac_pub, MAC_PUB_LEN); off += MAC_PUB_LEN;
        if (!identity_sign(ack_t, off, ack_sig)) {
            ESP_LOGW(TAG, "ack sign failed");
            continue;
        }

        // AES-GCM tag over empty plaintext, AAD = bytes 0..ACK_AAD_LEN-1.
        uint8_t iv[12];
        gcm_iv(iv, 'A', 'C', ack_seq);
        ack_seq++;
        uint8_t dummy = 0;
        xSemaphoreTake(s_gcm_lock, portMAX_DELAY);
        // Re-init before re-keying; see audio_task: HW GCM caches H per context until init.
        mbedtls_gcm_init(&s_gcm_ack);
        const int gcm_rc = mbedtls_gcm_setkey(&s_gcm_ack, MBEDTLS_CIPHER_ID_AES, key, SESSION_KEY_LEN * 8) == 0
                               ? mbedtls_gcm_crypt_and_tag(&s_gcm_ack, MBEDTLS_GCM_ENCRYPT, 0, iv, sizeof(iv), ack, ACK_AAD_LEN,
                                                           &dummy, &dummy, GCM_TAG_LEN, ack_tag)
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
            const int bat_mv = mv * BAT_ADC_MULT;
            int pct = (bat_mv - 3300) * 100 / (4200 - 3300);
            pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
            atomic_store(&s_battery, pct);
        }
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
        atomic_store(&s_charging, false);  // no charger-status GPIO wired on the ePaper V2 board
#else
        atomic_store(&s_charging, gpio_get_level(PIN_CHARGING) == 0);
#endif
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
}

// Hold BOOT + PWR together for 3 s to cut the battery latch. On USB power the board
// stays on; latch power is restored once both buttons are released.
static void power_off(void) {
    ESP_LOGI(TAG, "power off (BOOT+PWR)");
#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
    gpio_set_level(PIN_LCD_BL, 0);
    lcd_rect(0, 0, LCD_W, LCD_H, C_BLACK);
    vTaskDelay(pdMS_TO_TICKS(100));
#endif
    gpio_set_level(PIN_POWER_LATCH, 0);
    while (gpio_get_level(PIN_BTN_PWR) == 0 || gpio_get_level(PIN_BTN_TALK) == 0) {
        vTaskDelay(pdMS_TO_TICKS(50));  // still alive: USB powered
    }
    gpio_set_level(PIN_POWER_LATCH, 1);
#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
    gpio_set_level(PIN_LCD_BL, 1);
#endif
}

static void wake_toggle(const char *how);

// Shared PWR/BOOT handling for both UI tasks:
//   PWR short press (idle) -> wake-word toggle
//   BOOT + PWR held 3 s     -> power off
typedef struct {
    bool pwr_prev;
    bool pwr_armed;       // ignore the PWR press that powered the board on
    bool pwr_combo;       // BOOT was involved in this PWR press
    bool combo_latched;   // avoid re-triggering while combo buttons stay held
    int64_t pwr_started;
    int64_t combo_started;
} pwr_btn_ctx_t;

static void power_button_poll(pwr_btn_ctx_t *c, int64_t now, bool talking) {
    const bool pwr = gpio_get_level(PIN_BTN_PWR) == 0;
    const bool talk = gpio_get_level(PIN_BTN_TALK) == 0;
    if (pwr && !c->pwr_prev) {
        c->pwr_started = now;
        c->pwr_combo = talk;
    }
    if (pwr && talk) {
        c->pwr_combo = true;
        if (!c->combo_latched) {
            if (!c->combo_started) c->combo_started = now;
            if (now - c->combo_started > PWR_HOLD_OFF_US) {
                c->combo_latched = true;
                c->combo_started = 0;
                power_off();
            }
        }
    } else {
        c->combo_started = 0;
        c->combo_latched = false;
    }
    if (!pwr && c->pwr_prev) {
        if (c->pwr_armed && !c->pwr_combo && now - c->pwr_started < 600 * 1000LL) {
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
            if (talking) atomic_store(&s_cancel_request, true);
            else wake_toggle("pwr");
#else
            if (!talking) wake_toggle("pwr");
#endif
        }
        c->pwr_armed = true;
    }
    c->pwr_prev = pwr;
}

#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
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

// Header icon: tiny monitor + signal bars. Bright when Wi-Fi is up and an
// authenticated Mac session is live; dim and slashed otherwise.
static void ui_link_icon(void) {
    struct sockaddr_in dummy;
    const bool linked = atomic_load(&s_wifi_up) && peer_get(&dummy, false);
    const uint8_t v = linked ? 205 : 55;
    ui_frame(88, 5, 96, 10, v);
    ui_vline(92, 11, 12, v);
    ui_hline(12, 89, 95, v);
    static const uint8_t bh[3] = {3, 5, 7};
    for (int i = 0; i < 3; i++) {
        const int x = 101 + i * 4;
        for (int y = 13 - bh[i]; y <= 12; y++) {
            ui_hline(y, x, x + 1, (uint8_t)(linked ? 220 : 55));
        }
    }
    if (!linked) {
        for (int k = 0; k < 25; k++) {
            const int x = 87 + k;
            const int y = 13 - (k * 9) / 24;
            lum_max(x, y, 150);
            lum_max(x, y + 1, 100);
        }
    }
}

// alpha 0..255 crossfades the grid between the face view (0) and mic view (255).
static void ui_grid(uint8_t alpha) {
    if (!alpha) return;
    const int a = alpha;
    ui_frame(UI_GRID_L, UI_GRID_T, UI_GRID_R, UI_GRID_B, (30 * a) >> 8);
    static const uint8_t vx[] = {42, 68, 94, 120, 146, 172, 198};
    for (unsigned i = 0; i < sizeof(vx); i++) {
        ui_vline(vx[i], UI_GRID_T + 1, UI_GRID_B - 1, (20 * a) >> 8);
        ui_vline(vx[i], WAVE_YC - 4, WAVE_YC + 4, (80 * a) >> 8);  // tick at the centreline
    }
    static const uint8_t hy[] = {48, 62, 75, 115, 129, 142};
    for (unsigned i = 0; i < sizeof(hy); i++) ui_hline(hy[i], UI_GRID_L + 1, UI_GRID_R - 1, (20 * a) >> 8);
    ui_hline(WAVE_YC, UI_GRID_L + 1, UI_GRID_R - 1, (50 * a) >> 8);
    for (int x = UI_GRID_L + 3; x < UI_GRID_R - 3; x += 10) ui_hline(WAVE_YC, x, x + 4, (95 * a) >> 8);
}

static void ui_vu(int segs, uint8_t alpha) {
    if (!alpha) return;
    const int a = alpha;
    for (int i = 0; i < 24; i++) {
        const int x = 13 + i * 9;
        const uint8_t v = (uint8_t)(((i < segs ? 210 : 36) * a) >> 8);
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

// Original pixel-art Yes Man idle face, drawn at 1:1 below the header
// (face plate spans x 19..221, y 35..193; clip protects header/footer).
#define FACE_CX   120
#define FACE_CY   114
#define FACE_RX   101
#define FACE_RY   79
#define FACE_HGT  (FACE_RY * 2)
#define FACE_CLIP_L 9
#define FACE_CLIP_R 230
#define FACE_CLIP_T 20
#define FACE_CLIP_B 208

static inline bool face_in_scope(int x, int y) {
    return x >= FACE_CLIP_L && x <= FACE_CLIP_R && y >= FACE_CLIP_T && y <= FACE_CLIP_B;
}

static inline void face_plot(int x, int y, int v, int gain) {
    if (!face_in_scope(x, y) || v <= 0) return;
    int g = (v * gain) >> 8;
    if (g > 255) g = 255;
    lum_set(x, y, (uint8_t)g);
}

// Filled axis-aligned ellipse overwriting the grid.
static void face_fill_ellipse(float cx, float cy, float rx, float ry, int v, int gain) {
    const int x0 = (int)(cx - rx) - 1, x1 = (int)(cx + rx) + 1;
    const int y0 = (int)(cy - ry) - 1, y1 = (int)(cy + ry) + 1;
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            const float dx = ((float)x - cx) / rx, dy = ((float)y - cy) / ry;
            if (dx * dx + dy * dy <= 1.0f) face_plot(x, y, v, gain);
        }
    }
}

static void face_ring_ellipse(float cx, float cy, float rx, float ry, float thick, int v, int gain) {
    const int x0 = (int)(cx - rx) - 2, x1 = (int)(cx + rx) + 2;
    const int y0 = (int)(cy - ry) - 2, y1 = (int)(cy + ry) + 2;
    const float tol = thick / ((rx + ry) * 0.5f);
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) {
            const float dx = ((float)x - cx) / rx, dy = ((float)y - cy) / ry;
            const float d = sqrtf(dx * dx + dy * dy);
            if (d >= 1.0f - tol && d <= 1.0f + tol) face_plot(x, y, v, gain);
        }
    }
}

static void face_draw_frame(int yoff, int gain, bool blink, float look, float mouth) {
    const float cx = (float)FACE_CX, cy = (float)FACE_CY + yoff;
    // Monitor plate: superellipse, soft shading, bright rim.
    for (int y = (int)cy - FACE_RY; y <= (int)cy + FACE_RY; y++) {
        for (int x = (int)cx - FACE_RX; x <= (int)cx + FACE_RX; x++) {
            const int dx = x - FACE_CX, dy = y - ((int)cy);
            const int nx = (dx * dx * 256) / (FACE_RX * FACE_RX);
            const int ny = (dy * dy * 256) / (FACE_RY * FACE_RY);
            const int q = (nx * nx + ny * ny) >> 8;
            if (q > 256) continue;
            int shade = 120 + (q < 110 ? 18 : 0) - (dx * 27) / 100 - (dy * 37) / 100;
            if (q > 220) shade = 185;
            face_plot(x, y, shade, gain);
        }
    }
    // Eyebrows: raised arcs over each eye.
    for (int side = 0; side < 2; side++) {
        const int bx = side ? 141 : 99;
        for (int x = bx - 18; x <= bx + 18; x++) {
            const float t = (float)(x - (bx - 18)) / 36.0f;
            const int y = (int)cy - 53 - (int)(9.5f * sinf(3.14159265f * t));
            for (int d = 0; d < 4; d++) face_plot(x, y + d, 5, gain);
        }
    }
    // Eyes: tall ovals with bright sclera and drifting pupils.
    for (int side = 0; side < 2; side++) {
        const float ex = (float)(side ? 141 : 99), ey = cy - 19.0f;
        if (blink) {
            face_fill_ellipse(ex, ey, 17.5f, 26.0f, 128, gain);
            for (int x = (int)ex - 15; x <= (int)ex + 15; x++) {
                const float t = ((float)x - ex) / 15.0f;
                const int y = (int)(ey + 5.0f + 6.5f * (1.0f - t * t));
                for (int d = 0; d < 4; d++) face_plot(x, y + d, 8, gain);
            }
            continue;
        }
        face_fill_ellipse(ex, ey, 15.0f, 24.0f, 175, gain);
        face_ring_ellipse(ex, ey, 15.0f, 24.0f, 3.0f, 8, gain);
        for (int x = (int)ex - 12; x <= (int)ex + 12; x++) {
            const float t = ((float)x - ex) / 15.0f;
            const int y = (int)(ey - 20.0f + 4.0f * (1.0f - t * t));
            for (int d = 0; d < 3; d++) face_plot(x, y + d, 140, gain);
        }
        const float px = ex + look, py = ey + 3.0f;
        face_fill_ellipse(px, py, 6.3f, 11.0f, 4, gain);
        face_fill_ellipse(px - 2.2f, py - 3.4f, 2.0f, 2.8f, 210, gain);
    }
    // Smile creases at the mouth corners.
    for (int side = -1; side <= 1; side += 2) {
        for (int i = 0; i < 16; i++) {
            const float t = (float)i / 15.0f;
            const int x = (int)((float)FACE_CX + (float)side * (72.0f + 9.0f * t));
            const int y = (int)(cy + 18.0f + 15.0f * t * t);
            face_plot(x, y, 12, gain);
            face_plot(x, y + 1, 12, gain);
        }
    }
    // Open smile: dark bowl, bright teeth band, small tongue.
    for (int y = (int)cy + 13; y <= (int)cy + 74; y++) {
        const float tt = (float)(y - (int)cy - 23) / 47.0f;
        const float below = tt > 0.0f ? tt : 0.0f;
        const float bw = 41.5f * (1.0f - 0.55f * below * below);
        for (int x = FACE_CX - 44; x <= FACE_CX + 44; x++) {
            const float t = (float)(x - FACE_CX) / 41.5f;
            const float top = 23.5f - 8.3f * t * t + mouth;
            if ((float)(y - (int)cy) >= top && (float)(y - (int)cy) <= 69.0f &&
                (float)(x - FACE_CX) >= -bw && (float)(x - FACE_CX) <= bw)
                face_plot(x, y, 4, gain);
        }
    }
    for (int x = FACE_CX - 33; x <= FACE_CX + 33; x++) {
        const float t = (float)(x - FACE_CX) / 39.0f;
        const int top = (int)cy + (int)(23.5f - 8.3f * t * t + mouth);
        for (int y = top + 1; y <= top + 12; y++) face_plot(x, y, 225, gain);
    }
    for (int x = FACE_CX - 45; x <= FACE_CX + 45; x++) {
        const float t = (float)(x - FACE_CX) / 44.0f;
        const int y = (int)cy + (int)(23.5f - 8.3f * t * t + mouth);
        for (int d = 0; d < 3; d++) face_plot(x, y + d, 6, gain);
    }
    face_fill_ellipse((float)FACE_CX, cy + 61.0f, 12.5f, 6.8f, 205, gain);
    for (int x = FACE_CX - 14; x <= FACE_CX + 14; x++) {
        const float t = (float)(x - FACE_CX) / 14.0f;
        const int y = (int)(cy + 57.0f - 3.5f * (1.0f - t * t));
        face_plot(x, y, 35, gain);
        face_plot(x, y + 1, 35, gain);
    }
    for (int x = FACE_CX - 41; x <= FACE_CX + 41; x++) {
        const float t = (float)(x - FACE_CX) / 41.0f;
        const int y = (int)cy + (int)(69.0f - 8.3f * t * t);
        for (int d = 0; d < 2; d++) face_plot(x, y + d, 8, gain);
    }
}

// Scans the intensity buffers out to the panel: barrel bow, noise, flicker,
// vignette and scanlines, then the 64-step green phosphor ramp.
static void crt_present(uint32_t frame, bool use_persist) {
    static int dx2[LCD_W];
    static bool dx2_ready = false;
    if (!dx2_ready) {
        for (int x = 0; x < LCD_W; x++) dx2[x] = (x - LCD_W / 2) * (x - LCD_W / 2);
        dx2_ready = true;
    }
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
                    const int l = use_persist && s_persist[i] > s_lum[i] ? s_persist[i] : s_lum[i];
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
                row[x] = s_pal[v >> 2];
            }
        }
        const esp_err_t err = esp_lcd_panel_draw_bitmap(s_panel, 0, yb, LCD_W, yb + h, s_band);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "draw_bitmap: %s", esp_err_to_name(err));
            xSemaphoreGive(s_lcd_done);
        }
    }
}

#endif  // !CONFIG_FLOWMIC_BOARD_EPAPER_154

// ---- Wake-word on/off setting (NVS key "wake_on"; default from Kconfig) ----
static bool wake_setting_load(void) {
    const uint8_t def = CONFIG_FLOWMIC_WAKE_WORD_DEFAULT ? 1 : 0;
    uint8_t v = def;
    nvs_handle_t h;
    if (nvs_open("flowmic", NVS_READWRITE, &h) == ESP_OK) {
        uint8_t stored = 0, migrated = 0;
        const bool have_stored = nvs_get_u8(h, "wake_on", &stored) == ESP_OK;
        if (nvs_get_u8(h, "wake_default_v3", &migrated) != ESP_OK) {
            // One-time migration: enable wake word on boards carrying the
            // temporary persisted-OFF default; later toggles still persist.
            if (def) {
                v = 1;
                nvs_set_u8(h, "wake_on", 1);
            } else if (have_stored) {
                v = stored;
            }
            nvs_set_u8(h, "wake_default_v3", 1);
            nvs_commit(h);
        } else if (have_stored) {
            v = stored;
        }
        nvs_close(h);
    }
    return v != 0;
}

static void wake_setting_save(bool on) {
    nvs_handle_t h;
    if (nvs_open("flowmic", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "wake_on", on ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

static void wake_toggle(const char *how) {
    if (!s_ww_ok) {
        ESP_LOGW(TAG, "wake word unavailable (init failed); ignoring %s toggle", how);
        return;
    }
    const bool on = !atomic_load(&s_wake_on);
    atomic_store(&s_wake_on, on);
    wake_setting_save(on);
    // audio_task resets the wake-word front end itself when detection is ineligible.
    ESP_LOGI(TAG, "wake word: %s (%s)", on ? "enabled" : "disabled", how);
}

#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
// Poll touch independently of LCD rendering. UI frames can take ~200 ms when
// the scope/face animation slows down, which made a 350-1200 ms hold become an
// unreliable 0-2 sample measurement. A dedicated 20 ms task measures the
// physical hold directly and ignores transient I2C read failures.
static void touch_task(void *arg) {
    (void)arg;
    if (!s_touch) {
        ESP_LOGW(TAG, "touch: unavailable; touch toggle disabled");
        vTaskDelete(NULL);
        return;
    }
    bool touch_ready = false;
    bool was_pressed = false;
    bool noisy = false;
    int64_t press_start_us = 0;
    int64_t last_err_log_us = 0;
    for (;;) {
        const int64_t now = esp_timer_get_time();
        if (!touch_ready && now > 1200 * 1000LL) touch_ready = true;
        if (touch_ready) {
            const int state = touch_pressed_state();
            if (state < 0) {
                if (now - last_err_log_us > 1000 * 1000LL) {
                    ESP_LOGW(TAG, "touch: read failed");
                    last_err_log_us = now;
                }
            } else {
                const bool pressed = state > 0;
                if (pressed && !was_pressed) {
                    press_start_us = now;
                    const int64_t last_loud_us = atomic_load(&s_last_loud_us);
                    noisy = last_loud_us && now - last_loud_us < TOUCH_LOUD_GUARD_US;
                } else if (!pressed && was_pressed) {
                    const int64_t held_us = now - press_start_us;
                    const int held_ms = (int)(held_us / 1000);
                    const bool talking = atomic_load(&s_talking);
                    if (noisy) {
                        ESP_LOGI(TAG, "touch rejected: %d ms (loud guard)", held_ms);
                    } else if (held_us < TOUCH_TOGGLE_MIN_US) {
                        ESP_LOGI(TAG, "touch rejected: %d ms (too short)", held_ms);
                    } else if (held_us > TOUCH_TOGGLE_MAX_US) {
                        ESP_LOGI(TAG, "touch rejected: %d ms (too long)", held_ms);
                    } else if (talking) {
                        ESP_LOGI(TAG, "touch rejected: %d ms (talking)", held_ms);
                    } else {
                        ESP_LOGI(TAG, "touch toggle: held %d ms", held_ms);
                        wake_toggle("touch");
                    }
                }
                was_pressed = pressed;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(TOUCH_POLL_MS));
    }
}
#endif  // !CONFIG_FLOWMIC_BOARD_EPAPER_154

#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
static void ui_task(void *arg) {
    (void)arg;
    s_lum = heap_caps_malloc(LCD_W * LCD_H, MALLOC_CAP_8BIT);
    s_persist = heap_caps_calloc(LCD_W * LCD_H, 1, MALLOC_CAP_8BIT);
    assert(s_lum && s_persist);
    ESP_LOGI(TAG, "heap after UI buffers: internal free %u KB (largest %u KB), psram free %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    // Green phosphor ramp: #030B05 (background) -> #72FF85 (primary), gamma 1.55.
    for (int i = 0; i < 64; i++) {
        const float t = (float)i / 63.0f;
        const float g = powf(t, 1.55f);
        const int r = (int)(3 + (114 - 3) * g);
        const int gg = (int)(11 + (255 - 11) * g);
        const int b = (int)(5 + (133 - 5) * g);
        const uint16_t c = (uint16_t)(((r >> 3) << 11) | ((gg >> 2) << 5) | (b >> 3));
        s_pal[i] = (uint16_t)((c >> 8) | (c << 8));  // panel wants big-endian
    }

    pwr_btn_ctx_t btn = {0};
    float env = 300.0f, idle_phase = 0.0f;
    float face_mix = 0.0f;
    bool prev_mic_active = false;
    uint32_t frame = 0;
    int64_t fps_t0 = esp_timer_get_time();
    uint32_t fps_frames = 0;

    for (;;) {
        const int64_t now_p = esp_timer_get_time();
        power_button_poll(&btn, now_p, atomic_load(&s_talking));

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

        // The scope interior shows the animated trace while the mic is live,
        // and the Yes Man idle face when resting.
        const bool talking = atomic_load(&s_talking);
        const bool ptt = atomic_load(&s_ptt);
        const bool mic_active = talking || ptt;
        const bool show_face = !mic_active;

        // Phosphor persistence: decay the trail, then stamp the new trace.
        // s_persist can spill into PSRAM; don't touch it while the face is shown,
        // and clear the stale trail when entering the mic view.
        if (mic_active && !prev_mic_active) {
            memset(s_persist, 0, LCD_W * LCD_H);
        }
        prev_mic_active = mic_active;
        if (mic_active) {
            for (int i = 0; i < LCD_W * LCD_H; i++) s_persist[i] = (uint8_t)((s_persist[i] * 178) >> 8);
            if (peak >= 120) ui_wave(s_scope, SCOPE_SAMPLES, peak, &env);
            else ui_idle_wave(&idle_phase);
        }
        face_mix = show_face ? 255.0f : 0.0f;  // instant cut: no frame-count fade
        const uint8_t ui_alpha = (uint8_t)(255 - (int)face_mix);

        // Static HUD layer.
        const uint32_t fno = frame++;
        const bool flash = ((fno / 14) & 1) == 0;  // ~0.5 s blink at ~19 fps
        memset(s_lum, 0, LCD_W * LCD_H);
        if (talking) {
            // Microphone open (still green phosphor): tall pulsing inverse REC /
            // MIC OPEN banner, thick outer border and scope frame so the state
            // reads at a glance.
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
            ui_link_icon();
            ui_text_right(232, UI_Y_HDR, ui_status(), 160);
            ui_hline(UI_Y_SEP1, 8, 232, 60);
            if (ui_alpha) {
                ui_frame(8, UI_SCOPE_T, 231, UI_SCOPE_B, (uint8_t)((44 * (int)ui_alpha) >> 8));
            }
        }
        ui_grid(ui_alpha);
        if (face_mix > 0.0f) {
            // Game-like idle motion: self-illum waver, blink every ~6 s, slow
            // pupil glance, subtle smile breathing, and an occasional CRT
            // vertical-roll glitch burst (~0.4 s every ~12 s).
            const uint32_t gcyc = fno % 240u;
            const bool glitch = (gcyc >= 225u && gcyc <= 232u);
            int yoff = 0;
            if (glitch) {
                static const int8_t roll[8] = {-14, -38, -66, -96, -118, -68, -22, 5};
                yoff = roll[gcyc - 225u];
            }
            const float waver = 0.86f + 0.09f * sinf((float)fno * 0.17f);
            int gain = (int)(face_mix * waver);
            if (gain < 0) gain = 0;
            if (gain > 255) gain = 255;
            const bool blink = (fno % 113u) >= 106u && (fno % 113u) <= 108u;
            const float look = 4.5f * sinf((float)fno * 0.045f);
            const float mouth = 2.0f * sinf((float)fno * 0.065f);
            const int passes = glitch ? 2 : 1;
            for (int pass = 0; pass < passes; pass++) {
                face_draw_frame(yoff + pass * FACE_HGT, gain, blink, look, mouth);
            }
            if (glitch) {
                static uint8_t rowbuf[FACE_CLIP_R - FACE_CLIP_L + 1];
                for (int k = 0; k < 3; k++) {
                    const int y = FACE_CLIP_T + 4 +
                                  (int)((fno * 7u + (uint32_t)k * 29u) % (uint32_t)(FACE_CLIP_B - FACE_CLIP_T - 7));
                    const int jx = ((int)(fno + (uint32_t)k * 3u) % 5) + 5;
                    for (int x = FACE_CLIP_L; x <= FACE_CLIP_R; x++) rowbuf[x - FACE_CLIP_L] = s_lum[y * LCD_W + x];
                    for (int x = FACE_CLIP_L; x <= FACE_CLIP_R; x++) {
                        const int sx = x - jx;
                        s_lum[y * LCD_W + x] = (sx >= FACE_CLIP_L && sx <= FACE_CLIP_R) ? rowbuf[sx - FACE_CLIP_L] : 0;
                    }
                }
            }
        }
        char batt[24];
        ui_vu(segs, ui_alpha);
        if (ui_alpha) {
            const int la = (110 * (int)ui_alpha) >> 8;
            const int va = (215 * (int)ui_alpha) >> 8;
            char v1[24], v2[24], v3[24];
            if (freq > 0) snprintf(v1, sizeof v1, "%d HZ", freq);
            else snprintf(v1, sizeof v1, "--- HZ");
            snprintf(v2, sizeof v2, "%.2f", amp);
            snprintf(v3, sizeof v3, "%.1f DB", db);
            ui_text(12, UI_RD_LABEL_Y, "FREQUENCY", (uint8_t)la);
            ui_text(92, UI_RD_LABEL_Y, "AMPLITUDE", (uint8_t)la);
            ui_text(172, UI_RD_LABEL_Y, "LEVEL", (uint8_t)la);
            ui_text(12, UI_RD_VALUE_Y, v1, (uint8_t)va);
            ui_text(92, UI_RD_VALUE_Y, v2, (uint8_t)va);
            ui_text(172, UI_RD_VALUE_Y, v3, (uint8_t)va);
        }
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
            if (atomic_load(&s_wake_on)) {
                for (int yy = UI_FOOT_Y - 1; yy <= UI_FOOT_Y + 7; yy++) {
                    for (int xx = 78; xx < 154; xx++) lum_set(xx, yy, 200);
                }
                ui_text_set(82, UI_FOOT_Y, "HEY RICK ON", 0);
            } else {
                ui_text(82, UI_FOOT_Y, "HEY RICK OFF", 95);
            }
            const int b = atomic_load(&s_battery);
            if (b == 255) snprintf(batt, sizeof batt, "BAT --%%");
            else snprintf(batt, sizeof batt, "BAT %d%%%s", b, atomic_load(&s_charging) ? " CHG" : "");
            ui_text_right(232, UI_FOOT_Y, batt, 140);
        }

        crt_present(fno, mic_active);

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
#endif  // !CONFIG_FLOWMIC_BOARD_EPAPER_154

#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
// Static status page for the 200x200 e-paper panel. Refresh only when state
// changes, plus a 700 ms waveform tick while the mic is open; periodic full
// refreshes clear partial-refresh ghosting.
static void epaper_ui_task(void *arg) {
    (void)arg;
    if (!epaper_init()) {
        ESP_LOGW(TAG, "epaper init failed; display disabled");
        vTaskDelete(NULL);
        return;
    }
    pwr_btn_ctx_t btn = {0};
    char last_sig[96] = {0};
    int64_t last_wave_us = 0;
    uint32_t refresh_count = 0;
    bool rec_phase = false;
    bool rec_was_talking = false;
    for (;;) {
        const int64_t now = esp_timer_get_time();
        const bool talking = atomic_load(&s_talking);
        const bool ptt = atomic_load(&s_ptt);
        const bool hf = atomic_load(&s_handsfree);
        const bool wake_on = atomic_load(&s_wake_on);
        const int battery = atomic_load(&s_battery);
        const bool charging = atomic_load(&s_charging);
        struct sockaddr_in tmp;
        const bool linked = peer_get(&tmp, talking);
        power_button_poll(&btn, now, talking);

        char sig[96];
        snprintf(sig, sizeof sig, "%d%d%d%d%d%d", talking ? 1 : 0, ptt ? 1 : 0, hf ? 1 : 0,
                 wake_on ? 1 : 0, battery, linked ? 1 : 0);
        const bool wave_tick = talking && now - last_wave_us >= 700 * 1000LL;
        const bool talking_started = talking && !rec_was_talking;
        rec_was_talking = talking;
        if (strcmp(sig, last_sig) == 0 && !wave_tick) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        snprintf(last_sig, sizeof last_sig, "%s", sig);
        last_wave_us = now;
        if (talking_started) rec_phase = true;
        else if (wave_tick) rec_phase = !rec_phase;

        epaper_clear();
        epaper_rect(3, 3, 197, 197, true);
        epaper_text(10, 9, "FLOW MIC", 2, true);
        char batt[32];
        if (battery == 255) snprintf(batt, sizeof batt, "BAT --");
        else snprintf(batt, sizeof batt, "BAT %d%%%s", battery, charging ? "+" : "");
        epaper_text_right(191, 11, batt, 1, true);
        epaper_fill_rect(8, 30, 192, 31, true);

        const char *state = talking ? (hf ? "HANDS-FREE" : "MIC OPEN") : (ptt ? "PTT" : "STANDBY");
        epaper_text(10, 40, state, 2, true);
        // Coarse recording blink, toggled on each 700 ms waveform redraw.
        if (talking && rec_phase) {
            epaper_text_right(190, 40, "REC", 2, true);
        }

        epaper_rect(10, 68, 190, 112, true);
        int16_t scope[256];
        const uint32_t w = atomic_load_explicit(&s_ring_w, memory_order_acquire);
        for (int i = 0; i < 256; i++) {
            scope[i] = s_ring[(w - 256 + i) & (SCOPE_SAMPLES * 2 - 1)];
        }
        epaper_wave(scope, 256, 13, 72, 174, 36, true);

        epaper_text(10, 121, wake_on ? "WAKE ON" : "WAKE OFF", 2, true);
        epaper_text_right(190, 121, linked ? "LINKED" : "NO MAC", 2, true);
        epaper_text(10, 140, linked ? "MAC READY" : "PAIR OVER USB", 2, true);

        epaper_fill_rect(8, 160, 192, 161, true);
        if (talking && hf) {
            epaper_text(8, 164, "BOOT TAP CANCEL", 1, true);
            epaper_text(8, 174, "BOOT 2X SEND", 1, true);
            epaper_text(8, 184, "PWR CANCEL 3S OFF", 1, true);
        } else if (talking) {
            epaper_text(8, 164, "RELEASE BOOT SEND", 1, true);
            epaper_text(8, 174, "PWR TAP CANCEL", 1, true);
            epaper_text(8, 184, "HOLD BOTH 3S OFF", 1, true);
        } else {
            epaper_text(8, 164, "BOOT HOLD TALK TAP ENTER", 1, true);
            epaper_text(8, 174, "PWR TAP WAKE BOTH 3S OFF", 1, true);
            epaper_text(8, 184, wake_on ? "SAY HEY RICK TO DICTATE" : "WAKE OFF - PWR TO ENABLE", 1, true);
        }

        const bool full = (refresh_count == 0) || (refresh_count % 20 == 0);
        epaper_present(full);
        refresh_count++;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
#endif  // CONFIG_FLOWMIC_BOARD_EPAPER_154

// ---------------------------------------------------------------- main

void app_main(void) {
    ESP_LOGI(TAG, "board: %s", BOARD_NAME);
    // Latch battery power first, before anything slow.
    gpio_set_direction(PIN_POWER_LATCH, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_POWER_LATCH, 1);

#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << PIN_BTN_PWR) | (1ULL << PIN_BTN_TALK),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&inputs));
    // Power the ES8311 codec rail before probe; speaker PA stays disabled.
    gpio_set_direction(PIN_AUDIO_PWR, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_AUDIO_PWR, 0);
#else
    const gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << PIN_BTN_PWR) | (1ULL << PIN_BTN_TALK) | (1ULL << PIN_BTN_ENTER) | (1ULL << PIN_CHARGING),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&inputs));
#endif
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
    if (!identity_init()) {
        ESP_LOGE(TAG, "device identity init failed");
        abort();
    }

#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
    lcd_init();
#endif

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
#ifndef CONFIG_FLOWMIC_BOARD_EPAPER_154
    const bool touch_ok = touch_init(i2c);
#endif

    wifi_init();
    // Fresh per-boot nonce; filled after Wi-Fi init so the RNG has true entropy.
    esp_fill_random(s_device_nonce, sizeof(s_device_nonce));

    atomic_store(&s_wake_on, wake_setting_load());
    if (!ww_init()) {
        s_ww_ok = false;
        atomic_store(&s_wake_on, false);
        ESP_LOGE(TAG, "wake word init failed; detector disabled (PSRAM unavailable?)");
    } else {
        s_ww_ok = true;
        ESP_LOGI(TAG, "wake word: %s (\"hey rick\", local CNN)", atomic_load(&s_wake_on) ? "enabled" : "disabled");
    }

    xTaskCreate(net_task, "net", 12288, NULL, 5, NULL);  // ECDSA handshake needs stack headroom
    xTaskCreatePinnedToCore(audio_task, "audio", 6144, NULL, 6, NULL, 1);
#ifdef CONFIG_FLOWMIC_BOARD_EPAPER_154
    xTaskCreatePinnedToCore(epaper_ui_task, "ui", 6144, NULL, 3, NULL, 0);
#else
    xTaskCreatePinnedToCore(ui_task, "ui", 8192, NULL, 3, NULL, 0);
    if (touch_ok) xTaskCreatePinnedToCore(touch_task, "touch", 4096, NULL, 4, NULL, 0);
#endif
    xTaskCreate(battery_task, "battery", 3072, NULL, 2, NULL);
}
