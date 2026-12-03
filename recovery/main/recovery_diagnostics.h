#pragma once
#include <stdint.h>
/* Fixed bounded stage identifiers. No URL, SSID, credential or raw error text. */
typedef enum {
    AP_REC_STAGE_IDLE=0, AP_REC_STAGE_CLOCK=1, AP_REC_STAGE_NETWORK_INIT=2,
    AP_REC_STAGE_WIFI=3, AP_REC_STAGE_TLS=4, AP_REC_STAGE_HTTP=5,
    AP_REC_STAGE_LAYOUT=6, AP_REC_STAGE_BACKUP=7, AP_REC_STAGE_JOURNAL=8,
    AP_REC_STAGE_ERASE=9, AP_REC_STAGE_STREAM=10, AP_REC_STAGE_INPUT_HASH=11,
    AP_REC_STAGE_READBACK=12, AP_REC_STAGE_IMAGE=13, AP_REC_STAGE_TABLE=14,
    AP_REC_STAGE_CLEAR=15, AP_REC_STAGE_DONE=16, AP_REC_STAGE_SCAN=17,
} ap_recovery_stage_t;
typedef struct {
    uint8_t stage;
    int32_t native_error;
    uint16_t http_status;
} ap_recovery_diagnostic_t;
typedef struct {
    uint8_t state,error;
    uint16_t reserved;
    uint32_t received,total;
    uint8_t stage,diagnostic_version;
    uint16_t http_status;
    int32_t native_error;
} __attribute__((packed)) ap_recovery_status_t;
_Static_assert(sizeof(ap_recovery_status_t)==20,"Recovery status must fit default ATT payload");
