#pragma once
#include "ap_store.h"
#include "../sha256.h"

/* Every callback must return failure for partial IO, not short success. Writes
 * only clear flash bits; erase offsets and lengths are sector aligned. */
typedef struct {
  void *ctx;
  esp_err_t (*read)(void *, bool meta, uint32_t offset, void *, size_t);
  esp_err_t (*write)(void *, bool meta, uint32_t offset, const void *, size_t);
  esp_err_t (*erase)(void *, bool meta, uint32_t offset, size_t);
  uint32_t voice_bytes, meta_bytes, slot_bytes;
} ap_store_io_t;
/* Fixed APJ2 layout: two 32 KiB banks, 256-byte header, 254 entries. */
#define AP_STORE_JOURNAL_ENTRIES 254u
typedef enum {
  AP_JOURNAL_IDLE = 0,
  AP_JOURNAL_ERASE,
  AP_JOURNAL_SCAN,
  AP_JOURNAL_COPY,
  AP_JOURNAL_HEADER,
  AP_JOURNAL_COMMIT
} ap_journal_phase_t;
typedef struct {
  ap_journal_phase_t phase;
  int source_bank, target_bank;
  uint32_t source_generation, source_next;
  uint32_t erase_offset, scan, copy, copied, ack_count;
  uint8_t keep[(AP_STORE_JOURNAL_ENTRIES + 7u) / 8u];
  uint8_t seen_slots[(AP_STORE_MAX_RECORDS + 7u) / 8u];
  bool root_seen;
} ap_journal_maintenance_t;
typedef struct {
  bool active, valid;
  uint8_t bitmap[10], fingerprint[AP_STORE_MAX_RECORDS][32];
  char id[33];
  uint32_t slot, offset;
  uint64_t mutation;
  ap_sha256_t hash;
} ap_store_inspection_work_t;
typedef struct {
  bool receipt_valid, preparing;
  uint8_t receipt[128], candidate[128];
  uint32_t phase, slot, offset;
  ap_sha256_t hash;
  int executing_slot;
  uint32_t executing_phase, erase_offset;
  uint8_t executing_entry[128];
} ap_store_cleanup_work_t;
typedef struct {
  ap_store_io_t io;
  uint8_t slots[AP_STORE_MAX_RECORDS];
  uint32_t slot_count, journal_generation, journal_next;
  int journal_bank, writer_slot;
  uint32_t writer_bytes;
  int reclaim_slot;
  uint32_t reclaim_offset;
  ap_journal_maintenance_t journal_maintenance;
  uint16_t slot_entry[AP_STORE_MAX_RECORDS];
  uint8_t slot_generation[AP_STORE_MAX_RECORDS][16];
  uint64_t mutation;
  ap_store_inspection_work_t inspection;
  ap_store_cleanup_work_t cleanup;
  ap_record_t pending;
  bool ready;
} ap_store_core_t;

esp_err_t ap_store_core_init(ap_store_core_t *, const ap_store_io_t *);
esp_err_t ap_store_core_prepare(ap_store_core_t *);
esp_err_t ap_store_core_prepare_sync(ap_store_core_t *);
esp_err_t ap_store_core_begin(ap_store_core_t *, const ap_record_t *);
esp_err_t ap_store_core_capture_started(ap_store_core_t *, uint64_t);
esp_err_t ap_store_core_append(ap_store_core_t *, const void *, size_t);
esp_err_t ap_store_core_commit(ap_store_core_t *, uint32_t, uint32_t, uint32_t,
                               ap_record_t *);
esp_err_t ap_store_core_abort(ap_store_core_t *);
esp_err_t ap_store_core_get(ap_store_core_t *, const char *, ap_record_t *);
esp_err_t ap_store_core_get_at(ap_store_core_t *, size_t, ap_record_t *);
esp_err_t ap_store_core_list(ap_store_core_t *, ap_record_t *, size_t,
                             size_t *);
esp_err_t ap_store_core_read(ap_store_core_t *, const char *, size_t, void *,
                             size_t, size_t *);
esp_err_t ap_store_core_ack(ap_store_core_t *, const char *, uint32_t,
                            const char *);
esp_err_t ap_store_core_reclaim(ap_store_core_t *);
esp_err_t ap_store_core_maintenance_step(ap_store_core_t *, bool *did_work);
esp_err_t ap_store_core_set_audio_info(ap_store_core_t *, const ap_record_audio_info_t *);
size_t ap_store_core_count(const ap_store_core_t *);

size_t ap_store_core_corrupt_count(const ap_store_core_t *);
size_t ap_store_core_free_count(const ap_store_core_t *);

esp_err_t ap_store_core_inspection_begin(ap_store_core_t *);
esp_err_t ap_store_core_inspection_step(ap_store_core_t *, bool *complete);
esp_err_t ap_store_core_inspection_get(ap_store_core_t *, ap_store_inspection_t *);
esp_err_t ap_store_core_inspection_cancel(ap_store_core_t *);
esp_err_t ap_store_core_cleanup_prepare(ap_store_core_t *, const char *, const char *,
    const uint8_t *, size_t, bool *, ap_store_cleanup_result_t *);
esp_err_t ap_store_core_cleanup_prepare_step(ap_store_core_t *, bool *,
    ap_store_cleanup_result_t *);
esp_err_t ap_store_core_cleanup_prepare_cancel(ap_store_core_t *);
