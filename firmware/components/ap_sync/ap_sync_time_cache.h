#pragma once
#include "ap_sync.h"
#include "ap_contracts.h"
#define AP_SYNC_TIME_CACHE_CAPACITY AP_CONTRACT_TIME_OPERATION_CACHE
typedef struct {
  unsigned count;
  struct {char id[33];int64_t utc_ms;int32_t tz;ap_sync_time_result_t result;} entries[AP_SYNC_TIME_CACHE_CAPACITY];
} ap_sync_time_cache_t;
/* One cache per TCP session / GATT epoch; successful entries never evicted.
 * INVALID_ARG means same ID/different content. NO_MEM means full, retry with
 * a new ID in a new connection. Failures never consume a cache slot. */
esp_err_t ap_sync_time_apply(ap_sync_time_cache_t *cache,const ap_sync_config_t *config,
    const char *id,int64_t utc_ms,int32_t tz,ap_sync_time_result_t *out);
