// Minimal 200x200 1-bit e-paper driver and mono drawing helpers for the
// Waveshare ESP32-S3-ePaper-1.54 V2.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define EPAPER_W 200
#define EPAPER_H 200

// Powers the panel, initializes SPI/GPIO, clears the screen and prepares
// partial refresh. Returns false if SPI setup failed.
bool epaper_init(void);

// Powers down the panel supply (GPIO6 high on the V2 board).
void epaper_power_off(void);

// Framebuffer drawing (black = ink, white = paper).
void epaper_clear(void);
void epaper_pixel(int x, int y, bool black);
void epaper_fill_rect(int x0, int y0, int x1, int y1, bool black);
void epaper_rect(int x0, int y0, int x1, int y1, bool black);

// 5x7 bitmap text, scale 1..3. Only uppercase ASCII, digits and the small
// punctuation set in the font table are supported; other chars map to space.
int epaper_text_width(const char *s, int scale);
void epaper_text(int x, int y, const char *s, int scale, bool black);
void epaper_text_right(int xr, int y, const char *s, int scale, bool black);

// Draws a compact audio waveform inside the given box.
void epaper_wave(const int16_t *samples, int n, int x0, int y0, int w, int h, bool black);

// Pushes the framebuffer to the panel. Full refresh clears ghosting; partial
// refresh is faster and leaves the previous image as the base.
void epaper_present(bool full_refresh);

#ifdef __cplusplus
}
#endif
