#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef enum {AP_HONOR_OK=0,AP_HONOR_INVALID_REQUEST,AP_HONOR_AUTH_REJECTED,
  AP_HONOR_CREDENTIAL_UNAVAILABLE,AP_HONOR_STALE,AP_HONOR_CONFLICT,
  AP_HONOR_UNSUPPORTED,AP_HONOR_STORAGE_FAILURE} ap_honor_result_t;
typedef struct {uint64_t revision,number;char fontset[33],group[49];} ap_honor_value_t;
typedef bool (*ap_honor_validate_fn)(const char *,uint64_t);
/* After UI creation. Hardware ID and the immutable public root authenticate APH2.
 * Invalid/unknown honor data is retained;
 * no credential changes or automatic repair/erase is allowed. */
ap_honor_result_t ap_honor_init(const char *fontset,ap_honor_validate_fn validate);
ap_honor_result_t ap_honor_get(ap_honor_value_t *value);
ap_honor_result_t ap_honor_set(const char *payload,size_t payload_bytes,
    const char *signature,size_t signature_bytes,ap_honor_value_t *committed);
const char *ap_honor_error(ap_honor_result_t result);
