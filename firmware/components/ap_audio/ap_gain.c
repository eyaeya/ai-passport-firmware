#include "ap_gain.h"
#include <stdbool.h>
#define UNITY 65536u
#define MAX_GAIN 520570u
uint32_t ap_gain_for_peak(uint32_t peak) {
  if (!peak || peak > 32768u) return UNITY;
  uint32_t gain = (uint32_t)(((uint64_t)30000u * UNITY) / peak);
  return gain < UNITY ? UNITY : gain > MAX_GAIN ? MAX_GAIN : gain;
}
void ap_gain_apply(int16_t *pcm, size_t count, uint32_t gain) {
  if (gain < UNITY) gain = UNITY;
  if (gain > MAX_GAIN) gain = MAX_GAIN;
  for (size_t i = 0; i < count; i++) {
    int64_t value = (int64_t)pcm[i] * gain / UNITY;
    bool negative = value < 0;
    if (negative) value = -value; /* int64_t includes INT16_MIN safely. */
    /* Continuous soft knee at 0.75 full scale; bounded below 32767. */
    if (value > 24576) {
      int64_t excess = value - 24576;
      value = 24576 + 8191 * excess / (8191 + excess);
    }
    pcm[i] = (int16_t)(negative ? -value : value);
  }
}
