#include "ap_metrics.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
/* ESP32-C3 single-core SAFE critical sections mask interrupts (also valid from
 * ISR), with no heap calls or blocking mutex. Keep the hook bounded. */
static portMUX_TYPE allocation_mux = portMUX_INITIALIZER_UNLOCKED;
static ap_metrics_alloc_failure_t allocation_failure;
static void alloc_failed(size_t size, uint32_t caps,
                         const char *function_name) {
  (void)function_name;
  portENTER_CRITICAL_SAFE(&allocation_mux);
  allocation_failure.size = size;
  allocation_failure.caps = caps;
  if (allocation_failure.count != UINT32_MAX)
    ++allocation_failure.count;
  portEXIT_CRITICAL_SAFE(&allocation_mux);
}
ap_metrics_alloc_failure_t ap_metrics_last_alloc_failure(void) {
  portENTER_CRITICAL_SAFE(&allocation_mux);
  ap_metrics_alloc_failure_t result = allocation_failure;
  portEXIT_CRITICAL_SAFE(&allocation_mux);
  return result;
}
esp_err_t ap_metrics_install_alloc_hook(void) {
  return heap_caps_register_failed_alloc_callback(alloc_failed);
}

#include "esp_system.h"
#include "esp_timer.h"
ap_metrics_snapshot_t ap_metrics_sample(void) {
  return (ap_metrics_snapshot_t){
      .free_internal =
          heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
      .min_internal = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL |
                                                      MALLOC_CAP_8BIT),
      .largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL |
                                                           MALLOC_CAP_8BIT),
      .free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA),
      .largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA),
      .task_stack_bytes = uxTaskGetStackHighWaterMark(NULL),
      .reset_reason = esp_reset_reason(),
      .allocation_failures =
          ap_metrics_last_alloc_failure().count,
      .uptime_ms = esp_timer_get_time() / 1000};
}

