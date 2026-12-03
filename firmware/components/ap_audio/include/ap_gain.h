#pragma once
#include <stddef.h>
#include <stdint.h>
/* Playback-only Q16 gain: target peak 30000, unity minimum, +18 dB maximum.
 * These acoustic defaults require speaker listening, not capture/ASR changes. */
uint32_t ap_gain_for_peak(uint32_t pcm_peak);
void ap_gain_apply(int16_t *pcm, size_t samples, uint32_t gain_q16);
