#pragma once
#include <stddef.h>
#include <stdint.h>

typedef enum { AP_IDENTITY_OK = 0, AP_IDENTITY_UNINITIALIZED,
  AP_IDENTITY_INVALID, AP_IDENTITY_IO_ERROR, AP_IDENTITY_REJECTED,
  AP_IDENTITY_CONFLICT } ap_identity_result_t;
typedef enum { AP_IDENTITY_STATE_UNINITIALIZED, AP_IDENTITY_STATE_READY,
  AP_IDENTITY_STATE_INVALID } ap_identity_state_t;
typedef struct { ap_identity_state_t state; uint32_t key_version;
  char card_id[13]; } ap_identity_info_t;
typedef struct { uint8_t raw[103]; uint8_t purpose; char challenge_id[33];
  uint64_t expires_at_sec; } ap_identity_challenge_t;

/* Startup only; unknown/error never formats identity. No key getter exists. */
ap_identity_result_t ap_identity_load(void);
ap_identity_info_t ap_identity_info(void);
void ap_identity_forget(void);
/* Exact 138-char canonical base64url and 64 lowercase hex; length is explicit,
 * buffers need not be NUL terminated. Absolute expiry is server-validated. */
ap_identity_result_t ap_identity_verify_challenge(const char *payload, size_t payload_len,
    const char *server_tag, size_t tag_len, ap_identity_challenge_t *out);
/* Trusted owner only: raw must be the exact verified challenge kept by owner,
 * and owner must enforce physical approval, connection epoch and deadlines.
 * This primitive does NOT authorize a user or create a separate state machine. */
ap_identity_result_t ap_identity_proof(const uint8_t raw[103], char proof[65]);
/* Fixed-domain verification only. APH1 plaintext/tag are public signed data;
 * this never exports the key, computes a caller-selected domain, or writes NVS.
 * Display/font/revision persistence policy belongs to ap_honor. */
ap_identity_result_t ap_identity_verify_honor(const uint8_t *aph1, size_t bytes,
                                              const uint8_t server_tag[32]);
