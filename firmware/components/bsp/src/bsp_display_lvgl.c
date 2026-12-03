// components/bsp/src/bsp_display_lvgl.c
// LVGL 接入单独成文件:不用 LVGL 的开发者删掉本文件 + idf_component.yml 里的两条依赖即可。
#include "bsp_display.h"
#include "bsp_display_budget.h"
#include "bsp_pins.h"
#include "esp_lvgl_port.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
#include "bsp_display_perf.h"
#include "esp_timer.h"
#include "esp_private/esp_clk.h"
#include "esp_lcd_panel_io.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
static portMUX_TYPE perf_mux = portMUX_INITIALIZER_UNLOCKED;
static bsp_display_perf_state_t perf;
static TaskHandle_t perf_lvgl_task;
static bsp_display_phase_state_t phase_state;
static bool phase_events_ready;
static lv_obj_t *phase_canvas;
_Static_assert(sizeof(bsp_display_phase_state_t)<=192,"bounded phase accumulator");
static void phase_mark(unsigned which,bool begin,uint64_t now) {
    portENTER_CRITICAL(&perf_mux);
    if(begin)bsp_display_phase_begin(&phase_state,which,now);
    else bsp_display_phase_end(&phase_state,which,now);
    portEXIT_CRITICAL(&perf_mux);
}
static void phase_wait_event(lv_event_t *e) {
    phase_mark(BSP_DISPLAY_PHASE_WAIT,lv_event_get_code(e)==LV_EVENT_FLUSH_WAIT_START,
               (uint64_t)esp_timer_get_time());
}
static void phase_pre_event(lv_event_t *e) {
    if(lv_event_get_target_obj(e)!=phase_canvas)return;
    phase_mark(BSP_DISPLAY_PHASE_PRE_CUSTOM,true,(uint64_t)esp_timer_get_time());
}
static void phase_delete_event(lv_event_t *e) {
    if(lv_event_get_target_obj(e)!=phase_canvas)return;
    phase_canvas=NULL;
    portENTER_CRITICAL(&perf_mux);bsp_display_phase_init(&phase_state,false);portEXIT_CRITICAL(&perf_mux);
}
static void perf_event(lv_event_t *e) {
    uint64_t now=(uint64_t)esp_timer_get_time();
    lv_event_code_t code=lv_event_get_code(e);
    const lv_area_t *area=code==LV_EVENT_FLUSH_START?lv_event_get_param(e):NULL;
    bool last=area&&lv_display_flush_is_last(lv_event_get_target(e));
    uint32_t cpu_mhz=code==LV_EVENT_RENDER_START?(uint32_t)(esp_clk_cpu_freq()/1000000):0;
    portENTER_CRITICAL(&perf_mux);
    if(code==LV_EVENT_RENDER_START) {
        bsp_display_phase_boundary(&phase_state);
        bsp_display_perf_render(&perf,now,cpu_mhz);
    }
    else if(area)bsp_display_perf_submit(&perf,now,area->x1,area->y1,area->x2,area->y2,last);
    portEXIT_CRITICAL(&perf_mux);
}
/* Locked port 2.9.0's original SPI callback only called flush_ready and returned
 * false. Preserve that behavior; timestamp before ready releases the single
 * buffer to LVGL. No log, allocation, wait, or extra refresh in this ISR. */
static bool perf_flush_done(esp_lcd_panel_io_handle_t io,esp_lcd_panel_io_event_data_t *data,void *ctx) {
    (void)io;(void)data;uint64_t now=(uint64_t)esp_timer_get_time();
    portENTER_CRITICAL_ISR(&perf_mux);
    bsp_display_perf_complete(&perf,now);
    portEXIT_CRITICAL_ISR(&perf_mux);
    lv_display_flush_ready(ctx);return false;
}
static void perf_draw_event(lv_event_t *e) {
    (void)e;portENTER_CRITICAL(&perf_mux);
    /* Normal DRAW_MAIN runs in the locked port's permanent taskLVGL. Capture
     * only its first actual handle; no stack scan on this render path. */
    if(!perf_lvgl_task)perf_lvgl_task=xTaskGetCurrentTaskHandle();
    bsp_display_perf_draw(&perf);portEXIT_CRITICAL(&perf_mux);
}
bool bsp_display_perf_watch(struct _lv_obj_t *obj) {
    if(!obj||!phase_events_ready||phase_canvas)return false;
    uint32_t n=lv_obj_get_event_count(obj);
    bool ok=lv_obj_add_event_cb(obj,perf_draw_event,LV_EVENT_DRAW_MAIN,NULL)!=NULL;
    ok=ok&&lv_obj_add_event_cb(obj,phase_pre_event,LV_EVENT_DRAW_MAIN|LV_EVENT_PREPROCESS,NULL)!=NULL;
    ok=ok&&lv_obj_add_event_cb(obj,phase_delete_event,LV_EVENT_DELETE,NULL)!=NULL;
    ok=ok&&lv_obj_get_event_count(obj)==n+3;
    if(!ok) {
        lv_obj_remove_event_cb(obj,perf_draw_event);lv_obj_remove_event_cb(obj,phase_pre_event);
        lv_obj_remove_event_cb(obj,phase_delete_event);
        portENTER_CRITICAL(&perf_mux);bsp_display_phase_init(&phase_state,false);portEXIT_CRITICAL(&perf_mux);
        return false;
    }
    phase_canvas=obj;
    portENTER_CRITICAL(&perf_mux);bsp_display_phase_init(&phase_state,true);portEXIT_CRITICAL(&perf_mux);
    return true;
}
bsp_display_perf_t bsp_display_perf_snapshot(void) {
    portENTER_CRITICAL(&perf_mux);bsp_display_perf_t out=perf.value;portEXIT_CRITICAL(&perf_mux);return out;
}
bsp_display_phase_t bsp_display_phase_snapshot(void) {
    portENTER_CRITICAL(&perf_mux);bsp_display_phase_t out=phase_state.value;portEXIT_CRITICAL(&perf_mux);return out;
}
bool bsp_display_perf_lvgl_stack_bytes(uint32_t *bytes) {
    if(!bytes)return false;
    *bytes=0;
    portENTER_CRITICAL(&perf_mux);TaskHandle_t task=perf_lvgl_task;portEXIT_CRITICAL(&perf_mux);
    if(!task)return false; /* NULL would measure this caller, not LVGL. */
    /* The product never deinitializes this port or manually refreshes from
     * another task. A future teardown must invalidate and drain readers before
     * deleting taskLVGL; a task-state query cannot make a stale handle safe.
     * Locked IDF/C3 reports bytes (StackType_t is uint8_t). Scan only on an
     * explicit v3 request, outside perf_mux/LVGL locks and never in an ISR. */
    *bytes=(uint32_t)uxTaskGetStackHighWaterMark(task);
    return true; /* A measured zero is valid, distinct from no first draw. */
}
uint64_t bsp_display_perf_draw_begin(void) {
    uint64_t now=(uint64_t)esp_timer_get_time();
    phase_mark(BSP_DISPLAY_PHASE_PRE_CUSTOM,false,now);
    return now;
}
void bsp_display_perf_draw_end(uint64_t start_us) {
    uint64_t end_us=(uint64_t)esp_timer_get_time();
    portENTER_CRITICAL(&perf_mux);bsp_display_perf_draw_duration(&perf,start_us,end_us);portEXIT_CRITICAL(&perf_mux);
}
#endif

#if !CONFIG_IDF_TARGET_ESP32C3 || !CONFIG_ESP_SYSTEM_ALLOW_RTC_FAST_MEM_AS_HEAP
#error "LVGL RTC stack placement requires the locked C3 RTC heap configuration"
#endif

static const char *TAG = "bsp_lvgl";

static lv_display_t *s_disp;
static bool s_port_initialized;
static bool s_port_init_failed;

lv_display_t *bsp_lvgl_init(void) {
    if (s_disp) return s_disp;
    if (!bsp_display_panel()) {
        ESP_LOGE(TAG, "请先成功调用 bsp_display_init()");
        return NULL;
    }

    if (!s_port_initialized) {
        // Port 2.9.0 has no public completion handshake for asynchronous deinit.
        // Never overwrite a possibly live context after a partial port failure.
        if (s_port_init_failed) {
            ESP_LOGE(TAG, "LVGL port 初始化未完成，需重启后重试");
            return NULL;
        }
        lvgl_port_cfg_t pc = ESP_LVGL_PORT_INIT_CONFIG();
        // Keep the locked port's 7168-byte stack, placing it in internal,
        // byte-accessible RTC RAM so it cannot split the audio DRAM block.
        // Do not fall back to DRAM if this dedicated capability cannot fit.
        pc.task_stack_caps = MALLOC_CAP_RTCRAM | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        if (lvgl_port_init(&pc) != ESP_OK) {
            s_port_init_failed = true;
            ESP_LOGE(TAG, "lvgl_port_init 失败，需重启后重试");
            return NULL;
        }
        s_port_initialized = true;
    }

    const lvgl_port_display_cfg_t dc = {
        .panel_handle = bsp_display_panel(),
        .io_handle    = bsp_display_io(),
        // C3 无 PSRAM；4 行单缓冲占 1920B 内部 DMA，给录音 worker/Opus
        // 留出空间。增加分块次数，真实帧率仍须在同候选上实测。
        .buffer_size   = (uint32_t)BSP_LCD_W * BSP_LVGL_DRAW_BUFFER_LINES,
        .double_buffer = false,
        .hres = BSP_LCD_W, .vres = BSP_LCD_H,
        // 旋转/镜像必须在这里配:esp_lvgl_port 注册显示时会重新下发 MADCTL,
        // 覆盖 bsp_display.c 里 esp_lcd_panel_mirror() 的设置。
        .rotation = { .swap_xy = false, .mirror_x = false, .mirror_y = false },
        // swap_bytes:LVGL 输出小端 RGB565,ST7789 走 SPI 要大端 → 需交换高低字节。
        .flags = { .buff_dma = true, .swap_bytes = true },
    };
    // The port mutex is recursive. Register validation observers before the
    // new display can produce its first flush.
    if (!lvgl_port_lock(0)) {
        ESP_LOGE(TAG, "LVGL 初始化加锁失败");
        return NULL;
    }
    lv_display_t *disp = lvgl_port_add_disp(&dc);
    bool display_ready = disp != NULL;
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
    if (disp) {
        bsp_display_perf_init(&perf,BSP_LCD_W,BSP_LCD_H,BSP_LVGL_DRAW_BUFFER_LINES);
        bsp_display_phase_init(&phase_state,false);phase_events_ready=false;
        // LVGL 9.5 returns void here; check the list while holding the lock.
        const uint32_t before=lv_display_get_event_count(disp);
        lv_display_add_event_cb(disp,perf_event,LV_EVENT_RENDER_START,NULL);
        lv_display_add_event_cb(disp,perf_event,LV_EVENT_FLUSH_START,NULL);
        lv_display_add_event_cb(disp,phase_wait_event,LV_EVENT_FLUSH_WAIT_START,NULL);
        lv_display_add_event_cb(disp,phase_wait_event,LV_EVENT_FLUSH_WAIT_FINISH,NULL);
        const esp_lcd_panel_io_callbacks_t callbacks={.on_color_trans_done=perf_flush_done};
        display_ready=lv_display_get_event_count(disp)==before+4&&
            esp_lcd_panel_io_register_event_callbacks(bsp_display_io(),&callbacks,disp)==ESP_OK;
        phase_events_ready=display_ready&&lv_display_get_render_mode(disp)==LV_DISPLAY_RENDER_MODE_PARTIAL&&
            !lv_display_is_double_buffered(disp)&&lv_display_get_tile_cnt(disp)==1;
        display_ready=display_ready&&phase_events_ready;
    }
#endif
    if (!display_ready) {
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
        phase_events_ready=false;
        bsp_display_phase_init(&phase_state,false);
#endif
        ESP_LOGE(TAG, "LVGL display 初始化失败");
        if (disp) lvgl_port_remove_disp(disp);
        lvgl_port_unlock();
        // Retain the initialized port for retry. Deinit is asynchronous and can
        // race the next init (or even run before the task sets running=true).
        return NULL;
    }

    // The enclosure provides rounded corners. Send the unmasked RGB565 frame;
    // page layout owns its safe area. Do not create a rounded root clip/layer.
    s_disp = disp;
    lvgl_port_unlock();

    ESP_LOGI(TAG, "LVGL 就绪");
    return s_disp;
}

bool bsp_lvgl_lock(int timeout_ms) {
    if (!s_disp) return false;
    bool locked=lvgl_port_lock(timeout_ms);
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
    if(!locked){portENTER_CRITICAL(&perf_mux);bsp_display_perf_lock_timeout(&perf);portEXIT_CRITICAL(&perf_mux);}
#endif
    return locked;
}
bool bsp_lvgl_present_lock(void) {
    if (!s_disp) return false;
    /* Port 2.9.0 maps zero to portMAX_DELAY. Keep this positive; expected
     * retryable busy does not enter the blocking-lock timeout PERF counter. */
    return lvgl_port_lock(1);
}
void bsp_lvgl_unlock(void) {
    if (s_disp) lvgl_port_unlock();
}
