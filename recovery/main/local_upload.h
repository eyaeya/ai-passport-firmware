#pragma once
#include "wifi_install.h"
typedef struct { uint8_t card[6];uint32_t boot_nonce; } local_upload_request_t;
typedef struct {
    bool installed, network_closed, restart_required;
    uint8_t io_phase;
    int32_t io_error, socket_close_error, wifi_error, wifi_close_error;
    uint8_t status[48];
} local_upload_result_t;

/* Called only by wifi_install's sole queue worker after it reserves upload
 * ownership. No new task, event loop, STA netif or Wi-Fi driver is created. */
local_upload_result_t local_upload_run(const local_upload_request_t *,
                                     bool (*cancelled)(void),install_event_cb_t);
bool wifi_install_upload_result(local_upload_result_t *);
