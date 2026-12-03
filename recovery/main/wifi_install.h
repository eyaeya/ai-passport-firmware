#pragma once

#include "esp_err.h"
#include "recovery_diagnostics.h"
#include "upload_gatt.h"
#include <stdbool.h>
#include <stdint.h>

#define INSTALL_URL_MAX 512
#define WIFI_INSTALL_ERR_CLOCK_REQUIRED 0x6f01

typedef enum {
    INSTALL_EVENT_AP = 1,
    INSTALL_EVENT_WIFI_CONNECTED,
    INSTALL_EVENT_WIFI_CONNECTING,
    INSTALL_EVENT_WIFI_FAILED,
    INSTALL_EVENT_PROGRESS,
    INSTALL_EVENT_DONE,
    INSTALL_EVENT_FAILED,
    INSTALL_EVENT_CLOCK_REQUIRED,
    INSTALL_EVENT_DETAIL,
    INSTALL_EVENT_UPLOAD_READY,
    INSTALL_EVENT_UPLOAD_STOPPED,
    INSTALL_EVENT_UPLOAD_STATUS,
} install_event_t;

typedef void (*install_event_cb_t)(install_event_t event, uint32_t value,
                                   const char *text, int8_t rssi);

esp_err_t wifi_install_repair_table(void);
bool wifi_install_layout_ok(void);
esp_err_t wifi_install_init(install_event_cb_t callback);
/* New local-only entry: never autoconnect remembered router credentials. */
esp_err_t wifi_install_init_local(install_event_cb_t callback);
esp_err_t wifi_install_scan(void);
esp_err_t wifi_install_connect(const char *ssid, const char *password);
esp_err_t wifi_install_download(const char *url, uint32_t total_size,
                                const uint8_t sha256[32], uint32_t app_offset);
bool wifi_install_connected(void);

#include <stddef.h>
bool wifi_install_clock_info(uint32_t *nonce, bool *ready);
esp_err_t wifi_install_set_time(const uint8_t *packet, size_t bytes);

void wifi_install_diagnostic_info(ap_recovery_diagnostic_t *value);

void wifi_install_initialization_failed(esp_err_t error);

/* Caller must bind full MAC/boot nonce; no image or credentials travel here. */
esp_err_t wifi_install_upload_open(const uint8_t card[6],uint32_t boot_nonce);
esp_err_t wifi_install_upload_stop(const uint8_t card[6],uint32_t boot_nonce);
bool wifi_install_upload_nonce(uint32_t *boot_nonce);
bool wifi_install_upload_snapshot(ap_upload_gatt_detail_t *);
/* Sole upload worker publishes copies; never expose the live protocol object
 * to the NimBLE task. Emits a status event after releasing the mutex. */
void wifi_install_upload_observe(const uint8_t status[AP_UPLOAD_REPLY_BYTES],bool ready);
