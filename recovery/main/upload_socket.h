#pragma once
#include "upload_protocol.h"

typedef enum {
    AP_UPLOAD_SOCKET_RUNNING=0, AP_UPLOAD_SOCKET_STOPPED,
    AP_UPLOAD_SOCKET_INSTALLED, AP_UPLOAD_SOCKET_FAILED
} ap_upload_socket_outcome_t;
typedef enum {
    AP_UPLOAD_IO_NONE=0, AP_UPLOAD_IO_OPEN, AP_UPLOAD_IO_OPTIONS,
    AP_UPLOAD_IO_BIND, AP_UPLOAD_IO_LISTEN, AP_UPLOAD_IO_ACCEPT,
    AP_UPLOAD_IO_READ, AP_UPLOAD_IO_WRITE, AP_UPLOAD_IO_PROTOCOL,
    AP_UPLOAD_IO_IDLE, AP_UPLOAD_IO_DEADLINE, AP_UPLOAD_IO_CLOSE,
    AP_UPLOAD_IO_CANCELLED
} ap_upload_io_phase_t;
typedef struct {
    uint32_t accept_ms, idle_ms, session_ms, done_drain_ms;
} ap_upload_socket_limits_t;
typedef struct {
    int listener, client;
    bool initialized, live, stopping, completed, close_unknown, reject_after_reply;
    ap_upload_io_phase_t failure;
    int native_error, close_error;
    unsigned accepted;
    uint64_t started_ms, activity_ms, completed_ms, last_ms;
    ap_upload_socket_limits_t limits;
    ap_upload_session_t *protocol;
    uint8_t rx[4096], tx[AP_UPLOAD_HEADER_BYTES+AP_UPLOAD_REPLY_BYTES];
    size_t tx_bytes, tx_sent;
} ap_upload_socket_t;

/* Zero-initialize once. Production binds only192.168.4.1:4567; loopback/port0
 * is enabled only for the host build. Poll/stop and all descriptors belong to
 * one worker. An unconfirmed close blocks this object until hardware reboot. */
bool ap_upload_socket_open(ap_upload_socket_t *, ap_upload_session_t *,
                           uint64_t now_ms, const ap_upload_socket_limits_t *,
                           const char *address, uint16_t port);
ap_upload_socket_outcome_t ap_upload_socket_poll(ap_upload_socket_t *, uint64_t now_ms, bool stop);
ap_upload_socket_outcome_t ap_upload_socket_close(ap_upload_socket_t *);
