#pragma once
#include <stdbool.h>
#include <stdint.h>

#define AP_CLOCK_SAFE_MS UINT64_C(9007199254740991)
typedef struct {
  bool known;
  uint32_t sequence;
  uint64_t monotonic_ms;
  int64_t utc_ms;
  int32_t timezone_minutes;
} ap_clock_t;
/* Pure state: caller serializes access. No persisted UTC is accepted on reset.
 * Repeated TIME_SET operation IDs must be deduplicated by the protocol owner. */
void ap_clock_reset(ap_clock_t *clock);
bool ap_clock_set(ap_clock_t *clock, uint64_t monotonic_ms, int64_t utc_ms,
                  int32_t timezone_minutes);
bool ap_clock_now(const ap_clock_t *clock, uint64_t monotonic_ms,
                  int64_t *utc_ms);
