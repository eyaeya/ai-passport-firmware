/* Bounded core response serializers. Output excludes GATT newline framing. */
#pragma once
#include "ap_contract_codec.h"
#include <inttypes.h>
#include <stdio.h>

static inline bool ap_contract_request_id_valid(const char *id) {
  if (!id) return false;
  size_t n = 0;
  while (n < 33 && id[n]) {
    char c = id[n++];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
  }
  return n > 0 && n <= 32 && !id[n];
}
static inline size_t ap_contract_json_done(char *out, size_t capacity, int written, size_t wire_limit) {
  if (!out || !capacity) return 0;
  if (written < 0 || (size_t)written >= capacity || (size_t)written > wire_limit) { out[0] = 0; return 0; }
  return (size_t)written;
}
static inline bool ap_contract_caps_json(uint32_t caps, char out[192]) {
  static const char *const names[] = {AP_CAP_NAME_AUDIO_SYNC_V2, AP_CAP_NAME_TIME_SYNC_V2,
    AP_CAP_NAME_CLOUD_AUTH_V1, AP_CAP_NAME_HONOR_V1, AP_CAP_NAME_CLEAN_CORRUPT_V2, AP_CAP_NAME_FIRMWARE_UPDATE_V1, AP_CAP_NAME_HONOR_V2, AP_CAP_NAME_FIRMWARE_HANDOFF_V1, AP_CAP_NAME_SYNC_STOP_V1};
  if ((caps & AP_CAP_REQUIRED) != AP_CAP_REQUIRED || (caps & ~AP_CAP_ALLOWED)) return false;
  size_t used = 1; bool comma = false; out[0] = '[';
  for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) if (caps & (1u << i)) {
    int n = snprintf(out + used, 192 - used, "%s\"%s\"", comma ? "," : "", names[i]);
    if (n < 0 || (size_t)n >= 192 - used) return false;
    used += (size_t)n; comma = true;
  }
  out[used++] = ']'; out[used] = 0; return true;
}
static inline size_t ap_contract_status_json(char *out, size_t capacity, const char *session_id,
    const char *device_id, uint32_t record_count, uint32_t corrupt_count, uint32_t capabilities) {
  char caps[192];
  if (!out || !capacity || !ap_contract_hex(session_id, 32) || !ap_contract_hex(device_id, 12) ||
      record_count > 80 || corrupt_count > 80 - record_count || !ap_contract_caps_json(capabilities, caps)) return 0;
  int n = snprintf(out, capacity, "{\"v\":2,\"protocol_version\":2,\"record_schema\":2,\"session_id\":\"%s\",\"device_id\":\"%s\",\"state\":\"ready\",\"record_count\":%" PRIu32 ",\"capacity\":80,\"corrupt_count\":%" PRIu32 ",\"capabilities\":%s}", session_id, device_id, record_count, corrupt_count, caps);
  return ap_contract_json_done(out, capacity, n, 1024);
}
static inline size_t ap_contract_sync_inventory_json(char *out, size_t capacity, const char *request_id,
    const char *device_id, uint32_t record_count, uint32_t corrupt_count) {
  if (!out || !capacity || !ap_contract_request_id_valid(request_id) || !ap_contract_hex(device_id, 12) ||
      record_count > 80 || corrupt_count > 80 - record_count) return 0;
  int n = snprintf(out, capacity, "{\"v\":2,\"state\":\"sync_inventory\",\"request_id\":\"%s\","
      "\"device_id\":\"%s\",\"record_count\":%" PRIu32 ",\"corrupt_count\":%" PRIu32 "}",
      request_id, device_id, record_count, corrupt_count);
  return ap_contract_json_done(out, capacity, n, 511);
}
static inline size_t ap_contract_ack_json(char *out, size_t capacity, const char *record_id) {
  if (!out || !capacity || !ap_contract_hex(record_id, 32)) return 0;
  return ap_contract_json_done(out, capacity, snprintf(out, capacity, "{\"v\":2,\"record_id\":\"%s\",\"committed\":true}", record_id), 1024);
}
static inline size_t ap_contract_end_json(char *out, size_t capacity) {
  if (!out || !capacity) return 0;
  return ap_contract_json_done(out, capacity, snprintf(out, capacity, "{\"v\":2,\"ended\":true}"), 1024);
}
typedef struct {
  char boot_id[17]; uint32_t anchor_seq; uint64_t anchor_monotonic_ms, anchor_utc_ms; int32_t tz_offset_min;
} ap_contract_anchor_t;
static inline bool ap_contract_anchor_valid(const ap_contract_anchor_t *a) {
  return a && ap_contract_hex(a->boot_id, 16) && a->anchor_seq > 0 &&
    a->anchor_monotonic_ms <= AP_CONTRACT_JS_SAFE_MAX && a->anchor_utc_ms <= AP_CONTRACT_JS_SAFE_MAX &&
    a->tz_offset_min >= -840 && a->tz_offset_min <= 840;
}
static inline size_t ap_contract_time_json(char *out, size_t capacity, const char *operation_id,
    const ap_contract_anchor_t *a, bool gatt) {
  if (!out || !capacity || !ap_contract_anchor_valid(a) ||
      (gatt ? !ap_contract_request_id_valid(operation_id) : !ap_contract_hex(operation_id, 32))) return 0;
  int n = snprintf(out, capacity, "{\"v\":2,%s\"%s\":\"%s\",\"boot_id\":\"%s\",\"anchor_seq\":%" PRIu32 ",\"anchor_monotonic_ms\":%" PRIu64 ",\"anchor_utc_ms\":%" PRIu64 ",\"tz_offset_min\":%" PRId32 ",\"clock_known\":true}",
      gatt ? "\"state\":\"time_set\"," : "", gatt ? "request_id" : "op_id", operation_id, a->boot_id,
      a->anchor_seq, a->anchor_monotonic_ms, a->anchor_utc_ms, a->tz_offset_min);
  return ap_contract_json_done(out, capacity, n, gatt ? 511 : 1024);
}
static inline size_t ap_contract_ready_json(char *out, size_t capacity, const char *request_id,
    const char *session_id, const char *device_id) {
  if (!out || !capacity || !ap_contract_request_id_valid(request_id) ||
      !ap_contract_hex(session_id, 32) || !ap_contract_hex(device_id, 12)) return 0;
  int n = snprintf(out, capacity, "{\"v\":2,\"state\":\"ready\",\"request_id\":\"%s\",\"session_id\":\"%s\",\"device_id\":\"%s\",\"ssid\":\"Passport-%s\",\"wifi_auth\":\"open\",\"password\":\"\",\"transport\":\"tcp-v2\",\"host\":\"192.168.4.1\",\"port\":4567}", request_id, session_id, device_id, device_id + 6);
  return ap_contract_json_done(out, capacity, n, 511);
}
/* Caller-owned strings; NULL fontset means both honor capabilities are unavailable. */
typedef struct {
  const char *device_id, *firmware_version, *credential_state, *fontset_id;
  uint32_t capabilities; bool clock_known; uint64_t honor_revision;
  bool has_firmware_update;
} ap_contract_device_info_t;
static inline bool ap_contract_label_valid(const char *s, bool firmware) {
  if (!s) return false;
  size_t n = 0;
  while (n < 33 && s[n]) {
    char c = s[n++];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
          c == '_' || c == '-' || c == '.' || (firmware && c == '+'))) return false;
  }
  return n > 0 && n <= 32 && !s[n];
}
static inline bool ap_contract_info_valid(const ap_contract_device_info_t *i) {
  char caps[192];
  return i && ap_contract_hex(i->device_id, 12) && ap_contract_label_valid(i->firmware_version, true) &&
    i->credential_state && (!strcmp(i->credential_state, "ready") || !strcmp(i->credential_state, "invalid") || !strcmp(i->credential_state, "uninitialized")) &&
    i->honor_revision <= AP_CONTRACT_JS_SAFE_MAX && ap_contract_caps_json(i->capabilities, caps) &&
    ((i->capabilities & AP_CAP_FIRMWARE_UPDATE_V1) != 0) == i->has_firmware_update &&
    ((i->capabilities & (AP_CAP_HONOR_V1 | AP_CAP_HONOR_V2)) != 0) == (i->fontset_id != NULL) &&
    (!i->fontset_id || ap_contract_label_valid(i->fontset_id, false));
}
/* Snapshot only: false storage_ready serializes an unknown count as null.
 * battery_valid requires a real sampled value and age, never a fabricated 100%. */
typedef struct {
  const char *device_id, *firmware_version, *project_name, *app_elf_sha256;
  bool storage_ready, busy, battery_valid;
  uint32_t unsynced_records, battery_percent, battery_age_ms;
} ap_contract_firmware_status_t;
static inline size_t ap_contract_firmware_status_json(char *out, size_t capacity, const char *request_id,
    const ap_contract_firmware_status_t *s) {
  if (!out || !capacity || !s || !ap_contract_request_id_valid(request_id) ||
      !ap_contract_hex(s->device_id, 12) || !ap_contract_label_valid(s->firmware_version, true) ||
      !s->project_name || (strcmp(s->project_name, "ai_passport_product") && strcmp(s->project_name, "ai_passport_stage") &&
                          strcmp(s->project_name, "ai_passport_val") && strcmp(s->project_name, "ai_passport_maint")) ||
      !ap_contract_hex(s->app_elf_sha256, 64) || (s->storage_ready && s->unsynced_records > 80) ||
      (s->battery_valid && (s->battery_percent > 100 || s->battery_age_ms > 60000))) return 0;
  char count[11], percent[11], age[11];
  if (s->storage_ready) snprintf(count, sizeof count, "%" PRIu32, s->unsynced_records); else memcpy(count, "null", 5);
  if (s->battery_valid) {
    snprintf(percent, sizeof percent, "%" PRIu32, s->battery_percent);
    snprintf(age, sizeof age, "%" PRIu32, s->battery_age_ms);
  } else { memcpy(percent, "null", 5); memcpy(age, "null", 5); }
  int n = snprintf(out, capacity, "{\"v\":2,\"state\":\"firmware_status\",\"request_id\":\"%s\",\"device_id\":\"%s\",\"firmware_version\":\"%s\",\"project_name\":\"%s\",\"app_elf_sha256\":\"%s\",\"storage_ready\":%s,\"unsynced_records\":%s,\"busy\":%s,\"battery_percent\":%s,\"battery_age_ms\":%s}",
      request_id, s->device_id, s->firmware_version, s->project_name, s->app_elf_sha256,
      s->storage_ready ? "true" : "false", count, s->busy ? "true" : "false", percent, age);
  return ap_contract_json_done(out, capacity, n, 511);
}
static inline bool ap_contract_targets_valid(const uint8_t *targets, size_t count, bool allow_empty) {
  if (count > 80 || (!count && !allow_empty) || (count && !targets)) return false;
  for (size_t n = 0; n < count; n++) if (targets[n] >= 80 || (n && targets[n] <= targets[n-1])) return false;
  return true;
}
static inline bool ap_contract_targets_json(const uint8_t *targets, size_t count, char out[241]) {
  if (!ap_contract_targets_valid(targets, count, true)) return false;
  size_t used = 1; out[0] = '[';
  for (size_t n = 0; n < count; n++) {
    int wrote = snprintf(out + used, 241 - used, "%s%u", n ? "," : "", targets[n]);
    if (wrote < 0 || (size_t)wrote >= 241 - used) return false;
    used += (size_t)wrote;
  }
  out[used++] = ']'; out[used] = 0; return true;
}
static inline size_t ap_contract_info_json(char *out, size_t capacity, const char *request_id,
    const ap_contract_device_info_t *i) {
  char caps[192], font[36];
  if (!out || !capacity || !ap_contract_request_id_valid(request_id) || !ap_contract_info_valid(i)) return 0;
  if (!ap_contract_caps_json(i->capabilities, caps)) return 0;
  if (i->fontset_id) snprintf(font, sizeof font, "\"%s\"", i->fontset_id); else memcpy(font, "null", 5);
  int n = snprintf(out, capacity, "{\"v\":2,\"state\":\"info\",\"request_id\":\"%s\",\"device_id\":\"%s\",\"firmware_version\":\"%s\",\"protocol_version\":2,\"record_schema\":2,\"capabilities\":%s,\"clock_known\":%s,\"credential_state\":\"%s\",\"honor_revision\":%" PRIu64 ",\"fontset_id\":%s}",
      request_id, i->device_id, i->firmware_version, caps, i->clock_known ? "true" : "false", i->credential_state, i->honor_revision, font);
  return ap_contract_json_done(out, capacity, n, 511);
}
static inline size_t ap_contract_card_info_json(char *out, size_t capacity, const ap_contract_device_info_t *i,
    const ap_contract_anchor_t *a, const char *inspection_id, const uint8_t *targets, size_t target_count) {
  char caps[192], font[36], slots[241];
  if (!out || !capacity || !ap_contract_info_valid(i) || !a || !ap_contract_hex(a->boot_id, 16) || !ap_contract_hex(inspection_id, 32) ||
      !ap_contract_targets_json(targets, target_count, slots)) return 0;
  if (i->clock_known ? !ap_contract_anchor_valid(a) : (a->anchor_seq || a->anchor_monotonic_ms || a->anchor_utc_ms || a->tz_offset_min)) return 0;
  if (!ap_contract_caps_json(i->capabilities, caps)) return 0;
  if (i->fontset_id) snprintf(font, sizeof font, "\"%s\"", i->fontset_id); else memcpy(font, "null", 5);
  int n = snprintf(out, capacity, "{\"v\":2,\"device_id\":\"%s\",\"firmware_version\":\"%s\",\"protocol_version\":2,\"record_schema\":2,\"capabilities\":%s,\"clock_known\":%s,\"credential_state\":\"%s\",\"honor_revision\":%" PRIu64 ",\"fontset_id\":%s,\"boot_id\":\"%s\",\"anchor_seq\":%" PRIu32 ",\"anchor_monotonic_ms\":%" PRIu64 ",\"anchor_utc_ms\":%" PRIu64 ",\"tz_offset_min\":%" PRId32 ",\"inspection_id\":\"%s\",\"corrupt_count\":%zu,\"targets\":%s}",
      i->device_id, i->firmware_version, caps, i->clock_known ? "true" : "false", i->credential_state, i->honor_revision, font,
      a->boot_id, a->anchor_seq, a->anchor_monotonic_ms, a->anchor_utc_ms, a->tz_offset_min, inspection_id, target_count, slots);
  return ap_contract_json_done(out, capacity, n, 1024);
}
typedef enum { AP_CLEAN_ACCEPTED = 0, AP_CLEAN_COMPLETE, AP_CLEAN_FAILED } ap_contract_clean_state_t;
static inline size_t ap_contract_clean_json(char *out, size_t capacity, const char *op_id, const char *inspection_id,
    ap_contract_clean_state_t state, uint32_t cleared, uint32_t target_count, const char *error) {
  if (!out || !capacity || !ap_contract_hex(op_id, 32) || !ap_contract_hex(inspection_id, 32) ||
      !target_count || target_count > 80 || cleared > target_count || state > AP_CLEAN_FAILED || state < AP_CLEAN_ACCEPTED ||
      (state == AP_CLEAN_COMPLETE && cleared != target_count)) return 0;
  bool failed = state == AP_CLEAN_FAILED;
  if (failed ? (!error || (strcmp(error, "inspection_changed") && strcmp(error, "storage_failure"))) : error != NULL) return 0;
  const char *name = failed ? "failed" : state == AP_CLEAN_COMPLETE ? "complete" : "accepted";
  int n = snprintf(out, capacity, "{\"v\":2,\"op_id\":\"%s\",\"inspection_id\":\"%s\",\"state\":\"%s\",\"cleared_count\":%" PRIu32 "%s%s%s}",
      op_id, inspection_id, name, cleared, failed ? ",\"error\":\"" : "", failed ? error : "", failed ? "\"" : "");
  return ap_contract_json_done(out, capacity, n, 1024);
}
static inline size_t ap_contract_honor_json(char *out, size_t capacity, const char *request_id, uint64_t revision) {
  if (!out || !capacity || !ap_contract_request_id_valid(request_id) || !revision || revision > AP_CONTRACT_JS_SAFE_MAX) return 0;
  return ap_contract_json_done(out, capacity, snprintf(out, capacity,
      "{\"v\":2,\"state\":\"committed\",\"request_id\":\"%s\",\"revision\":%" PRIu64 ",\"committed\":true}", request_id, revision), 511);
}
typedef enum { AP_TCP_AWAIT_STATUS = 0, AP_TCP_AWAIT_LIST, AP_TCP_READY, AP_TCP_ENDING, AP_TCP_CLOSED, AP_TCP_FAILED } ap_contract_tcp_state_t;
/* Does not replace one-pending-request/session ownership or actual close confirmation. */
static inline bool ap_contract_tcp_operation_allowed(ap_contract_tcp_state_t state, uint8_t opcode) {
  if (state == AP_TCP_AWAIT_STATUS) return opcode == 1;
  if (state == AP_TCP_AWAIT_LIST) return opcode == 2 || (opcode >= 5 && opcode <= 9);
  if (state == AP_TCP_READY) return opcode >= 3 && opcode <= 9;
  return false;
}
