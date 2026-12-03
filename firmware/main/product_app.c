#include "product_app.h"
#include "ap_audio.h"
#include "ap_clock.h"
#include "ap_owner.h"
#include "ap_store.h"
#include "ap_sync.h"
#include "ap_firmware_identity.h"
#include "ap_handoff.h"
#include "../../contracts/flash_layout.h"
#if AP_LAYOUT_HAS_STAGE
#include "ap_recovery_stage.h"
#include "ap_recovery_update_esp.h"
#endif
#include "esp_system.h"
#include "ap_auth.h"
#include "ap_identity.h"
#include "ap_ui.h"
#include "ap_honor.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#if defined(AP_VALIDATION_HONOR_FIXTURE)
#if !defined(AP_VALIDATION_BUILD) || AP_VALIDATION_BUILD != 1 || !defined(AP_VALIDATION_PROJECT) || AP_VALIDATION_PROJECT != 1
#error "Honor fixture requires the independent validation target"
#endif
#if AP_VALIDATION_HONOR_FIXTURE < 0 || AP_VALIDATION_HONOR_FIXTURE > 2
#error "Unknown honor fixture"
#endif
_Static_assert(AP_VALIDATION_HONOR_FIXTURE >= 0 && AP_VALIDATION_HONOR_FIXTURE <= 2,
               "Honor fixture must be an integer selector");
#endif

#ifdef AP_VALIDATION_BUILD
typedef struct { uint8_t kind,key,code,source;
  union {int error;uint32_t generation;};uint64_t ms;} event_t;
_Static_assert(sizeof(event_t)==16,"Validation input must reuse event padding, not grow the 24-item queue");
#else
typedef struct { uint8_t kind, key, code; int error; uint64_t ms; } event_t;
#endif
enum { EVENT_KEY_DOWN, EVENT_KEY_UP, EVENT_AUDIO };
static QueueHandle_t events;
static SemaphoreHandle_t state_lock;
static ap_owner_t owner;
static ap_clock_t clock_state;
static ap_auth_t authorization;
static ap_cue_t pending_cue; /* Protected by state_lock, one current UI outcome. */
static atomic_uint observed_ble_epoch;
static char card_id[13], boot_id[17];
static ap_record_t selected;
static uint32_t sequence;
static atomic_bool storage_ready;
static atomic_bool input_lost, redraw, refresh_selection, honor_ui_pending;
/* Read and publish the SOC/time pair only with state_lock held. */
static int battery_percent = -1;
static uint64_t battery_sample_ms;
static bool sync_cue_active;
static uint16_t sync_total, sync_done;
static bool receiving_update, update_staged;
static uint64_t notice_since;
static ap_owner_notice_t previous_notice;
static ap_ui_row_t cached_rows[AP_UI_ROWS];
static uint8_t cached_row_count;
static uint16_t cached_live_count;
static char cached_selection[33];
static int cached_today = -1;
static void auth_refresh_locked(uint64_t now);
_Static_assert((int)BSP_BTN_UP == (int)AP_KEY_UP &&
               (int)BSP_BTN_DOWN == (int)AP_KEY_DOWN &&
               (int)BSP_BTN_OK == (int)AP_KEY_OK, "button index contract");
static uint64_t now_ms(void) { return (uint64_t)esp_timer_get_time() / 1000; }
static void lock(void) { xSemaphoreTake(state_lock, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(state_lock); }
static void random_hex(char *out, size_t bytes) {
  static const char hex[] = "0123456789abcdef";
  uint8_t data[16];
  esp_fill_random(data, bytes);
  for (size_t i = 0; i < bytes; i++) {
    out[2*i] = hex[data[i] >> 4]; out[2*i+1] = hex[data[i] & 15];
  }
  out[bytes*2] = 0;
}
static bool sync_acquire(void *unused) {
  (void)unused;
  if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  auth_refresh_locked(now_ms());
  bool accepted = ap_owner_acquire_sync(&owner);
  if (accepted) { pending_cue = AP_CUE_NONE; sync_total = (uint16_t)ap_store_count(); sync_done = 0;
    receiving_update = update_staged = false; }
  unlock();
  /* A session may ACK every LIVE record. Reserve that journal budget before
   * Wi-Fi starts, because foreground ACK must never run hidden maintenance. */
  if (accepted) ap_ui_quiesce();
  if (accepted && atomic_load(&storage_ready) && ap_store_prepare_sync() != ESP_OK) {
    lock(); ap_owner_release_sync(&owner); unlock();
    accepted = false;
  }
  if (accepted) atomic_store(&redraw, true);
  return accepted;
}
static void sync_release(bool completed, void *unused) {
  (void)unused;
  lock();
  ap_owner_release_sync(&owner);
  size_t remaining = ap_store_count();
  sync_done = remaining <= sync_total ? (uint16_t)(sync_total - remaining) : 0;
  bool success = completed && remaining == 0;
  owner.notice = receiving_update ? (update_staged ? AP_NOTICE_UPDATE_READY : AP_NOTICE_UPDATE_LOST)
                                  : (success ? AP_NOTICE_SYNC_DONE : AP_NOTICE_SYNC_LOST);
  pending_cue = receiving_update ? AP_CUE_NONE : (success ? AP_CUE_SYNC_DONE : AP_CUE_SYNC_LOST);
  receiving_update = update_staged = false;
  ap_owner_feedback(&owner, now_ms(), 3000);
  /* A rejection cue may still own TX when network teardown completes. Hand
   * that ownership to AUDIO until its reliable terminal arrives. */
  if (sync_cue_active) { owner.owner = AP_OWNER_AUDIO; owner.job = AP_JOB_CUE; }
  unlock();
  atomic_store(&refresh_selection, true);
  atomic_store(&redraw, true);
}
static void sync_phase(const char *phase, void *unused) {
  (void)unused;
  if (!strcmp(phase, "recovery_receiving") || !strcmp(phase, "recovery_staged")) {
    lock();
    receiving_update = true;
    update_staged = !strcmp(phase, "recovery_staged");
    unlock();
  }
  atomic_store(&redraw, true);
}
static void time_result(ap_sync_time_result_t *out) {
  memcpy(out->boot_id, boot_id, sizeof(boot_id));
  out->anchor_seq = clock_state.sequence;
  out->anchor_monotonic_ms = clock_state.monotonic_ms;
  out->anchor_utc_ms = clock_state.utc_ms;
  out->tz_offset_min = clock_state.timezone_minutes;
}
/* The transport owns its bounded per-session operation cache. It calls this
 * exactly once for a new successful operation and returns old anchors itself. */
static esp_err_t set_time(const char *op, int64_t utc, int32_t timezone,
                           ap_sync_time_result_t *out, void *unused) {
  (void)unused;
  if (!op || !op[0] || strlen(op) > 32 || !out) return ESP_ERR_INVALID_ARG;
  for (const char *p = op; *p; p++)
    if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
          (*p >= '0' && *p <= '9') || *p == '_' || *p == '-'))
      return ESP_ERR_INVALID_ARG;
  if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE)
    return ESP_ERR_INVALID_STATE;
  esp_err_t result = ESP_ERR_INVALID_STATE;
  if (owner.owner != AP_OWNER_AUDIO && owner.owner != AP_OWNER_MAINTENANCE) {
    if (ap_clock_set(&clock_state, now_ms(), utc, timezone)) {
      time_result(out); result = ESP_OK;
    } else result = ESP_ERR_INVALID_ARG;
  }
  unlock();
  if (result == ESP_OK) atomic_store(&redraw, true);
  return result;
}
static esp_err_t sync_info(ap_sync_info_t *out, void *unused) {
  (void)unused;
  if (!out) return ESP_ERR_INVALID_ARG;
  if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE)
    return ESP_ERR_INVALID_STATE;
  memset(out, 0, sizeof(*out));
  out->clock_known = clock_state.known;
  time_result(&out->time);
  ap_identity_info_t identity = ap_identity_info();
  out->credential_state = identity.state == AP_IDENTITY_STATE_READY ? AP_SYNC_CREDENTIAL_READY :
      identity.state == AP_IDENTITY_STATE_INVALID ? AP_SYNC_CREDENTIAL_INVALID : AP_SYNC_CREDENTIAL_UNINITIALIZED;
  ap_honor_value_t honor={0};
  if(ap_honor_get(&honor)==AP_HONOR_OK)out->honor_revision=honor.revision;
  memcpy(out->fontset_id,AP_UI_FONTSET_ID,sizeof(AP_UI_FONTSET_ID));
  unlock(); return ESP_OK;
}
/* Existing coordinator/initialization are the only I2C callers. Publish after
 * the read completes; a failed read invalidates the pair rather than refreshing
 * an older percentage. No I2C is performed by the GATT worker. */
static void sample_battery(void) {
  int percent = bsp_battery_soc();
  uint64_t sampled_ms = now_ms();
  lock();
  battery_percent = percent;
  battery_sample_ms = sampled_ms;
  unlock();
}
static int fresh_battery_percent_locked(uint64_t now) {
  if (battery_percent < 0 || battery_percent > 100 || now < battery_sample_ms ||
      now - battery_sample_ms > 60000) return -1;
  return battery_percent;
}

static bool status_busy_locked(void) {
  return owner.owner != AP_OWNER_IDLE || owner.auth_pending ||
      owner.down[0] || owner.down[1] || owner.down[2] ||
      pending_cue != AP_CUE_NONE || sync_cue_active || atomic_load(&input_lost);
}
static esp_err_t sync_inventory(uint32_t *records, uint32_t *corrupt, void *unused) {
  (void)unused;
  if (!records || !corrupt) return ESP_ERR_INVALID_ARG;
  if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_INVALID_STATE;
  bool ready = false;
  size_t live_count = 0, corrupt_count = 0;
  esp_err_t result = ESP_ERR_INVALID_STATE;
  if (!status_busy_locked()) {
    result = atomic_load(&storage_ready)
        ? ap_store_inventory_read(&ready, &live_count, &corrupt_count) : ESP_FAIL;
    if (result == ESP_OK && (!ready || live_count > AP_STORE_MAX_RECORDS ||
                            corrupt_count > AP_STORE_MAX_RECORDS - live_count)) result = ESP_FAIL;
    if (result == ESP_OK) {
      *records = (uint32_t)live_count;
      *corrupt = (uint32_t)corrupt_count;
    }
  }
  unlock();
  return result;
}
static esp_err_t firmware_status(ap_sync_firmware_status_t *out, void *unused) {
  (void)unused;
  if (!out) return ESP_ERR_INVALID_ARG;
  memset(out, 0, sizeof(*out));
  if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE)
    return ESP_ERR_INVALID_STATE;
  out->busy = status_busy_locked();
  bool ready = false; size_t count = 0;
  /* Taking the store mutex is nonblocking and copies RAM only. Holding the
   * owner lock therefore cannot wait behind a Flash operation or start one. */
  esp_err_t result = atomic_load(&storage_ready)
      ? ap_store_status_read(&ready, &count) : ESP_OK;
  if (result == ESP_OK && ready && count <= AP_STORE_MAX_RECORDS) {
    out->storage_ready = true; out->unsynced_records = (uint32_t)count;
  } else if (result == ESP_OK && ready) result = ESP_FAIL;
  uint64_t now = now_ms();
  int percent = fresh_battery_percent_locked(now);
  if (percent >= 0) {
    out->battery_valid = true; out->battery_percent = (uint32_t)percent;
    out->battery_age_ms = (uint32_t)(now - battery_sample_ms);
  }
  unlock(); return result;
}
/* Reserve before Flash, so key/audio/maintenance cannot start between the
 * final inventory/battery check and installer handoff. */
static int firmware_enter_recovery(void *unused) {
  (void)unused;
  if(xSemaphoreTake(state_lock,pdMS_TO_TICKS(100))!=pdTRUE)return 0;
  bool ready=false;size_t count=0;
  bool allowed=atomic_load(&storage_ready)&&pending_cue==AP_CUE_NONE&&!sync_cue_active&&!atomic_load(&input_lost)&&
    fresh_battery_percent_locked(now_ms())>=30&&
    ap_store_status_read(&ready,&count)==ESP_OK&&ready&&count==0&&ap_owner_acquire_maintenance(&owner);
  unlock();if(!allowed)return 0;
  ap_ui_quiesce();
  int result=ap_handoff_prepare_esp();
  if(result<=0){lock();ap_owner_release_maintenance(&owner);unlock();atomic_store(&redraw,true);}
  return result;
}
static void firmware_restart(void *unused) {
  (void)unused;
  esp_restart();
}
#if AP_LAYOUT_HAS_STAGE && !defined(AP_VALIDATION_BUILD)
_Static_assert((int)AP_SYNC_RECOVERY_EMPTY == (int)AP_RU_EMPTY &&
               (int)AP_SYNC_RECOVERY_PENDING == (int)AP_RU_PENDING &&
               (int)AP_SYNC_RECOVERY_APPLIED == (int)AP_RU_APPLIED, "Recovery OTA phase contract");
static bool recovery_ota_acquire(void) {
  if (xSemaphoreTake(state_lock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  bool acquired = atomic_load(&storage_ready) && !status_busy_locked() && ap_owner_acquire_maintenance(&owner);
  unlock();
  return acquired;
}
static void recovery_ota_release(void) {
  lock();
  ap_owner_release_maintenance(&owner);
  unlock();
}
static const char *recovery_ota_status(ap_sync_recovery_ota_status_t *out, void *unused) {
  (void)unused;
  if (!recovery_ota_acquire()) return "busy";
  ap_ru_phase_t phase;
  ap_ru_manifest_t manifest;
  ap_ru_result_t result = ap_ru_esp_ota_status(&phase, &manifest, &out->usb_ready);
  recovery_ota_release();
  if (result != AP_RU_OK) return "storage_failure";
  out->phase = (ap_sync_recovery_ota_phase_t)phase;
  out->revision = manifest.revision;
  out->image_bytes = manifest.image_bytes;
  memcpy(out->sha256, manifest.sha256, sizeof(out->sha256));
  return NULL;
}
static const char *recovery_ota_reboot(const ap_ru_image_identity_t *expected, void *unused) {
  (void)unused;
  if (!recovery_ota_acquire()) return "busy";
  ap_ru_result_t result = ap_ru_esp_ota_reboot_gate(expected);
  if (result != AP_RU_OK) {
    recovery_ota_release();
    return result == AP_RU_BUSY ? "busy" : result == AP_RU_DENIED ? "operation_not_found" : "storage_failure";
  }
  ap_ui_quiesce();
  return NULL; /* The restart owns maintenance until reset. */
}
#endif
static const char *honor_set(uint32_t epoch,const char *payload,const char *tag,
                             uint64_t *revision,void *unused) {
  (void)unused;
#if defined(AP_VALIDATION_HONOR_FIXTURE) && AP_VALIDATION_HONOR_FIXTURE
  /* Fixed validation scene: no quiesce, maintenance or persistent mutation. */
  (void)epoch;(void)payload;(void)tag;(void)revision;
  return "busy";
#else
  if(epoch!=atomic_load(&observed_ble_epoch))return "operation_not_found";
  lock();auth_refresh_locked(now_ms());
  bool acquired=epoch==atomic_load(&observed_ble_epoch)&&ap_owner_acquire_maintenance(&owner);
  unlock();if(!acquired)return "busy";
  ap_ui_quiesce();ap_honor_value_t committed={0};
  ap_honor_result_t result=ap_honor_set(payload,strlen(payload),tag,strlen(tag),&committed);
  if(result==AP_HONOR_OK){
    /* Sole coordinator applies the newest committed view. Queue a dirty bit;
     * never race an older pending redraw from this network worker. */
    atomic_store(&honor_ui_pending,true);
    *revision=committed.revision;
  }
  lock();ap_owner_release_maintenance(&owner);unlock();
  atomic_store(&redraw,true);
  return result==AP_HONOR_OK?NULL:ap_honor_error(result);
#endif
}
static void ble_epoch_changed(uint32_t epoch, void *unused) {
  (void)unused;
  atomic_store(&observed_ble_epoch, epoch); /* BLE host: no app lock or crypto. */
}
static void auth_refresh_locked(uint64_t now) {
  uint32_t epoch = atomic_load(&observed_ble_epoch);
  bool changed = authorization.epoch != epoch;
  bool ended = ap_auth_tick(&authorization, epoch, now);
  if ((ended || changed) && owner.auth_pending) pending_cue = AP_CUE_AUTH_CANCELLED;
  if (ended || (owner.auth_pending && !ap_auth_pending(&authorization))) {
    ap_owner_auth_finish(&owner); atomic_store(&redraw, true);
  }
}
static ap_auth_error_t cloud_begin(uint32_t epoch, const char *id,
    const char *payload, const char *tag, ap_auth_result_t *out, void *unused) {
  (void)unused;
  if (epoch != atomic_load(&observed_ble_epoch)) return AP_AUTH_NOT_FOUND;
  ap_identity_challenge_t challenge;
  ap_identity_result_t verified = ap_identity_verify_challenge(payload, strlen(payload),
                                                               tag, strlen(tag), &challenge);
  if (verified != AP_IDENTITY_OK) return verified == AP_IDENTITY_REJECTED
      ? AP_AUTH_REJECTED : AP_AUTH_UNAVAILABLE;
  lock();
  uint64_t now = now_ms(); auth_refresh_locked(now);
  ap_auth_error_t result = AP_AUTH_NOT_FOUND;
  if (epoch == atomic_load(&observed_ble_epoch)) {
    result = ap_auth_begin(&authorization, epoch, id, challenge.raw, tag, now,
                           ap_owner_auth_available(&owner), out);
    if (result == AP_AUTH_OK && ap_auth_pending(&authorization) && !owner.auth_pending) {
      pending_cue = AP_CUE_NONE;
      if (!ap_owner_auth_open(&owner, now)) {
        (void)ap_auth_cancel(&authorization, epoch, id, now, out);
        result = AP_AUTH_BUSY;
      }
    }
  }
  unlock(); atomic_store(&redraw, true); return result;
}
static ap_auth_error_t cloud_status(uint32_t epoch, const char *id, bool cancel,
                                    ap_auth_result_t *out, void *unused) {
  (void)unused;
  lock(); uint64_t now = now_ms(); auth_refresh_locked(now);
  ap_auth_error_t result = AP_AUTH_NOT_FOUND;
  if (epoch == atomic_load(&observed_ble_epoch)) {
    bool was_pending = ap_auth_pending(&authorization);
    result = cancel ? ap_auth_cancel(&authorization, epoch, id, now, out)
                    : ap_auth_status(&authorization, epoch, id, now, out);
    if (cancel && result == AP_AUTH_OK && was_pending && out->state == AP_AUTH_CANCELLED)
      pending_cue = AP_CUE_AUTH_CANCELLED;
    if (owner.auth_pending && !ap_auth_pending(&authorization)) ap_owner_auth_finish(&owner);
  }
  unlock(); atomic_store(&redraw, true); return result;
}
static bool prove(const uint8_t raw[AP_AUTH_PACKET_BYTES], char proof[65], void *unused) {
  (void)unused; return ap_identity_proof(raw, proof) == AP_IDENTITY_OK;
}
#ifdef AP_VALIDATION_BUILD
#include "product_validation.inc"
#endif
static void button(bsp_btn_t key, bsp_btn_ev_t event, void *unused) {
  (void)unused;
  if (event != BSP_BTN_PRESS && event != BSP_BTN_RELEASE) return;
#ifdef AP_VALIDATION_BUILD
  validation_physical(key,event);
#endif
  event_t e = {.kind = event == BSP_BTN_PRESS ? EVENT_KEY_DOWN : EVENT_KEY_UP,
               .key = (uint8_t)key, .ms = now_ms()};
  if (xQueueSend(events, &e, 0) != pdTRUE) atomic_store(&input_lost, true);
}
static void audio(ap_audio_event_t event, esp_err_t error, void *unused) {
  (void)unused;
  if (event == AP_AUDIO_READY || event == AP_AUDIO_PLAYING) return;
  /* The supervisor has already reclaimed the codec stack. Reliable terminal
   * delivery may block, but neither button nor capture callbacks do so. */
  event_t e = {.kind = EVENT_AUDIO, .code = (uint8_t)event,
               .error = error, .ms = now_ms()};
  xQueueSend(events, &e, portMAX_DELAY);
}
static int compare_key(int64_t utc_a, uint32_t seq_a, const char *id_a,
                       int64_t utc_b, uint32_t seq_b, const char *id_b) {
  if (utc_a != utc_b) return utc_a > utc_b ? 1 : -1;
  if (seq_a != seq_b) return seq_a > seq_b ? 1 : -1;
  return strcmp(id_a, id_b);
}
static int compare(const ap_record_t *a, const ap_record_t *b) {
  return compare_key(a->utc_ms, a->sequence, a->record_id,
                     b->utc_ms, b->sequence, b->record_id);
}
/* One candidate at a time: never place 80 full manifests on SRAM/stack. Focus
 * is a record ID and survives index changes after ACK/reclaim. */
static void select_record(int direction) {
  ap_record_t candidate, best = {0};
  bool found = false;
  size_t count = ap_store_count();
  for (size_t i = 0; i < count; i++) {
    if (ap_store_get_at(i, &candidate) != ESP_OK) break;
    int relative = selected.record_id[0] ? compare(&candidate, &selected) : 1;
    bool eligible = direction == 0 || (direction < 0 ? relative < 0 : relative > 0);
    if (eligible && (!found || (direction > 0 ? compare(&candidate, &best) < 0
                                            : compare(&candidate, &best) > 0))) {
      best = candidate; found = true;
    }
  }
  if (found) selected = best;
  else if (direction == 0 || !count) memset(&selected, 0, sizeof(selected));
}
static ap_owner_gate_state_t gate(void) {
  ap_owner_gate_state_t g = {.recording = AP_GATE_OK,
                             .has_record = selected.record_id[0] != 0};
  int64_t utc;
  lock();
  uint64_t now = now_ms();
  bool timed = ap_clock_now(&clock_state, now, &utc);
  int percent = fresh_battery_percent_locked(now);
  unlock();
  if (!timed) g.recording = AP_GATE_TIME;
  else if (percent >= 0 && percent <= 3) g.recording = AP_GATE_BATTERY;
  else if (!storage_ready) g.recording = AP_GATE_STORAGE;
  else {
    esp_err_t e = ap_store_prepare();
    if (e != ESP_OK) {
      if (e == ESP_ERR_NO_MEM)
        g.recording = ap_store_count() + ap_store_corrupt_count() >= ap_store_capacity()
                          ? AP_GATE_FULL : AP_GATE_BUSY;
      else g.recording = AP_GATE_STORAGE;
    }
  }
  return g;
}
static esp_err_t start_preview(void) {
  ap_record_t r = {.time_quality = AP_TIME_EXACT, .sample_rate = 16000,
                  .channels = 1, .frame_samples = 960, .bitrate = 12000};
  int64_t pressed;
  lock();
  r.monotonic_ms = now_ms();
  if (sequence == UINT32_MAX || !ap_clock_now(&clock_state, r.monotonic_ms, &r.utc_ms)) {
    unlock(); return ESP_ERR_INVALID_STATE;
  }
  r.sequence = ++sequence;
  r.tz_offset_min = clock_state.timezone_minutes;
  r.anchor_seq = clock_state.sequence;
  r.anchor_monotonic_ms = clock_state.monotonic_ms;
  r.anchor_utc_ms = clock_state.utc_ms;
  pressed = (int64_t)owner.pressed_ms[AP_KEY_OK] * 1000;
  unlock();
  memcpy(r.device_id, card_id, sizeof(card_id));
  memcpy(r.boot_id, boot_id, sizeof(boot_id));
  random_hex(r.record_id, 16);
  return ap_audio_preview(&r, pressed);
}
/* One header read per live record builds the four-row window. Only the nearest
 * newer and three nearest older compact keys are retained, never 80 manifests. */
static bool list_rows(ap_ui_model_t *view, const struct tm *today) {
  typedef struct {
    int64_t utc_ms;
    uint32_t sequence, valid_samples;
    int32_t tz_offset_min;
    char record_id[33];
  } list_entry_t;
  _Static_assert(AP_UI_ROWS == 4, "fixed list window budget");
  _Static_assert(sizeof(list_entry_t) <= 64, "compact list candidate budget");
  list_entry_t nearby[AP_UI_ROWS] = {0};
  bool newer = false, selected_seen = false;
  unsigned older_kept = 0, older_count = 0;
  if (!view->count || !selected.record_id[0])
    return ap_store_count() == view->count;
  for (size_t i = 0; i < view->count; i++) {
    ap_record_t r;
    if (ap_store_get_at(i, &r) != ESP_OK) return false;
    int relation = compare(&r, &selected);
    if (!relation) { selected_seen = true; continue; }
    list_entry_t entry = {.utc_ms = r.utc_ms, .sequence = r.sequence,
        .valid_samples = r.valid_samples, .tz_offset_min = r.tz_offset_min};
    memcpy(entry.record_id, r.record_id, sizeof(entry.record_id));
    if (relation > 0) {
      if (!newer || compare_key(entry.utc_ms, entry.sequence, entry.record_id,
          nearby[0].utc_ms, nearby[0].sequence, nearby[0].record_id) < 0) {
        nearby[0] = entry; newer = true;
      }
    } else {
      older_count++;
      unsigned at = 0;
      while (at < older_kept && compare_key(entry.utc_ms, entry.sequence, entry.record_id,
          nearby[at + 1].utc_ms, nearby[at + 1].sequence, nearby[at + 1].record_id) < 0) at++;
      if (at < AP_UI_ROWS - 1) {
        unsigned end = older_kept < AP_UI_ROWS - 1 ? older_kept : AP_UI_ROWS - 2;
        for (unsigned j = end; j > at; j--) nearby[j + 1] = nearby[j];
        nearby[at + 1] = entry;
        if (older_kept < AP_UI_ROWS - 1) older_kept++;
      }
    }
  }
  /* A concurrent count change or failed read must not make a partial window
   * authoritative. Caller retains its previous rows and retries the rebuild. */
  if (ap_store_count() != view->count) return false;
  list_entry_t focus = {.utc_ms = selected.utc_ms, .sequence = selected.sequence,
      .valid_samples = selected.valid_samples, .tz_offset_min = selected.tz_offset_min};
  memcpy(focus.record_id, selected.record_id, sizeof(focus.record_id));
  /* The legacy window starts at the nearest newer LIVE record when present.
   * If focus disappeared meanwhile, that walk skips it; only the no-newer
   * path still starts at the saved focus until coordinator refreshes it. */
  bool focus_visible = selected_seen || !newer;
  unsigned rows = (unsigned)focus_visible + (unsigned)newer + older_kept;
  if (rows > AP_UI_ROWS) rows = AP_UI_ROWS;
  static const char *week[] = {"日", "一", "二", "三", "四", "五", "六"};
  for (unsigned i = 0; i < rows; i++) {
    const list_entry_t *entry;
    unsigned ordinal;
    if (newer && i == 0) {
      entry = &nearby[0]; ordinal = older_count + 1u + (unsigned)selected_seen;
    } else if (focus_visible && i == (unsigned)newer) {
      entry = &focus; ordinal = older_count + 1u;
    } else {
      unsigned older = i - (unsigned)newer - (unsigned)focus_visible;
      entry = &nearby[older + 1u]; ordinal = older_count - older;
    }
    ap_ui_row_t *row = &view->rows[view->row_count++];
    time_t t = (time_t)(entry->utc_ms / 1000 + entry->tz_offset_min * 60);
    struct tm parts; gmtime_r(&t, &parts);
    snprintf(row->date, sizeof(row->date), "%02d/%02d（周%s）",
             parts.tm_mon + 1, parts.tm_mday, week[parts.tm_wday]);
    strftime(row->time, sizeof(row->time), "%H:%M", &parts);
    row->duration_sec = (uint16_t)((entry->valid_samples + 15999) / 16000);
    row->selected = focus_visible && i == (unsigned)newer;
    row->today = view->clock_known && today->tm_year == parts.tm_year && today->tm_yday == parts.tm_yday;
    row->ordinal = (uint16_t)ordinal;
  }
  return true;
}
static bool animation_allowed(const ap_owner_t *state) {
  /* Stopping ordinary feedback still belongs to that short cue. Preserve
   * overlapping bursts until capture/playback or another real exit begins. */
  return !state->auth_pending&&(state->owner==AP_OWNER_IDLE||
      (state->owner==AP_OWNER_AUDIO&&(state->job==AP_JOB_CUE||
          (state->job==AP_JOB_STOPPING&&state->stopping_from==AP_JOB_CUE))));
}
static bool render(void) {
  ap_owner_t state;ap_clock_t clock;uint16_t total,done;
  lock();state=owner;clock=clock_state;total=sync_total;done=sync_done;
  bool updating=receiving_update;
  int percent = fresh_battery_percent_locked(now_ms());
  unlock();
  ap_audio_metrics_t audio=ap_audio_metrics();
  ap_ui_model_t view={.page=state.page,.notice=state.notice,.asleep=state.asleep,
      .battery_percent=percent,.count=(uint16_t)ap_store_count(),
      .corrupt=(uint16_t)ap_store_corrupt_count(),.capacity=(uint16_t)ap_store_capacity(),
      .storage_ready=atomic_load(&storage_ready),.syncing=state.owner==AP_OWNER_SYNC,.receiving_update=updating,
      .recording=state.job==AP_JOB_RECORD || (state.job==AP_JOB_STOPPING && audio.record_metrics_valid),
      .playing=state.job==AP_JOB_PLAY,.record_samples=audio.samples,
      .playback_samples=audio.playback_samples,.playback_total_samples=audio.playback_total_samples,
      /* Short feedback shares the audio owner but must not destroy the current
       * confetti burst. Capture/playback and other owners still quiesce it. */
      .animation_allowed=animation_allowed(&state),
      .saved_ordinal=(uint16_t)ap_store_count(),.sync_total=total,.sync_done=done};
  view.saving=view.recording&&(audio.samples>=480000||state.job==AP_JOB_STOPPING);
  if(view.syncing&&view.count<=total)view.sync_done=(uint16_t)(total-view.count);
  memcpy(view.card_id,card_id,sizeof(card_id));(void)ap_firmware_version(view.firmware);
  int64_t utc=0;view.clock_known=ap_clock_now(&clock,now_ms(),&utc);struct tm today={0};
  if(view.clock_known){time_t t=(time_t)(utc/1000+clock.timezone_minutes*60);gmtime_r(&t,&today);strftime(view.clock,sizeof(view.clock),"%H:%M",&today);}
  bool list_visible=state.page==AP_PAGE_LIST&&!view.recording&&!view.syncing;
  int today_key=view.clock_known?today.tm_year*366+today.tm_yday:-1;
  bool rebuild=list_visible&&(view.count!=cached_live_count||strcmp(cached_selection,selected.record_id)||cached_today!=today_key);
  bool rows_ready = rebuild && list_rows(&view, &today);
  if(rows_ready){memcpy(cached_rows,view.rows,sizeof(cached_rows));cached_row_count=view.row_count;
    cached_live_count=view.count;memcpy(cached_selection,selected.record_id,sizeof(cached_selection));cached_today=today_key;}
  if(list_visible&&!rows_ready){memcpy(view.rows,cached_rows,sizeof(view.rows));view.row_count=cached_row_count;}
  if(atomic_exchange(&honor_ui_pending,false)){
    ap_honor_value_t honor={0};
    if(ap_honor_get(&honor)!=AP_HONOR_OK||!honor.revision||!ap_ui_set_honor(honor.group,honor.number))
      atomic_store(&honor_ui_pending,true);
    /* A later commit's true bit remains set, even if this read preceded it. */
  }
  if(!ap_ui_present(&view))return false;
  bsp_display_backlight(view.asleep?0:30);
  return true; /* Accepted by UI; this is not a display/DMA completion. */
}
/* Consume only this attempt's request. A callback may set redraw while the
 * model is built/presented; success must not erase that later request. */
static void present_pending(uint64_t *last_render, bool allow_periodic) {
  uint64_t now=now_ms();
  if(!atomic_exchange(&redraw,false)&&(!allow_periodic||now-*last_render<100))return;
  if(render())*last_render=now_ms();
  else atomic_store(&redraw,true);
}
/* Coordinator-only dispatch. Claim the same AUDIO/SYNC ownership as before,
 * but submit the lightweight audio job before any potentially slow rendering.
 * A playback STOP keeps AUDIO until its reliable terminal; this never borrows
 * TX just because the worker happens to have cleared its internal busy flag. */
static bool dispatch_pending_cue(void) {
  lock();
  ap_cue_t cue = pending_cue;
  bool sync_reject = cue==AP_CUE_REJECT&&owner.owner==AP_OWNER_SYNC&&!sync_cue_active;
  bool acquired = cue != AP_CUE_NONE && (sync_reject || ap_owner_acquire_cue(&owner));
  if(sync_reject)sync_cue_active=true;
  if(acquired)pending_cue=AP_CUE_NONE;
  unlock();
  if(acquired && ap_audio_cue(cue)!=ESP_OK){
    ap_owner_gate_state_t g=gate();
    lock();sync_cue_active=false;
    (void)ap_owner_audio_terminal(&owner,AP_TERM_FAILED,0,now_ms(),g);
    unlock();atomic_store(&redraw,true);
  }
  return acquired;
}
/* Coordinator-only: cancel obsolete intent on every business transition,
 * even if no intermediate model is accepted. This atomic request takes no
 * LVGL lock; recording/honor quiesce retain their separate locked barrier. */
static void cancel_inactive_burst(void) {
  lock();
  if(owner.page!=AP_PAGE_HONOR||owner.asleep||!animation_allowed(&owner))
    ap_ui_cancel_burst();
  unlock();
}
static bool actions(uint32_t a, const ap_auth_target_t *target) {
  esp_err_t result = ESP_OK;
#ifdef AP_VALIDATION_BUILD
  lock();a=validation_actions_locked(a);unlock();
#endif
  if (a & (AP_ACT_AUTH_APPROVE | AP_ACT_AUTH_CANCEL)) {
    lock(); auth_refresh_locked(now_ms());
    ap_auth_result_t auth_result = {0};
    uint32_t epoch = atomic_load(&observed_ble_epoch);
    if (owner.auth_pending && ap_auth_target_current(&authorization, target)) {
      ap_auth_error_t auth_error = AP_AUTH_OK;
      if (a & AP_ACT_AUTH_APPROVE) {
        auth_error = ap_auth_approve(&authorization, epoch, now_ms(), prove, NULL, &auth_result);
        if (auth_error != AP_AUTH_OK && ap_auth_pending(&authorization))
          (void)ap_auth_cancel(&authorization, epoch,
              authorization.entries[authorization.current].id, now_ms(), &auth_result);
      } else (void)ap_auth_cancel(&authorization, epoch,
          authorization.entries[authorization.current].id, now_ms(), &auth_result);
      pending_cue = auth_error == AP_AUTH_OK && auth_result.state == AP_AUTH_APPROVED
          ? AP_CUE_AUTH_APPROVED : AP_CUE_AUTH_CANCELLED;
      if (auth_error != AP_AUTH_OK) owner.notice = AP_NOTICE_ERROR;
      /* A disconnect racing proof calculation invalidates it before any
       * status callback can expose it to a later connection. */
      auth_refresh_locked(now_ms());
      ap_owner_auth_finish(&owner);
    }
    unlock(); a |= AP_ACT_RENDER;
  }
  if (a & (AP_ACT_TICK|AP_ACT_OPEN|AP_ACT_REJECT)) {
    lock();ap_cue_t requested=(a&AP_ACT_REJECT)?AP_CUE_REJECT:(a&AP_ACT_OPEN)?AP_CUE_OPEN:AP_CUE_TICK;
    if(pending_cue==AP_CUE_NONE||pending_cue==AP_CUE_TICK||pending_cue==AP_CUE_OPEN)pending_cue=requested;
    unlock();
  }
  if(a&AP_ACT_BURST_UP)ap_ui_burst(false);
  if(a&AP_ACT_BURST_DOWN)ap_ui_burst(true);
  if (a & AP_ACT_LATEST) select_record(0);
  /* Rows run newest to oldest: visual UP selects newer, DOWN selects older. */
  if (a & AP_ACT_PREVIOUS) select_record(1);
  if (a & AP_ACT_NEXT) select_record(-1);
  if (a & (AP_ACT_RECORD | AP_ACT_PLAY)) {
    lock(); pending_cue = AP_CUE_NONE; unlock();
  }
  if (a & AP_ACT_RECORD) { ap_ui_quiesce(); result = start_preview(); }
  if (a & AP_ACT_CONFIRM) ap_audio_confirm();
  if (a & AP_ACT_DISCARD) ap_audio_discard();
  else if (a & AP_ACT_STOP) ap_audio_stop();
  if (a & AP_ACT_PLAY) result = ap_audio_play(selected.record_id);
  if (result != ESP_OK) {
    ap_owner_gate_state_t g = gate();
    lock(); (void)ap_owner_audio_terminal(&owner, AP_TERM_FAILED, 0, now_ms(), g); unlock();
    a |= AP_ACT_RENDER;
  }
  /* RECORD/PLAY and stop/confirm/discard always take priority. In particular,
   * terminal-driven transitions can now start a held DOWN tick in this same
   * event iteration, before the coordinator's optional presentation attempt. */
  bool cue_dispatched=dispatch_pending_cue();
  cancel_inactive_burst();
  if (a & AP_ACT_RENDER) atomic_store(&redraw,true);
  return cue_dispatched;
}
static void coordinator(void *unused) {
  (void)unused;
  uint64_t last_render = 0, last_battery = 0;
  uint64_t ignore_keys_through = 0;
  bool maintenance_work = false;
  for (;;) {
    event_t e;
    bool received = xQueueReceive(events, &e, maintenance_work ? 0 : pdMS_TO_TICKS(20)) == pdTRUE;
    maintenance_work = false;
    bool cue_dispatched=false;
    bool periodic_present = false;
    ap_owner_gate_state_t g = gate();
    uint32_t a = 0;
    ap_auth_target_t target = {0};
    if (atomic_exchange(&input_lost, false)) {
      /* Lost edges cannot safely be reconstructed. Abort and wait terminal. */
      ignore_keys_through = now_ms();
      lock(); auth_refresh_locked(now_ms());
      if(pending_cue==AP_CUE_TICK||pending_cue==AP_CUE_OPEN)pending_cue=AP_CUE_NONE;
      a = ap_owner_input_lost(&owner);
#ifdef AP_VALIDATION_BUILD
      validation_action_generation=0;
#endif
      target = ap_auth_target(&authorization); unlock();
      cue_dispatched |= actions(a, &target);
      /* Never reset this queue: it may already contain the only reliable
       * audio terminal. Discard stale physical edges individually instead. */
    }
    if (received && (e.kind == EVENT_AUDIO || e.ms > ignore_keys_through)) {
      lock();
      auth_refresh_locked(now_ms());
      a=0;
#ifdef AP_VALIDATION_BUILD
      a=validation_guard_locked();
#endif
      if (e.kind == EVENT_AUDIO) {
        ap_owner_terminal_t t = e.code == AP_AUDIO_SAVED ? AP_TERM_SAVED :
            e.code == AP_AUDIO_DISCARDED ? AP_TERM_DISCARDED :
            e.code == AP_AUDIO_DONE ? AP_TERM_DONE : AP_TERM_FAILED;
        if(sync_cue_active&&owner.owner==AP_OWNER_SYNC){sync_cue_active=false;a=AP_ACT_RENDER;}
        else {sync_cue_active=false;a |= ap_owner_audio_terminal(&owner, t, ap_audio_metrics().samples, e.ms, g);}
#ifdef AP_VALIDATION_BUILD
        if(validation_terminals[t]!=UINT32_MAX)validation_terminals[t]++;
        validation_last_error=e.error;
#endif
      } else {
#ifdef AP_VALIDATION_BUILD
        a |= validation_button_locked(&e,g);
#else
        a |= ap_owner_button(&owner, (ap_owner_key_t)e.key,e.kind==EVENT_KEY_DOWN,e.ms,g);
#endif
      }
#ifdef AP_VALIDATION_BUILD
      if(validation_input.owns_gesture)a=ap_validation_input_actions(a);
      validation_action_generation=validation_input.owns_gesture?validation_input.generation:0;
#endif
      target = ap_auth_target(&authorization);
      unlock(); cue_dispatched |= actions(a, &target);
#ifdef AP_VALIDATION_BUILD
      if(e.kind==EVENT_AUDIO&&e.code==AP_AUDIO_SAVED&&selected.record_id[0]){
        lock();validation_last_saved=selected;validation_last_saved_valid=true;unlock();
      }
      validation_progress(g.recording);
#endif
    }
    /* Only an empty receive may advance thresholds/sleep: queued releases
     * retain their original event time and must not become long presses. */
    if (!received) {
      if (atomic_exchange(&refresh_selection, false)) {
        if (!selected.record_id[0] || ap_store_get(selected.record_id, &selected) != ESP_OK)
          select_record(0);
      }
      uint64_t now = now_ms();
      lock(); auth_refresh_locked(now); a=0;
#ifdef AP_VALIDATION_BUILD
      a=validation_guard_locked();
#endif
      a |= ap_owner_tick(&owner, now, ap_audio_metrics().samples, g);
#ifdef AP_VALIDATION_BUILD
      if(validation_input.owns_gesture)a=ap_validation_input_actions(a);
      validation_action_generation=validation_input.owns_gesture?validation_input.generation:0;
#endif
      if(owner.notice!=previous_notice){previous_notice=owner.notice;notice_since=now;}
      uint64_t notice_duration=(owner.notice==AP_NOTICE_SYNC_DONE||owner.notice==AP_NOTICE_SYNC_LOST)?3000:2000;
      if(owner.notice!=AP_NOTICE_NONE&&owner.notice!=AP_NOTICE_LIMIT&&now-notice_since>=notice_duration){owner.notice=AP_NOTICE_NONE;previous_notice=AP_NOTICE_NONE;a|=AP_ACT_RENDER;}
      /* A black screen needs no clock/progress refresh. Retain scheduled
       * retries for an honor update that could not acquire the display. */
      periodic_present = !owner.asleep || atomic_load(&honor_ui_pending);
      target = ap_auth_target(&authorization); unlock();
      cue_dispatched |= actions(a, &target);
#ifdef AP_VALIDATION_BUILD
      validation_progress(g.recording);
#endif
    }
    /* Drain already queued business/audio terminals first, but present as
     * soon as the queue is temporarily empty; no receive timeout is needed. */
    if(uxQueueMessagesWaiting(events))continue;
    present_pending(&last_render,periodic_present);
    if(received||cue_dispatched)continue; /* Keep audio ahead of optional idle work. */
    uint64_t now=now_ms();
    lock();bool battery_idle=owner.owner==AP_OWNER_IDLE&&!owner.auth_pending&&!owner.down[0]&&!owner.down[1]&&!owner.down[2];unlock();
    if(battery_idle&&now-last_battery>=30000){sample_battery();last_battery=now;}
    bool maintain = false;
    if (storage_ready && ap_store_maintenance_pending()) {
      lock();
      maintain = ap_owner_acquire_maintenance(&owner);
      unlock();
    }
    if (maintain) {
      esp_err_t result = ap_store_maintenance_step(&maintenance_work);
      lock(); ap_owner_release_maintenance(&owner); unlock();
      if (result != ESP_OK) {
        storage_ready = false; /* Ambiguous commit: require reboot scan. */
        atomic_store(&redraw, true);
        ESP_LOGE("product", "storage maintenance failed: %d", (int)result);
      }
      if (maintenance_work) vTaskDelay(1); /* Each step releases store + owner. */
    }
  }
}
esp_err_t product_app_start(const char id[13], bool ready) {
  if (!id || strlen(id) != 12 || events) return ESP_ERR_INVALID_STATE;
  memcpy(card_id, id, sizeof(card_id));
  random_hex(boot_id, 8); storage_ready = ready;
  ap_owner_init(&owner, now_ms()); ap_clock_reset(&clock_state);
#ifdef AP_VALIDATION_BUILD
  ap_validation_input_init(&validation_input);
#endif
  ap_auth_init(&authorization, atomic_load(&observed_ble_epoch));
  state_lock = xSemaphoreCreateMutex();
  events = xQueueCreate(24, sizeof(event_t));
  if (!state_lock || !events) return ESP_ERR_NO_MEM;
  esp_err_t ui = ap_ui_init(); if(ui != ESP_OK) return ui;
  ap_honor_result_t honor_result=ap_honor_init(AP_UI_FONTSET_ID,ap_ui_validate_honor);
  ap_honor_value_t honor={0};
  if(honor_result==AP_HONOR_OK&&ap_honor_get(&honor)==AP_HONOR_OK&&honor.revision)
    atomic_store(&honor_ui_pending,!ap_ui_set_honor(honor.group,honor.number));
  if(honor_result!=AP_HONOR_OK&&honor_result!=AP_HONOR_CREDENTIAL_UNAVAILABLE)
    ESP_LOGW("product","Honor load retained unavailable data: %d",(int)honor_result);
#if defined(AP_VALIDATION_HONOR_FIXTURE) && AP_VALIDATION_HONOR_FIXTURE
  esp_err_t fixture=validation_honor_fixture_apply(honor_result);
  if(fixture!=ESP_OK)return fixture; /* No coordinator or APV bridge on failure. */
#endif
  sample_battery();
  select_record(0);
  esp_err_t result = ap_audio_init(audio, NULL);
  if (result != ESP_OK) return result;
  ap_sync_config_t sync = {.cleanup_enabled=true, .acquire = sync_acquire, .release = sync_release,
      .set_time = set_time, .info = sync_info, .inventory = sync_inventory,
      .firmware_status = firmware_status,
#ifndef AP_VALIDATION_BUILD
      .firmware_restart = firmware_restart,
#if AP_LAYOUT_HAS_STAGE
      .staged_firmware_handoff = true,
      .firmware_enter_recovery = ap_handoff_staged_ready_esp() ? firmware_enter_recovery : NULL,
      .recovery_ota_status = ap_rs_esp_available() ? recovery_ota_status : NULL,
      .recovery_ota_reboot = ap_rs_esp_available() ? recovery_ota_reboot : NULL,
#else
      .firmware_enter_recovery = firmware_enter_recovery,
#endif
#endif
      .status_changed = sync_phase, .honor_set=honor_set,
      .cloud_begin = cloud_begin, .cloud_status = cloud_status,
      .ble_epoch_changed = ble_epoch_changed};
  if (xTaskCreate(coordinator, "ap_owner", 6144, NULL, 4, NULL) != pdPASS)
    return ESP_ERR_NO_MEM;
  result = ap_sync_init(&sync);
  if (result != ESP_OK) return result;
  result = bsp_button_init(button, NULL);
  if (result != ESP_OK) return result;
#ifdef AP_VALIDATION_BUILD
  const ap_validation_callbacks_t validation={.status=validation_status,.key=validation_key,
      .release=validation_release,.lease=validation_lease};
  result=ap_validation_start(&validation);
  if(result!=ESP_OK)return result;
#endif
  atomic_store(&redraw, true);
  return ESP_OK;
}
