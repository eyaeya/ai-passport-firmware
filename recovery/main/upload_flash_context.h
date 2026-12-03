#pragma once

#define STAGED_APP_PREFIX_BYTES 112u
#include "upload_protocol.h"
/* Include after mbedtls/sha256.h. Zero-initialize once before constructing its
 * port; invoke only via upload_protocol's sole installer TCP worker.
 * this is volatile work, not a durable install receipt. */
typedef struct {
    uint8_t *table;
    mbedtls_sha256_context sha;
    uint32_t total, written;
    uint8_t expected_sha[32];
    bool sha_live, claimed;
} ap_install_stream_t;

ap_upload_port_t wifi_install_upload_port(ap_install_stream_t *);
