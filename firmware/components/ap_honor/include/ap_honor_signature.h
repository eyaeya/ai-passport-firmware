#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
/* APH2 verification only. The caller supplies a build-trusted uncompressed P-256
 * public point, never a key supplied by the phone or the signed package. */
bool ap_honor_signature_verify(const uint8_t *payload,size_t length,
    const uint8_t signature[64],uint32_t trusted_key_id,
    const uint8_t public_point[65],const uint8_t hardware_id[6]);
