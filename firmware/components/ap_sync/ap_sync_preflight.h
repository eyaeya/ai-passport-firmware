#pragma once
#include "esp_err.h"

/* Normal API use after scheduler startup, before network initialization.
 * Moves three known process-lifetime lazy locks ahead of transient Wi-Fi
 * allocations; does not set wall time, access lock internals, or free locks. */
esp_err_t ap_sync_preflight(void);
