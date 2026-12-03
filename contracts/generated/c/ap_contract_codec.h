/* Portable contract codec; generated copy. No IO, allocation or platform dependency. */
#pragma once
#include "ap_contracts.h"
#include <string.h>

static inline uint32_t ap_contract_u32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t ap_contract_u64(const uint8_t *p) {
  return (uint64_t)ap_contract_u32(p) | (uint64_t)ap_contract_u32(p + 4) << 32;
}
static inline void ap_contract_p32(uint8_t *p, uint32_t n) {
  for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(n >> (i * 8));
}
static inline void ap_contract_p64(uint8_t *p, uint64_t n) {
  ap_contract_p32(p, (uint32_t)n); ap_contract_p32(p + 4, (uint32_t)(n >> 32));
}
static inline uint32_t ap_contract_crc32(const uint8_t *p, size_t n) {
  uint32_t c = UINT32_MAX;
  while (n--) { c ^= *p++; for (unsigned i = 0; i < 8; i++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u))); }
  return ~c;
}
static inline bool ap_contract_hex(const char *p, size_t n) {
  if (!p) return false;
  for (size_t i = 0; i < n; i++) if (!((p[i] >= '0' && p[i] <= '9') || (p[i] >= 'a' && p[i] <= 'f'))) return false;
  return p[n] == '\0';
}
static inline uint8_t ap_contract_nibble(char c) { return (uint8_t)(c <= '9' ? c - '0' : c - 'a' + 10); }
static inline bool ap_contract_record_valid(const ap_contract_record_t *r) {
  if (!r || !ap_contract_hex(r->record_id, 32) || !ap_contract_hex(r->device_id, 12) ||
      !ap_contract_hex(r->boot_id, 16) || !ap_contract_hex(r->sha256, 64) ||
      r->time_quality != AP_CONTRACT_TIME_ACCURATE || r->sample_rate != 16000 || r->channels != 1 ||
      r->frame_samples != 960 || r->bitrate != 12000 || r->valid_samples < 16000 || r->valid_samples > 480000 ||
      r->pre_skip > 5760 || !r->packet_count || r->packet_count > 507 || !r->byte_length || r->byte_length > 48640 ||
      r->tz_offset_min < -840 || r->tz_offset_min > 840 || r->pcm_peak > 32768 || !r->anchor_seq ||
      (r->processing_flags & ~AP_CONTRACT_PROCESSING_FLAGS_MASK) ||
      r->processing_flags == (AP_CONTRACT_CUE_START_ATTENUATED | AP_CONTRACT_CUE_TIMING_UNCALIBRATED) ||
      r->monotonic_ms > AP_CONTRACT_JS_SAFE_MAX || r->utc_ms > AP_CONTRACT_JS_SAFE_MAX ||
      r->anchor_monotonic_ms > r->monotonic_ms || r->anchor_utc_ms > r->utc_ms ||
      r->utc_ms - r->anchor_utc_ms != r->monotonic_ms - r->anchor_monotonic_ms ||
      r->packet_count * 960 < r->valid_samples + r->pre_skip ||
      r->byte_length < r->packet_count * 3 || r->byte_length > r->packet_count * 1277) return false;
  if (r->start_cue_sample > r->valid_samples || r->start_cue_samples > r->valid_samples - r->start_cue_sample ||
      r->warn_cue_sample > r->valid_samples || r->warn_cue_samples > r->valid_samples - r->warn_cue_sample) return false;
  if (r->processing_flags == AP_CONTRACT_CUE_TIMING_UNCALIBRATED &&
      !r->start_cue_samples && !r->warn_cue_samples) return false;
  return true;
}

static inline bool ap_contract_apr2_encode(const ap_contract_record_t *r, uint8_t out[512]) {
  if (!out || !ap_contract_record_valid(r)) return false;
  memset(out, 255, 512);
  ap_contract_p32(out, AP_CONTRACT_RECORD_MAGIC); ap_contract_p32(out + 4, 2); ap_contract_p32(out + 8, 512);
  ap_contract_p32(out + 12, r->byte_length);
  memcpy(out + 16, r->record_id, 32); memcpy(out + 48, r->device_id, 12); memcpy(out + 60, r->boot_id, 16);
  ap_contract_p32(out + 76, r->sequence); ap_contract_p64(out + 80, r->monotonic_ms); ap_contract_p64(out + 88, r->utc_ms);
  ap_contract_p32(out + 96, r->time_quality); ap_contract_p32(out + 100, r->sample_rate);
  ap_contract_p32(out + 104, r->channels); ap_contract_p32(out + 108, r->frame_samples);
  ap_contract_p32(out + 112, r->valid_samples); ap_contract_p32(out + 116, r->pre_skip);
  ap_contract_p32(out + 120, r->bitrate); ap_contract_p32(out + 124, r->packet_count);
  for (unsigned i = 0; i < 32; i++) out[128 + i] = (uint8_t)((ap_contract_nibble(r->sha256[2*i]) << 4) | ap_contract_nibble(r->sha256[2*i+1]));
  ap_contract_p32(out + 160, (uint32_t)r->tz_offset_min); ap_contract_p32(out + 164, r->pcm_peak);
  ap_contract_p32(out + 168, r->anchor_seq); ap_contract_p64(out + 176, r->anchor_monotonic_ms); ap_contract_p64(out + 184, r->anchor_utc_ms);
  ap_contract_p32(out + 192, r->start_cue_sample); ap_contract_p32(out + 196, r->start_cue_samples);
  ap_contract_p32(out + 200, r->warn_cue_sample); ap_contract_p32(out + 204, r->warn_cue_samples);
  ap_contract_p32(out + 208, r->processing_flags);
  ap_contract_p32(out + 504, ap_contract_crc32(out, 504)); ap_contract_p32(out + 508, AP_CONTRACT_RECORD_COMMIT);
  return true;
}

/* Only the metadata codec is here. Caller separately verifies the payload SHA and
 * independently writes the commit word last after payload + header durability. */
static inline bool ap_contract_apr2_decode(const uint8_t *p, size_t n, ap_contract_record_t *out) {
  if (!p || !out || n != 512 || ap_contract_u32(p) != AP_CONTRACT_RECORD_MAGIC || ap_contract_u32(p + 4) != 2 ||
      ap_contract_u32(p + 8) != 512 || ap_contract_u32(p + 504) != ap_contract_crc32(p, 504) ||
      ap_contract_u32(p + 508) != AP_CONTRACT_RECORD_COMMIT) return false;
  for (unsigned i = 172; i < 176; i++) if (p[i] != 255) return false;
  for (unsigned i = 212; i < 504; i++) if (p[i] != 255) return false;
  ap_contract_record_t r; memset(&r, 0, sizeof r);
  memcpy(r.record_id, p + 16, 32); memcpy(r.device_id, p + 48, 12); memcpy(r.boot_id, p + 60, 16);
  r.byte_length = ap_contract_u32(p + 12); r.sequence = ap_contract_u32(p + 76);
  r.monotonic_ms = ap_contract_u64(p + 80); r.utc_ms = ap_contract_u64(p + 88); r.time_quality = ap_contract_u32(p + 96);
  r.sample_rate = ap_contract_u32(p + 100); r.channels = ap_contract_u32(p + 104); r.frame_samples = ap_contract_u32(p + 108);
  r.valid_samples = ap_contract_u32(p + 112); r.pre_skip = ap_contract_u32(p + 116);
  r.bitrate = ap_contract_u32(p + 120); r.packet_count = ap_contract_u32(p + 124);
  static const char hex[] = "0123456789abcdef";
  for (unsigned i = 0; i < 32; i++) { r.sha256[2*i] = hex[p[128+i] >> 4]; r.sha256[2*i+1] = hex[p[128+i] & 15]; }
  uint32_t tz = ap_contract_u32(p + 160);
  r.tz_offset_min = tz <= INT32_MAX ? (int32_t)tz : -(int32_t)(UINT32_MAX - tz) - 1;
  r.pcm_peak = ap_contract_u32(p + 164); r.anchor_seq = ap_contract_u32(p + 168);
  r.anchor_monotonic_ms = ap_contract_u64(p + 176); r.anchor_utc_ms = ap_contract_u64(p + 184);
  r.start_cue_sample = ap_contract_u32(p + 192); r.start_cue_samples = ap_contract_u32(p + 196);
  r.warn_cue_sample = ap_contract_u32(p + 200); r.warn_cue_samples = ap_contract_u32(p + 204);
  r.processing_flags = ap_contract_u32(p + 208);
  if (!ap_contract_record_valid(&r)) return false;
  *out = r; return true;
}

typedef struct { uint8_t opcode, flags; uint16_t status; uint32_t request_id, payload_length; } ap_contract_frame_t;
static inline bool ap_contract_frame_valid(const ap_contract_frame_t *h) {
  if (!h || h->opcode < 1 || h->opcode > 9 || (h->flags & ~7u) || !h->request_id) return false;
  if (!(h->flags & 1)) return !h->flags && !h->status && h->payload_length <= 512;
  if (h->payload_length > 1024) return false;
  if (h->flags & 4) return (h->flags & 2) && (h->status == 400 || h->status == 404 || h->status == 409 || h->status == 500);
  return !h->status;
}
static inline bool ap_contract_frame_encode(const ap_contract_frame_t *h, uint8_t out[16]) {
  if (!out || !ap_contract_frame_valid(h)) return false;
  memcpy(out, "APT1", 4); out[4] = h->opcode; out[5] = h->flags;
  out[6] = (uint8_t)h->status; out[7] = (uint8_t)(h->status >> 8);
  ap_contract_p32(out + 8, h->request_id); ap_contract_p32(out + 12, h->payload_length); return true;
}
static inline bool ap_contract_frame_decode(const uint8_t *p, size_t n, ap_contract_frame_t *out) {
  if (!p || !out || n != 16 || memcmp(p, "APT1", 4)) return false;
  ap_contract_frame_t h = {p[4], p[5], (uint16_t)((uint16_t)p[6] | (uint16_t)p[7] << 8), ap_contract_u32(p + 8), ap_contract_u32(p + 12)};
  if (!ap_contract_frame_valid(&h)) return false;
  *out = h; return true;
}
