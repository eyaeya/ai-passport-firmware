#pragma once

#include "ap_recovery_update.h"
#include "esp_partition.h"

typedef struct {
    const esp_partition_t *stage;
    const esp_partition_t *target;
    uint8_t *scratch;
    bool (*peer_idle)(void);
} ap_ru_esp_context_t;

/* Only the normal split-layout app can obtain this writable port. The owner
 * retains the context/scratch and serializes use until the operation ends. */
ap_ru_result_t ap_ru_esp_bind(ap_ru_esp_context_t *context, ap_ru_io_t *io, uint8_t scratch[AP_RU_SECTOR]);

/* Register the board's live battery check during app startup, before any
 * writer runs. A missing check fails closed. The Recovery image's read-only
 * application gate does not need a board battery driver. */
void ap_ru_esp_set_battery_check(bool (*check)(void));

#define AP_OTA_MIN_BATTERY_PERCENT 30

/* Boot calls this after the gauge initializes, before other app tasks own Flash. */
ap_ru_result_t ap_ru_esp_boot_resume(void);

/* Caller must already have validated the complete live split partition table
 * and hold the ordinary installation lease. This opens no writable port. */
ap_ru_result_t ap_ru_esp_application_gate(void);

/* These read-only checks run under the normal application's maintenance owner. */
ap_ru_result_t ap_ru_esp_ota_status(ap_ru_phase_t *phase, ap_ru_manifest_t *manifest, bool *power_available);
ap_ru_result_t ap_ru_esp_ota_reboot_gate(const ap_ru_image_identity_t *expected);
