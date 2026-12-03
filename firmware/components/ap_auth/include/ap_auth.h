#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "ap_contracts.h"

/* Only verified APC1 packets may enter this module. It owns no long-term key.
 * Caller serializes access and supplies the currently observed BLE epoch. */
#define AP_AUTH_PACKET_BYTES AP_CONTRACT_APC1_BYTES
#define AP_AUTH_CACHE_CAPACITY AP_CONTRACT_CLOUD_AUTH_OPERATION_CACHE
typedef enum { AP_AUTH_EMPTY, AP_AUTH_PENDING, AP_AUTH_APPROVED,
               AP_AUTH_CANCELLED, AP_AUTH_EXPIRED } ap_auth_state_t;
typedef enum { AP_AUTH_OK, AP_AUTH_INVALID, AP_AUTH_BUSY, AP_AUTH_CONFLICT,
               AP_AUTH_NOT_FOUND, AP_AUTH_REJECTED, AP_AUTH_UNAVAILABLE } ap_auth_error_t;
typedef struct {
  ap_auth_state_t state;
  char target_request_id[33], challenge_id[33], proof[65];
} ap_auth_result_t;
typedef struct {
  char id[33];
  uint8_t verified_tag[32], challenge_id[16];
  ap_auth_state_t state;
} ap_auth_entry_t;
typedef struct {
  uint32_t epoch;
  uint64_t accepted_ms;
  size_t count;
  int current;
  ap_auth_entry_t entries[AP_AUTH_CACHE_CAPACITY];
  uint8_t packet[AP_AUTH_PACKET_BYTES];
  char proof[65];
} ap_auth_t;
typedef bool (*ap_auth_prove_t)(const uint8_t packet[AP_AUTH_PACKET_BYTES],
                                char proof[65], void *context);
void ap_auth_init(ap_auth_t *s, uint32_t epoch);
/* Returns true only when a pending prompt was invalidated. */
bool ap_auth_tick(ap_auth_t *s, uint32_t epoch, uint64_t now_ms);
typedef struct { uint32_t epoch; char request_id[33]; } ap_auth_target_t;
bool ap_auth_pending(const ap_auth_t *s);
/* Capture while serializing owner input; recheck after any adapter unlock. */
ap_auth_target_t ap_auth_target(const ap_auth_t *s);
bool ap_auth_target_current(const ap_auth_t *s, const ap_auth_target_t *target);
ap_auth_error_t ap_auth_begin(ap_auth_t *s, uint32_t epoch, const char *id,
    const uint8_t verified_packet[AP_AUTH_PACKET_BYTES], const char tag_hex[65],
    uint64_t now_ms, bool can_prompt, ap_auth_result_t *out);
ap_auth_error_t ap_auth_status(ap_auth_t *s, uint32_t epoch, const char *id,
                               uint64_t now_ms, ap_auth_result_t *out);
ap_auth_error_t ap_auth_cancel(ap_auth_t *s, uint32_t epoch, const char *id,
                               uint64_t now_ms, ap_auth_result_t *out);
ap_auth_error_t ap_auth_approve(ap_auth_t *s, uint32_t epoch, uint64_t now_ms,
    ap_auth_prove_t prove, void *context, ap_auth_result_t *out);
const char *ap_auth_error_code(ap_auth_error_t error);
const char *ap_auth_state_name(ap_auth_state_t state);
