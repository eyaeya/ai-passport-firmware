#pragma once
#include "bsp_audio.h"
#include "freertos/FreeRTOS.h"
#include "esp_attr.h"

/* Shared with channel configuration: changing DMA geometry requires revisiting
 * the drain proof in firmware/README.md. */
#define BSP_AUDIO_DMA_DESCRIPTORS 6
#define BSP_AUDIO_DMA_FRAMES 240
typedef struct {
    portMUX_TYPE lock;
    uint32_t completed;
} bsp_audio_tx_progress_t;
#define BSP_AUDIO_TX_PROGRESS_INITIALIZER { .lock = portMUX_INITIALIZER_UNLOCKED }

void IRAM_ATTR bsp_audio_tx_completed(bsp_audio_tx_progress_t *progress);
esp_err_t bsp_audio_tx_wait(bsp_audio_tx_progress_t *progress, uint32_t timeout_ms,
                           bool (*cancelled)(void *), void *context);
