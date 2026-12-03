#pragma once
#include "upload_protocol.h"
typedef struct {
    uint8_t flags,io_phase;
    int32_t io_error,socket_close_error,wifi_error,wifi_close_error;
    uint8_t status[AP_UPLOAD_REPLY_BYTES];
} ap_upload_gatt_detail_t;
void ap_upload_gatt_info(uint8_t out[40],const uint8_t card[6],uint32_t nonce,uint32_t flash_bytes,bool layout_ok);
bool ap_upload_gatt_command(const uint8_t *,size_t,const uint8_t card[6],uint32_t nonce,uint8_t *command);
void ap_upload_gatt_idle(uint8_t out[AP_UPLOAD_REPLY_BYTES],const uint8_t card[6],uint32_t nonce);
void ap_upload_gatt_detail(uint8_t out[AP_UPLOAD_GATT_DETAIL_BYTES],const ap_upload_gatt_detail_t *);
