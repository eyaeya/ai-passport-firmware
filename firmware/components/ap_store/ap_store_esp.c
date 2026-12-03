#include "ap_store_core.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdatomic.h>

static ap_store_core_t store;
static const esp_partition_t *voice, *meta;
static SemaphoreHandle_t lock;
/* Cache only a successful no-work result. Mutations that may create work or
 * leave the core unavailable clear this hint before releasing the mutex. */
static atomic_bool maintenance_idle;
static esp_err_t read_flash(void *ctx, bool is_meta, uint32_t offset, void *out,
                            size_t n) {
  (void)ctx;
  return esp_partition_read(is_meta ? meta : voice, offset, out, n);
}
static esp_err_t write_flash(void *ctx, bool is_meta, uint32_t offset,
                             const void *data, size_t n) {
  (void)ctx;
  return esp_partition_write(is_meta ? meta : voice, offset, data, n);
}
static esp_err_t erase_flash(void *ctx, bool is_meta, uint32_t offset,
                             size_t n) {
  (void)ctx;
  return esp_partition_erase_range(is_meta ? meta : voice, offset, n);
}
#define LOCK_CALL_WITH(expr, after)                                            \
  do {                                                                         \
    if (!lock)                                                                 \
      return ESP_ERR_INVALID_STATE;                                            \
    if (xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE)                         \
      return ESP_ERR_INVALID_STATE;                                            \
    esp_err_t e = (expr);                                                      \
    after;                                                                     \
    xSemaphoreGive(lock);                                                      \
    return e;                                                                  \
  } while (0)
#define LOCK_CALL(expr) LOCK_CALL_WITH(expr, (void)0)
#define LOCK_CALL_WAKE_MAINTENANCE(expr) \
  LOCK_CALL_WITH(expr, atomic_store(&maintenance_idle, false))
esp_err_t ap_store_init(void) {
  if (lock)
    return ESP_ERR_INVALID_STATE;
  voice = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                   ESP_PARTITION_SUBTYPE_ANY, "voice");
  meta = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                  ESP_PARTITION_SUBTYPE_ANY, "record_meta");
  if (!voice || !meta)
    return ESP_ERR_NOT_FOUND;
  if (voice->size % AP_STORE_MAX_RECORDS)
    return ESP_ERR_INVALID_SIZE;
  lock = xSemaphoreCreateMutex();
  if (!lock)
    return ESP_ERR_NO_MEM;
  ap_store_io_t io = {.read = read_flash,
                      .write = write_flash,
                      .erase = erase_flash,
                      .voice_bytes = voice->size,
                      .meta_bytes = meta->size,
                      .slot_bytes = voice->size / AP_STORE_MAX_RECORDS};
  esp_err_t e = ap_store_core_init(&store, &io);
  if (e != ESP_OK) {
    vSemaphoreDelete(lock);
    lock = NULL;
  }
  return e;
}
esp_err_t ap_store_prepare(void) { LOCK_CALL(ap_store_core_prepare(&store)); }
esp_err_t ap_store_prepare_sync(void) {
  LOCK_CALL(ap_store_core_prepare_sync(&store));
}
esp_err_t ap_store_begin(const ap_record_t *r) {
  LOCK_CALL_WAKE_MAINTENANCE(ap_store_core_begin(&store, r));
}
esp_err_t ap_store_capture_started(uint64_t monotonic_ms) {
  LOCK_CALL(ap_store_core_capture_started(&store, monotonic_ms));
}
esp_err_t ap_store_append(const void *p, size_t n) {
  LOCK_CALL(ap_store_core_append(&store, p, n));
}
esp_err_t ap_store_commit(uint32_t valid, uint32_t packets, uint32_t skip,
                          ap_record_t *r) {
  LOCK_CALL(ap_store_core_commit(&store, valid, packets, skip, r));
}
esp_err_t ap_store_abort(void) { LOCK_CALL(ap_store_core_abort(&store)); }
esp_err_t ap_store_get(const char *id, ap_record_t *out) {
  LOCK_CALL(ap_store_core_get(&store, id, out));
}
esp_err_t ap_store_get_at(size_t index, ap_record_t *out) {
  LOCK_CALL(ap_store_core_get_at(&store, index, out));
}
esp_err_t ap_store_list(ap_record_t *out, size_t capacity, size_t *count) {
  LOCK_CALL(ap_store_core_list(&store, out, capacity, count));
}
esp_err_t ap_store_read(const char *id, size_t offset, void *out, size_t n,
                        size_t *count) {
  LOCK_CALL(ap_store_core_read(&store, id, offset, out, n, count));
}
esp_err_t ap_store_ack(const char *id, uint32_t n, const char *sha) {
  LOCK_CALL_WAKE_MAINTENANCE(ap_store_core_ack(&store, id, n, sha));
}
esp_err_t ap_store_reclaim(void) { return ap_store_maintenance_step(NULL); }
size_t ap_store_count(void) {
  if (!lock || xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE)
    return 0;
  size_t n = ap_store_core_count(&store);
  xSemaphoreGive(lock);
  return n;
}
esp_err_t ap_store_inventory_read(bool *ready, size_t *unsynced_records, size_t *corrupt_records) {
  if (!ready || !unsynced_records || !corrupt_records) return ESP_ERR_INVALID_ARG;
  *ready = false; *unsynced_records = 0;
  *corrupt_records = 0;
  if (!lock) return ESP_OK;
  if (xSemaphoreTake(lock, 0) != pdTRUE) return AP_STORE_ERR_BUSY;
  *ready = store.ready;
  if (*ready) {
    *unsynced_records = ap_store_core_count(&store);
    *corrupt_records = ap_store_core_corrupt_count(&store);
  }
  xSemaphoreGive(lock);
  return ESP_OK;
}
esp_err_t ap_store_status_read(bool *ready, size_t *unsynced_records) {
  size_t corrupt_records;
  return ap_store_inventory_read(ready, unsynced_records, &corrupt_records);
}
size_t ap_store_capacity(void) { return store.ready ? store.slot_count : 0; }
size_t ap_store_free_count(void) {
  if(!lock||xSemaphoreTake(lock,portMAX_DELAY)!=pdTRUE)return SIZE_MAX;
  size_t count=ap_store_core_free_count(&store);
  xSemaphoreGive(lock);return count;
}

size_t ap_store_corrupt_count(void) {
  if (!lock || xSemaphoreTake(lock, portMAX_DELAY) != pdTRUE)
    return 0;
  size_t n = ap_store_core_corrupt_count(&store);
  xSemaphoreGive(lock);
  return n;
}


bool ap_store_maintenance_pending(void) {
  return !atomic_load(&maintenance_idle);
}
esp_err_t ap_store_maintenance_step(bool *did_work) {
  bool worked = false;
  if (!did_work) did_work = &worked;
  LOCK_CALL_WITH(ap_store_core_maintenance_step(&store, did_work),
                 atomic_store(&maintenance_idle, e == ESP_OK && !*did_work));
}
esp_err_t ap_store_set_audio_info(const ap_record_audio_info_t *info) {
  LOCK_CALL(ap_store_core_set_audio_info(&store, info));
}

esp_err_t ap_store_update_audio_metadata(uint32_t pcm_peak,
    uint32_t start_sample, uint32_t start_samples, uint32_t warn_sample,
    uint32_t warn_samples, uint32_t flags) {
  ap_record_audio_info_t info = {pcm_peak, start_sample, start_samples,
                               warn_sample, warn_samples, flags};
  return ap_store_set_audio_info(&info);
}
esp_err_t ap_store_inspection_begin(void) {
  LOCK_CALL_WAKE_MAINTENANCE(ap_store_core_inspection_begin(&store));
}
esp_err_t ap_store_inspection_step(bool *complete) {
  LOCK_CALL(ap_store_core_inspection_step(&store, complete));
}
esp_err_t ap_store_inspection_get(ap_store_inspection_t *out) {
  LOCK_CALL(ap_store_core_inspection_get(&store, out));
}
esp_err_t ap_store_inspection_cancel(void) {
  LOCK_CALL(ap_store_core_inspection_cancel(&store));
}
esp_err_t ap_store_cleanup_prepare(const char *op, const char *inspection,
    const uint8_t *targets, size_t count, bool *pending, ap_store_cleanup_result_t *out) {
  LOCK_CALL_WAKE_MAINTENANCE(ap_store_core_cleanup_prepare(&store, op, inspection, targets, count, pending, out));
}
esp_err_t ap_store_cleanup_prepare_step(bool *pending, ap_store_cleanup_result_t *out) {
  LOCK_CALL_WAKE_MAINTENANCE(ap_store_core_cleanup_prepare_step(&store, pending, out));
}
esp_err_t ap_store_cleanup_prepare_cancel(void) {
  LOCK_CALL(ap_store_core_cleanup_prepare_cancel(&store));
}
