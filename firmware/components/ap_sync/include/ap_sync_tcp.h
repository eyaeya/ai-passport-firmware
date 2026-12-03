#pragma once
#include "ap_sync.h"
#include "ap_contracts.h"
#define AP_SYNC_TCP_PORT AP_CONTRACT_TCP_PORT
#define AP_SYNC_TCP_HEADER_BYTES AP_CONTRACT_FRAME_HEADER_BYTES
#define AP_SYNC_TCP_REQUEST_MAX AP_CONTRACT_REQUEST_MAX_BYTES
#define AP_SYNC_TCP_RESPONSE_MAX AP_CONTRACT_RESPONSE_MAX_BYTES
/* All calls belong to one persistent network worker. No authentication is
 * implied by the OPEN network or its random session identifier. */
esp_err_t ap_sync_tcp_start(const char *session_id, const char *device_id,
                          const ap_sync_config_t *config);
bool ap_sync_tcp_poll(void);
esp_err_t ap_sync_tcp_stop(void);
uint64_t ap_sync_tcp_last_activity_ms(void);
bool ap_sync_tcp_busy(void);
bool ap_sync_tcp_active(void);
bool ap_sync_tcp_cleanup_confirmed(void);
bool ap_sync_tcp_end_requested(void);

/* Successful END response bytes fully sent; distinct from merely requested. */
bool ap_sync_tcp_end_sent(void);
