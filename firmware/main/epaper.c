// Minimal e-paper driver for the Waveshare ESP32-S3-ePaper-1.54 V2
// (200x200 1-bit panel, SPI2). Init/LUT sequences are ported from the
// Waveshare ESP-IDF V2 epaper_driver_bsp example and kept deliberately small:
// one full-screen framebuffer, full and partial refresh support.

#include "epaper.h"

#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "epaper";

#define PIN_EPD_CS   ((gpio_num_t)CONFIG_FLOWMIC_PIN_EPD_CS)
#define PIN_EPD_DC   ((gpio_num_t)CONFIG_FLOWMIC_PIN_EPD_DC)
#define PIN_EPD_RST  ((gpio_num_t)CONFIG_FLOWMIC_PIN_EPD_RST)
#define PIN_EPD_BUSY ((gpio_num_t)CONFIG_FLOWMIC_PIN_EPD_BUSY)
#define PIN_EPD_SCLK ((gpio_num_t)CONFIG_FLOWMIC_PIN_EPD_SCLK)
#define PIN_EPD_MOSI ((gpio_num_t)CONFIG_FLOWMIC_PIN_EPD_MOSI)
#define PIN_EPD_PWR  ((gpio_num_t)CONFIG_FLOWMIC_PIN_EPD_PWR)  // low = panel powered

#define EPD_W 200
#define EPD_H 200
#define EPD_BUF_LEN ((EPD_W / 8) * EPD_H)  // 5000 bytes

static const uint8_t WF_FULL[159] = {
    0x80, 0x48, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x40, 0x48, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x80, 0x48, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x40, 0x48, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x0A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x08, 0x01, 0x00, 0x08, 0x01, 0x00, 0x02,
    0x0A, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x00, 0x00, 0x00,
    0x22, 0x17, 0x41, 0x00, 0x32, 0x20,
};

static const uint8_t WF_PARTIAL[159] = {
    0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x80, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x40, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x22, 0x22, 0x22, 0x22, 0x22, 0x22, 0x00, 0x00, 0x00,
    0x02, 0x17, 0x41, 0xB0, 0x32, 0x28,
};

static const char FONT_CHARS[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:/+%!?=<>#";
static const uint8_t FONT_DATA[][5] = {
    {0x00, 0x00, 0x00, 0x00, 0x00}, {0x7E, 0x11, 0x11, 0x11, 0x7E},
    {0x7F, 0x49, 0x49, 0x49, 0x36}, {0x3E, 0x41, 0x41, 0x41, 0x22},
    {0x7F, 0x41, 0x41, 0x22, 0x1C}, {0x7F, 0x49, 0x49, 0x49, 0x41},
    {0x7F, 0x09, 0x09, 0x09, 0x01}, {0x3E, 0x41, 0x49, 0x49, 0x7A},
    {0x7F, 0x08, 0x08, 0x08, 0x7F}, {0x00, 0x41, 0x7F, 0x41, 0x00},
    {0x20, 0x40, 0x41, 0x3F, 0x01}, {0x7F, 0x08, 0x14, 0x22, 0x41},
    {0x7F, 0x40, 0x40, 0x40, 0x40}, {0x7F, 0x02, 0x0C, 0x02, 0x7F},
    {0x7F, 0x04, 0x08, 0x10, 0x7F}, {0x3E, 0x41, 0x41, 0x41, 0x3E},
    {0x7F, 0x09, 0x09, 0x09, 0x06}, {0x3E, 0x41, 0x51, 0x21, 0x5E},
    {0x7F, 0x09, 0x19, 0x29, 0x46}, {0x46, 0x49, 0x49, 0x49, 0x31},
    {0x01, 0x01, 0x7F, 0x01, 0x01}, {0x3F, 0x40, 0x40, 0x40, 0x3F},
    {0x1F, 0x20, 0x40, 0x20, 0x1F}, {0x3F, 0x40, 0x38, 0x40, 0x3F},
    {0x63, 0x14, 0x08, 0x14, 0x63}, {0x07, 0x08, 0x70, 0x08, 0x07},
    {0x61, 0x51, 0x49, 0x45, 0x43}, {0x3E, 0x51, 0x49, 0x45, 0x3E},
    {0x00, 0x42, 0x7F, 0x40, 0x00}, {0x42, 0x61, 0x51, 0x49, 0x46},
    {0x21, 0x41, 0x45, 0x4B, 0x31}, {0x18, 0x14, 0x12, 0x7F, 0x10},
    {0x27, 0x45, 0x45, 0x45, 0x39}, {0x3C, 0x4A, 0x49, 0x49, 0x30},
    {0x01, 0x71, 0x09, 0x05, 0x03}, {0x36, 0x49, 0x49, 0x49, 0x36},
    {0x06, 0x49, 0x49, 0x29, 0x1E}, {0x00, 0x60, 0x60, 0x00, 0x00},
    {0x08, 0x08, 0x08, 0x08, 0x08}, {0x00, 0x36, 0x36, 0x00, 0x00},
    {0x20, 0x10, 0x08, 0x04, 0x02}, {0x08, 0x08, 0x3E, 0x08, 0x08},
    {0x23, 0x13, 0x08, 0x64, 0x62}, {0x00, 0x00, 0x5F, 0x00, 0x00},
    {0x02, 0x01, 0x51, 0x09, 0x06}, {0x14, 0x14, 0x14, 0x14, 0x14},
    {0x08, 0x14, 0x22, 0x41, 0x00}, {0x41, 0x22, 0x14, 0x08, 0x00},
    {0x14, 0x7F, 0x14, 0x7F, 0x14},
};
_Static_assert(sizeof(FONT_DATA) / sizeof(FONT_DATA[0]) == sizeof(FONT_CHARS) - 1, "font table size");

static uint8_t s_fb[EPD_BUF_LEN];
static spi_device_handle_t s_spi;
static bool s_ready;
static bool s_partial_ready;

static void epd_cs(int level) { gpio_set_level(PIN_EPD_CS, level); }
static void epd_dc(int level) { gpio_set_level(PIN_EPD_DC, level); }

static void epd_spi_byte(uint8_t b) {
    spi_transaction_t t = {0};
    t.length = 8;
    t.tx_buffer = &b;
    if (spi_device_polling_transmit(s_spi, &t) != ESP_OK) ESP_LOGW(TAG, "spi byte failed");
}

static void epd_cmd(uint8_t cmd) {
    epd_dc(0);
    epd_cs(0);
    epd_spi_byte(cmd);
    epd_cs(1);
}

static void epd_data(uint8_t data) {
    epd_dc(1);
    epd_cs(0);
    epd_spi_byte(data);
    epd_cs(1);
}

static void epd_data_buf(const uint8_t *buf, size_t len) {
    epd_dc(1);
    epd_cs(0);
    spi_transaction_t t = {0};
    t.length = len * 8;
    t.tx_buffer = buf;
    if (spi_device_polling_transmit(s_spi, &t) != ESP_OK) ESP_LOGW(TAG, "spi data failed");
    epd_cs(1);
}

static void epd_wait_busy(void) {
    // BUSY is high while the panel is refreshing; timeout keeps UI task alive
    // if the panel is missing or wedged.
    const int64_t deadline = esp_timer_get_time() + 15 * 1000 * 1000LL;
    while (gpio_get_level(PIN_EPD_BUSY) == 1) {
        if (esp_timer_get_time() > deadline) {
            ESP_LOGW(TAG, "busy timeout");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

static void epd_reset(void) {
    gpio_set_level(PIN_EPD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(PIN_EPD_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(PIN_EPD_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
}

static void epd_set_windows(uint16_t xs, uint16_t ys, uint16_t xe, uint16_t ye) {
    epd_cmd(0x44);
    epd_data((xs >> 3) & 0xFF);
    epd_data((xe >> 3) & 0xFF);
    epd_cmd(0x45);
    epd_data(ys & 0xFF);
    epd_data((ys >> 8) & 0xFF);
    epd_data(ye & 0xFF);
    epd_data((ye >> 8) & 0xFF);
}

static void epd_set_cursor(uint16_t x, uint16_t y) {
    epd_cmd(0x4E);
    epd_data(x & 0xFF);
    epd_cmd(0x4F);
    epd_data(y & 0xFF);
    epd_data((y >> 8) & 0xFF);
}

static void epd_set_lut(const uint8_t *lut) {
    epd_cmd(0x32);
    epd_data_buf(lut, 153);
    epd_wait_busy();
    epd_cmd(0x3F);
    epd_data(lut[153]);
    epd_cmd(0x03);
    epd_data(lut[154]);
    epd_cmd(0x04);
    epd_data(lut[155]);
    epd_data(lut[156]);
    epd_data(lut[157]);
    epd_cmd(0x2C);
    epd_data(lut[158]);
}

static void epd_turn_on_full(void) {
    epd_cmd(0x22);
    epd_data(0xC7);
    epd_cmd(0x20);
    epd_wait_busy();
}

static void epd_turn_on_partial(void) {
    epd_cmd(0x22);
    epd_data(0xCF);
    epd_cmd(0x20);
    epd_wait_busy();
}

static void epd_init_panel(void) {
    epd_reset();
    epd_wait_busy();
    epd_cmd(0x12);  // software reset
    epd_wait_busy();

    epd_cmd(0x01);  // driver output control: 200 rows
    epd_data(0xC7);
    epd_data(0x00);
    epd_data(0x01);

    epd_cmd(0x11);  // data entry mode
    epd_data(0x01);

    epd_set_windows(0, EPD_H - 1, EPD_W - 1, 0);

    epd_cmd(0x3C);  // border waveform
    epd_data(0x01);
    epd_cmd(0x18);
    epd_data(0x80);
    epd_cmd(0x22);  // load temperature/waveform
    epd_data(0xB1);
    epd_cmd(0x20);

    epd_set_cursor(0, EPD_H - 1);
    epd_wait_busy();
    epd_set_lut(WF_FULL);
}

static void epd_init_partial_mode(void) {
    epd_set_lut(WF_PARTIAL);
    epd_cmd(0x37);
    epd_data(0x00);
    epd_data(0x00);
    epd_data(0x00);
    epd_data(0x00);
    epd_data(0x00);
    epd_data(0x40);
    epd_data(0x00);
    epd_data(0x00);
    epd_data(0x00);
    epd_data(0x00);
    epd_cmd(0x3C);
    epd_data(0x80);
    epd_cmd(0x22);
    epd_data(0xC0);
    epd_cmd(0x20);
    epd_wait_busy();
    s_partial_ready = true;
}

bool epaper_init(void) {
    gpio_set_direction(PIN_EPD_PWR, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_EPD_PWR, 0);  // panel supply on
    vTaskDelay(pdMS_TO_TICKS(20));

    const gpio_config_t out = {
        .pin_bit_mask = (1ULL << PIN_EPD_RST) | (1ULL << PIN_EPD_DC) | (1ULL << PIN_EPD_CS),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    if (gpio_config(&out) != ESP_OK) return false;
    const gpio_config_t in = {
        .pin_bit_mask = (1ULL << PIN_EPD_BUSY),
        .mode = GPIO_MODE_INPUT,
    };
    if (gpio_config(&in) != ESP_OK) return false;
    gpio_set_level(PIN_EPD_RST, 1);
    gpio_set_level(PIN_EPD_CS, 1);
    gpio_set_level(PIN_EPD_DC, 1);

    const spi_bus_config_t bus = {
        .mosi_io_num = PIN_EPD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_EPD_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EPD_BUF_LEN,
    };
    esp_err_t err = spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "spi bus init: %s", esp_err_to_name(err));
        return false;
    }
    const spi_device_interface_config_t dev = {
        .clock_speed_hz = 20 * 1000 * 1000,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 4,
    };
    err = spi_bus_add_device(SPI2_HOST, &dev, &s_spi);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi device add: %s", esp_err_to_name(err));
        return false;
    }

    epd_init_panel();
    epaper_clear();
    // Establish the white image as the partial-refresh base.
    epd_cmd(0x24);
    epd_data_buf(s_fb, sizeof s_fb);
    epd_cmd(0x26);
    epd_data_buf(s_fb, sizeof s_fb);
    epd_turn_on_full();
    epd_init_partial_mode();
    s_ready = true;
    ESP_LOGI(TAG, "200x200 panel ready");
    return true;
}

void epaper_power_off(void) {
    if (s_ready) {
        epd_cmd(0x22);
        epd_data(0xC7);
        epd_cmd(0x20);
        epd_wait_busy();
    }
    gpio_set_level(PIN_EPD_PWR, 1);  // panel supply off
}

void epaper_clear(void) {
    memset(s_fb, 0xFF, sizeof s_fb);
}

void epaper_pixel(int x, int y, bool black) {
    if ((unsigned)x >= EPD_W || (unsigned)y >= EPD_H) return;
    uint8_t *p = &s_fb[y * 25 + (x >> 3)];
    const uint8_t mask = (uint8_t)(1u << (7 - (x & 7)));
    if (black) *p &= (uint8_t)~mask;
    else *p |= mask;
}

void epaper_fill_rect(int x0, int y0, int x1, int y1, bool black) {
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > EPD_W) x1 = EPD_W;
    if (y1 > EPD_H) y1 = EPD_H;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) epaper_pixel(x, y, black);
}

void epaper_rect(int x0, int y0, int x1, int y1, bool black) {
    epaper_fill_rect(x0, y0, x1, y0 + 1, black);
    epaper_fill_rect(x0, y1 - 1, x1, y1, black);
    epaper_fill_rect(x0, y0, x0 + 1, y1, black);
    epaper_fill_rect(x1 - 1, y0, x1, y1, black);
}

int epaper_text_width(const char *s, int scale) {
    const int n = (int)strlen(s);
    return n > 0 ? n * 6 * scale - scale : 0;
}

void epaper_text(int x, int y, const char *s, int scale, bool black) {
    if (scale < 1) scale = 1;
    for (; *s; s++) {
        const char *p = strchr(FONT_CHARS, *s);
        const uint8_t *g = FONT_DATA[p ? (size_t)(p - FONT_CHARS) : 0];
        for (int col = 0; col < 5; col++) {
            for (int row = 0; row < 7; row++) {
                if (g[col] & (1 << row)) {
                    epaper_fill_rect(x + col * scale, y + row * scale,
                                     x + (col + 1) * scale, y + (row + 1) * scale, black);
                }
            }
        }
        x += 6 * scale;
    }
}

void epaper_text_right(int xr, int y, const char *s, int scale, bool black) {
    epaper_text(xr - epaper_text_width(s, scale), y, s, scale, black);
}

void epaper_wave(const int16_t *samples, int n, int x0, int y0, int w, int h, bool black) {
    if (n <= 0 || w <= 0 || h <= 0) return;
    const int mid = y0 + h / 2;
    for (int x = 0; x < w; x++) {
        const int i0 = x * n / w;
        int i1 = (x + 1) * n / w;
        if (i1 <= i0) i1 = i0 + 1;
        int mn = 32767, mx = -32768;
        for (int i = i0; i < i1 && i < n; i++) {
            if (samples[i] < mn) mn = samples[i];
            if (samples[i] > mx) mx = samples[i];
        }
        int a = mid - (int)((int64_t)mx * (h / 2) / 32768);
        int b = mid - (int)((int64_t)mn * (h / 2) / 32768);
        if (a > b) { const int t = a; a = b; b = t; }
        if (a < y0) a = y0;
        if (b >= y0 + h) b = y0 + h - 1;
        epaper_fill_rect(x0 + x, a, x0 + x + 1, b + 1, black);
    }
}

void epaper_present(bool full_refresh) {
    if (!s_ready) return;
    epd_cmd(0x24);
    epd_data_buf(s_fb, sizeof s_fb);
    if (full_refresh) {
        epd_cmd(0x26);
        epd_data_buf(s_fb, sizeof s_fb);
        epd_turn_on_full();
        // Restore the partial LUT/base after a full refresh.
        epd_init_partial_mode();
    } else {
        if (!s_partial_ready) epd_init_partial_mode();
        epd_turn_on_partial();
    }
}
