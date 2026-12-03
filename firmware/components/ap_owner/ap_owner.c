#include "ap_owner.h"
#include <string.h>

enum { DEFER_NONE, DEFER_TAP, DEFER_STOP_TAP, DEFER_RECORD, DEFER_PREVIOUS, DEFER_NEXT,
       DEFER_STATUS, DEFER_HONOR };
static bool any_down(const ap_owner_t *s) {
  return s->down[0] || s->down[1] || s->down[2];
}
static ap_owner_notice_t denied(ap_owner_gate_t g) {
  switch (g) {
  case AP_GATE_TIME: return AP_NOTICE_TIME;
  case AP_GATE_FULL: return AP_NOTICE_FULL;
  case AP_GATE_STORAGE: return AP_NOTICE_STORAGE;
  case AP_GATE_BUSY: return AP_NOTICE_BUSY;
  case AP_GATE_BATTERY: return AP_NOTICE_BATTERY;
  default: return AP_NOTICE_NONE;
  }
}
void ap_owner_init(ap_owner_t *s, uint64_t now) {
  memset(s, 0, sizeof(*s));
  s->last_activity_ms = now;
}
static uint32_t start_preview(ap_owner_t *s, ap_owner_gate_state_t gate) {
  if (gate.recording != AP_GATE_OK) return 0;
  s->owner = AP_OWNER_AUDIO;
  s->job = AP_JOB_PREVIEW;
  s->preview_failed=false;
  s->notice = AP_NOTICE_NONE;
  return AP_ACT_RECORD;
}
static uint32_t tap(ap_owner_t *s, ap_owner_gate_state_t gate) {
  if (s->wake_only[AP_KEY_OK]) return AP_ACT_RENDER;
  s->notice = AP_NOTICE_NONE;
  if (s->page != AP_PAGE_LIST) {
    s->page = s->page == AP_PAGE_HONOR ? s->honor_return_page : AP_PAGE_LIST;
    return AP_ACT_RENDER;
  }
  if (!gate.has_record) return AP_ACT_RENDER;
  s->owner = AP_OWNER_AUDIO;
  s->job = AP_JOB_PLAY;
  return AP_ACT_PLAY | AP_ACT_RENDER;
}
static uint32_t navigation(ap_owner_t *s, unsigned which) {
  s->notice = AP_NOTICE_NONE;
  switch (which) {
  case DEFER_PREVIOUS:
    if(s->page==AP_PAGE_HONOR)return AP_ACT_BURST_UP;
    if(s->page==AP_PAGE_STATUS)return 0;
    return AP_ACT_PREVIOUS | AP_ACT_RENDER;
  case DEFER_NEXT:
    if(s->page==AP_PAGE_HONOR)return AP_ACT_BURST_DOWN;
    if(s->page==AP_PAGE_STATUS)return 0;
    return AP_ACT_NEXT | AP_ACT_RENDER;
  case DEFER_STATUS:
    if(s->page==AP_PAGE_STATUS){s->page=AP_PAGE_LIST;return AP_ACT_RENDER|AP_ACT_OPEN;}
    s->page=AP_PAGE_STATUS;return AP_ACT_RENDER|AP_ACT_OPEN;
  case DEFER_HONOR:
    if(s->page==AP_PAGE_HONOR)return 0;
    s->honor_return_page=s->page;s->page=AP_PAGE_HONOR;return AP_ACT_RENDER|AP_ACT_OPEN;
  default: return 0;
  }
}
static uint32_t schedule_navigation(ap_owner_t *s, unsigned which) {
  if(s->owner==AP_OWNER_AUDIO&&s->job==AP_JOB_STOPPING&&
      (s->stopping_from==AP_JOB_PLAY||s->stopping_from==AP_JOB_CUE)){
    s->deferred=(uint8_t)which;
    return 0;
  }
  if (s->owner == AP_OWNER_AUDIO && (s->job == AP_JOB_PLAY || s->job == AP_JOB_CUE)) {
    s->deferred = (uint8_t)which;
    s->stopping_from=s->job;
    s->job = AP_JOB_STOPPING;
    return AP_ACT_STOP;
  }
  return s->owner == AP_OWNER_IDLE ? navigation(s, which) : 0;
}
static uint32_t hold(ap_owner_t *s, ap_owner_key_t key, uint64_t now,
                     ap_owner_gate_state_t gate) {
  if (!s->down[key] || s->long_fired[key] || now < s->pressed_ms[key]) return 0;
  uint64_t threshold = key == AP_KEY_OK ? 300 : 500;
  if (now - s->pressed_ms[key] < threshold) return 0;
  s->long_fired[key] = true;
  if(s->owner==AP_OWNER_SYNC){s->notice=AP_NOTICE_SYNC;s->press_failed=true;return AP_ACT_RENDER|AP_ACT_REJECT;}
  if(key==AP_KEY_UP&&s->wake_only[key])return 0;
  if (s->auth_pending && key != AP_KEY_OK) return 0;
  if(key!=AP_KEY_OK&&s->press_failed)return 0;
  if (key != AP_KEY_OK)
    return schedule_navigation(s, key == AP_KEY_UP ? DEFER_STATUS : DEFER_HONOR);
  if (s->release_latch || s->press_failed) return 0;
  if (s->preview_failed) {
    s->press_failed=true;s->notice=AP_NOTICE_ERROR;
    return AP_ACT_RENDER|AP_ACT_REJECT;
  }
  if (s->auth_pending) {
    /* Long OK never approves. Cancel first, then record only if the ordinary
     * time/storage gates allow it. This page has no speculative capture. */
    uint32_t actions = AP_ACT_AUTH_CANCEL | AP_ACT_RENDER;
    if (gate.recording == AP_GATE_OK) {
      actions |= start_preview(s, gate) | AP_ACT_CONFIRM;
      s->job = AP_JOB_RECORD; s->page = AP_PAGE_LIST;
    } else {s->notice = denied(gate.recording);actions |= AP_ACT_REJECT;}
    return actions;
  }
  if (s->job == AP_JOB_PREVIEW) {
    s->job = AP_JOB_RECORD;
    s->page = AP_PAGE_LIST;
    return AP_ACT_CONFIRM | AP_ACT_RENDER;
  }
  if(s->owner==AP_OWNER_AUDIO&&s->job==AP_JOB_CUE){
    /* A DOWN tick can still be in flight at the hold boundary. It must not
     * swallow a recording intent or a time/storage/battery rejection. */
    if(gate.recording!=AP_GATE_OK){
      s->notice=denied(gate.recording);s->press_failed=true;
      return AP_ACT_RENDER|AP_ACT_REJECT;
    }
    s->deferred=DEFER_RECORD;s->stopping_from=AP_JOB_CUE;s->job=AP_JOB_STOPPING;
    return AP_ACT_STOP|AP_ACT_RENDER;
  }
  if (s->owner == AP_OWNER_IDLE) {
    s->notice = denied(gate.recording);
    return AP_ACT_RENDER | AP_ACT_REJECT;
  }
  return 0;
}
uint32_t ap_owner_button(ap_owner_t *s, ap_owner_key_t key, bool down,
                         uint64_t now, ap_owner_gate_state_t gate) {
  if ((unsigned)key > AP_KEY_OK ||
      s->owner == AP_OWNER_MAINTENANCE || s->down[key] == down) return 0;
  if (s->owner==AP_OWNER_SYNC) {
    if(key!=AP_KEY_OK)return 0;
    if(down){s->down[key]=true;s->pressed_ms[key]=now;s->long_fired[key]=false;s->press_failed=true;return 0;}
    uint32_t a=hold(s,key,now,gate);s->down[key]=false;return a;
  }
  if (s->auth_pending && now <= s->auth_open_ms) return 0;
  if (down) {
    if (any_down(s)) return 0; /* The board has a single ADC ladder, no chords. */
    s->down[key] = true;
    s->pressed_ms[key] = now;
    s->long_fired[key] = false;
    s->wake_only[key] = s->asleep;
    s->last_activity_ms = now;
    uint32_t actions = s->asleep ? AP_ACT_LATEST | AP_ACT_RENDER : 0;
    s->asleep = false;
    if (s->auth_pending) return actions; /* Wait for a real short release. */
    actions|=AP_ACT_TICK; /* Press feedback, never deferred to key-up. */
    s->press_failed=false;
    if (key != AP_KEY_OK) {
      /* Release TX on DOWN so its tick does not wait for key-up. Navigation
       * remains a separate short/long intent after the old worker exits. */
      if(s->owner==AP_OWNER_AUDIO&&s->job==AP_JOB_PLAY){
        s->deferred=DEFER_NONE;s->stopping_from=AP_JOB_PLAY;s->job=AP_JOB_STOPPING;
        actions|=AP_ACT_STOP;
      }
      return actions;
    }
    s->press_failed = false;
    s->preview_failed = false;
    s->press_from_play = s->owner == AP_OWNER_AUDIO && s->job == AP_JOB_PLAY;
    if (s->release_latch) return actions;
    if (s->owner == AP_OWNER_IDLE) return actions | start_preview(s, gate);
    if (s->owner == AP_OWNER_AUDIO && (s->job == AP_JOB_PLAY || s->job == AP_JOB_CUE)) {
      s->deferred = DEFER_RECORD;
      s->stopping_from=s->job;
      s->job = AP_JOB_STOPPING;
      return actions | AP_ACT_STOP;
    }
    s->press_failed = true;
    return actions;
  }
  uint32_t actions = hold(s, key, now, gate);
  bool was_long = s->long_fired[key];
  s->down[key] = false;
  s->last_activity_ms = now;
  if (s->auth_pending && !was_long) {
    if (key == AP_KEY_OK) return actions | AP_ACT_AUTH_APPROVE;
    if (key == AP_KEY_UP) return actions | AP_ACT_AUTH_CANCEL;
    return actions;
  }
  if (key != AP_KEY_OK) {
    if (was_long || s->wake_only[key] || s->press_failed) return actions;
    return actions | schedule_navigation(s,
        key == AP_KEY_UP ? DEFER_PREVIOUS : DEFER_NEXT);
  }
  if (s->release_latch) {
    s->release_latch = false;
    s->notice = AP_NOTICE_NONE;
    return actions | AP_ACT_RENDER;
  }
  if (s->press_failed) return actions;
  if (s->job == AP_JOB_PREVIEW || s->job == AP_JOB_RECORD) {
    s->stopping_from=s->job;
    s->job = AP_JOB_STOPPING;
    if (!was_long) {
      s->deferred = s->press_from_play ? DEFER_STOP_TAP : DEFER_TAP;
      return actions | AP_ACT_DISCARD;
    }
    s->deferred = DEFER_NONE;
    return actions | AP_ACT_STOP;
  }
  if (s->job == AP_JOB_STOPPING && s->deferred == DEFER_RECORD) {
    if(was_long){
      s->deferred=DEFER_NONE;
      s->notice=gate.recording==AP_GATE_OK?AP_NOTICE_SHORT:denied(gate.recording);
      return actions|AP_ACT_RENDER;
    }
    s->deferred = s->press_from_play ? DEFER_STOP_TAP : DEFER_TAP;
    return actions;
  }
  if(s->job==AP_JOB_CUE&&!was_long){
    s->deferred=s->press_from_play?DEFER_STOP_TAP:DEFER_TAP;
    s->stopping_from=AP_JOB_CUE;s->job=AP_JOB_STOPPING;
    return actions|AP_ACT_STOP;
  }
  if (s->owner == AP_OWNER_IDLE && !was_long && !s->press_from_play)
    return actions | tap(s, gate);
  return actions;
}
uint32_t ap_owner_tick(ap_owner_t *s, uint64_t now, uint32_t samples,
                       ap_owner_gate_state_t gate) {
  if (s->owner == AP_OWNER_MAINTENANCE) return 0;
  if (s->owner == AP_OWNER_SYNC) return hold(s,AP_KEY_OK,now,gate);
  uint32_t actions = 0;
  for (unsigned k = 0; k < 3; k++) actions |= hold(s, (ap_owner_key_t)k, now, gate);
  if (s->owner == AP_OWNER_AUDIO && s->job == AP_JOB_RECORD && samples >= 480000) {
    s->release_latch = s->down[AP_KEY_OK];
    s->notice = AP_NOTICE_LIMIT;
    actions |= AP_ACT_RENDER;
  }
  if (s->owner == AP_OWNER_IDLE && !s->auth_pending && !any_down(s) && !s->asleep &&
      now >= s->feedback_until_ms && now >= s->last_activity_ms && now - s->last_activity_ms >= 15000) {
    s->asleep = true;
    actions |= AP_ACT_RENDER;
  }
  return actions;
}
uint32_t ap_owner_audio_terminal(ap_owner_t *s, ap_owner_terminal_t terminal,
                                 uint32_t samples, uint64_t now,
                                 ap_owner_gate_state_t gate) {
  if (s->owner != AP_OWNER_AUDIO) return 0;
  unsigned pending = s->deferred;
  ap_owner_job_t finished=s->job==AP_JOB_STOPPING?s->stopping_from:s->job;
  s->deferred = DEFER_NONE;
  s->owner = AP_OWNER_IDLE;
  s->job = AP_JOB_NONE;
  s->stopping_from=AP_JOB_NONE;
  if (terminal == AP_TERM_FAILED) {
    if(finished==AP_JOB_PREVIEW&&!s->press_failed){
      /* Speculation failed before a recording intent was confirmed. Keep
       * pure short-press semantics; a later hold still reports the error. */
      s->preview_failed=true;
      if(pending==DEFER_TAP)return tap(s,gate);
      if(pending==DEFER_STOP_TAP){s->notice=AP_NOTICE_NONE;return AP_ACT_RENDER;}
      return AP_ACT_RENDER;
    }
    if(finished!=AP_JOB_CUE){
      s->notice = AP_NOTICE_ERROR;
      s->press_failed = true;
      return AP_ACT_RENDER;
    }
    /* Feedback failure remains visible to audio diagnostics, but cannot
     * cancel an unrelated UI return/navigation or reinterpret a real save. */
  }
  if (terminal == AP_TERM_SAVED) {
    s->release_latch = samples >= 480000 && s->down[AP_KEY_OK];
    s->notice = s->release_latch ? AP_NOTICE_LIMIT : AP_NOTICE_SAVED;
    s->page = AP_PAGE_LIST;
    return AP_ACT_LATEST | AP_ACT_RENDER;
  }
  if (pending == DEFER_TAP) return tap(s, gate);
  if (pending == DEFER_STOP_TAP) {
    s->notice = AP_NOTICE_NONE;
    return AP_ACT_RENDER;
  }
  if (pending == DEFER_RECORD) {
    if (!s->down[AP_KEY_OK]) return AP_ACT_RENDER;
    uint32_t actions = start_preview(s, gate);
    if (s->long_fired[AP_KEY_OK]) {
      if (s->job == AP_JOB_PREVIEW) {
        s->job = AP_JOB_RECORD;
        actions |= AP_ACT_CONFIRM;
      } else s->notice = denied(gate.recording);
    } else actions |= hold(s, AP_KEY_OK, now, gate);
    return actions | AP_ACT_RENDER;
  }
  if (pending != DEFER_NONE) return navigation(s, pending);
  if (terminal == AP_TERM_DISCARDED) s->notice = AP_NOTICE_SHORT;
  return AP_ACT_RENDER;
}
uint32_t ap_owner_input_lost(ap_owner_t *s) {
  memset(s->down, 0, sizeof(s->down));
  s->deferred = DEFER_NONE;
  s->release_latch = false;
  s->press_failed = true;
  s->notice = AP_NOTICE_ERROR;
  if (s->auth_pending) return AP_ACT_RENDER | AP_ACT_AUTH_CANCEL;
  if (s->owner != AP_OWNER_AUDIO) return AP_ACT_RENDER;
  bool record = s->job == AP_JOB_PREVIEW || s->job == AP_JOB_RECORD;
  s->stopping_from=s->job;
  s->job = AP_JOB_STOPPING;
  return AP_ACT_RENDER | (record ? AP_ACT_DISCARD : AP_ACT_STOP);
}
bool ap_owner_acquire_sync(ap_owner_t *s) {
  if (s->owner != AP_OWNER_IDLE || any_down(s) || s->auth_pending) return false;
  s->owner = AP_OWNER_SYNC;
  s->asleep = false;
  return true;
}
void ap_owner_release_sync(ap_owner_t *s) {
  if (s->owner == AP_OWNER_SYNC) s->owner = AP_OWNER_IDLE;
}
bool ap_owner_acquire_maintenance(ap_owner_t *s) {
  if (s->owner != AP_OWNER_IDLE || any_down(s) || s->auth_pending) return false;
  s->owner = AP_OWNER_MAINTENANCE;
  return true;
}
void ap_owner_release_maintenance(ap_owner_t *s) {
  if (s->owner == AP_OWNER_MAINTENANCE) s->owner = AP_OWNER_IDLE;
}
bool ap_owner_auth_available(const ap_owner_t *s) {
  return s->owner == AP_OWNER_IDLE && !s->auth_pending && !any_down(s);
}
bool ap_owner_auth_open(ap_owner_t *s, uint64_t now) {
  if (!ap_owner_auth_available(s)) return false;
  s->auth_pending = true; s->auth_open_ms = now;
  s->auth_return_page = s->page; s->page = AP_PAGE_AUTH;
  s->asleep = false;
  return true;
}
void ap_owner_auth_finish(ap_owner_t *s) {
  if (!s->auth_pending) return;
  s->auth_pending = false;
  if (s->page == AP_PAGE_AUTH) s->page = s->auth_return_page;
  /* Leave the actual held key state intact: a held OK cannot become a fresh
   * press on the restored page after timeout/disconnect/cancellation. */
  if (s->down[AP_KEY_OK] && !(s->owner == AP_OWNER_AUDIO &&
      (s->job == AP_JOB_PREVIEW || s->job == AP_JOB_RECORD))) s->press_failed = true;
}

bool ap_owner_acquire_cue(ap_owner_t *s) {
  /* Press feedback is allowed while a key remains down. Auth and synchronization
   * still reserve their own paths; a cue owns AUDIO until its real terminal. */
  if(s->owner!=AP_OWNER_IDLE||s->auth_pending)return false;
  s->owner = AP_OWNER_AUDIO; s->job = AP_JOB_CUE;
  return true;
}

void ap_owner_feedback(ap_owner_t *s, uint64_t now, uint32_t duration) {
  uint64_t end=UINT64_MAX-now<duration?UINT64_MAX:now+duration;
  if(end>s->feedback_until_ms)s->feedback_until_ms=end;
  s->asleep=false;
}
