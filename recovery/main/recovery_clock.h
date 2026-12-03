#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AP_RECOVERY_SET_UTC 0x0du
#define AP_RECOVERY_CLOCK_PACKET_SIZE 13u
#define AP_RECOVERY_UTC_MIN_MS UINT64_C(1767225600000)
#define AP_RECOVERY_UTC_MAX_MS UINT64_C(4102444800000)
#define AP_RECOVERY_CLOCK_MAX_AGE_MS UINT64_C(120000)

/* UTC comes from the user's phone, as with recording time. This is not a
 * cryptographic time authority. All adapter access uses the installer guard. */
typedef struct {
    uint32_t nonce;
    uint64_t utc_ms;
    uint64_t monotonic_ms;
    bool ready;
} ap_recovery_clock_t;
void ap_recovery_clock_init(ap_recovery_clock_t *clock, uint32_t nonce);
bool ap_recovery_clock_set(ap_recovery_clock_t *clock, const uint8_t *packet,
                          size_t bytes, uint32_t next_nonce, uint64_t monotonic_ms,
                          bool install_busy);
bool ap_recovery_clock_get(const ap_recovery_clock_t *clock, uint64_t monotonic_ms,
                          uint64_t *utc_ms);
