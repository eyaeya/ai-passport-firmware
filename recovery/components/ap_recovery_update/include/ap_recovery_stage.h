#pragma once

#include "ap_recovery_update.h"

/* Experimental APRS protocol on the normal app's exclusive hotspot session. */
#define AP_RS_ID_BYTES 22u
#define AP_RS_REPLY_BYTES 74u
#define AP_RS_MAX_CHUNK 480u
#define AP_RS_BEGIN_BYTES (AP_RS_ID_BYTES + 104u)
enum { AP_RS_BEGIN = 1, AP_RS_APPEND, AP_RS_SEAL, AP_RS_STATE };
enum { AP_RS_RECEIVING = 3 };

bool ap_rs_length_valid(uint8_t op, size_t bytes);
bool ap_rs_session_matches(const uint8_t *identity, const char session[33], const char card[13]);
void ap_rs_reply(uint8_t out[AP_RS_REPLY_BYTES], const uint8_t identity[AP_RS_ID_BYTES], ap_ru_result_t result);

/* The socket/session owner has already verified the identity and frame. */
void ap_rs_exchange(const ap_ru_io_t *io, ap_ru_download_t *download, uint8_t op,
                    const uint8_t *body, size_t bytes, uint8_t out[AP_RS_REPLY_BYTES]);

/* Runs on the normal app's persistent network worker. Retire on every close. */
bool ap_rs_esp_available(void);
void ap_rs_esp_exchange(uint8_t op, const uint8_t *body, size_t bytes,
                         uint8_t out[AP_RS_REPLY_BYTES], bool (*peer_idle)(void));
void ap_rs_esp_close(void);
