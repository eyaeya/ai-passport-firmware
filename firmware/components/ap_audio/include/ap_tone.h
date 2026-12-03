#pragma once
#include <stddef.h>
#include <stdint.h>
typedef enum {
  AP_CUE_NONE, AP_CUE_TICK, AP_CUE_OPEN, AP_CUE_START, AP_CUE_WARN,
  AP_CUE_SAVED, AP_CUE_SHORT, AP_CUE_REJECT, AP_CUE_SYNC_DONE, AP_CUE_SYNC_LOST,
  AP_CUE_COUNT,
  AP_CUE_AUTH_APPROVED = AP_CUE_SYNC_DONE,
  AP_CUE_AUTH_CANCELLED = AP_CUE_SYNC_LOST
} ap_cue_t;
typedef struct { ap_cue_t cue; uint32_t sample, phase, note_sample; uint8_t note; } ap_tone_t;
/* 16 kHz mono, fixed flash sine table, bounded caller-owned output. */
void ap_tone_init(ap_tone_t *tone, ap_cue_t cue);
size_t ap_tone_read(ap_tone_t *tone, int16_t *pcm, size_t capacity);
uint32_t ap_tone_samples(ap_cue_t cue);
