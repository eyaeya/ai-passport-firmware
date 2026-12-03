#pragma once
#include "esp_err.h"
#include <stdbool.h>
/* Starts the sole business coordinator after BSP and storage initialization.
 * Unknown/old storage stays unavailable; this API never erases or formats it. */
esp_err_t product_app_start(const char device_id[13], bool storage_ready);
