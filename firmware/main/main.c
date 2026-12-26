// esp-mic: push-to-talk wireless microphone for a Mac.
// Board: Waveshare ESP32-S3-Touch-LCD-1.54.
//
// While +/KEY or BOOT/- is held, the two-mic ES7210 array is mixed to mono
// 48 kHz s16le and streamed over UDP to the Mac that most recently sent a
// SUBSCRIBE packet. The Mac finds the device as espmic.local (mDNS) and
// initiates the flow, so the Mac's "block all incoming" firewall still
// admits the replies.

#include <stdatomic.h>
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
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs_flash.h"
#include "wifi_secrets.h"  // WIFI_SSID / WIFI_PASS, gitignored

static const char *TAG = "espmic";

// ---- Board pins (Waveshare ESP32-S3-Touch-LCD-1.54) ----
#define PIN_POWER_LATCH GPIO_NUM_2  // must be high to stay powered on battery
#define PIN_BAT_ADC     GPIO_NUM_1  // ADC1_CH0, battery voltage / 3
#define PIN_CHARGING    GPIO_NUM_3  // low while charging
#define PIN_BTN_PWR     GPIO_NUM_5
#define PIN_BTN_KEY     GPIO_NUM_4
#define PIN_BTN_BOOT    GPIO_NUM_0
#define PIN_I2C_SDA     GPIO_NUM_42
#define PIN_I2C_SCL     GPIO_NUM_41
#define PIN_I2S_MCLK    GPIO_NUM_8
#define PIN_I2S_BCLK    GPIO_NUM_9
#define PIN_I2S_WS      GPIO_NUM_10
#define PIN_I2S_DIN     GPIO_NUM_11
#define PIN_SPK_PA      GPIO_NUM_7
#define PIN_LCD_CS      GPIO_NUM_21
#define PIN_LCD_MOSI    GPIO_NUM_39
#define PIN_LCD_CLK     GPIO_NUM_38
#define PIN_LCD_DC      GPIO_NUM_45
#define PIN_LCD_RST     GPIO_NUM_40
#define PIN_LCD_BL      GPIO_NUM_46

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

enum { PKT_SUBSCRIBE = 1, PKT_ACK = 2, PKT_AUDIO = 3 };
enum { FLAG_START = 1 << 0, FLAG_END = 1 << 1, FLAG_CHARGING = 1 << 2, FLAG_HANDSFREE = 1 << 3 };

typedef struct __attribute__((packed)) {
    char magic[4];    // "EMIC"
    uint8_t version;  // 1
    uint8_t type;     // PKT_*
    uint8_t flags;    // FLAG_*
    uint8_t battery;  // percent, 255 = unknown
    uint32_t seq;     // little endian, per packet type stream
} pkt_hdr_t;

#define LCD_W  240
#define LCD_H  240
#define BAND_H 20

// RGB565
#define C_AMBER  0xFC00
#define C_BLUE   0x001F
#define C_GREEN  0x0320
#define C_RED    0xF800
#define C_DKRED  0x6000
#define C_PURPLE 0x780F
#define C_WHITE  0xFFFF
#define C_BLACK  0x0000

static atomic_bool s_wifi_up;
static atomic_bool s_talking;
static atomic_bool s_ptt;
static atomic_int s_level;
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
    h->version = 1;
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

static void audio_task(void *arg) {
    static int16_t in[FRAME_SAMPLES * 2];
    static uint8_t pkt[sizeof(pkt_hdr_t) + FRAME_SAMPLES * sizeof(int16_t)];
    pkt_hdr_t *hdr = (pkt_hdr_t *)pkt;
    int16_t *out = (int16_t *)(pkt + sizeof(pkt_hdr_t));
    uint32_t seq = 0;
    bool was_talking = false;
    gesture_ctx_t gesture = {.state = G_IDLE};

    for (;;) {
        if (esp_codec_dev_read(s_mic, in, sizeof(in)) != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        int peak = 0;
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            const int32_t s = ((int32_t)in[2 * i] + in[2 * i + 1]) / 2;
            out[i] = (int16_t)s;
            const int a = abs(s);
            if (a > peak) peak = a;
        }
        atomic_store(&s_level, peak);

        const bool pressed = ptt_pressed();
        gesture_step(&gesture, pressed, esp_timer_get_time());
        const bool handsfree = gesture.state >= G_LATCH_ARM;
        const bool ptt = gesture.state != G_IDLE;
        struct sockaddr_in dst;
        const bool have_peer = peer_get(&dst, was_talking);
        const bool talking = ptt && have_peer;
        if (!have_peer && !pressed) gesture.state = G_IDLE;  // nobody listening: don't latch
        atomic_store(&s_ptt, ptt);

        if (talking != was_talking) {
            // Power save delays the radio; keep it awake only while streaming.
            esp_wifi_set_ps(talking ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
            ESP_LOGI(TAG, "talk %s", talking ? "start" : "end");
        }
        if ((talking || was_talking) && have_peer) {
            const uint8_t flags = (talking ? (was_talking ? 0 : FLAG_START) : FLAG_END) |
                                  (handsfree ? FLAG_HANDSFREE : 0);
            hdr_fill(hdr, PKT_AUDIO, flags, seq++);
            if (sendto(s_sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
                ESP_LOGW(TAG, "audio sendto failed: errno %d", errno);
            }
        }
        was_talking = talking;
        atomic_store(&s_talking, talking);
    }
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
    ESP_ERROR_CHECK(mdns_hostname_set("espmic"));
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
    ESP_ERROR_CHECK(bind(s_sock, (const struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0 ? ESP_OK : ESP_FAIL);

    uint32_t ack_seq = 0;
    int64_t last_sub_us = 0;
    for (;;) {
        uint8_t buf[64];
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        const int n = recvfrom(s_sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &from_len);
        if (n < (int)sizeof(pkt_hdr_t)) continue;
        const pkt_hdr_t *in = (const pkt_hdr_t *)buf;
        if (memcmp(in->magic, "EMIC", 4) != 0 || in->version != 1 || in->type != PKT_SUBSCRIBE) continue;

        const int64_t now = esp_timer_get_time();
        xSemaphoreTake(s_peer_lock, portMAX_DELAY);
        const bool changed = s_peer.sin_addr.s_addr != from.sin_addr.s_addr || s_peer.sin_port != from.sin_port;
        s_peer = from;
        s_peer_seen_us = now;
        xSemaphoreGive(s_peer_lock);
        if (changed) ESP_LOGI(TAG, "subscriber " IPSTR ":%u", IP2STR((esp_ip4_addr_t *)&from.sin_addr), ntohs(from.sin_port));
        if (last_sub_us && now - last_sub_us > 2500 * 1000) {
            ESP_LOGW(TAG, "subscribe gap %lld ms", (now - last_sub_us) / 1000);
        }
        last_sub_us = now;

        pkt_hdr_t ack;
        hdr_fill(&ack, PKT_ACK, 0, ack_seq++);
        if (sendto(s_sock, &ack, sizeof(ack), 0, (struct sockaddr *)&from, sizeof(from)) < 0) {
            ESP_LOGW(TAG, "ack sendto failed: errno %d", errno);
        }
    }
}

// ---------------------------------------------------------------- power / ui

static void battery_task(void *arg) {
    adc_oneshot_unit_handle_t adc;
    const adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &adc));
    const adc_oneshot_chan_cfg_t ch = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, ADC_CHANNEL_0, &ch));
    adc_cali_handle_t cali = NULL;
    const adc_cali_curve_fitting_config_t cc = {.unit_id = ADC_UNIT_1, .chan = ADC_CHANNEL_0, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT};
    const bool calibrated = adc_cali_create_scheme_curve_fitting(&cc, &cali) == ESP_OK;

    for (;;) {
        int raw = 0, mv = 0;
        if (calibrated && adc_oneshot_read(adc, ADC_CHANNEL_0, &raw) == ESP_OK && adc_cali_raw_to_voltage(cali, raw, &mv) == ESP_OK) {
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

typedef enum { UI_NONE, UI_WIFI, UI_SEARCH, UI_READY, UI_LIVE, UI_PTT_NO_PEER } ui_state_t;

static void ui_task(void *arg) {
    ui_state_t shown = UI_NONE;
    bool pwr_armed = false;  // ignore the press that powered the board on
    int64_t pwr_down_since = 0;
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
                shown = UI_NONE;
            }
        }

        struct sockaddr_in dummy;
        ui_state_t st;
        if (atomic_load(&s_talking)) st = UI_LIVE;
        else if (atomic_load(&s_ptt)) st = UI_PTT_NO_PEER;
        else if (!atomic_load(&s_wifi_up)) st = UI_WIFI;
        else if (!peer_get(&dummy, false)) st = UI_SEARCH;
        else st = UI_READY;

        if (st != shown) {
            static const uint16_t bg[] = {
                [UI_WIFI] = C_AMBER, [UI_SEARCH] = C_BLUE, [UI_READY] = C_GREEN,
                [UI_LIVE] = C_RED, [UI_PTT_NO_PEER] = C_PURPLE,
            };
            lcd_rect(0, 0, LCD_W, LCD_H, bg[st]);
            shown = st;
        }
        if (st == UI_LIVE) {
            int w = atomic_load(&s_level) * 200 / 16384;
            w = w > 200 ? 200 : w;
            lcd_rect(20, 160, 20 + w, 190, C_WHITE);
            if (w < 200) lcd_rect(20 + w, 160, 220, 190, C_DKRED);
        }
        vTaskDelay(pdMS_TO_TICKS(40));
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

    xTaskCreate(net_task, "net", 4096, NULL, 5, NULL);
    xTaskCreatePinnedToCore(audio_task, "audio", 6144, NULL, 6, NULL, 1);
    xTaskCreate(ui_task, "ui", 4096, NULL, 3, NULL);
    xTaskCreate(battery_task, "battery", 3072, NULL, 2, NULL);
}
