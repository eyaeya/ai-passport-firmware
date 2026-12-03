#pragma once

/* Numeric observations exist only in the separately built validation role. */
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
#include <stdint.h>

enum {
  AP_SYNC_VALIDATION_NOT_STARTED = 0,
  AP_SYNC_VALIDATION_INIT_ENTERED = 1,
  AP_SYNC_VALIDATION_HOST_LAUNCH_REQUESTED = 2,
  AP_SYNC_VALIDATION_HOST_SYNCED = 3,
  AP_SYNC_VALIDATION_ENSURE_ADDR_DONE = 4,
  AP_SYNC_VALIDATION_INFER_ADDR_DONE = 5,
  AP_SYNC_VALIDATION_ADV_DATA_DONE = 6,
  AP_SYNC_VALIDATION_ADV_START_DONE = 7,
  AP_SYNC_VALIDATION_CONNECTED = 8,
  AP_SYNC_VALIDATION_DISCONNECTED = 9,
  AP_SYNC_VALIDATION_HOST_RESET = 10,
  AP_SYNC_VALIDATION_ADV_COMPLETE = 11
};
enum {
  AP_SYNC_VALIDATION_VALID_ENSURE_ADDR = 1u << 0,
  AP_SYNC_VALIDATION_VALID_INFER_ADDR = 1u << 1,
  AP_SYNC_VALIDATION_VALID_ADV_DATA = 1u << 2,
  AP_SYNC_VALIDATION_VALID_ADV_START = 1u << 3,
  AP_SYNC_VALIDATION_VALID_RESET_REASON = 1u << 4,
  /* adv_active/current_connected/sample_monotonic_ms form one observation.
   * Its timestamp is the last BLE host callback, NOT this getter's time. */
  AP_SYNC_VALIDATION_VALID_HOST_SAMPLE = 1u << 5,
  AP_SYNC_VALIDATION_VALID_MASK = (1u << 6) - 1
};
typedef struct {
  uint32_t stage, valid_bits, host_synced_count, host_reset_count;
  int32_t ensure_addr_rc, infer_addr_rc, adv_data_rc, adv_start_rc;
  int32_t last_reset_reason;
  uint32_t adv_active, sample_monotonic_ms;
  uint32_t connect_count, disconnect_count, current_connected;
} ap_sync_validation_t;
_Static_assert(sizeof(ap_sync_validation_t) == 56, "validation BLE numeric snapshot");

/* Non-ISR: one short critical-section copy, with no allocation, host API,
 * logging, event insertion, or control action. NULL is a no-op.
 * Counts are boot-lifetime saturating event counts, always valid; connect_count
 * counts only successful connects, disconnect_count counts all GAP disconnects.
 * Stage is the latest observed point, not success/progress or a monotonic value.
 * Return codes are valid only with their bits; successful host resync/reset
 * invalidates the previous address/advertising attempt. Invalid fields are zero.
 * The reset reason is retained across later host syncs. Host sampling runs in
 * existing GAP/sync/reset callbacks and may be arbitrarily old; uint32 ms wraps.
 * No identity, handles, peers, application content, or automatic repair. */
void ap_sync_validation_snapshot(ap_sync_validation_t *out);
#endif
