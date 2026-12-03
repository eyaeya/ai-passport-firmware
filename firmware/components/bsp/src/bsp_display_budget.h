#pragma once

/* Shared by the ESP LVGL port and the real-LVGL host renderer. A single
 * RGB565 strip uses 240 * 4 * 2 = 1920 internal DMA bytes. Keep the strip
 * bounded so the 32 KiB codec worker and Opus state can coexist with BLE. */
#define BSP_LVGL_DRAW_BUFFER_LINES 4
