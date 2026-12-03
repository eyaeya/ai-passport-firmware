#pragma once
#include "ap_store.h"
#include "ap_auth.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct {
  char boot_id[17];
  uint32_t anchor_seq;
  uint64_t anchor_monotonic_ms;
  int64_t anchor_utc_ms;
  int32_t tz_offset_min;
} ap_sync_time_result_t;
typedef struct {
  bool clock_known;
  ap_sync_time_result_t time;
  uint64_t honor_revision;
  char fontset_id[33];
  enum { AP_SYNC_CREDENTIAL_UNINITIALIZED, AP_SYNC_CREDENTIAL_READY,
         AP_SYNC_CREDENTIAL_INVALID } credential_state;
} ap_sync_info_t;
typedef struct {
  bool storage_ready, busy, battery_valid;
  uint32_t unsynced_records, battery_percent, battery_age_ms;
} ap_sync_firmware_status_t;
struct ap_ru_image_identity;
typedef enum {
  AP_SYNC_RECOVERY_EMPTY, AP_SYNC_RECOVERY_PENDING, AP_SYNC_RECOVERY_APPLIED,
} ap_sync_recovery_ota_phase_t;
typedef struct {
  ap_sync_recovery_ota_phase_t phase;
  bool usb_ready; /* Wire compatibility: reports that OTA power is sufficient. */
  uint32_t revision, image_bytes;
  uint8_t sha256[32];
} ap_sync_recovery_ota_status_t;
typedef struct {
  bool cleanup_enabled;
  /* All callbacks run only on the persistent sync worker, never BLE host.
   * acquire/set_time/info may wait <= 1 second for the app owner queue reply.
   * release must complete owner handoff; it occurs only after confirmed TCP
   * close and Wi-Fi stop/deinit. A failed cleanup retains ownership. */
  bool (*acquire)(void *ctx);
  /* completed requires a fully transmitted successful END response. */
  void (*release)(bool completed, void *ctx);
  esp_err_t (*set_time)(const char *op_id, int64_t utc_ms, int32_t tz_offset_min,
                       ap_sync_time_result_t *out, void *ctx);
  esp_err_t (*info)(ap_sync_info_t *out, void *ctx);
  /* Read-only, bounded owner/store RAM snapshot. No I2C, Flash or reservation. */
  esp_err_t (*firmware_status)(ap_sync_firmware_status_t *out, void *ctx);
  /* Ready/idle RAM snapshot. Busy or unavailable is distinct from zero. */
  esp_err_t (*inventory)(uint32_t *records, uint32_t *corrupt, void *ctx);
  /* Commits a verified install journal while reserving the app owner. Positive
   * result requires restart even if the GATT response/link is lost. */
  int (*firmware_enter_recovery)(void *ctx);
  bool staged_firmware_handoff;
  /* Independent discovery for clients that know this command. Keep INFO stable. */
  const char *(*recovery_ota_status)(ap_sync_recovery_ota_status_t *out, void *ctx);
  /* Verifies the staged image and reserves maintenance until firmware_restart. */
  const char *(*recovery_ota_reboot)(const struct ap_ru_image_identity *expected, void *ctx);
  void (*firmware_restart)(void *ctx);
  void (*status_changed)(const char *state, void *ctx);
  ap_auth_error_t (*cloud_begin)(uint32_t epoch, const char *request_id,
      const char *payload, const char *server_tag, ap_auth_result_t *out, void *ctx);
  ap_auth_error_t (*cloud_status)(uint32_t epoch, const char *target_request_id,
      bool cancel, ap_auth_result_t *out, void *ctx);
  /* Signed public honor update. NULL error means durably committed. */
  const char *(*honor_set)(uint32_t epoch,const char *payload,const char *server_tag,
                          uint64_t *revision,void *ctx);
  /* Only this hook runs on the BLE host: it must merely publish an atomic
   * epoch, never wait, allocate, perform crypto, touch LVGL or take app locks. */
  void (*ble_epoch_changed)(uint32_t epoch, void *ctx);
  void *ctx;
} ap_sync_config_t;
/* Must follow successful ap_sync_bootstrap_network(), before normal use. */
esp_err_t ap_sync_init(const ap_sync_config_t *config);
void ap_sync_cancel(void);
bool ap_sync_is_active(void);
