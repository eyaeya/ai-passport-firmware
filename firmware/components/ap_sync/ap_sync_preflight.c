#include "ap_sync_preflight.h"
#include "esp_crypto_lock.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <sys/time.h>

esp_err_t ap_sync_preflight(void) {
  if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING)
    return ESP_ERR_INVALID_STATE;
  /* A NULL timeval would skip the locked IDF time implementation. Reading a
   * real value initializes time and boot-time locks without changing time. */
  struct timeval now;
  if (gettimeofday(&now, NULL) != 0)
    return ESP_FAIL;
  /* These IDF APIs return void. Pair every successful acquire with release;
   * allocator failure inside the libc lock remains IDF's fatal path, not a
   * recoverable error code that this caller can detect or invent. */
  esp_crypto_sha_aes_lock_acquire();
  esp_crypto_sha_aes_lock_release();
  return ESP_OK;
}
