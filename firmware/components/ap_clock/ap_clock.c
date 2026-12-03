#include "ap_clock.h"
#include <stddef.h>
#include <string.h>
void ap_clock_reset(ap_clock_t *clock) {
  if (clock) memset(clock, 0, sizeof(*clock));
}
bool ap_clock_set(ap_clock_t *clock, uint64_t mono, int64_t utc, int32_t zone) {
  if (!clock || mono > AP_CLOCK_SAFE_MS || utc < 0 ||
      (uint64_t)utc > AP_CLOCK_SAFE_MS || zone < -840 || zone > 840 ||
      clock->sequence == UINT32_MAX ||
      (clock->known && mono < clock->monotonic_ms)) return false;
  *clock = (ap_clock_t){.known=true,.sequence=clock->sequence+1,
      .monotonic_ms=mono,.utc_ms=utc,.timezone_minutes=zone};
  return true;
}
bool ap_clock_now(const ap_clock_t *clock, uint64_t mono, int64_t *utc) {
  if (!clock || !utc || !clock->known || mono > AP_CLOCK_SAFE_MS ||
      mono < clock->monotonic_ms) return false;
  uint64_t elapsed = mono - clock->monotonic_ms;
  if (elapsed > AP_CLOCK_SAFE_MS - (uint64_t)clock->utc_ms) return false;
  *utc = clock->utc_ms + (int64_t)elapsed;
  return true;
}
