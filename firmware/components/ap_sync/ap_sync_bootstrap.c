#include "ap_sync_bootstrap.h"
#include "ap_sync_preflight.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdbool.h>

ESP_EVENT_DEFINE_BASE(AP_SYNC_BOOTSTRAP_EVENT);
static bool attempted;
static esp_err_t bootstrap_result = ESP_ERR_INVALID_STATE;
static _Atomic bool event_done, worker_done, ready, worker_gate;
static esp_err_t event_result, worker_result;
static esp_event_handler_instance_t event_instance;
static TaskHandle_t bootstrap_worker;
#define BOOTSTRAP_WAIT_MS 5000

/* Serial startup only. No mode/config/start or product session. The caller's
 * Wi-Fi TLS belongs to that persistent task, not to the main bootstrap task. */
static esp_err_t warm_current_task(void) {
  wifi_init_config_t wifi = WIFI_INIT_CONFIG_DEFAULT();
  esp_err_t result = esp_wifi_init(&wifi);
  if (result == ESP_OK) result = esp_wifi_deinit();
  return result; /* IDF owns init failure unwind; uncertain deinit is fatal. */
}
static bool wait_done(_Atomic bool *done) {
  TickType_t start = xTaskGetTickCount();
  while (!atomic_load(done)) {
    if ((TickType_t)(xTaskGetTickCount() - start) >= pdMS_TO_TICKS(BOOTSTRAP_WAIT_MS))
      return false;
    vTaskDelay(1);
  }
  return true;
}
static void bootstrap_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
  (void)arg; (void)base; (void)id; (void)data;
  event_result = warm_current_task();
  if (event_result == ESP_OK)
    ESP_LOGW("ap_sync", "bootstrap_event_hwm=%u", (unsigned)uxTaskGetStackHighWaterMark(NULL));
  /* IDF supports unregistering the executing handler through its recursive
   * loop lock and deferred removal. Complete only after unregister returns. */
  esp_err_t removed = esp_event_handler_instance_unregister(AP_SYNC_BOOTSTRAP_EVENT, 1, event_instance);
  if (event_result == ESP_OK) event_result = removed;
  atomic_store(&event_done, true);
}
void ap_sync_bootstrap_worker_wait(void) {
  bootstrap_worker = xTaskGetCurrentTaskHandle();
  worker_result = warm_current_task();
  if (worker_result == ESP_OK)
    ESP_LOGW("ap_sync", "bootstrap_worker_hwm=%u", (unsigned)uxTaskGetStackHighWaterMark(NULL));
  atomic_store(&worker_done, true);
  /* No normal worker mutex/queue/config may be touched until ap_sync_init has
   * finished. On any bootstrap failure/timeout this task remains parked. */
  while (!atomic_load(&worker_gate)) ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}
bool ap_sync_bootstrap_ready(void) {
  return atomic_load(&ready);
}
esp_err_t ap_sync_bootstrap_worker_release(void) {
  if (!ap_sync_bootstrap_ready()) return ESP_ERR_INVALID_STATE;
  atomic_store(&worker_gate, true);
  xTaskNotifyGive(bootstrap_worker);
  return ESP_OK;
}
esp_err_t ap_sync_bootstrap_network(void) {
  if (attempted) return bootstrap_result;
  attempted = true;
  const char *stage = "preflight";
  esp_err_t result = ap_sync_preflight();
  if (result != ESP_OK) goto finished;
  stage = "netif_init";
  result = esp_netif_init();
  if (result != ESP_OK) goto finished;
  stage = "event_loop";
  result = esp_event_loop_create_default();
  if (result != ESP_OK && result != ESP_ERR_INVALID_STATE) goto finished;
  stage = "event_register";
  result = esp_event_handler_instance_register(AP_SYNC_BOOTSTRAP_EVENT, 1, bootstrap_event, NULL, &event_instance);
  if (result != ESP_OK) goto finished;
  stage = "event_post";
  result = esp_event_post(AP_SYNC_BOOTSTRAP_EVENT, 1, NULL, 0, pdMS_TO_TICKS(BOOTSTRAP_WAIT_MS));
  if (result != ESP_OK) {
    /* No event was enqueued. Preserve the original error even if removal fails. */
    (void)esp_event_handler_instance_unregister(AP_SYNC_BOOTSTRAP_EVENT, 1, event_instance);
    goto finished;
  }
  stage = "event_context";
  if (!wait_done(&event_done)) { result = ESP_ERR_TIMEOUT; goto finished; }
  result = event_result;
  if (result != ESP_OK) goto finished;
  stage = "worker_create";
  result = ap_sync_prepare_worker();
  if (result != ESP_OK) goto finished;
  stage = "worker_context";
  if (!wait_done(&worker_done)) { result = ESP_ERR_TIMEOUT; goto finished; }
  result = worker_result;
  if (result == ESP_OK) atomic_store(&ready, true);
finished:
  bootstrap_result = result;
  ESP_LOGW("ap_sync", "bootstrap stage=%s err=%d", stage, (int)result);
  /* Timeout never tears down a task still executing SDK code. Static contexts
   * remain valid for late completion, but sticky failure cannot open the gate.
   * Main stops before UI/audio/BLE. Shared netif/default loop stay allocated. */
  return result;
}
