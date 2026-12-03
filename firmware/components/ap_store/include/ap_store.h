#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef ESP_PLATFORM
#include "esp_err.h"
#else
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_INVALID_CRC 0x109
#endif

#define AP_RECORD_ID_LEN 32
#define AP_SHA256_HEX_LEN 64
#define AP_STORE_MAX_RECORDS 80
#define AP_STORE_HEADER_BYTES 512
#define AP_STORE_ERR_INSPECTION_CHANGED 0x7101
#define AP_STORE_ERR_REQUEST_CONFLICT 0x7102
#define AP_STORE_ERR_BUSY 0x7103

typedef struct {
  char inspection_id[33];
  uint8_t targets[AP_STORE_MAX_RECORDS]; /* Ascending CORRUPT slots only. */
  uint8_t count;
} ap_store_inspection_t;
typedef enum { AP_STORE_CLEAN_ACCEPTED, AP_STORE_CLEAN_COMPLETE, AP_STORE_CLEAN_FAILED }
  ap_store_cleanup_state_t;
typedef enum { AP_STORE_CLEAN_ERROR_NONE, AP_STORE_CLEAN_ERROR_INSPECTION_CHANGED,
               AP_STORE_CLEAN_ERROR_STORAGE_FAILURE } ap_store_cleanup_error_t;
typedef struct {
  char op_id[33], inspection_id[33];
  ap_store_cleanup_state_t state;
  ap_store_cleanup_error_t error;
  uint8_t cleared_count, target_count;
} ap_store_cleanup_result_t;

typedef enum {
  AP_TIME_UNKNOWN = 0,
  AP_TIME_ESTIMATED = 1,
  AP_TIME_EXACT = 2
} ap_time_quality_t;
typedef struct {
  char record_id[33];
  char device_id[13];
  char boot_id[17];
  uint32_t sequence;
  uint64_t monotonic_ms;
  int64_t utc_ms;
  ap_time_quality_t time_quality;
  uint32_t sample_rate;
  uint16_t channels;
  uint16_t frame_samples;
  uint32_t valid_samples;
  uint32_t pre_skip;
  uint32_t bitrate;
  uint32_t packet_count;
  uint32_t byte_length;
  char sha256[65];
  int32_t tz_offset_min;
  uint32_t pcm_peak, anchor_seq;
  uint64_t anchor_monotonic_ms;
  int64_t anchor_utc_ms;
  uint32_t start_cue_sample, start_cue_samples;
  uint32_t warn_cue_sample, warn_cue_samples;
  uint32_t processing_flags;
} ap_record_t;

typedef struct {
  uint32_t pcm_peak;
  uint32_t start_cue_sample, start_cue_samples;
  uint32_t warn_cue_sample, warn_cue_samples;
  uint32_t processing_flags;
} ap_record_audio_info_t;

/* All public adapter operations are serialized. init scans without writes.
 * prepare is a read-only check (no reservation); NO_MEM means no free slot or no
 * journal space yet. Owner schedules maintenance while idle, then rechecks.
 * prepare/maintenance fail while a writer exists. */
esp_err_t ap_store_init(void);
esp_err_t ap_store_prepare(void);
/* Read-only SYNC gate: requires one journal item per current LIVE record plus
 * one spare BEGIN. Owner must hold SYNC across this check and all ACKs so no
 * recording can consume the budget. NO_MEM: release owner, maintain, retry. */
esp_err_t ap_store_prepare_sync(void);
esp_err_t ap_store_begin(const ap_record_t *record);
esp_err_t ap_store_capture_started(uint64_t monotonic_ms);
esp_err_t ap_store_append(const void *data, size_t length);
esp_err_t ap_store_commit(uint32_t valid_samples, uint32_t packet_count,
                          uint32_t pre_skip, ap_record_t *out);
esp_err_t ap_store_abort(void);
esp_err_t ap_store_get(const char *record_id, ap_record_t *out);
esp_err_t ap_store_get_at(size_t index, ap_record_t *out);
esp_err_t ap_store_list(ap_record_t *out, size_t capacity, size_t *count);
esp_err_t ap_store_read(const char *record_id, size_t offset, void *out,
                        size_t length, size_t *read_count);
esp_err_t ap_store_ack(const char *record_id, uint32_t byte_length,
                       const char *sha256);
/* One bounded step: at most one 4 KiB voice/metadata erase+verification, one
 * journal scan/copy, or bank-header commit. Mutex is released between calls.
 * On ESP_OK, did_work=false means idle. Callers must check errors first.
 * Empty APJ2 initialization is explicit maintenance; unknown data is not erased.
 * BEGIN/ACK may abandon an uncommitted target if the source still has space.
 * Ambiguous bank commit fails closed until reboot scan; never retry writes on
 * an unready store. A foreground operation never performs metadata erase. */
esp_err_t ap_store_maintenance_step(bool *did_work);
/* Lock-free scheduling hint. False after a successful idle step, until an
 * operation may create work or invalidate the store. True also covers errors
 * and unscanned boot state. The maintenance step still checks under lock. */
bool ap_store_maintenance_pending(void);
esp_err_t ap_store_reclaim(void); /* One step only, not a drain-all operation. */
esp_err_t ap_store_set_audio_info(const ap_record_audio_info_t *info);
size_t ap_store_count(void);
/* Immediate try-lock, pure RAM snapshot. LIVE means not durably ACKed; ACKED
 * awaiting erase is excluded. Unavailable storage succeeds with ready=false;
 * contention returns AP_STORE_ERR_BUSY, never a fabricated zero count. */
esp_err_t ap_store_status_read(bool *ready, size_t *unsynced_records);
/* Zero-wait joint RAM snapshot. Null outputs are invalid. */
esp_err_t ap_store_inventory_read(bool *ready, size_t *unsynced_records, size_t *corrupt_records);
size_t ap_store_capacity(void);
size_t ap_store_corrupt_count(void);
/* Read-only actual FREE count, excluding LIVE/ACK/DIRTY/CORRUPT/active writer.
 * SIZE_MAX means the store is unavailable; never infer free from live count. */
size_t ap_store_free_count(void);

/* Inspection/prepare are driven by the SYNC owner, one call per worker poll.
 * Each step reads at most 4 KiB or writes one 128-byte journal item; adapter
 * releases its mutex after every call. begin/get/cancel do not mutate Flash.
 * A new inspection invalidates the prior RAM snapshot while scanning; its ID
 * is stable across sessions/reboots when corrupt content/generations match.
 * Inspection and clean preparation are mutually exclusive (BUSY on reentry).
 * Accepted plans survive END/disconnect and run only through idle maintenance.
 * Unknown formats are never made eligible for this API. */
esp_err_t ap_store_inspection_begin(void);
esp_err_t ap_store_inspection_step(bool *complete);
esp_err_t ap_store_inspection_get(ap_store_inspection_t *out);
esp_err_t ap_store_inspection_cancel(void);
/* targets must be strictly ascending, unique, 1..80 entries, each 0..79.
 * Existing durable operation is checked before the current snapshot. A new
 * request returns pending=true until prepare_step commits the entire plan.
 * The caller must retain SYNC ownership and stop on error. Uncertain writes
 * fail closed until reboot; no successful accepted/failed receipt is invented.
 * One active or most recent terminal receipt is retained. A newer accepted
 * operation expires older inspection IDs, preventing stale-request execution. */
esp_err_t ap_store_cleanup_prepare(const char *op_id, const char *inspection_id,
    const uint8_t *targets, size_t count, bool *pending,
    ap_store_cleanup_result_t *out);
esp_err_t ap_store_cleanup_prepare_step(bool *pending,
    ap_store_cleanup_result_t *out);
/* Cancels only unaccepted preparation. Always preserves accepted/terminal
 * receipts; it cannot revoke an already committed plan. */
esp_err_t ap_store_cleanup_prepare_cancel(void);


esp_err_t ap_store_update_audio_metadata(uint32_t pcm_peak,
    uint32_t start_sample, uint32_t start_samples, uint32_t warn_sample,
    uint32_t warn_samples, uint32_t flags);
