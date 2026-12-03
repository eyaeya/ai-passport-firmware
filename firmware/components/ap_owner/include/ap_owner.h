#pragma once
#include <stdbool.h>
#include <stdint.h>

/* Pure business state. The adapter serializes every call with one mutex, then
 * executes returned actions after unlocking. Owner reservation precedes I/O. */
typedef enum { AP_OWNER_IDLE, AP_OWNER_AUDIO, AP_OWNER_SYNC,
               AP_OWNER_MAINTENANCE } ap_owner_kind_t;
typedef enum { AP_PAGE_LIST, AP_PAGE_STATUS, AP_PAGE_HONOR, AP_PAGE_AUTH } ap_owner_page_t;
typedef enum { AP_KEY_UP, AP_KEY_DOWN, AP_KEY_OK } ap_owner_key_t;
typedef enum { AP_GATE_OK, AP_GATE_TIME, AP_GATE_FULL, AP_GATE_STORAGE,
               AP_GATE_BUSY, AP_GATE_BATTERY } ap_owner_gate_t;
typedef enum { AP_NOTICE_NONE, AP_NOTICE_TIME, AP_NOTICE_FULL,
               AP_NOTICE_STORAGE, AP_NOTICE_BUSY, AP_NOTICE_SAVED,
               AP_NOTICE_SHORT, AP_NOTICE_ERROR, AP_NOTICE_LIMIT, AP_NOTICE_BATTERY, AP_NOTICE_SYNC,
               AP_NOTICE_SYNC_DONE, AP_NOTICE_SYNC_LOST, AP_NOTICE_UPDATE_READY, AP_NOTICE_UPDATE_LOST } ap_owner_notice_t;
typedef enum { AP_JOB_NONE, AP_JOB_PREVIEW, AP_JOB_RECORD, AP_JOB_PLAY,
               AP_JOB_STOPPING, AP_JOB_CUE } ap_owner_job_t;
typedef enum { AP_TERM_SAVED, AP_TERM_DISCARDED, AP_TERM_DONE,
               AP_TERM_FAILED } ap_owner_terminal_t;
typedef struct { ap_owner_gate_t recording; bool has_record; } ap_owner_gate_state_t;
enum {
  AP_ACT_RENDER = 1u << 0, AP_ACT_RECORD = 1u << 1,
  AP_ACT_STOP = 1u << 2, AP_ACT_DISCARD = 1u << 3,
  AP_ACT_PLAY = 1u << 4, AP_ACT_PREVIOUS = 1u << 5,
  AP_ACT_NEXT = 1u << 6, AP_ACT_LATEST = 1u << 7,
  AP_ACT_CONFIRM = 1u << 8, AP_ACT_AUTH_APPROVE = 1u << 9,
  AP_ACT_AUTH_CANCEL = 1u << 10, AP_ACT_BURST_UP = 1u << 11,
  AP_ACT_BURST_DOWN = 1u << 12, AP_ACT_TICK = 1u << 13,
  AP_ACT_OPEN = 1u << 14, AP_ACT_REJECT = 1u << 15
};
typedef struct {
  ap_owner_kind_t owner;
  ap_owner_page_t page;
  ap_owner_job_t job;
  ap_owner_job_t stopping_from;
  ap_owner_notice_t notice;
  bool down[3], long_fired[3], wake_only[3], asleep;
  bool release_latch, press_failed, press_from_play;
  bool preview_failed;
  bool auth_pending;
  ap_owner_page_t auth_return_page, honor_return_page;
  uint64_t auth_open_ms;
  uint64_t pressed_ms[3], last_activity_ms, feedback_until_ms;
  uint8_t deferred;
} ap_owner_t;
void ap_owner_init(ap_owner_t *s, uint64_t now_ms);
uint32_t ap_owner_button(ap_owner_t *s, ap_owner_key_t key, bool down,
                         uint64_t now_ms, ap_owner_gate_state_t gate);
uint32_t ap_owner_tick(ap_owner_t *s, uint64_t now_ms, uint32_t samples,
                       ap_owner_gate_state_t gate);
/* Terminal must only arrive after codec/DMA/resources are reclaimed. */
uint32_t ap_owner_audio_terminal(ap_owner_t *s, ap_owner_terminal_t terminal,
                                 uint32_t samples, uint64_t now_ms,
                                 ap_owner_gate_state_t gate);
uint32_t ap_owner_input_lost(ap_owner_t *s);
bool ap_owner_acquire_sync(ap_owner_t *s);
void ap_owner_release_sync(ap_owner_t *s);
bool ap_owner_acquire_maintenance(ap_owner_t *s);
void ap_owner_release_maintenance(ap_owner_t *s);
bool ap_owner_acquire_cue(ap_owner_t *s);
bool ap_owner_auth_available(const ap_owner_t *s);
bool ap_owner_auth_open(ap_owner_t *s, uint64_t now_ms);
void ap_owner_auth_finish(ap_owner_t *s);

/* Minimum visibility for a completed external result; not user activity. */
void ap_owner_feedback(ap_owner_t *s, uint64_t now_ms, uint32_t duration_ms);
