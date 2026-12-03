#pragma once
#include "esp_err.h"
#include <stdbool.h>
/* Serial startup after scheduler/NVS and before UI/audio allocations. Public
 * Wi-Fi init/deinit runs in persistent sys_evt then ap_sync task contexts.
 * Never starts Wi-Fi/BLE. Failure is sticky and must stop product startup. */
esp_err_t ap_sync_bootstrap_network(void);
/* Internal startup contract shared with ap_sync.c; not session operations. */
esp_err_t ap_sync_prepare_worker(void);
void ap_sync_bootstrap_worker_wait(void);
bool ap_sync_bootstrap_ready(void);
esp_err_t ap_sync_bootstrap_worker_release(void);
