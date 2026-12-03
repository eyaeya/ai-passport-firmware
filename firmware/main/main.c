/* Product startup. Business ownership/input are in product_app/ap_owner;
 * no Demo main, debug control or implicit data migration is linked. */
#include "bsp_audio.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "ap_audio.h"
#include "ap_clock.h"
#include "ap_metrics.h"
#include "ap_store.h"
#include "ap_sync_bootstrap.h"
#include "product_app.h"
#include "ap_identity.h"
#include "ap_handoff.h"
#include "../../contracts/flash_layout.h"
#if AP_LAYOUT_HAS_STAGE
#include "ap_recovery_update_esp.h"
#endif
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_pm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "nvs_flash.h"
#include "opus.h"
#include <string.h>
#include <stdio.h>

#if ESP_IDF_VERSION != ESP_IDF_VERSION_VAL(5, 5, 3) || !CONFIG_IDF_TARGET_ESP32C3
#error "Product foundation is locked to ESP32-C3 and ESP-IDF 5.5.3"
#endif
#if defined(CONFIG_AP_MAINTENANCE_BUILD) && CONFIG_AP_MAINTENANCE_BUILD
#error "Maintenance transport must never enter normal product firmware"
#endif
#if defined(CONFIG_AP_DEBUG_CONTROL) && CONFIG_AP_DEBUG_CONTROL
#error "Demo APD1 control must not enter the product build"
#endif
#if defined(AP_VALIDATION_BUILD) && !defined(AP_VALIDATION_PROJECT)
#error "Validation bridge requires the independent validation engineering target"
#endif
_Static_assert(CONFIG_AP_BITRATE == 12000 && CONFIG_AP_SLOT_BYTES == 49152,
               "Recording layout/codec require a versioned change");
_Static_assert(CONFIG_FREERTOS_HZ == 1000 && CONFIG_LV_MEM_SIZE_KILOBYTES == 16 &&
               CONFIG_LV_DEF_REFR_PERIOD == 100,
               "Re-review audio scheduling and display resources");
_Static_assert(CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM == 6 &&
               CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM == 32 &&
               CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM == 6,
               "Preserve the diag23 wireless resource baseline");

static const char *TAG = "product";

#if AP_LAYOUT_HAS_STAGE
static bool recovery_ota_battery_ready(void) {
  return bsp_battery_soc() >= AP_OTA_MIN_BATTERY_PERCENT;
}
#endif

static esp_err_t check_layout(void) {
  const struct { const char *name; uint32_t offset, bytes; } expected[] = {
      {"factory", AP_LAYOUT_APP_OFFSET, AP_LAYOUT_APP_BYTES}, {"voice", 0x2e4000, 0x3c0000},
      {"record_meta", 0x6a4000, 0x10000}, {"identity", 0x6b4000, 0x4000},
      {"netcfg", 0x6bc000, 0x4000}, {"recovery", 0x6c0000, 0x140000}};
  for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
    const esp_partition_t *p = esp_partition_find_first(
        ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, expected[i].name);
    if (!p || p->address != expected[i].offset || p->size != expected[i].bytes)
      return ESP_ERR_INVALID_STATE;
  }
#if AP_LAYOUT_HAS_STAGE
  const esp_partition_t *stage = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, AP_LAYOUT_STAGE_SUBTYPE, "rec_stage");
  if (!stage || stage->address != AP_LAYOUT_STAGE_OFFSET || stage->size != AP_LAYOUT_STAGE_BYTES ||
      !ap_handoff_layout_valid_esp()) return ESP_ERR_INVALID_STATE;
#endif
  return ESP_OK;
}

void app_main(void) {
  ESP_LOGI(TAG, "Product v2 integration; physical validation pending");
  /* Keep the reset clue even under the release WARN log ceiling. */
  ESP_LOGW(TAG, "Boot reset_reason=%d", (int)esp_reset_reason());
  ESP_ERROR_CHECK(ap_metrics_install_alloc_hook());
  ESP_ERROR_CHECK(check_layout());
  /* Never auto-erase unknown NVS or initialize recording/identity partitions. */
  ESP_ERROR_CHECK(nvs_flash_init());
  uint8_t factory[6], station[6];
  ESP_ERROR_CHECK(esp_efuse_mac_get_default(factory));
  ESP_ERROR_CHECK(esp_read_mac(station, ESP_MAC_WIFI_STA));
  if (memcmp(factory, station, sizeof(factory))) {
    ESP_LOGE(TAG, "Factory identity mismatch; initialization stopped");
    return;
  }
  char card_id[13];
  snprintf(card_id, sizeof(card_id), "%02x%02x%02x%02x%02x%02x",
      factory[0], factory[1], factory[2], factory[3], factory[4], factory[5]);
  /* Establish real persistent task TLS before LVGL/codec allocations fragment
   * internal memory; do not replace this with a main-task warmup. */
  ESP_ERROR_CHECK(ap_sync_bootstrap_network());
  ESP_ERROR_CHECK(bsp_display_init());
  if (!bsp_lvgl_init()) {
    ESP_LOGE(TAG, "Display initialization incomplete");
    return;
  }
  bsp_display_backlight(30);
  esp_err_t battery = bsp_battery_init();
  if(battery != ESP_OK) ESP_LOGW(TAG, "Battery gauge unavailable: %d", (int)battery);
#if AP_LAYOUT_HAS_STAGE
  ap_ru_esp_set_battery_check(recovery_ota_battery_ready);
  const ap_ru_result_t staged = ap_ru_esp_boot_resume();
  if (staged != AP_RU_OK) ESP_LOGW(TAG, "Recovery staging retained, result=%d", (int)staged);
#endif
  ESP_ERROR_CHECK(bsp_audio_init());
  ESP_ERROR_CHECK(bsp_audio_set_format(16000, 16, 1));
  ESP_ERROR_CHECK(bsp_audio_sleep());
  esp_err_t storage = ap_store_init();
  if (storage != ESP_OK)
    ESP_LOGW(TAG, "Storage unavailable; contents retained, error=%d", (int)storage);
  ap_identity_result_t identity = ap_identity_load();
  ESP_LOGI(TAG, "Credential load result=%d", (int)identity);
  esp_pm_config_t pm = {
      .max_freq_mhz = 160, .min_freq_mhz = 40, .light_sleep_enable = true};
  ESP_ERROR_CHECK(esp_pm_configure(&pm));
  ESP_ERROR_CHECK(product_app_start(card_id, storage == ESP_OK));
  ESP_LOGI(TAG, "Board foundation initialized; codec=%s, free=%u, largest=%u",
           opus_get_version_string(),
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  vTaskDelete(NULL);
}
