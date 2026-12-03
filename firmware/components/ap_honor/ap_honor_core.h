#pragma once
#include "ap_honor.h"
#define AP_HONOR_BLOB_BYTES 192u
#define AP_HONOR_RAW_MAX 112u
typedef struct {uint32_t key_id;uint8_t point[65];} ap_honor_root_t;
typedef struct {ap_honor_root_t root;uint8_t card[6];} ap_honor_trust_t;
extern const ap_honor_root_t ap_honor_root;
typedef enum {AP_HONOR_IO_OK,AP_HONOR_IO_ABSENT,AP_HONOR_IO_FAILED} ap_honor_io_result_t;
typedef struct {void *ctx;
  ap_honor_io_result_t (*read)(void *,uint8_t out[192],size_t *length);
  ap_honor_io_result_t (*write)(void *,const uint8_t blob[192]);
} ap_honor_io_t;
typedef struct {bool available,present;uint8_t blob[192];ap_honor_value_t value;} ap_honor_state_t;
ap_honor_result_t ap_honor_core_load(ap_honor_state_t *,const ap_honor_io_t *,
    const ap_honor_trust_t *,const char *fontset,ap_honor_validate_fn validate);
ap_honor_result_t ap_honor_core_set(ap_honor_state_t *,const ap_honor_io_t *,
    const ap_honor_trust_t *,const char *fontset,ap_honor_validate_fn validate,const char *payload,size_t payload_len,
    const char *server_tag,size_t tag_len);
