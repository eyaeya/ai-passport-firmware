#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "generated/ap_recovery_upload.h"

/* One TCP worker owns this object. Ports own hashing, fixed-layout journal,
 * Flash and full readback/image verification. No network callback may call a
 * port concurrently; no success is inferred from merely receiving bytes. */
typedef struct {
    uint8_t operation[16], sha256[32];
    uint32_t image_bytes;
} ap_upload_image_t;
typedef struct { uint8_t error, stage; int32_t native; } ap_upload_fault_t;
typedef struct {
    void *context;
    ap_upload_fault_t (*start)(void *, const ap_upload_image_t *);
    ap_upload_fault_t (*write)(void *, uint32_t, const uint8_t *, size_t);
    ap_upload_fault_t (*finish)(void *, const ap_upload_image_t *);
    /* Release only volatile work. Never clear the install journal here. */
    void (*release)(void *);
} ap_upload_port_t;
typedef bool (*ap_upload_reply_fn)(void *, const uint8_t *, size_t);
typedef struct {
    ap_upload_port_t port;
    ap_upload_image_t image;
    uint8_t card[6];
    uint32_t boot_nonce, received, sequence;
    ap_upload_fault_t fault;
    uint8_t state;
    bool attached, attempted, port_live, poisoned;
    size_t used, expected;
    uint8_t frame[AP_UPLOAD_HEADER_BYTES + AP_UPLOAD_MAX_PAYLOAD_BYTES];
} ap_upload_session_t;

bool ap_upload_init(ap_upload_session_t *, const uint8_t card[6], uint32_t nonce,
                    const ap_upload_port_t *);
bool ap_upload_attach(ap_upload_session_t *);
/* Fragment/coalescing safe, one bounded frame, no heap allocations. A false
 * result requires closing this connection and calling detach; no replay. */
bool ap_upload_feed(ap_upload_session_t *, const uint8_t *, size_t,
                    ap_upload_reply_fn, void *);
void ap_upload_detach(ap_upload_session_t *);
void ap_upload_status(const ap_upload_session_t *, uint8_t reply[AP_UPLOAD_REPLY_BYTES]);
