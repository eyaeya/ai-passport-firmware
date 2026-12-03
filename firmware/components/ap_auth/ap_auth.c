#include "ap_auth.h"
#include <string.h>

static void wipe(void *data, size_t n) {
  volatile uint8_t *p = data;
  while (n--) *p++ = 0;
}
static bool id_valid(const char *s) {
  if (!s || !s[0]) return false;
  size_t n = 0;
  for (; s[n] && n < 33; n++)
    if (!((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= 'A' && s[n] <= 'Z') ||
          (s[n] >= '0' && s[n] <= '9') || s[n] == '_' || s[n] == '-')) return false;
  return n <= 32;
}
static bool hex_tag(const char *s, uint8_t out[32]) {
  if (!s || strlen(s) != 64) return false;
  for (size_t i = 0; i < 32; i++) {
    unsigned value = 0;
    for (unsigned j = 0; j < 2; j++) {
      char c = s[2*i+j];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
      value = value * 16 + (unsigned)(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    out[i] = (uint8_t)value;
  }
  return true;
}
static void tohex(const uint8_t *bytes, size_t n, char *out) {
  static const char alphabet[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[2*i] = alphabet[bytes[i] >> 4]; out[2*i+1] = alphabet[bytes[i] & 15];
  }
  out[2*n] = 0;
}
void ap_auth_init(ap_auth_t *s, uint32_t epoch) {
  wipe(s, sizeof(*s)); s->epoch = epoch; s->current = -1;
}
bool ap_auth_pending(const ap_auth_t *s) {
  return s->current >= 0 && s->entries[s->current].state == AP_AUTH_PENDING;
}
ap_auth_target_t ap_auth_target(const ap_auth_t *s) {
  ap_auth_target_t target = {.epoch = s->epoch};
  if (ap_auth_pending(s)) memcpy(target.request_id, s->entries[s->current].id, sizeof(target.request_id));
  return target;
}
bool ap_auth_target_current(const ap_auth_t *s, const ap_auth_target_t *target) {
  return target && s->epoch == target->epoch && ap_auth_pending(s) &&
      !strcmp(target->request_id, s->entries[s->current].id);
}
bool ap_auth_tick(ap_auth_t *s, uint32_t epoch, uint64_t now) {
  bool pending = ap_auth_pending(s);
  if (epoch != s->epoch) { ap_auth_init(s, epoch); return pending; }
  if (s->current < 0) return false;
  ap_auth_entry_t *entry = &s->entries[s->current];
  uint64_t limit = entry->state == AP_AUTH_PENDING ? 30000 : 180000;
  if (now < s->accepted_ms || now - s->accepted_ms >= limit) {
    entry->state = AP_AUTH_EXPIRED; s->current = -1;
    wipe(s->packet, sizeof(s->packet)); wipe(s->proof, sizeof(s->proof));
    return pending;
  }
  return false;
}
static int find(const ap_auth_t *s, const char *id) {
  for (size_t i = 0; i < s->count; i++) if (!strcmp(s->entries[i].id, id)) return (int)i;
  return -1;
}
static void result(const ap_auth_t *s, int index, ap_auth_result_t *out) {
  const ap_auth_entry_t *e = &s->entries[index];
  memset(out, 0, sizeof(*out)); out->state = e->state;
  memcpy(out->target_request_id, e->id, sizeof(e->id));
  tohex(e->challenge_id, sizeof(e->challenge_id), out->challenge_id);
  if (index == s->current && e->state == AP_AUTH_APPROVED)
    memcpy(out->proof, s->proof, sizeof(s->proof));
}
ap_auth_error_t ap_auth_begin(ap_auth_t *s, uint32_t epoch, const char *id,
    const uint8_t packet[AP_AUTH_PACKET_BYTES], const char tag_hex[65],
    uint64_t now, bool can_prompt, ap_auth_result_t *out) {
  if (!s || !out || !id_valid(id) || !packet) return AP_AUTH_INVALID;
  uint8_t tag[32];
  if (!hex_tag(tag_hex, tag)) return AP_AUTH_INVALID;
  (void)ap_auth_tick(s, epoch, now);
  int old = find(s, id);
  if (old >= 0) {
    unsigned difference = 0;
    for (unsigned i = 0; i < sizeof(tag); i++) difference |= tag[i] ^ s->entries[old].verified_tag[i];
    if (difference) return AP_AUTH_CONFLICT;
    result(s, old, out); return AP_AUTH_OK;
  }
  if (s->current >= 0 || s->count >= AP_AUTH_CACHE_CAPACITY || !can_prompt) return AP_AUTH_BUSY;
  int index = (int)s->count++;
  ap_auth_entry_t *entry = &s->entries[index];
  memcpy(entry->id, id, strlen(id) + 1);
  memcpy(entry->verified_tag, tag, sizeof(tag));
  memcpy(entry->challenge_id, packet + 15, sizeof(entry->challenge_id));
  entry->state = AP_AUTH_PENDING;
  s->current = index; s->accepted_ms = now;
  memcpy(s->packet, packet, sizeof(s->packet)); wipe(s->proof, sizeof(s->proof));
  result(s, index, out); return AP_AUTH_OK;
}
ap_auth_error_t ap_auth_status(ap_auth_t *s, uint32_t epoch, const char *id,
                               uint64_t now, ap_auth_result_t *out) {
  if (!s || !out || !id_valid(id)) return AP_AUTH_INVALID;
  (void)ap_auth_tick(s, epoch, now);
  int index = find(s, id);
  if (index < 0) return AP_AUTH_NOT_FOUND;
  result(s, index, out); return AP_AUTH_OK;
}
ap_auth_error_t ap_auth_cancel(ap_auth_t *s, uint32_t epoch, const char *id,
                               uint64_t now, ap_auth_result_t *out) {
  ap_auth_error_t e = ap_auth_status(s, epoch, id, now, out);
  if (e != AP_AUTH_OK) return e;
  int index = find(s, id);
  if (s->entries[index].state == AP_AUTH_PENDING) {
    s->entries[index].state = AP_AUTH_CANCELLED; s->current = -1;
    wipe(s->packet, sizeof(s->packet)); wipe(s->proof, sizeof(s->proof));
    result(s, index, out);
  }
  return AP_AUTH_OK; /* Approved cancel never retracts an emitted proof. */
}
ap_auth_error_t ap_auth_approve(ap_auth_t *s, uint32_t epoch, uint64_t now,
    ap_auth_prove_t prove, void *context, ap_auth_result_t *out) {
  if (!s || !prove || !out) return AP_AUTH_INVALID;
  (void)ap_auth_tick(s, epoch, now);
  if (!ap_auth_pending(s)) return AP_AUTH_NOT_FOUND;
  if (!prove(s->packet, s->proof, context)) {
    wipe(s->proof, sizeof(s->proof)); return AP_AUTH_REJECTED;
  }
  uint8_t check[32];
  if (!hex_tag(s->proof, check)) { wipe(s->proof, sizeof(s->proof)); return AP_AUTH_REJECTED; }
  s->entries[s->current].state = AP_AUTH_APPROVED;
  wipe(s->packet, sizeof(s->packet));
  result(s, s->current, out); return AP_AUTH_OK;
}
const char *ap_auth_error_code(ap_auth_error_t e) {
  switch (e) {
  case AP_AUTH_OK: return NULL;
  case AP_AUTH_INVALID: return "invalid_request";
  case AP_AUTH_BUSY: return "busy";
  case AP_AUTH_CONFLICT: return "request_conflict";
  case AP_AUTH_NOT_FOUND: return "operation_not_found";
  case AP_AUTH_UNAVAILABLE: return "credential_unavailable";
  default: return "auth_rejected";
  }
}
const char *ap_auth_state_name(ap_auth_state_t s) {
  switch (s) {
  case AP_AUTH_PENDING: return "pending";
  case AP_AUTH_APPROVED: return "approved";
  case AP_AUTH_CANCELLED: return "cancelled";
  case AP_AUTH_EXPIRED: return "expired";
  default: return "error";
  }
}
