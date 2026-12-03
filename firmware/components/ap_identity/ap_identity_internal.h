#pragma once
#include "ap_identity_provision.h"
#define AP_IDENTITY_BLOB_BYTES 180u
#define AP_IDENTITY_SCHEMA 1u
#define AP_IDENTITY_NAMESPACE "ap_identity"
#define AP_IDENTITY_BLOB_KEY "credential"
/* Internal adapter seam; no erase callback. UNINITIALIZED requires raw proof
 * of all-FF or an exact known empty NVS state, never logical absence alone.
 * Malformed namespace, unsupported schema or IO fail closed.
 * write_once only runs after absent credential was established and must commit.
 * Caller serializes load/provision, then treats loaded identity as immutable. */
typedef struct { void *context;
  ap_identity_result_t (*read)(void *, uint8_t out[180], size_t *length);
  ap_identity_result_t (*write_once)(void *, const uint8_t blob[180]);
} ap_identity_io_t;
ap_identity_result_t ap_identity_core_load(const ap_identity_io_t *, const uint8_t factory_mac[6]);
ap_identity_result_t ap_identity_core_provision(const ap_identity_io_t *,
    const uint8_t factory_mac[6], const ap_identity_registration_t *);
void ap_identity_zero(void *, size_t);
int ap_identity_sha256(const uint8_t *, size_t, uint8_t out[32]);
int ap_identity_hmac(const uint8_t key[32], const uint8_t *, size_t, uint8_t out[32]);
