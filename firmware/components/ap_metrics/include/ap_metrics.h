#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef struct {
  size_t free_internal, min_internal, largest_internal, free_dma, largest_dma;
  uint32_t task_stack_bytes, reset_reason, allocation_failures;
  uint64_t uptime_ms;
} ap_metrics_snapshot_t;
typedef struct { size_t size; uint32_t caps, count; } ap_metrics_alloc_failure_t;
ap_metrics_snapshot_t ap_metrics_sample(void);
ap_metrics_alloc_failure_t ap_metrics_last_alloc_failure(void);
esp_err_t ap_metrics_install_alloc_hook(void);
