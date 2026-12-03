#pragma once
#include "ap_identity.h"
/* Controlled C interface only, never an application BLE/TCP command. Caller
 * obtains secret from CSPRNG, verifies actual factory MAC, and wipes its input.
 * No factory/tool link is exposed by this component. */
typedef struct { char registration_id[97], card_id[13]; uint32_t key_version;
  uint8_t secret[32]; } ap_identity_registration_t;
typedef struct { char registration_id[97], card_id[13], challenge_id[33], nonce[65];
  uint32_t key_version; uint64_t expires_at_sec; } ap_identity_activation_t;
ap_identity_result_t ap_identity_provision(const ap_identity_registration_t *registration);
ap_identity_result_t ap_identity_activation_proof(const ap_identity_activation_t *challenge,
    char proof[65]);
