/* Host harness for firmware/main/wakeword.c.
 *
 * Usage: test_host <16 kHz mono s16le WAV>
 * Feeds samples in 160-sample chunks, calls ww_score() after each chunk, and prints
 * the maximum score and total log-mel frames produced.
 */

#include "wakeword.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const unsigned char *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Minimal RIFF/WAVE parser: accepts 16-bit PCM mono 16 kHz. */
static int read_wav16k(const char *path, int16_t **out, size_t *out_n) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long sz = ftell(f);
    if (sz <= 44) { fclose(f); return 0; }
    rewind(f);
    unsigned char *buf = (unsigned char *)malloc((size_t)sz);
    if (!buf) { fclose(f); return 0; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return 0; }
    fclose(f);

    if (memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        free(buf);
        return 0;
    }
    int have_fmt = 0;
    size_t pos = 12;
    uint16_t channels = 0, bits = 0, format = 0;
    uint32_t rate = 0;
    const unsigned char *data = NULL;
    uint32_t data_bytes = 0;
    while (pos + 8 <= (size_t)sz) {
        uint32_t csz = rd32(buf + pos + 4);
        const unsigned char *body = buf + pos + 8;
        if (pos + 8 + csz > (size_t)sz) break;
        if (memcmp(buf + pos, "fmt ", 4) == 0 && csz >= 16) {
            format = rd16(body + 0);
            channels = rd16(body + 2);
            rate = rd32(body + 4);
            bits = rd16(body + 14);
            have_fmt = 1;
        } else if (memcmp(buf + pos, "data", 4) == 0) {
            data = body;
            data_bytes = csz;
            break;
        }
        pos += 8 + csz + (csz & 1u);
    }
    if (!have_fmt || !data || format != 1 || channels != 1 || bits != 16 || rate != 16000) {
        free(buf);
        return 0;
    }
    size_t n = data_bytes / 2;
    int16_t *pcm = (int16_t *)malloc(n * sizeof(int16_t));
    if (!pcm) { free(buf); return 0; }
    for (size_t i = 0; i < n; i++) pcm[i] = (int16_t)rd16(data + 2 * i);
    free(buf);
    *out = pcm;
    *out_n = n;
    return 1;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <16k-mono-s16le.wav>\n", argv[0]);
        return 2;
    }
    int16_t *pcm = NULL;
    size_t n = 0;
    if (!read_wav16k(argv[1], &pcm, &n)) {
        fprintf(stderr, "failed to read 16 kHz mono s16le wav: %s\n", argv[1]);
        return 1;
    }
    if (!ww_init()) {
        fprintf(stderr, "ww_init failed\n");
        free(pcm);
        return 1;
    }
    ww_reset();
    float max_score = 0.0f;
    size_t off = 0;
    while (off < n) {
        int chunk = (int)((n - off) < 160 ? (n - off) : 160);
        ww_push_16k(pcm + off, chunk);
        float sc = ww_score();
        if (sc > max_score) max_score = sc;
        off += (size_t)chunk;
    }
    printf("frames=%d max_score=%.6f\n", ww_frames(), (double)max_score);
    free(pcm);
    return 0;
}
