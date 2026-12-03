#include "bsp_audio_tx_drain.h"
#include "esp_timer.h"
#include "freertos/task.h"

_Static_assert(BSP_AUDIO_DMA_FRAMES * sizeof(int16_t) > 64 * sizeof(uint32_t),
               "TX guard descriptor must exceed the C3 I2S FIFO");

void bsp_audio_tx_completed(bsp_audio_tx_progress_t *progress) {
    portENTER_CRITICAL_ISR(&progress->lock);
    progress->completed++;
    portEXIT_CRITICAL_ISR(&progress->lock);
}

static uint32_t completed(bsp_audio_tx_progress_t *progress) {
    taskENTER_CRITICAL(&progress->lock);
    uint32_t value = progress->completed;
    taskEXIT_CRITICAL(&progress->lock);
    return value;
}

esp_err_t bsp_audio_tx_wait(bsp_audio_tx_progress_t *progress, uint32_t timeout_ms,
                           bool (*cancelled)(void *), void *context) {
    /* Snapshot AFTER the final memcpy. One complete ring covers every buffer,
     * including a partially filled last buffer. The extra 240-frame descriptor
     * pushes the tail beyond the C3's 64 x 32-bit TX FIFO. auto_clear_after_cb
     * supplies silence after each consumed descriptor. No writes may overlap.
     * This waits for actual EOF progress, never only elapsed playback time. */
    uint32_t start = completed(progress);
    int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;) {
        if (cancelled && cancelled(context)) return ESP_ERR_INVALID_STATE;
        if ((uint32_t)(completed(progress) - start) >= BSP_AUDIO_DMA_DESCRIPTORS + 1)
            return ESP_OK;
        if (esp_timer_get_time() >= deadline) return ESP_ERR_TIMEOUT;
        vTaskDelay(1); // bounded cancellation latency: one RTOS tick
    }
}
