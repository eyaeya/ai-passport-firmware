#pragma once
#include "ap_owner.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define AP_UI_ROWS 4u
#include "ap_ui_fontset.h"
typedef struct {
  char date[32], time[8];
  uint16_t ordinal, duration_sec;
  bool selected, today;
} ap_ui_row_t;
typedef struct {
  ap_owner_page_t page;
  ap_owner_notice_t notice;
  bool asleep, clock_known, recording, saving, playing, syncing, receiving_update, storage_ready;
  bool animation_allowed;
  int battery_percent; /* -1 = unknown, never silently 0%. */
  char clock[8], card_id[13], firmware[33];
  uint16_t count, corrupt, capacity, saved_ordinal;
  uint32_t record_samples, playback_samples, playback_total_samples;
  uint16_t sync_done, sync_total;
  uint8_t row_count;
  ap_ui_row_t rows[AP_UI_ROWS];
} ap_ui_model_t;
/* Sole UI object + timer. present/burst/cancel belong to the coordinator;
 * other lifecycle/layout methods use the BSP LVGL lock internally. */
esp_err_t ap_ui_init(void);
/* Retryable short-lock presentation. True means model accepted, not DMA done;
 * false changes no UI state and the caller must retain a pending redraw. */
bool ap_ui_present(const ap_ui_model_t *model);
void ap_ui_burst(bool downward);
/* Coordinator-only logical exit/sleep/ownership boundary. No LVGL wait;
 * cancels unclaimed burst and forces a fresh entry even if presents coalesce.
 * An old frame already claimed before cancel may finish. External shutdown
 * still uses the synchronous quiesce barrier below. */
void ap_ui_cancel_burst(void);
void ap_ui_quiesce(void);
/* Display-only trusted data adapter. Future honor_set must verify+persist first.
 * No default group/number is fabricated. Invalid glyph/width preserves old data. */
bool ap_ui_set_honor(const char *group, uint64_t number);
/* Useful for device numeric diagnostics, no record or credential content. */
typedef struct { uint32_t frames, max_update_us, particles; size_t animation_bytes; } ap_ui_metrics_t;
ap_ui_metrics_t ap_ui_metrics(void);

/* Pure layout validation under the display lock; does not change the model. */
bool ap_ui_validate_honor(const char *group, uint64_t number);
