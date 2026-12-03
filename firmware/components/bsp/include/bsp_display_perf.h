#pragma once
/* Numeric-only validation measurements. No frame contents or product command. */
#include <stdbool.h>
#include <stdint.h>
typedef struct {
    uint32_t flags, refresh_cycles_started, refresh_cycles_completed;
    uint32_t fullscreen_cycles_completed, draw_main_calls, flush_submitted;
    uint32_t flush_completed, lock_timeouts, anomalies;
    uint64_t completed_total_us;
    uint32_t last_cycle_us, max_cycle_us, last_complete_gap_us, max_complete_gap_us;
    uint32_t flush_max_us;
    uint64_t last_completed_us, active_start_us;
    uint32_t last_cycle_flushes, last_cycle_pixels;
    uint16_t width, height, buffer_lines;
    uint64_t flush_total_us, draw_total_us;
    uint32_t draw_max_us, last_render_cpu_mhz;
} bsp_display_perf_t;
/* Pure accumulator; its caller serializes task/ISR access. */
typedef struct {
    bsp_display_perf_t value;
    uint64_t render_start_us, flush_start_us;
    uint32_t cycle_flushes, cycle_pixels;
    int32_t next_row;
    bool full_coverage, last;
} bsp_display_perf_state_t;
void bsp_display_perf_init(bsp_display_perf_state_t *, uint16_t, uint16_t, uint16_t);
void bsp_display_perf_render(bsp_display_perf_state_t *, uint64_t, uint32_t);
void bsp_display_perf_submit(bsp_display_perf_state_t *, uint64_t, int32_t, int32_t, int32_t, int32_t, bool);
void bsp_display_perf_complete(bsp_display_perf_state_t *, uint64_t);
void bsp_display_perf_draw(bsp_display_perf_state_t *);
void bsp_display_perf_draw_duration(bsp_display_perf_state_t *, uint64_t, uint64_t);
void bsp_display_perf_lock_timeout(bsp_display_perf_state_t *);
/* Independent completed-pair diagnostics; never sum with overlapping DMA time.
 * No wire/native-struct copying: the APV adapter encodes PERF4 explicitly.
 * MASK retains its wire slot for compatibility. With no software display
 * mask, it receives no events: count/max/total stay zero (no sample). */
enum { BSP_DISPLAY_PHASE_WAIT, BSP_DISPLAY_PHASE_PRE_CUSTOM,
       BSP_DISPLAY_PHASE_MASK, BSP_DISPLAY_PHASE_COUNT };
enum { BSP_DISPLAY_PHASE_ENABLED=1, BSP_DISPLAY_PHASE_SATURATED=2 };
typedef struct {
    uint32_t count, max_us;
    uint64_t total_us;
} bsp_display_phase_metric_t;
typedef struct {
    uint32_t flags, open_mask, pair_errors, discarded_pairs;
    bsp_display_phase_metric_t metrics[BSP_DISPLAY_PHASE_COUNT];
} bsp_display_phase_t;
typedef struct {
    bsp_display_phase_t value;
    uint64_t start_us[BSP_DISPLAY_PHASE_COUNT];
    uint32_t poisoned_mask;
} bsp_display_phase_state_t;
/* Single-task events; caller serializes against the read-only snapshot. */
void bsp_display_phase_init(bsp_display_phase_state_t *, bool enabled);
void bsp_display_phase_begin(bsp_display_phase_state_t *, unsigned phase, uint64_t now_us);
void bsp_display_phase_end(bsp_display_phase_state_t *, unsigned phase, uint64_t now_us);
void bsp_display_phase_boundary(bsp_display_phase_state_t *);
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
struct _lv_obj_t;
bool bsp_display_perf_watch(struct _lv_obj_t *);
bsp_display_perf_t bsp_display_perf_snapshot(void);
bsp_display_phase_t bsp_display_phase_snapshot(void);
/* Explicit validation request only. Boot-lifetime observed minimum unused
 * LVGL stack in bytes, not current free space; false means no actual draw task
 * captured and writes zero. True+zero is a valid measured zero. The current
 * product keeps the port/task alive for the boot; teardown requires a reader
 * lifetime barrier before this API can be used with a deletable task. */
bool bsp_display_perf_lvgl_stack_bytes(uint32_t *bytes);
uint64_t bsp_display_perf_draw_begin(void);
void bsp_display_perf_draw_end(uint64_t start_us);
#endif
