/* Pure C99 streaming log-mel + CNN wake-word detector ("hey rick").
 *
 * Numerically matches tools/wakeword/features.py (log-mel, quantization) and the
 * PyTorch CNN exported in wakeword_model.h (Conv2d k3 stride2 pad1, ReLU,
 * channel-major flatten, FC16->1, sigmoid). The mel filterbank is computed once
 * at ww_init() using the same HTK mel formula as features.mel_matrix().
 */

#if defined(ESP_PLATFORM) && defined(__GNUC__)
#pragma GCC optimize("O3")
#endif

#include "wakeword.h"
#include "wakeword_model.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
static void *ww_alloc(size_t n) { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
#else
static void *ww_alloc(size_t n) { return malloc(n); }
#endif

#define WW_PI 3.14159265358979323846
#define WW_NBINS (WW_NFFT / 2 + 1)

/* Conv output dimensions: k=3, stride=2, pad=1 -> floor((L-1)/2)+1. */
#define WW_D1_H ((WW_FRAMES - 1) / 2 + 1)
#define WW_D1_W ((WW_MELS - 1) / 2 + 1)
#define WW_D2_H ((WW_D1_H - 1) / 2 + 1)
#define WW_D2_W ((WW_D1_W - 1) / 2 + 1)
#define WW_D3_H ((WW_D2_H - 1) / 2 + 1)
#define WW_D3_W ((WW_D2_W - 1) / 2 + 1)
#define WW_D4_H ((WW_D3_H - 1) / 2 + 1)
#define WW_D4_W ((WW_D3_W - 1) / 2 + 1)

/* Compile-time sanity checks against the exported architecture. */
typedef char ww_check_c1[(WW_C1_OUT == 8 && WW_C2_OUT == 12 && WW_C3_OUT == 16 && WW_C4_OUT == 16) ? 1 : -1];
typedef char ww_check_fc[(WW_FC1_IN == WW_C4_OUT * WW_D4_H * WW_D4_W) ? 1 : -1];
typedef char ww_check_fft[((WW_NFFT & (WW_NFFT - 1)) == 0 && WW_NFFT >= WW_WIN) ? 1 : -1];

#ifndef WW_FMIN
#define WW_FMIN 20.0f
#endif
#ifndef WW_FMAX
#define WW_FMAX 7600.0f
#endif

typedef struct {
    int initialized;
    float *mel;        /* WW_MELS * WW_NBINS */
    float *hann;       /* WW_WIN */
    float *tw_c;       /* WW_NFFT / 2 */
    float *tw_s;       /* WW_NFFT / 2 */
    float *fft_re;     /* WW_NFFT */
    float *fft_im;     /* WW_NFFT */
    float *power;      /* WW_NBINS */
    float *buf_a;      /* max conv output: WW_C1_OUT * WW_D1_H * WW_D1_W */
    float *buf_b;      /* max second conv output: WW_C2_OUT * WW_D2_H * WW_D2_W */
    int16_t *ring;     /* WW_WIN samples */
    uint8_t *feat_ring; /* WW_FRAMES * WW_MELS */
    uint8_t *window;   /* WW_FRAMES * WW_MELS, ordered oldest -> newest */
    int ring_wr;
    int samples_to_frame;
    int frames_total;
} ww_state_t;

static ww_state_t s;

static void ww_release(void) {
    free(s.mel);
    free(s.hann);
    free(s.tw_c);
    free(s.tw_s);
    free(s.fft_re);
    free(s.fft_im);
    free(s.power);
    free(s.buf_a);
    free(s.buf_b);
    free(s.ring);
    free(s.feat_ring);
    free(s.window);
    memset(&s, 0, sizeof(s));
}

static void *ww_zalloc(size_t n) {
    void *p = ww_alloc(n);
    if (p) memset(p, 0, n);
    return p;
}


static void ww_build_mel(float *mel) {
    const int nbins = WW_NBINS;
    const double sr = (double)WW_SR;
    const double fmin = (double)WW_FMIN;
    const double fmax = (double)WW_FMAX;
    const double mel_min = 2595.0 * log10(1.0 + fmin / 700.0);
    const double mel_max = 2595.0 * log10(1.0 + fmax / 700.0);
    double pts[WW_MELS + 2];
    for (int i = 0; i < WW_MELS + 2; i++) {
        double m = mel_min + (mel_max - mel_min) * (double)i / (double)(WW_MELS + 1);
        pts[i] = 700.0 * (pow(10.0, m / 2595.0) - 1.0);
    }
    for (int k = 0; k < nbins; k++) {
        double f = (sr / 2.0) * (double)k / (double)(nbins - 1);
        for (int m = 0; m < WW_MELS; m++) {
            double lo = pts[m], ce = pts[m + 1], hi = pts[m + 2];
            double den_up = ce - lo;
            double den_dn = hi - ce;
            if (den_up < 1e-9) den_up = 1e-9;
            if (den_dn < 1e-9) den_dn = 1e-9;
            double up = (f - lo) / den_up;
            double dn = (hi - f) / den_dn;
            double v = up < dn ? up : dn;
            if (v < 0.0) v = 0.0;
            mel[m * nbins + k] = (float)v;
        }
    }
}

bool ww_init(void) {
    if (s.initialized) {
        ww_reset();
        return true;
    }
    memset(&s, 0, sizeof(s));

    const size_t n_mel = (size_t)WW_MELS * WW_NBINS;
    const size_t n_buf_a = (size_t)WW_C1_OUT * WW_D1_H * WW_D1_W;
    const size_t n_buf_b = (size_t)WW_C2_OUT * WW_D2_H * WW_D2_W;

    s.mel = (float *)ww_zalloc(n_mel * sizeof(float));
    s.hann = (float *)ww_zalloc((size_t)WW_WIN * sizeof(float));
    s.tw_c = (float *)ww_zalloc((size_t)(WW_NFFT / 2) * sizeof(float));
    s.tw_s = (float *)ww_zalloc((size_t)(WW_NFFT / 2) * sizeof(float));
    s.fft_re = (float *)ww_zalloc((size_t)WW_NFFT * sizeof(float));
    s.fft_im = (float *)ww_zalloc((size_t)WW_NFFT * sizeof(float));
    s.power = (float *)ww_zalloc((size_t)WW_NBINS * sizeof(float));
    s.buf_a = (float *)ww_zalloc(n_buf_a * sizeof(float));
    s.buf_b = (float *)ww_zalloc(n_buf_b * sizeof(float));
    s.ring = (int16_t *)ww_zalloc((size_t)WW_WIN * sizeof(int16_t));
    s.feat_ring = (uint8_t *)ww_zalloc((size_t)WW_FRAMES * WW_MELS);
    s.window = (uint8_t *)ww_zalloc((size_t)WW_FRAMES * WW_MELS);

    if (!s.mel || !s.hann || !s.tw_c || !s.tw_s || !s.fft_re || !s.fft_im ||
        !s.power || !s.buf_a || !s.buf_b || !s.ring || !s.feat_ring || !s.window) {
        ww_release();
        return false;
    }

    ww_build_mel(s.mel);

    for (int n = 0; n < WW_WIN; n++) {
        double a = 2.0 * WW_PI * (double)n / (double)(WW_WIN - 1);
        s.hann[n] = (float)(0.5 - 0.5 * cos(a));
    }
    for (int k = 0; k < WW_NFFT / 2; k++) {
        double a = -2.0 * WW_PI * (double)k / (double)WW_NFFT;
        s.tw_c[k] = (float)cos(a);
        s.tw_s[k] = (float)sin(a);
    }

    s.initialized = 1;
    ww_reset();
    return true;
}

void ww_reset(void) {
    s.ring_wr = 0;
    s.samples_to_frame = WW_WIN;
    s.frames_total = 0;
}

int ww_frames(void) { return s.frames_total; }

bool ww_ready(void) { return s.frames_total >= WW_FRAMES; }

static void ww_fft(float *re, float *im) {
    const int n = WW_NFFT;
    /* bit-reversal permutation */
    for (int i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    /* iterative radix-2 decimation-in-time */
    for (int len = 2; len <= n; len <<= 1) {
        const int half = len >> 1;
        const int step = n / len;
        for (int base = 0; base < n; base += len) {
            for (int j = 0; j < half; j++) {
                const int k = j * step;
                const float wr = s.tw_c[k];
                const float wi = s.tw_s[k];
                const int a = base + j;
                const int b = a + half;
                const float br = re[b], bi = im[b];
                const float tr = br * wr - bi * wi;
                const float ti = br * wi + bi * wr;
                const float ar = re[a], ai = im[a];
                re[a] = ar + tr;
                im[a] = ai + ti;
                re[b] = ar - tr;
                im[b] = ai - ti;
            }
        }
    }
}

/* Compute one log-mel frame from the latest WW_WIN samples in the ring. */
static void ww_extract_frame(const int16_t *ring, int oldest, uint8_t *out) {
    for (int i = 0; i < WW_WIN; i++) {
        int idx = oldest + i;
        if (idx >= WW_WIN) idx -= WW_WIN;
        s.fft_re[i] = (float)ring[idx] * s.hann[i];
        s.fft_im[i] = 0.0f;
    }
    for (int i = WW_WIN; i < WW_NFFT; i++) {
        s.fft_re[i] = 0.0f;
        s.fft_im[i] = 0.0f;
    }
    ww_fft(s.fft_re, s.fft_im);
    for (int k = 0; k < WW_NBINS; k++) {
        float r = s.fft_re[k], im = s.fft_im[k];
        s.power[k] = r * r + im * im;
    }
    for (int m = 0; m < WW_MELS; m++) {
        const float *fb = s.mel + (size_t)m * WW_NBINS;
        float e = 0.0f;
        for (int k = 0; k < WW_NBINS; k++) e += fb[k] * s.power[k];
        float lm = logf(e + WW_EPS);
        float q = rintf(((lm - WW_FEAT_MEAN) / WW_FEAT_STD) * WW_Q_SCALE + 128.0f);
        if (q < 0.0f) q = 0.0f;
        if (q > 255.0f) q = 255.0f;
        out[m] = (uint8_t)q;
    }
}

static void ww_conv(const float *weight, const float *bias,
                    int in_ch, int in_h, int in_w,
                    int out_ch, int out_h, int out_w,
                    const float *in, float *out) {
    for (int oc = 0; oc < out_ch; oc++) {
        for (int oh = 0; oh < out_h; oh++) {
            for (int ow = 0; ow < out_w; ow++) {
                float acc = bias[oc];
                for (int ic = 0; ic < in_ch; ic++) {
                    const float *kern = weight + ((oc * in_ch + ic) * 3) * 3;
                    const float *src = in + (size_t)ic * in_h * in_w;
                    for (int kh = 0; kh < 3; kh++) {
                        int ih = oh * 2 + kh - 1;
                        if (ih < 0 || ih >= in_h) continue;
                        for (int kw = 0; kw < 3; kw++) {
                            int iw = ow * 2 + kw - 1;
                            if (iw < 0 || iw >= in_w) continue;
                            acc += kern[kh * 3 + kw] * src[ih * in_w + iw];
                        }
                    }
                }
                out[(size_t)(oc * out_h + oh) * out_w + ow] = acc > 0.0f ? acc : 0.0f;
            }
        }
    }
}

/* Conv1 consumes the uint8 quantized window with on-the-fly normalization. */
static void ww_conv1(const uint8_t *win, float *out) {
    for (int oc = 0; oc < WW_C1_OUT; oc++) {
        for (int oh = 0; oh < WW_D1_H; oh++) {
            for (int ow = 0; ow < WW_D1_W; ow++) {
                float acc = WW_C1_B[oc];
                const float *kern = WW_C1_W + oc * 9;
                for (int kh = 0; kh < 3; kh++) {
                    int ih = oh * 2 + kh - 1;
                    if (ih < 0 || ih >= WW_FRAMES) continue;
                    for (int kw = 0; kw < 3; kw++) {
                        int iw = ow * 2 + kw - 1;
                        if (iw < 0 || iw >= WW_MELS) continue;
                        float x = ((float)win[ih * WW_MELS + iw] - 128.0f) / WW_Q_SCALE;
                        acc += kern[kh * 3 + kw] * x;
                    }
                }
                out[(size_t)(oc * WW_D1_H + oh) * WW_D1_W + ow] = acc > 0.0f ? acc : 0.0f;
            }
        }
    }
}

float ww_score(void) {
    if (!s.initialized || s.frames_total < WW_FRAMES) return 0.0f;

    const int start = s.frames_total % WW_FRAMES;
    for (int i = 0; i < WW_FRAMES; i++) {
        int src = start + i;
        if (src >= WW_FRAMES) src -= WW_FRAMES;
        memcpy(s.window + (size_t)i * WW_MELS, s.feat_ring + (size_t)src * WW_MELS, WW_MELS);
    }

    ww_conv1(s.window, s.buf_a);
    ww_conv(WW_C2_W, WW_C2_B, WW_C1_OUT, WW_D1_H, WW_D1_W,
            WW_C2_OUT, WW_D2_H, WW_D2_W, s.buf_a, s.buf_b);
    ww_conv(WW_C3_W, WW_C3_B, WW_C2_OUT, WW_D2_H, WW_D2_W,
            WW_C3_OUT, WW_D3_H, WW_D3_W, s.buf_b, s.buf_a);
    ww_conv(WW_C4_W, WW_C4_B, WW_C3_OUT, WW_D3_H, WW_D3_W,
            WW_C4_OUT, WW_D4_H, WW_D4_W, s.buf_a, s.buf_b);

    float hidden[WW_FC1_OUT];
    for (int o = 0; o < WW_FC1_OUT; o++) {
        float acc = WW_FC1_B[o];
        const float *row = WW_FC1_W + (size_t)o * WW_FC1_IN;
        for (int i = 0; i < WW_FC1_IN; i++) acc += row[i] * s.buf_b[i];
        hidden[o] = acc > 0.0f ? acc : 0.0f;
    }
    float logit = WW_FC2_B[0];
    for (int i = 0; i < WW_FC1_OUT; i++) logit += WW_FC2_W[i] * hidden[i];
    return 1.0f / (1.0f + expf(-logit));
}

void ww_push_16k(const int16_t *samples, int n) {
    if (!s.initialized || !samples || n <= 0) return;
    for (int i = 0; i < n; i++) {
        s.ring[s.ring_wr] = samples[i];
        s.ring_wr++;
        if (s.ring_wr >= WW_WIN) s.ring_wr = 0;
        if (--s.samples_to_frame == 0) {
            uint8_t frame[WW_MELS];
            /* oldest sample is the one just overwritten next, i.e. ring_wr */
            ww_extract_frame(s.ring, s.ring_wr, frame);
            int slot = s.frames_total % WW_FRAMES;
            memcpy(s.feat_ring + (size_t)slot * WW_MELS, frame, WW_MELS);
            s.frames_total++;
            s.samples_to_frame = WW_HOP;
        }
    }
}
