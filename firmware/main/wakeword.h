#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Streaming log-mel CNN wake-word detector ("hey rick").
 *
 * Typical use:
 *   if (!ww_init()) { ... }
 *   ww_push_16k(samples, n);           // any chunk size, 16 kHz mono s16
 *   if (ww_ready()) {                  // >= WW_FRAMES log-mel frames available
 *       float p = ww_score();          // sigmoid probability of latest window
 *       // trigger when WW_TRIGGER_COUNT consecutive scores >= WW_THRESHOLD
 *   }
 */

bool ww_init(void);                    /* allocate buffers; idempotent */
void ww_reset(void);                   /* clear framing/feature state */
void ww_push_16k(const int16_t *samples, int n);
int ww_frames(void);                   /* total log-mel frames since reset */
bool ww_ready(void);                   /* ww_frames() >= WW_FRAMES */
float ww_score(void);                  /* sigmoid probability; 0 if not ready */

#ifdef __cplusplus
}
#endif
