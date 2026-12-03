#include "ap_store_core.h"
#include "ap_contracts.h"
#include "sha256.h"
#include <string.h>

/* Explicit little-endian disk format; never persist compiler-native structs. */
#define SLOT_MAGIC AP_CONTRACT_RECORD_MAGIC /* APR2 */
#define SLOT_COMMIT AP_CONTRACT_RECORD_COMMIT
#define BANK_MAGIC AP_CONTRACT_JOURNAL_MAGIC /* APJ2 */
#define BANK_COMMIT 0x42c04d17u
#define ACK_MAGIC 0x324b4341u
#define ACK_COMMIT 0x41c04d17u
#define BANK_HEADER 256u
#define ACK_BYTES 128u
#define OP_ACK 1u
#define OP_BEGIN 2u
#define OP_CLEAN_TARGET 3u
#define OP_CLEAN_STARTED 4u
#define OP_CLEAN_DONE 5u
#define OP_CLEAN_ACCEPTED 6u
#define OP_CLEAN_COMPLETE 7u
#define OP_CLEAN_FAILED 8u
#define ROOT_SLOT UINT32_MAX
#define FREE 0
#define LIVE 1
#define DIRTY 2
#define ACKED 3
#define CORRUPT 4
#define CLEANING 5
#define CLEANED 6

_Static_assert(AP_STORE_JOURNAL_ENTRIES == (32768u - BANK_HEADER) / ACK_BYTES,
               "APJ2 bank geometry drift");

/* Disk offsets below are audited against the generated shared contract. */
_Static_assert(AP_CONTRACT_RECORD_SCHEMA == 2u, "APR2 schema drift");
_Static_assert(AP_CONTRACT_RECORD_MAGIC == 0x32525041u, "APR2 magic drift");
_Static_assert(AP_CONTRACT_JOURNAL_MAGIC == 0x324a5041u, "APJ2 magic drift");
_Static_assert(AP_STORE_HEADER_BYTES == AP_CONTRACT_RECORD_HEADER_BYTES, "header size drift");
_Static_assert(AP_STORE_MAX_RECORDS == AP_CONTRACT_CAPACITY, "capacity drift");
_Static_assert(AP_APR2_OFFSET_MAGIC == 0u, "APR2 magic offset drift");
_Static_assert(AP_APR2_OFFSET_SCHEMA == 4u, "APR2 schema offset drift");
_Static_assert(AP_APR2_OFFSET_HEADER_BYTES == 8u, "APR2 header_bytes offset drift");
_Static_assert(AP_APR2_OFFSET_BYTE_LENGTH == 12u, "APR2 byte_length offset drift");
_Static_assert(AP_APR2_OFFSET_RECORD_ID == 16u, "APR2 record_id offset drift");
_Static_assert(AP_APR2_OFFSET_DEVICE_ID == 48u, "APR2 device_id offset drift");
_Static_assert(AP_APR2_OFFSET_BOOT_ID == 60u, "APR2 boot_id offset drift");
_Static_assert(AP_APR2_OFFSET_SEQUENCE == 76u, "APR2 sequence offset drift");
_Static_assert(AP_APR2_OFFSET_MONOTONIC_MS == 80u, "APR2 monotonic_ms offset drift");
_Static_assert(AP_APR2_OFFSET_UTC_MS == 88u, "APR2 utc_ms offset drift");
_Static_assert(AP_APR2_OFFSET_TIME_QUALITY == 96u, "APR2 time_quality offset drift");
_Static_assert(AP_APR2_OFFSET_SAMPLE_RATE == 100u, "APR2 sample_rate offset drift");
_Static_assert(AP_APR2_OFFSET_CHANNELS == 104u, "APR2 channels offset drift");
_Static_assert(AP_APR2_OFFSET_FRAME_SAMPLES == 108u, "APR2 frame_samples offset drift");
_Static_assert(AP_APR2_OFFSET_VALID_SAMPLES == 112u, "APR2 valid_samples offset drift");
_Static_assert(AP_APR2_OFFSET_PRE_SKIP == 116u, "APR2 pre_skip offset drift");
_Static_assert(AP_APR2_OFFSET_BITRATE == 120u, "APR2 bitrate offset drift");
_Static_assert(AP_APR2_OFFSET_PACKET_COUNT == 124u, "APR2 packet_count offset drift");
_Static_assert(AP_APR2_OFFSET_SHA256 == 128u, "APR2 sha256 offset drift");
_Static_assert(AP_APR2_OFFSET_TZ_OFFSET_MIN == 160u, "APR2 tz_offset_min offset drift");
_Static_assert(AP_APR2_OFFSET_PCM_PEAK == 164u, "APR2 pcm_peak offset drift");
_Static_assert(AP_APR2_OFFSET_ANCHOR_SEQ == 168u, "APR2 anchor_seq offset drift");
_Static_assert(AP_APR2_OFFSET_ANCHOR_MONOTONIC_MS == 176u, "APR2 anchor_monotonic_ms offset drift");
_Static_assert(AP_APR2_OFFSET_ANCHOR_UTC_MS == 184u, "APR2 anchor_utc_ms offset drift");
_Static_assert(AP_APR2_OFFSET_START_CUE_SAMPLE == 192u, "APR2 start_cue_sample offset drift");
_Static_assert(AP_APR2_OFFSET_START_CUE_SAMPLES == 196u, "APR2 start_cue_samples offset drift");
_Static_assert(AP_APR2_OFFSET_WARN_CUE_SAMPLE == 200u, "APR2 warn_cue_sample offset drift");
_Static_assert(AP_APR2_OFFSET_WARN_CUE_SAMPLES == 204u, "APR2 warn_cue_samples offset drift");
_Static_assert(AP_APR2_OFFSET_PROCESSING_FLAGS == 208u, "APR2 processing_flags offset drift");
_Static_assert(AP_APR2_OFFSET_CRC32 == 504u, "APR2 crc32 offset drift");
_Static_assert(AP_APR2_OFFSET_COMMIT == 508u, "APR2 commit offset drift");

#define TRY(x)                                                                 \
  do {                                                                         \
    esp_err_t e_ = (x);                                                        \
    if (e_ != ESP_OK)                                                          \
      return e_;                                                               \
  } while (0)
static uint32_t u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static uint64_t u64(const uint8_t *p) {
  return (uint64_t)u32(p) | ((uint64_t)u32(p + 4) << 32);
}
static void p32(uint8_t *p, uint32_t n) {
  for (unsigned i = 0; i < 4; i++)
    p[i] = (uint8_t)(n >> (i * 8));
}
static void p64(uint8_t *p, uint64_t n) {
  p32(p, (uint32_t)n);
  p32(p + 4, (uint32_t)(n >> 32));
}
static uint32_t crc(const void *data, size_t n) {
  const uint8_t *p = data;
  uint32_t c = ~0u;
  while (n--) {
    c ^= *p++;
    for (unsigned i = 0; i < 8; i++)
      c = (c >> 1) ^ (0xedb88320u & -(c & 1u));
  }
  return ~c;
}
static bool blank(const uint8_t *p, size_t n) {
  while (n--)
    if (*p++ != 255)
      return false;
  return true;
}
static bool hexok(const char *s, size_t n) {
  if (!s)
    return false;
  for (size_t i = 0; i < n; i++)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f')))
      return false;
  return s[n] == 0;
}
static void tohex(const uint8_t *p, size_t n, char *s) {
  static const char h[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    s[2 * i] = h[p[i] >> 4];
    s[2 * i + 1] = h[p[i] & 15];
  }
  s[2 * n] = 0;
}
static void fromhex(const char *s, size_t n, uint8_t *p) {
  for (size_t i = 0; i < n; i++) {
    unsigned a =
        (unsigned)(s[2 * i] >= 'a' ? s[2 * i] - 'a' + 10 : s[2 * i] - '0');
    unsigned b = (unsigned)(s[2 * i + 1] >= 'a' ? s[2 * i + 1] - 'a' + 10
                                                : s[2 * i + 1] - '0');
    p[i] = (uint8_t)(a * 16 + b);
  }
}
static esp_err_t rd(ap_store_core_t *s, bool m, uint32_t o, void *p, size_t n) {
  return s->io.read(s->io.ctx, m, o, p, n);
}
static esp_err_t wr(ap_store_core_t *s, bool m, uint32_t o, const void *p,
                    size_t n) {
  return s->io.write(s->io.ctx, m, o, p, n);
}
static uint32_t slotbase(ap_store_core_t *s, unsigned i) {
  return i * s->io.slot_bytes;
}
static uint32_t banksize(const ap_store_core_t *s) { return s->io.meta_bytes / 2; }
static uint32_t entries(const ap_store_core_t *s) {
  return (banksize(s) - BANK_HEADER) / ACK_BYTES;
}
static esp_err_t erase(ap_store_core_t *s, bool m, uint32_t o, size_t n) {
  if (s->writer_slot >= 0)
    return ESP_ERR_INVALID_STATE;
  return s->io.erase(s->io.ctx, m, o, n);
}
static bool valid_metadata(const ap_record_t *r) {
  return r && hexok(r->record_id, 32) && hexok(r->device_id, 12) &&
         hexok(r->boot_id, 16) && r->sample_rate == 16000 && r->channels == 1 &&
         r->frame_samples == 960 &&
         (r->bitrate == 12000) &&
         r->time_quality == AP_TIME_EXACT &&
         r->monotonic_ms <= 9007199254740991ULL && r->utc_ms >= 0 &&
         r->utc_ms <= 9007199254740991LL &&
         r->tz_offset_min >= -840 && r->tz_offset_min <= 840 &&
         r->pcm_peak <= 32768 && r->anchor_seq > 0 &&
         r->anchor_monotonic_ms <= r->monotonic_ms &&
         r->anchor_utc_ms >= 0 && r->anchor_utc_ms <= r->utc_ms &&
         (uint64_t)(r->utc_ms - r->anchor_utc_ms) ==
             r->monotonic_ms - r->anchor_monotonic_ms &&
         !(r->processing_flags & ~AP_CONTRACT_PROCESSING_FLAGS_MASK) &&
         r->processing_flags != (AP_CONTRACT_CUE_START_ATTENUATED | AP_CONTRACT_CUE_TIMING_UNCALIBRATED) &&
         (r->processing_flags != AP_CONTRACT_CUE_TIMING_UNCALIBRATED || r->start_cue_samples || r->warn_cue_samples) &&
         r->start_cue_sample <= 480000 &&
         r->start_cue_samples <= 480000 - r->start_cue_sample &&
         r->warn_cue_sample <= 480000 &&
         r->warn_cue_samples <= 480000 - r->warn_cue_sample;
}
static void encode(const ap_record_t *r, uint8_t h[512]) {
  memset(h, 255, 512);
  p32(h, SLOT_MAGIC);
  p32(h + 4, 2);
  p32(h + 8, 512);
  p32(h + 12, r->byte_length);
  memcpy(h + 16, r->record_id, 32);
  memcpy(h + 48, r->device_id, 12);
  memcpy(h + 60, r->boot_id, 16);
  p32(h + 76, r->sequence);
  p64(h + 80, r->monotonic_ms);
  p64(h + 88, (uint64_t)r->utc_ms);
  p32(h + 96, (uint32_t)r->time_quality);
  p32(h + 100, r->sample_rate);
  p32(h + 104, r->channels);
  p32(h + 108, r->frame_samples);
  p32(h + 112, r->valid_samples);
  p32(h + 116, r->pre_skip);
  p32(h + 120, r->bitrate);
  p32(h + 124, r->packet_count);
  fromhex(r->sha256, 32, h + 128);
  p32(h + 160, (uint32_t)r->tz_offset_min);
  p32(h + 164, r->pcm_peak);
  p32(h + 168, r->anchor_seq);
  p64(h + 176, r->anchor_monotonic_ms);
  p64(h + 184, (uint64_t)r->anchor_utc_ms);
  p32(h + 192, r->start_cue_sample);
  p32(h + 196, r->start_cue_samples);
  p32(h + 200, r->warn_cue_sample);
  p32(h + 204, r->warn_cue_samples);
  p32(h + 208, r->processing_flags);
  p32(h + 504, crc(h, 504));
  p32(h + 508, SLOT_COMMIT);
}
static esp_err_t decode(const uint8_t h[512], ap_record_t *r) {
  if (u32(h) != SLOT_MAGIC || u32(h + 4) != 2 || u32(h + 8) != 512 ||
      u32(h + 508) != SLOT_COMMIT || u32(h + 504) != crc(h, 504))
    return ESP_ERR_INVALID_CRC;
  memset(r, 0, sizeof(*r));
  memcpy(r->record_id, h + 16, 32);
  memcpy(r->device_id, h + 48, 12);
  memcpy(r->boot_id, h + 60, 16);
  r->byte_length = u32(h + 12);
  r->sequence = u32(h + 76);
  r->monotonic_ms = u64(h + 80);
  r->utc_ms = (int64_t)u64(h + 88);
  r->time_quality = (ap_time_quality_t)u32(h + 96);
  r->sample_rate = u32(h + 100);
  r->channels = (uint16_t)u32(h + 104);
  r->frame_samples = (uint16_t)u32(h + 108);
  r->valid_samples = u32(h + 112);
  r->pre_skip = u32(h + 116);
  r->bitrate = u32(h + 120);
  r->packet_count = u32(h + 124);
  tohex(h + 128, 32, r->sha256);
  r->tz_offset_min = (int32_t)u32(h + 160);
  r->pcm_peak = u32(h + 164);
  r->anchor_seq = u32(h + 168);
  r->anchor_monotonic_ms = u64(h + 176);
  r->anchor_utc_ms = (int64_t)u64(h + 184);
  r->start_cue_sample = u32(h + 192);
  r->start_cue_samples = u32(h + 196);
  r->warn_cue_sample = u32(h + 200);
  r->warn_cue_samples = u32(h + 204);
  r->processing_flags = u32(h + 208);
  if (!blank(h + 172, 4) || !blank(h + 212, 292) ||
      u32(h + 104) != 1 || u32(h + 108) != 960 ||
      r->start_cue_sample + r->start_cue_samples > r->valid_samples ||
      r->warn_cue_sample + r->warn_cue_samples > r->valid_samples)
    return ESP_ERR_INVALID_CRC;
  if (!valid_metadata(r) || r->valid_samples < 16000 || r->valid_samples > 480000 ||
      r->pre_skip > 5760 || !r->packet_count || r->packet_count > 507)
    return ESP_ERR_INVALID_CRC;
  return ESP_OK;
}
static esp_err_t readrecord(ap_store_core_t *s, unsigned i, ap_record_t *r) {
  uint8_t h[512];
  TRY(rd(s, false, slotbase(s, i), h, sizeof(h)));
  return decode(h, r);
}
static esp_err_t digest(ap_store_core_t *s, unsigned slot, uint32_t n,
                        char hex[65]) {
  if (!n || n > s->io.slot_bytes - 512)
    return ESP_ERR_INVALID_SIZE;
  ap_sha256_t hash;
  uint8_t buf[512], sum[32];
  ap_sha256_init(&hash);
  for (uint32_t o = 0; o < n;) {
    size_t c = n - o;
    if (c > sizeof(buf))
      c = sizeof(buf);
    TRY(rd(s, false, slotbase(s, slot) + 512 + o, buf, c));
    ap_sha256_update(&hash, buf, c);
    o += (uint32_t)c;
  }
  ap_sha256_final(&hash, sum);
  tohex(sum, 32, hex);
  return ESP_OK;
}
static esp_err_t validate_packets(ap_store_core_t *s, unsigned slot,
                                  const ap_record_t *r) {
  uint32_t off = 0, count = 0;
  uint8_t b[2];
  while (off < r->byte_length) {
    if (r->byte_length - off < 2)
      return ESP_ERR_INVALID_SIZE;
    TRY(rd(s, false, slotbase(s, slot) + 512 + off, b, 2));
    uint32_t n = (uint32_t)b[0] | ((uint32_t)b[1] << 8);
    if (!n || n > 1275 || n > r->byte_length - off - 2)
      return ESP_ERR_INVALID_SIZE;
    off += 2 + n;
    if (++count > 507)
      return ESP_ERR_INVALID_SIZE;
  }
  if (count != r->packet_count || (uint64_t)count * r->frame_samples <
                                      (uint64_t)r->pre_skip + r->valid_samples)
    return ESP_ERR_INVALID_SIZE;
  return ESP_OK;
}
static esp_err_t find(ap_store_core_t *s, const char *id, unsigned *slot,
                      ap_record_t *r) {
  if (!s || !s->ready || !hexok(id, 32))
    return ESP_ERR_INVALID_ARG;
  for (unsigned i = 0; i < s->slot_count; i++)
    if (s->slots[i] == LIVE) {
      ap_record_t item;
      TRY(readrecord(s, i, &item));
      if (!strcmp(id, item.record_id)) {
        if (slot)
          *slot = i;
        if (r)
          *r = item;
        return ESP_OK;
      }
    }
  return ESP_ERR_NOT_FOUND;
}
static bool ackvalid(const uint8_t e[128]) {
  return u32(e) == ACK_MAGIC && u32(e + 124) == ACK_COMMIT &&
         u32(e + 120) == crc(e, 120);
}
static bool bit_get(const uint8_t *, uint32_t);
static void bit_set(uint8_t *, uint32_t);
static unsigned bits_count(const uint8_t *bits) {
  unsigned n = 0;
  for (unsigned i = 0; i < AP_STORE_MAX_RECORDS; i++) n += bit_get(bits, i);
  return n;
}
static bool root_entry(const uint8_t *e) {
  return u32(e + 72) == ROOT_SLOT && u32(e + 76) >= OP_CLEAN_ACCEPTED &&
         u32(e + 76) <= OP_CLEAN_FAILED;
}
static bool cleanup_target(const uint8_t *e) {
  return u32(e + 76) >= OP_CLEAN_TARGET && u32(e + 76) <= OP_CLEAN_DONE;
}
/* A committed, checksummed unknown operation is a future format, never a hole
 * that can be silently discarded during compaction. */
static esp_err_t entry_semantics(const ap_store_core_t *s, const uint8_t *e) {
  uint32_t op = u32(e + 76), slot = u32(e + 72);
  if (op < OP_ACK || op > OP_CLEAN_FAILED) return ESP_ERR_NOT_SUPPORTED;
  if (op >= OP_CLEAN_TARGET) {
    char id[33]; memcpy(id, e + 4, 32); id[32] = 0;
    if (!hexok(id, 32)) return ESP_ERR_INVALID_CRC;
  }
  if (root_entry(e)) {
    if (!bits_count(e + 52) || u32(e + 68) != bits_count(e + 80) ||
        e[90] > AP_STORE_CLEAN_ERROR_STORAGE_FAILURE) return ESP_ERR_INVALID_CRC;
    for (unsigned i = 0; i < AP_STORE_MAX_RECORDS; i++) {
      if (bit_get(e + 52, i) && i >= s->slot_count) return ESP_ERR_INVALID_CRC;
      if (bit_get(e + 80, i) && !bit_get(e + 52, i)) return ESP_ERR_INVALID_CRC;
    }
    if ((op == OP_CLEAN_FAILED) != (e[90] != AP_STORE_CLEAN_ERROR_NONE) ||
        (op == OP_CLEAN_COMPLETE && memcmp(e + 52, e + 80, 10)))
      return ESP_ERR_INVALID_CRC;
    return ESP_OK;
  }
  if (slot >= s->slot_count || op >= OP_CLEAN_ACCEPTED)
    return ESP_ERR_INVALID_CRC;
  return ESP_OK;
}
static void cache_entry(ap_store_core_t *s, const uint8_t *e, uint32_t index) {
  if (root_entry(e)) {
    memcpy(s->cleanup.receipt, e, 128);
    s->cleanup.receipt_valid = true;
    return;
  }
  unsigned slot = u32(e + 72);
  s->slot_entry[slot] = (uint16_t)index;
  if (u32(e + 76) == OP_CLEAN_TARGET || u32(e + 76) == OP_CLEAN_STARTED) {
    memcpy(s->slot_generation[slot], e + 80, 16);
  } else {
    ap_sha256_t hash; uint8_t sum[32];
    ap_sha256_init(&hash); ap_sha256_update(&hash, e, 128); ap_sha256_final(&hash, sum);
    memcpy(s->slot_generation[slot], sum, 16);
  }
}
static esp_err_t cached_slot_entry(ap_store_core_t *s, unsigned slot, uint8_t e[128]) {
  if (s->journal_bank < 0 || s->slot_entry[slot] == UINT16_MAX)
    return ESP_ERR_NOT_FOUND;
  TRY(rd(s, true, (uint32_t)s->journal_bank * banksize(s) + BANK_HEADER +
      (uint32_t)s->slot_entry[slot] * ACK_BYTES, e, 128));
  return ackvalid(e) && u32(e + 72) == slot ? ESP_OK : ESP_ERR_INVALID_CRC;
}
static esp_err_t journal_find(ap_store_core_t *s, const char *id,
                              uint8_t out[128]) {
  if (s->journal_bank < 0)
    return ESP_ERR_NOT_FOUND;
  for (uint32_t i = s->journal_next; i > 0; i--) {
    uint8_t e[128];
    TRY(rd(s, true,
           (uint32_t)s->journal_bank * banksize(s) + BANK_HEADER +
               (i - 1) * ACK_BYTES,
           e, sizeof(e)));
    if (ackvalid(e) && u32(e + 76) == OP_ACK && !memcmp(e + 4, id, 32)) {
      if (out)
        memcpy(out, e, sizeof(e));
      return ESP_OK;
    }
  }
  return ESP_ERR_NOT_FOUND;
}
static void make_bank_header(uint8_t h[BANK_HEADER], uint32_t generation) {
  memset(h, 255, BANK_HEADER);
  p32(h, BANK_MAGIC);
  p32(h + 4, generation);
  p32(h + 8, 2);
  p32(h + 248, crc(h, 248));
  p32(h + 252, BANK_COMMIT);
}
static esp_err_t write_ack(ap_store_core_t *s, int bank, uint32_t index,
                           const uint8_t e[128]) {
  uint32_t off = (uint32_t)bank * banksize(s) + BANK_HEADER + index * ACK_BYTES;
  uint8_t rb[128];
  TRY(wr(s, true, off, e, 124));
  TRY(wr(s, true, off + 124, e + 124, 4));
  TRY(rd(s, true, off, rb, sizeof(rb)));
  return memcmp(e, rb, sizeof(rb)) ? ESP_ERR_INVALID_CRC : ESP_OK;
}
/* Never perform maintenance from a foreground request. In particular prepare
 * is a read-only readiness check, not a hidden bank erase or initialization. */
static esp_err_t journal_room(const ap_store_core_t *s) {
  if (s->writer_slot >= 0) return ESP_ERR_INVALID_STATE;
  return s->journal_bank >= 0 && s->journal_next < entries(s)
             ? ESP_OK : ESP_ERR_NO_MEM;
}
static void journal_cancel(ap_store_core_t *s) {
  memset(&s->journal_maintenance, 0, sizeof(s->journal_maintenance));
}
static bool bit_get(const uint8_t *bits, uint32_t index) {
  return (bits[index / 8] & (1u << (index % 8))) != 0;
}
static void bit_set(uint8_t *bits, uint32_t index) {
  bits[index / 8] |= (uint8_t)(1u << (index % 8));
}
static bool journal_snapshot_current(const ap_store_core_t *s) {
  const ap_journal_maintenance_t *m = &s->journal_maintenance;
  return m->source_bank == s->journal_bank &&
         m->source_generation == s->journal_generation &&
         m->source_next == s->journal_next;
}
static bool journal_due(const ap_store_core_t *s) {
  /* Start early enough for foreground BEGIN/ACK to preempt at a block boundary.
   * No reservation promise: owner still serializes prepare with audio start. */
  return s->journal_maintenance.phase != AP_JOURNAL_IDLE ||
         s->journal_bank < 0 ||
         s->journal_next >= AP_STORE_JOURNAL_ENTRIES - (AP_STORE_MAX_RECORDS + 1u);
}
static esp_err_t erase_sector(ap_store_core_t *s, bool meta, uint32_t offset) {
  TRY(erase(s, meta, offset, 4096));
  uint8_t check[256];
  for (uint32_t o = 0; o < 4096; o += sizeof(check)) {
    TRY(rd(s, meta, offset + o, check, sizeof(check)));
    if (!blank(check, sizeof(check))) return ESP_ERR_INVALID_CRC;
  }
  return ESP_OK;
}
/* Called under the adapter mutex for only one bounded operation. No recursion,
 * sleeps or drain-all loops: the caller gets the owner and lock back each step. */
static esp_err_t journal_step(ap_store_core_t *s) {
  ap_journal_maintenance_t *m = &s->journal_maintenance;
  if (m->phase != AP_JOURNAL_IDLE && !journal_snapshot_current(s))
    journal_cancel(s); /* An obsolete target must never become authoritative. */
  if (m->phase == AP_JOURNAL_IDLE) {
    if (s->journal_generation == UINT32_MAX) return ESP_ERR_INVALID_STATE;
    m->source_bank = s->journal_bank;
    m->source_generation = s->journal_generation;
    m->source_next = s->journal_next;
    m->target_bank = s->journal_bank < 0 ? 0 : 1 - s->journal_bank;
    m->phase = AP_JOURNAL_ERASE;
  }
  const uint32_t base = (uint32_t)m->target_bank * banksize(s);
  if (m->phase == AP_JOURNAL_ERASE) {
    TRY(erase_sector(s, true, base + m->erase_offset));
    m->erase_offset += 4096;
    if (m->erase_offset == banksize(s)) {
      m->scan = m->source_next;
      m->phase = m->source_bank < 0 ? AP_JOURNAL_HEADER : AP_JOURNAL_SCAN;
    }
    return ESP_OK;
  }
  if (m->phase == AP_JOURNAL_SCAN) {
    if (!m->scan) { m->phase = AP_JOURNAL_COPY; return ESP_OK; }
    uint8_t e[ACK_BYTES];
    uint32_t index = m->scan - 1;
    TRY(rd(s, true, (uint32_t)m->source_bank * banksize(s) +
                   BANK_HEADER + index * ACK_BYTES, e, sizeof(e)));
    if (ackvalid(e)) {
      uint32_t slot = u32(e + 72), op = u32(e + 76);
      TRY(entry_semantics(s, e));
      if (root_entry(e)) {
        if (!m->root_seen) bit_set(m->keep, index);
        m->root_seen = true;
      } else {
        bool latest = !bit_get(m->seen_slots, slot);
        bit_set(m->seen_slots, slot);
        if (latest || (op == OP_ACK && m->ack_count < AP_STORE_MAX_RECORDS))
          bit_set(m->keep, index);
        if (op == OP_ACK) m->ack_count++;
      }
    }
    m->scan--;
    return ESP_OK;
  }
  if (m->phase == AP_JOURNAL_COPY) {
    if (m->copy == m->source_next) { m->phase = AP_JOURNAL_HEADER; return ESP_OK; }
    if (bit_get(m->keep, m->copy)) {
      uint8_t e[ACK_BYTES];
      if (m->copied >= AP_STORE_JOURNAL_ENTRIES - 1u) return ESP_ERR_NO_MEM;
      TRY(rd(s, true, (uint32_t)m->source_bank * banksize(s) +
                     BANK_HEADER + m->copy * ACK_BYTES, e, sizeof(e)));
      /* Source is immutable while the snapshot remains current. */
      if (!ackvalid(e)) return ESP_ERR_INVALID_CRC;
      esp_err_t err = write_ack(s, m->target_bank, m->copied, e);
      if (err != ESP_OK) {
        journal_cancel(s); /* Restart by erasing; never reprogram partial bytes. */
        return err;
      }
      m->copied++;
    }
    m->copy++;
    return ESP_OK;
  }
  uint8_t h[BANK_HEADER], rb[BANK_HEADER];
  make_bank_header(h, m->source_generation + 1);
  if (m->phase == AP_JOURNAL_HEADER) {
    esp_err_t err = wr(s, true, base, h, 252);
    if (err != ESP_OK) { journal_cancel(s); return err; }
    m->phase = AP_JOURNAL_COMMIT;
    return ESP_OK;
  }
  if (m->phase != AP_JOURNAL_COMMIT) return ESP_ERR_INVALID_STATE;
  /* Mutex is held across commit, verification and switch. A failed commit or
   * readback is ambiguous: reboot scan must choose the authoritative bank before
   * any more writes can occur. Never append to the old bank in that state. */
  esp_err_t err = wr(s, true, base + 252, h + 252, 4);
  if (err == ESP_OK) err = rd(s, true, base, rb, sizeof(rb));
  if (err == ESP_OK && memcmp(h, rb, sizeof(h))) err = ESP_ERR_INVALID_CRC;
  if (err != ESP_OK) { s->ready = false; return err; }
  /* O(entries + slots) RAM remap; no extra Flash scan while holding the lock. */
  uint16_t rank[AP_STORE_JOURNAL_ENTRIES]; uint16_t next = 0;
  for (uint32_t i = 0; i < m->source_next; i++)
    rank[i] = bit_get(m->keep, i) ? next++ : UINT16_MAX;
  for (unsigned i = 0; i < s->slot_count; i++)
    if (s->slot_entry[i] != UINT16_MAX) s->slot_entry[i] = rank[s->slot_entry[i]];
  s->journal_bank = m->target_bank;
  s->journal_generation = m->source_generation + 1;
  s->journal_next = m->copied;
  journal_cancel(s);
  return ESP_OK;
}
static esp_err_t journal_slot(ap_store_core_t *s, unsigned slot, uint32_t *op,
                              uint8_t state[128]) {
  *op = 0;
  if (s->journal_bank < 0)
    return ESP_OK;
  for (uint32_t i = s->journal_next; i > 0; i--) {
    uint8_t e[128];
    TRY(rd(s, true,
           (uint32_t)s->journal_bank * banksize(s) + BANK_HEADER +
               (i - 1) * ACK_BYTES,
           e, sizeof(e)));
    if (ackvalid(e) && u32(e + 72) == slot) {
      *op = u32(e + 76);
      memcpy(state, e, 128);
      return ESP_OK;
    }
  }
  return ESP_OK;
}
static esp_err_t journal_append(ap_store_core_t *s, unsigned slot, uint32_t op,
                                const char *id, uint32_t len, const char *sha) {
  TRY(journal_room(s));
  journal_cancel(s); /* Foreground append invalidates the uncommitted copy. */
  uint8_t e[128];
  memset(e, 255, sizeof(e));
  p32(e, ACK_MAGIC);
  memcpy(e + 4, id, 32);
  if (sha)
    fromhex(sha, 32, e + 36);
  p32(e + 68, len);
  p32(e + 72, slot);
  p32(e + 76, op);
  p32(e + 120, crc(e, 120));
  p32(e + 124, ACK_COMMIT);
  esp_err_t err = write_ack(s, s->journal_bank, s->journal_next, e);
  if (err == ESP_OK) { cache_entry(s, e, s->journal_next); s->mutation++; }
  s->journal_next++;
  return err;
}
static esp_err_t recognized_first_bank(ap_store_core_t *s) {
  uint8_t expected[256], buf[256];
  memset(expected, 255, sizeof(expected));
  p32(expected, BANK_MAGIC);
  p32(expected + 4, 1);
  p32(expected + 8, 2);
  p32(expected + 248, crc(expected, 248));
  p32(expected + 252, BANK_COMMIT);
  for (uint32_t o = 0; o < s->io.meta_bytes; o += 256) {
    TRY(rd(s, true, o, buf, sizeof(buf)));
    for (unsigned j = 0; j < 256; j++) {
      uint8_t want = o == 0 ? expected[j] : 255;
      if ((buf[j] & want) != want)
        return ESP_ERR_INVALID_CRC;
    }
  }
  return ESP_OK;
}
static esp_err_t init_impl(ap_store_core_t *s, const ap_store_io_t *io) {
  if (!s || !io || !io->read || !io->write || !io->erase ||
      io->slot_bytes != 49152 ||
      io->voice_bytes % io->slot_bytes || io->meta_bytes != 65536)
    return ESP_ERR_INVALID_ARG;
  memset(s, 0, sizeof(*s));
  s->io = *io;
  s->writer_slot = -1;
  s->reclaim_slot = -1;
  s->journal_bank = -1;
  s->cleanup.executing_slot = -1;
  memset(s->slot_entry, 255, sizeof(s->slot_entry));
  s->slot_count = io->voice_bytes / io->slot_bytes;
  if (s->slot_count > 80 || s->slot_count == 0)
    return ESP_ERR_INVALID_SIZE;
  bool any_meta = false;
  for (int bank = 0; bank < 2; bank++) {
    uint8_t h[256];
    TRY(rd(s, true, (uint32_t)bank * banksize(s), h, sizeof(h)));
    bool valid = u32(h) == BANK_MAGIC && u32(h + 8) == 2 &&
                 u32(h + 252) == BANK_COMMIT &&
                 u32(h + 248) == crc(h, 248);
    if (u32(h) == 0x314a5041u ||
        (u32(h) == BANK_MAGIC && u32(h + 8) != 2 && u32(h + 252) == BANK_COMMIT))
      return ESP_ERR_NOT_SUPPORTED;
    if (!blank(h, sizeof(h)))
      any_meta = true;
    if (valid && (s->journal_bank < 0 || u32(h + 4) > s->journal_generation)) {
      s->journal_bank = bank;
      s->journal_generation = u32(h + 4);
    }
  }
  /* A torn first bank creation is safe to reinitialize only when recognized;
   * unknown metadata is not silently formatted. */
  if (s->journal_bank < 0) {
    TRY(recognized_first_bank(s));
    if (any_meta)
      s->journal_bank = -2;
  }
  if (s->journal_bank >= 0) {
    for (uint32_t i = 0; i < entries(s); i++) {
      uint8_t e[128];
      TRY(rd(s, true,
             (uint32_t)s->journal_bank * banksize(s) + BANK_HEADER + i * 128, e,
             sizeof(e)));
      if (!blank(e, sizeof(e)))
        s->journal_next = i + 1;
      if (ackvalid(e)) { TRY(entry_semantics(s, e)); cache_entry(s, e, i); }
    }
  }
  s->ready = true;
  for (unsigned i = 0; i < s->slot_count; i++) {
    uint8_t h[512];
    TRY(rd(s, false, slotbase(s, i), h, sizeof(h)));
    uint8_t clean_entry[128];
    const uint8_t *root = s->cleanup.receipt;
    if (s->cleanup.receipt_valid && u32(root + 76) == OP_CLEAN_ACCEPTED &&
        bit_get(root + 52, i) && !bit_get(root + 80, i)) {
      TRY(cached_slot_entry(s, i, clean_entry));
      if (!cleanup_target(clean_entry) || memcmp(clean_entry + 4, root + 4, 32))
        return ESP_ERR_INVALID_CRC;
      if (u32(clean_entry + 76) == OP_CLEAN_STARTED) { s->slots[i] = CLEANING; continue; }
      if (u32(clean_entry + 76) == OP_CLEAN_DONE) { s->slots[i] = CLEANED; continue; }
    }
    if (u32(h) == 0x31525041u ||
        (u32(h) == SLOT_MAGIC && u32(h + 4) != 2))
      return ESP_ERR_NOT_SUPPORTED;
    s->slots[i] = CORRUPT;
    uint32_t op;
    uint8_t slot_state[128];
    TRY(journal_slot(s, i, &op, slot_state));
    /* Latest slot journal state survives even a torn erase of the slot header.
     */
    if (op == OP_ACK) {
      ap_record_t current;
      if (decode(h, &current) == ESP_OK) {
        uint8_t hash[32];
        fromhex(current.sha256, 32, hash);
        if (!memcmp(current.record_id, slot_state + 4, 32) &&
            current.byte_length == u32(slot_state + 68) &&
            !memcmp(hash, slot_state + 36, 32)) {
          s->slots[i] = ACKED;
          continue;
        }
        /* Never apply an old slot ACK to a different complete record. */
        op = 0;
      } else {
        s->slots[i] = ACKED;
        continue;
      }
    }
    if (blank(h, sizeof(h))) {
      bool clean = true;
      for (uint32_t o = 512; o < io->slot_bytes; o += 512) {
        TRY(rd(s, false, slotbase(s, i) + o, h, sizeof(h)));
        if (!blank(h, sizeof(h))) {
          clean = false;
          break;
        }
      }
      s->slots[i] = clean ? FREE : (op == OP_BEGIN ? DIRTY : CORRUPT);
      continue;
    }
    if (op == OP_BEGIN && u32(h + 508) != SLOT_COMMIT) {
      s->slots[i] = DIRTY;
      continue;
    }
    ap_record_t r;
    char hash[65];
    if (decode(h, &r) != ESP_OK)
      continue;
    esp_err_t e = digest(s, i, r.byte_length, hash);
    if (e != ESP_OK) {
      if (e != ESP_ERR_INVALID_SIZE)
        return e;
      continue;
    }
    if (strcmp(hash, r.sha256))
      continue;
    e = validate_packets(s, i, &r);
    if (e != ESP_OK) {
      if (e != ESP_ERR_INVALID_SIZE)
        return e;
      continue;
    }
    s->slots[i] = LIVE;
  }
  return ESP_OK;
}
esp_err_t ap_store_core_init(ap_store_core_t *s, const ap_store_io_t *io) {
  if (!s) return ESP_ERR_INVALID_ARG;
  s->ready = false;
  esp_err_t e = init_impl(s, io);
  if (e != ESP_OK) s->ready = false;
  return e;
}
esp_err_t ap_store_core_prepare(ap_store_core_t *s) {
  if (!s || !s->ready || s->writer_slot >= 0 || s->inspection.active || s->cleanup.preparing)
    return ESP_ERR_INVALID_STATE;
  TRY(journal_room(s));
  for (unsigned i = 0; i < s->slot_count; ++i)
    if (s->slots[i] == FREE) return ESP_OK;
  return ESP_ERR_NO_MEM;
}
esp_err_t ap_store_core_prepare_sync(ap_store_core_t *s) {
  if (!s || !s->ready || s->writer_slot >= 0 || s->inspection.active || s->cleanup.preparing)
    return ESP_ERR_INVALID_STATE;
  TRY(journal_room(s));
  const size_t required = ap_store_core_count(s) + 1u;
  return entries(s) - s->journal_next >= required ? ESP_OK : ESP_ERR_NO_MEM;
}
esp_err_t ap_store_core_begin(ap_store_core_t *s, const ap_record_t *r) {
  if (!s || !s->ready || s->writer_slot >= 0 || s->inspection.active || s->cleanup.preparing)
    return ESP_ERR_INVALID_STATE;
  if (!valid_metadata(r))
    return ESP_ERR_INVALID_ARG;
  esp_err_t e = find(s, r->record_id, NULL, NULL);
  if (e == ESP_OK)
    return ESP_ERR_INVALID_STATE;
  if (e != ESP_ERR_NOT_FOUND)
    return e;
  e = journal_find(s, r->record_id, NULL);
  if (e == ESP_OK)
    return ESP_ERR_INVALID_STATE;
  if (e != ESP_ERR_NOT_FOUND)
    return e;
  for (unsigned i = 0; i < s->slot_count; i++)
    if (s->slots[i] == FREE) {
      TRY(journal_append(s, i, OP_BEGIN, r->record_id, 0, NULL));
      uint8_t intent[8];
      p32(intent, SLOT_MAGIC);
      p32(intent + 4, 2);
      s->slots[i] = DIRTY;
      TRY(wr(s, false, slotbase(s, i), intent, sizeof(intent)));
      s->writer_slot = (int)i;
      s->writer_bytes = 0;
      s->pending = *r;
      return ESP_OK;
    }
  return ESP_ERR_NO_MEM;
}
esp_err_t ap_store_core_capture_started(ap_store_core_t *s,
                                        uint64_t monotonic_ms) {
  if (!s || !s->ready || s->writer_slot < 0)
    return ESP_ERR_INVALID_STATE;
  if (monotonic_ms < s->pending.monotonic_ms ||
      monotonic_ms > 9007199254740991ULL)
    return ESP_ERR_INVALID_ARG;
  uint64_t delta = monotonic_ms - s->pending.monotonic_ms;
  if (s->pending.time_quality != AP_TIME_UNKNOWN) {
    if (delta > (uint64_t)(9007199254740991LL - s->pending.utc_ms))
      return ESP_ERR_INVALID_ARG;
    s->pending.utc_ms += (int64_t)delta;
  }
  s->pending.monotonic_ms = monotonic_ms;
  return ESP_OK;
}
esp_err_t ap_store_core_append(ap_store_core_t *s, const void *data, size_t n) {
  if (!s || !s->ready || s->writer_slot < 0)
    return ESP_ERR_INVALID_STATE;
  if (!data || !n || n > s->io.slot_bytes - 512 - s->writer_bytes)
    return ESP_ERR_INVALID_SIZE;
  esp_err_t e = wr(
      s, false, slotbase(s, (unsigned)s->writer_slot) + 512 + s->writer_bytes,
      data, n);
  if (e != ESP_OK) {
    s->writer_slot = -1;
    s->writer_bytes = 0;
    return e;
  }
  s->writer_bytes += (uint32_t)n;
  return ESP_OK;
}
esp_err_t ap_store_core_commit(ap_store_core_t *s, uint32_t valid,
                               uint32_t packets, uint32_t skip,
                               ap_record_t *out) {
  if (!s || !s->ready || s->writer_slot < 0)
    return ESP_ERR_INVALID_STATE;
  if (valid < 16000 || valid > 480000 || skip > 5760 || !packets || packets > 507)
    return ESP_ERR_INVALID_ARG;
  unsigned slot = (unsigned)s->writer_slot;
  ap_record_t *r = &s->pending;
  r->valid_samples = valid;
  r->packet_count = packets;
  r->pre_skip = skip;
  r->byte_length = s->writer_bytes;
  if (!valid_metadata(r) || r->start_cue_sample + r->start_cue_samples > valid ||
      r->warn_cue_sample + r->warn_cue_samples > valid)
    return ESP_ERR_INVALID_ARG;
  TRY(validate_packets(s, slot, r));
  TRY(digest(s, slot, r->byte_length, r->sha256));
  uint8_t h[512], rb[512];
  encode(r, h);
  esp_err_t e = wr(s, false, slotbase(s, slot) + 8, h + 8, 500);
  if (e == ESP_OK)
    e = wr(s, false, slotbase(s, slot) + 508, h + 508, 4);
  if (e == ESP_OK)
    e = rd(s, false, slotbase(s, slot), rb, sizeof(rb));
  if (e == ESP_OK && memcmp(h, rb, sizeof(h)))
    e = ESP_ERR_INVALID_CRC;
  s->writer_slot = -1;
  s->writer_bytes = 0;
  if (e !=
      ESP_OK) { /* Ambiguous commit outcome: never erase without reboot scan. */
    s->slots[slot] = CORRUPT;
    return e;
  }
  s->slots[slot] = LIVE;
  if (out)
    *out = *r;
  return ESP_OK;
}
esp_err_t ap_store_core_abort(ap_store_core_t *s) {
  if (!s || !s->ready)
    return ESP_ERR_INVALID_STATE;
  s->writer_slot = -1;
  s->writer_bytes = 0;
  return ESP_OK;
}
esp_err_t ap_store_core_get(ap_store_core_t *s, const char *id,
                            ap_record_t *r) {
  if (!r)
    return ESP_ERR_INVALID_ARG;
  return find(s, id, NULL, r);
}
esp_err_t ap_store_core_get_at(ap_store_core_t *s, size_t index,
                               ap_record_t *r) {
  if (!s || !s->ready || !r)
    return ESP_ERR_INVALID_ARG;
  for (unsigned i = 0; i < s->slot_count; i++)
    if (s->slots[i] == LIVE) {
      if (index == 0)
        return readrecord(s, i, r);
      index--;
    }
  return ESP_ERR_NOT_FOUND;
}
esp_err_t ap_store_core_list(ap_store_core_t *s, ap_record_t *out, size_t cap,
                             size_t *count) {
  if (!s || !s->ready || !count || (!out && cap))
    return ESP_ERR_INVALID_ARG;
  size_t n = 0;
  for (unsigned i = 0; i < s->slot_count; i++)
    if (s->slots[i] == LIVE) {
      if (n < cap)
        TRY(readrecord(s, i, &out[n]));
      n++;
    }
  *count = n;
  return n > cap ? ESP_ERR_INVALID_SIZE : ESP_OK;
}
esp_err_t ap_store_core_read(ap_store_core_t *s, const char *id, size_t offset,
                             void *out, size_t n, size_t *read_count) {
  if (!out || !n || !read_count)
    return ESP_ERR_INVALID_ARG;
  *read_count = 0;
  unsigned slot;
  ap_record_t r;
  TRY(find(s, id, &slot, &r));
  if (offset > r.byte_length || n > r.byte_length - offset)
    return ESP_ERR_INVALID_SIZE;
  TRY(rd(s, false, slotbase(s, slot) + 512 + (uint32_t)offset, out, n));
  *read_count = n;
  return ESP_OK;
}
esp_err_t ap_store_core_ack(ap_store_core_t *s, const char *id, uint32_t length,
                            const char *sha) {
  if (!s || !s->ready || s->writer_slot >= 0 || s->inspection.active || s->cleanup.preparing)
    return ESP_ERR_INVALID_STATE;
  if (!hexok(id, 32) || !hexok(sha, 64) || !length)
    return ESP_ERR_INVALID_ARG;
  uint8_t entry[128], sum[32];
  fromhex(sha, 32, sum);
  esp_err_t e = journal_find(s, id, entry);
  if (e == ESP_OK) {
    if (u32(entry + 68) != length || memcmp(entry + 36, sum, 32))
      return ESP_ERR_INVALID_CRC;
    unsigned slot;
    ap_record_t r;
    esp_err_t found = find(s, id, &slot, &r);
    if (found == ESP_OK)
      s->slots[slot] = ACKED;
    else if (found != ESP_ERR_NOT_FOUND)
      return found;
    return ESP_OK;
  }
  if (e != ESP_ERR_NOT_FOUND)
    return e;
  unsigned slot;
  ap_record_t r;
  TRY(find(s, id, &slot, &r));
  if (r.byte_length != length || strcmp(r.sha256, sha))
    return ESP_ERR_INVALID_CRC;
  TRY(journal_append(s, slot, OP_ACK, id, length, sha));
  s->slots[slot] = ACKED;
  return ESP_OK;
}
esp_err_t ap_store_core_set_audio_info(ap_store_core_t *s,
                                         const ap_record_audio_info_t *info) {
  if (!s || !s->ready || s->writer_slot < 0 || !info)
    return ESP_ERR_INVALID_STATE;
  ap_record_t candidate = s->pending;
  candidate.pcm_peak = info->pcm_peak;
  candidate.start_cue_sample = info->start_cue_sample;
  candidate.start_cue_samples = info->start_cue_samples;
  candidate.warn_cue_sample = info->warn_cue_sample;
  candidate.warn_cue_samples = info->warn_cue_samples;
  candidate.processing_flags = info->processing_flags;
  if (!valid_metadata(&candidate)) return ESP_ERR_INVALID_ARG;
  s->pending = candidate;
  return ESP_OK;
}
/* Cleanup extends APJ2 entries, not the partition layout. Per-slot latest state
 * + newest 80 ACK tombstones + one current plan root retain at most 161 items.
 * A plan root commits only after every immutable target binding is durable. */
static esp_err_t clean_append(ap_store_core_t *s, uint8_t e[128]) {
  TRY(journal_room(s));
  journal_cancel(s);
  p32(e, ACK_MAGIC); p32(e + 120, crc(e, 120)); p32(e + 124, ACK_COMMIT);
  esp_err_t err = write_ack(s, s->journal_bank, s->journal_next, e);
  if (err == ESP_OK) { cache_entry(s, e, s->journal_next); s->mutation++; }
  s->journal_next++;
  /* A complete write followed by an error is indistinguishable from failure.
   * Do not append another competing root until reboot has replayed the log. */
  if (err != ESP_OK) s->ready = false;
  return err;
}
static bool cleanup_active(const ap_store_core_t *s) {
  return s->cleanup.receipt_valid &&
         u32(s->cleanup.receipt + 76) == OP_CLEAN_ACCEPTED;
}
static void cleanup_result(const uint8_t e[128], ap_store_cleanup_result_t *out) {
  memset(out, 0, sizeof(*out));
  memcpy(out->op_id, e + 4, 32); tohex(e + 36, 16, out->inspection_id);
  uint32_t op = u32(e + 76);
  out->state = op == OP_CLEAN_COMPLETE ? AP_STORE_CLEAN_COMPLETE :
               op == OP_CLEAN_FAILED ? AP_STORE_CLEAN_FAILED : AP_STORE_CLEAN_ACCEPTED;
  out->error = (ap_store_cleanup_error_t)e[90];
  out->cleared_count = (uint8_t)u32(e + 68);
  out->target_count = (uint8_t)bits_count(e + 52);
}
static void fingerprint_begin(ap_store_core_t *s, unsigned slot, ap_sha256_t *hash) {
  static const char domain[] = "ap-store-corrupt-slot-v2";
  uint8_t encoded_slot[4]; p32(encoded_slot, slot);
  ap_sha256_init(hash); ap_sha256_update(hash, domain, sizeof(domain));
  ap_sha256_update(hash, encoded_slot, sizeof(encoded_slot));
  ap_sha256_update(hash, s->slot_generation[slot], 16);
}
/* Exactly one <=4 KiB chunk, no writes; include the entire original slot, not
 * merely its header. A changed payload or incarnation invalidates the ticket. */
static esp_err_t fingerprint_step(ap_store_core_t *s, unsigned slot,
    uint32_t *offset, ap_sha256_t *hash) {
  uint8_t buf[512]; uint32_t end = *offset + 4096;
  if (end > s->io.slot_bytes) end = s->io.slot_bytes;
  for (uint32_t o = *offset; o < end; o += sizeof(buf)) {
    TRY(rd(s, false, slotbase(s, slot) + o, buf, sizeof(buf)));
    if (!o && (u32(buf) == 0x31525041u ||
        (u32(buf) == SLOT_MAGIC && u32(buf + 4) != 2)))
      return ESP_ERR_NOT_SUPPORTED;
    ap_sha256_update(hash, buf, sizeof(buf));
  }
  *offset = end;
  return ESP_OK;
}
static unsigned next_target(const uint8_t *bits, unsigned start, unsigned count) {
  while (start < count && !bit_get(bits, start)) start++;
  return start;
}
static void inspection_finish(ap_store_core_t *s) {
  static const char domain[] = "ap-store-inspection-v2";
  ap_sha256_t hash; uint8_t sum[32], zero[32] = {0};
  ap_sha256_init(&hash); ap_sha256_update(&hash, domain, sizeof(domain));
  /* Each newly accepted operation expires older inspection IDs even if it
   * fails before touching voice. Bounded receipt eviction cannot revive it. */
  ap_sha256_update(&hash, s->cleanup.receipt_valid ? s->cleanup.receipt + 4 : zero, 32);
  ap_sha256_update(&hash, s->inspection.bitmap, 10);
  for (unsigned i = 0; i < s->slot_count; i++)
    if (bit_get(s->inspection.bitmap, i))
      ap_sha256_update(&hash, s->inspection.fingerprint[i], 32);
  ap_sha256_final(&hash, sum); tohex(sum, 16, s->inspection.id);
  s->inspection.active = false; s->inspection.valid = true;
}
esp_err_t ap_store_core_inspection_begin(ap_store_core_t *s) {
  if (!s || !s->ready || s->writer_slot >= 0) return ESP_ERR_INVALID_STATE;
  if (s->inspection.active || s->cleanup.preparing) return AP_STORE_ERR_BUSY;
  memset(&s->inspection, 0, sizeof(s->inspection));
  s->inspection.active = true; s->inspection.mutation = s->mutation;
  for (unsigned i = 0; i < s->slot_count; i++)
    if (s->slots[i] == CORRUPT) bit_set(s->inspection.bitmap, i);
  return ESP_OK;
}
esp_err_t ap_store_core_inspection_step(ap_store_core_t *s, bool *complete) {
  if (complete) *complete = false;
  if (!s || !s->ready || !complete || !s->inspection.active)
    return ESP_ERR_INVALID_STATE;
  ap_store_inspection_work_t *w = &s->inspection;
  if (w->mutation != s->mutation) {
    w->active = false; return AP_STORE_ERR_INSPECTION_CHANGED;
  }
  w->slot = next_target(w->bitmap, w->slot, s->slot_count);
  if (w->slot == s->slot_count) { inspection_finish(s); *complete = true; return ESP_OK; }
  if (s->slots[w->slot] != CORRUPT) { w->active = false; return AP_STORE_ERR_INSPECTION_CHANGED; }
  if (!w->offset) fingerprint_begin(s, w->slot, &w->hash);
  esp_err_t err = fingerprint_step(s, w->slot, &w->offset, &w->hash);
  if (err != ESP_OK) { w->active = false; return err; }
  if (w->offset == s->io.slot_bytes) {
    ap_sha256_final(&w->hash, w->fingerprint[w->slot]); w->offset = 0; w->slot++;
  }
  return ESP_OK;
}
esp_err_t ap_store_core_inspection_get(ap_store_core_t *s, ap_store_inspection_t *out) {
  if (!s || !s->ready || !out) return ESP_ERR_INVALID_ARG;
  if (!s->inspection.valid || s->inspection.active || s->cleanup.preparing)
    return AP_STORE_ERR_BUSY;
  memset(out, 0, sizeof(*out)); memcpy(out->inspection_id, s->inspection.id, 33);
  for (unsigned i = 0; i < s->slot_count; i++)
    if (bit_get(s->inspection.bitmap, i)) out->targets[out->count++] = (uint8_t)i;
  return ESP_OK;
}
esp_err_t ap_store_core_inspection_cancel(ap_store_core_t *s) {
  if (!s) return ESP_ERR_INVALID_ARG;
  if (s->inspection.active) { s->inspection.active = false; s->inspection.valid = false; }
  return ESP_OK;
}
esp_err_t ap_store_core_cleanup_prepare(ap_store_core_t *s, const char *op_id,
    const char *inspection_id, const uint8_t *targets, size_t count, bool *pending,
    ap_store_cleanup_result_t *out) {
  if (pending) *pending = false;
  if (out) memset(out, 0, sizeof(*out));
  if (!s || !s->ready || !pending || !out || !hexok(op_id, 32) ||
      !hexok(inspection_id, 32) || !targets || !count || count > s->slot_count)
    return ESP_ERR_INVALID_ARG;
  uint8_t bits[10] = {0}, id[16]; fromhex(inspection_id, 16, id);
  for (size_t i = 0; i < count; i++) {
    if (targets[i] >= s->slot_count || (i && targets[i - 1] >= targets[i]))
      return ESP_ERR_INVALID_ARG;
    bit_set(bits, targets[i]);
  }
  /* Receipt lookup precedes snapshot/writer gates: completed cleanup is still
   * queryable after slot reuse or new inspection, with no extra mutation. */
  if (s->cleanup.receipt_valid && !memcmp(s->cleanup.receipt + 4, op_id, 32)) {
    if (memcmp(s->cleanup.receipt + 36, id, 16) || memcmp(s->cleanup.receipt + 52, bits, 10))
      return AP_STORE_ERR_REQUEST_CONFLICT;
    cleanup_result(s->cleanup.receipt, out); return ESP_OK;
  }
  if (s->writer_slot >= 0 || s->inspection.active || s->cleanup.preparing || cleanup_active(s))
    return AP_STORE_ERR_BUSY;
  if (!s->inspection.valid || strcmp(s->inspection.id, inspection_id))
    return AP_STORE_ERR_INSPECTION_CHANGED;
  for (size_t i = 0; i < count; i++)
    if (!bit_get(s->inspection.bitmap, targets[i]) || s->slots[targets[i]] != CORRUPT)
      return AP_STORE_ERR_INSPECTION_CHANGED;
  TRY(journal_room(s));
  if (entries(s) - s->journal_next < count + 1) return ESP_ERR_NO_MEM;
  uint8_t *e = s->cleanup.candidate; memset(e, 255, 128);
  memcpy(e + 4, op_id, 32); memcpy(e + 36, id, 16); memcpy(e + 52, bits, 10);
  p32(e + 68, 0); p32(e + 72, ROOT_SLOT); p32(e + 76, OP_CLEAN_ACCEPTED);
  memset(e + 80, 0, 10); e[90] = AP_STORE_CLEAN_ERROR_NONE;
  s->cleanup.preparing = true; s->cleanup.phase = 1;
  s->cleanup.slot = 0; s->cleanup.offset = 0; *pending = true;
  return ESP_OK;
}
esp_err_t ap_store_core_cleanup_prepare_step(ap_store_core_t *s, bool *pending,
    ap_store_cleanup_result_t *out) {
  if (pending) *pending = false;
  if (!s || !s->ready || !pending || !out || !s->cleanup.preparing)
    return ESP_ERR_INVALID_STATE;
  ap_store_cleanup_work_t *w = &s->cleanup;
  w->slot = next_target(w->candidate + 52, w->slot, s->slot_count);
  if (w->phase == 1) {
    if (w->slot == s->slot_count) { w->phase = 2; w->slot = 0; *pending = true; return ESP_OK; }
    if (s->slots[w->slot] != CORRUPT) { w->preparing = false; return AP_STORE_ERR_INSPECTION_CHANGED; }
    if (!w->offset) fingerprint_begin(s, w->slot, &w->hash);
    esp_err_t err = fingerprint_step(s, w->slot, &w->offset, &w->hash);
    if (err != ESP_OK) { w->preparing = false; return err; }
    if (w->offset == s->io.slot_bytes) {
      uint8_t sum[32]; ap_sha256_final(&w->hash, sum);
      if (memcmp(sum, s->inspection.fingerprint[w->slot], 32)) {
        w->preparing = false; return AP_STORE_ERR_INSPECTION_CHANGED;
      }
      w->slot++; w->offset = 0;
    }
    *pending = true; return ESP_OK;
  }
  if (w->slot < s->slot_count) {
    uint8_t e[128]; memset(e, 255, 128); memcpy(e + 4, w->candidate + 4, 32);
    memcpy(e + 36, s->inspection.fingerprint[w->slot], 32); p32(e + 68, 0);
    p32(e + 72, w->slot); p32(e + 76, OP_CLEAN_TARGET);
    memcpy(e + 80, s->slot_generation[w->slot], 16);
    esp_err_t err = clean_append(s, e);
    if (err != ESP_OK) { w->preparing = false; return err; }
    w->slot++; *pending = true; return ESP_OK;
  }
  esp_err_t err = clean_append(s, w->candidate); w->preparing = false;
  if (err != ESP_OK) return err;
  s->inspection.valid = false; w->executing_slot = -1;
  cleanup_result(w->receipt, out); return ESP_OK;
}
esp_err_t ap_store_core_cleanup_prepare_cancel(ap_store_core_t *s) {
  if (!s) return ESP_ERR_INVALID_ARG;
  if (s->cleanup.preparing) {
    s->cleanup.preparing = false; s->cleanup.phase = s->cleanup.offset = 0;
  }
  return ESP_OK;
}
static esp_err_t clean_fail(ap_store_core_t *s, ap_store_cleanup_error_t error) {
  uint8_t e[128]; memcpy(e, s->cleanup.receipt, 128);
  p32(e + 76, OP_CLEAN_FAILED); e[90] = (uint8_t)error;
  TRY(clean_append(s, e)); s->cleanup.executing_slot = -1;
  s->inspection.valid = false; return ESP_OK;
}
static esp_err_t cleanup_step(ap_store_core_t *s) {
  ap_store_cleanup_work_t *w = &s->cleanup;
  if (w->executing_slot < 0) {
    unsigned slot = 0;
    while (slot < s->slot_count && (!bit_get(w->receipt + 52, slot) || bit_get(w->receipt + 80, slot))) slot++;
    if (slot == s->slot_count) return ESP_ERR_INVALID_CRC;
    esp_err_t err = cached_slot_entry(s, slot, w->executing_entry);
    if (err != ESP_OK) {
      /* A rebooted START/DONE may already have erased bytes. Do not replace
       * its resumable authority with a terminal failure on a lookup I/O error. */
      if (s->slots[slot] == CLEANING || s->slots[slot] == CLEANED) {
        s->ready = false; return err;
      }
      return clean_fail(s, AP_STORE_CLEAN_ERROR_STORAGE_FAILURE);
    }
    if (!cleanup_target(w->executing_entry) || memcmp(w->executing_entry + 4, w->receipt + 4, 32))
      return clean_fail(s, AP_STORE_CLEAN_ERROR_INSPECTION_CHANGED);
    uint32_t op = u32(w->executing_entry + 76);
    w->executing_slot = (int)slot; w->offset = w->erase_offset = 0;
    w->executing_phase = op == OP_CLEAN_DONE ? 4 : op == OP_CLEAN_STARTED ? 2 : 0;
    return ESP_OK; /* Entry lookup is its own step, never 128B +4KiB under one lock. */
  }
  unsigned slot = (unsigned)w->executing_slot;
  if (w->executing_phase == 0) {
    if (s->slots[slot] != CORRUPT || memcmp(s->slot_generation[slot], w->executing_entry + 80, 16))
      return clean_fail(s, AP_STORE_CLEAN_ERROR_INSPECTION_CHANGED);
    if (!w->offset) fingerprint_begin(s, slot, &w->hash);
    esp_err_t err = fingerprint_step(s, slot, &w->offset, &w->hash);
    if (err != ESP_OK) return clean_fail(s, err == ESP_ERR_NOT_SUPPORTED ?
        AP_STORE_CLEAN_ERROR_INSPECTION_CHANGED : AP_STORE_CLEAN_ERROR_STORAGE_FAILURE);
    if (w->offset == s->io.slot_bytes) {
      uint8_t sum[32]; ap_sha256_final(&w->hash, sum);
      if (memcmp(sum, w->executing_entry + 36, 32)) return clean_fail(s, AP_STORE_CLEAN_ERROR_INSPECTION_CHANGED);
      w->executing_phase = 1;
    }
    return ESP_OK;
  }
  if (w->executing_phase == 1) {
    p32(w->executing_entry + 76, OP_CLEAN_STARTED);
    TRY(clean_append(s, w->executing_entry)); s->slots[slot] = CLEANING;
    w->executing_phase = 2; return ESP_OK;
  }
  if (w->executing_phase == 2) {
    esp_err_t err = erase_sector(s, false, slotbase(s, slot) + w->erase_offset);
    if (err != ESP_OK) { s->ready = false; return err; }
    w->erase_offset += 4096;
    if (w->erase_offset == s->io.slot_bytes) w->executing_phase = 3;
    return ESP_OK;
  }
  if (w->executing_phase == 3) {
    p32(w->executing_entry + 76, OP_CLEAN_DONE);
    TRY(clean_append(s, w->executing_entry)); s->slots[slot] = CLEANED;
    w->executing_phase = 4; return ESP_OK;
  }
  uint8_t root[128]; memcpy(root, w->receipt, 128); bit_set(root + 80, slot);
  p32(root + 68, bits_count(root + 80));
  if (!memcmp(root + 52, root + 80, 10)) p32(root + 76, OP_CLEAN_COMPLETE);
  TRY(clean_append(s, root));
  /* Progress receipt must commit before FREE permits recording reuse. */
  s->slots[slot] = FREE; w->executing_slot = -1; s->inspection.valid = false;
  return ESP_OK;
}
esp_err_t ap_store_core_maintenance_step(ap_store_core_t *s, bool *did_work) {
  if (did_work) *did_work = false;
  if (!s || !s->ready || s->writer_slot >= 0 || s->inspection.active || s->cleanup.preparing)
    return ESP_ERR_INVALID_STATE;
  if (journal_due(s)) {
    esp_err_t err = journal_step(s);
    if (err == ESP_OK && did_work) *did_work = true;
    return err;
  }
  if (cleanup_active(s)) {
    esp_err_t err = cleanup_step(s);
    if (err == ESP_OK && did_work) *did_work = true;
    return err;
  }
  if (s->reclaim_slot < 0) {
    for (unsigned i = 0; i < s->slot_count; ++i)
      if (s->slots[i] == ACKED || s->slots[i] == DIRTY) {
        s->reclaim_slot = (int)i;
        s->reclaim_offset = 0;
        break;
      }
  }
  if (s->reclaim_slot < 0) return ESP_OK;
  unsigned slot = (unsigned)s->reclaim_slot;
  if (s->slots[slot] != ACKED && s->slots[slot] != DIRTY)
    return ESP_ERR_INVALID_STATE;
  TRY(erase_sector(s, false, slotbase(s, slot) + s->reclaim_offset));
  s->reclaim_offset += 4096;
  if (did_work) *did_work = true;
  if (s->reclaim_offset == s->io.slot_bytes) {
    s->slots[slot] = FREE;
    s->reclaim_slot = -1;
    s->reclaim_offset = 0;
  }
  return ESP_OK;
}
esp_err_t ap_store_core_reclaim(ap_store_core_t *s) {
  return ap_store_core_maintenance_step(s, NULL);
}
size_t ap_store_core_free_count(const ap_store_core_t *s) {
  if(!s||!s->ready)return SIZE_MAX;
  size_t count=0;
  for(uint32_t i=0;i<s->slot_count;i++)if(s->slots[i]==FREE)count++;
  return count;
}
size_t ap_store_core_count(const ap_store_core_t *s) {
  size_t n = 0;
  if (s && s->ready)
    for (unsigned i = 0; i < s->slot_count; i++)
      if (s->slots[i] == LIVE)
        n++;
  return n;
}

size_t ap_store_core_corrupt_count(const ap_store_core_t *s) {
  size_t n = 0;
  if (s && s->ready)
    for (unsigned i = 0; i < s->slot_count; ++i)
      if (s->slots[i] == CORRUPT)
        ++n;
  return n;
}
