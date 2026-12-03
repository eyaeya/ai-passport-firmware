/* Included only by the ai_passport_val compilation of product_app.c. No USB
 * callback executes owner actions; all synthetic input goes through events. */
#include "ap_validation.h"
#include "ap_validation_input.h"
#include "ap_metrics.h"
#include <limits.h>
static ap_validation_input_t validation_input;
static atomic_uint validation_physical_mask;
static atomic_bool validation_physical_preempt;
static uint64_t validation_snapshot_ms;
static uint64_t validation_lease_deadline;
static uint32_t validation_stack_bytes, validation_gate, validation_action_generation;
static uint32_t validation_terminals[4];
static int32_t validation_last_error;
static ap_record_t validation_last_saved;
static bool validation_last_saved_valid;
static uint32_t validation_u32(uint64_t value){return value>UINT32_MAX?UINT32_MAX:(uint32_t)value;}
static void validation_put32(uint8_t *out,uint32_t value){for(unsigned i=0;i<4;i++)out[i]=(uint8_t)(value>>(8*i));}
static void validation_put64(uint8_t *out,uint64_t value){for(unsigned i=0;i<8;i++)out[i]=(uint8_t)(value>>(8*i));}
static uint8_t validation_owner_mask(void){return (uint8_t)(owner.down[0]|(owner.down[1]<<1)|(owner.down[2]<<2));}
static void validation_physical(bsp_btn_t key,bsp_btn_ev_t event){
  unsigned bit=1u<<(unsigned)key;
  if(event==BSP_BTN_PRESS)atomic_fetch_or(&validation_physical_mask,bit);
  else atomic_fetch_and(&validation_physical_mask,~bit);
  atomic_store(&validation_physical_preempt,true);
}
/* Same lock as auth/owner. Execute this before button, tick AND terminal;
 * an expired deferred record must never survive into an audio terminal. */
static uint32_t validation_guard_locked(void){
  if((validation_input.pending||validation_input.owns_gesture||validation_input.consumed_mask)&&
      (!validation_lease_deadline||now_ms()>=validation_lease_deadline)){
    validation_lease_deadline=0;(void)ap_validation_input_release(&validation_input);
  }
  if(atomic_exchange(&validation_physical_preempt,false))
    (void)ap_validation_input_release(&validation_input);
  if(ap_validation_input_drain(&validation_input,owner.auth_pending)){
    /* Revocation drops only feedback from the old synthetic gesture. A
     * pending sync/auth result belongs to its own completed operation. */
    if(pending_cue==AP_CUE_TICK||pending_cue==AP_CUE_OPEN)pending_cue=AP_CUE_NONE;
    if(validation_owner_mask()||owner.owner==AP_OWNER_AUDIO)
      return ap_validation_input_actions(ap_owner_input_lost(&owner));
  }
  return 0;
}
static uint32_t validation_button_locked(const event_t *e,ap_owner_gate_state_t gate){
  bool synthetic=e->source==1;
  if(synthetic&&ap_validation_input_consume(&validation_input,e->generation,e->key,
      e->kind==EVENT_KEY_DOWN,owner.auth_pending,atomic_load(&validation_physical_mask)!=0||
      atomic_load(&validation_physical_preempt)))return 0;
  uint32_t result=ap_owner_button(&owner,(ap_owner_key_t)e->key,e->kind==EVENT_KEY_DOWN,e->ms,gate);
  return synthetic?ap_validation_input_actions(result):result;
}
static uint32_t validation_actions_locked(uint32_t actions){
  uint32_t generation=validation_action_generation;
  uint32_t cleanup=validation_guard_locked();
  if(generation&&(generation!=validation_input.generation||!validation_input.owns_gesture))
    actions&=AP_ACT_RENDER|AP_ACT_STOP|AP_ACT_DISCARD|AP_ACT_LATEST;
  if(generation)actions=ap_validation_input_actions(actions);
  return actions|cleanup;
}
static uint32_t validation_release(void *unused){
  (void)unused;lock();uint32_t generation=ap_validation_input_release(&validation_input);unlock();return generation;
}
static void validation_lease(uint64_t deadline,void *unused){
  (void)unused;lock();validation_lease_deadline=deadline;unlock();
}
static uint16_t validation_key(uint8_t key,bool down,uint32_t seq,uint32_t *generation,void *unused){
  (void)unused;
  if(!events||!state_lock)return APV_UNAVAILABLE;
  lock();auth_refresh_locked(now_ms());
  if(!validation_lease_deadline||now_ms()>=validation_lease_deadline){unlock();return APV_STALE_INPUT;}
  bool physical=atomic_load(&validation_physical_mask)||atomic_load(&validation_physical_preempt)||
      (!validation_input.owns_gesture&&validation_owner_mask());
  uint16_t result=ap_validation_input_queue(&validation_input,key,down,seq,owner.auth_pending,physical);
  if(!result){
    event_t e={.kind=down?EVENT_KEY_DOWN:EVENT_KEY_UP,.key=key,.source=1,
        .generation=validation_input.generation,.ms=now_ms()};
    if(xQueueSend(events,&e,0)!=pdTRUE){ap_validation_input_queue_failed(&validation_input);result=APV_QUEUE_FULL;}
  }
  *generation=validation_input.exhausted?0:validation_input.generation;
  unlock();return result;
}
static void validation_status(uint8_t out[APV_PAYLOAD_MAX],void *unused){
  (void)unused;
  ap_metrics_snapshot_t m=ap_metrics_sample();ap_audio_metrics_t a=ap_audio_metrics();
  size_t live=ap_store_count(),corrupt=ap_store_corrupt_count(),free=ap_store_free_count();
  memset(out,0,APV_PAYLOAD_MAX);
  lock();
  validation_put64(out,now_ms());
  int64_t utc;bool timed=ap_clock_now(&clock_state,now_ms(),&utc);
  validation_put64(out+8,validation_snapshot_ms);
  uint32_t flags=(atomic_load(&storage_ready)?1u:0)|(timed?2u:0)|(owner.auth_pending?4u:0)|
      (ap_audio_busy()?8u:0)|(validation_input.abort_pending?16u:0)|(validation_last_saved_valid?32u:0);
  validation_put32(out+16,flags);out[20]=(uint8_t)owner.owner;out[21]=(uint8_t)owner.job;
  out[22]=(uint8_t)owner.page;out[23]=(uint8_t)owner.notice;
  out[24]=validation_owner_mask();out[25]=(uint8_t)atomic_load(&validation_physical_mask);
  out[26]=validation_input.queued_mask;out[27]=validation_input.consumed_mask;
  out[28]=(uint8_t)live;out[29]=(uint8_t)(live>>8);out[30]=(uint8_t)corrupt;out[31]=(uint8_t)(corrupt>>8);
  validation_put32(out+32,a.samples);validation_put32(out+36,a.playback_samples);validation_put32(out+40,a.playback_total_samples);
  for(unsigned i=0;i<4;i++)validation_put32(out+44+4*i,validation_terminals[i]);
  validation_put32(out+60,(uint32_t)validation_last_error);
  validation_put32(out+92,validation_stack_bytes);
  validation_put32(out+104,(validation_stack_bytes?1u:0)|(a.worker_stack_valid?2u:0)|
      (a.capture_stack_valid?4u:0)|(a.record_metrics_valid?8u:0));
  validation_put32(out+136,validation_input.rejected);
  validation_put32(out+144,validation_input.last_sequence);validation_put32(out+148,validation_input.last_result);
  validation_put32(out+160,validation_gate);
  size_t capacity=ap_store_capacity();out[164]=(uint8_t)capacity;out[165]=(uint8_t)(capacity>>8);
  out[166]=(uint8_t)free;out[167]=(uint8_t)(free>>8);
  if(validation_last_saved_valid){
    const ap_record_t *r=&validation_last_saved;
    validation_put32(out+168,r->sequence);validation_put32(out+172,r->valid_samples);
    validation_put32(out+176,r->packet_count);validation_put32(out+180,r->byte_length);
    validation_put32(out+184,r->pre_skip);validation_put32(out+188,r->pcm_peak);
    validation_put32(out+192,r->start_cue_sample);validation_put32(out+196,r->start_cue_samples);
    validation_put32(out+200,r->warn_cue_sample);validation_put32(out+204,r->warn_cue_samples);
    validation_put32(out+208,r->processing_flags);validation_put32(out+212,(uint32_t)r->time_quality);
    validation_put64(out+216,(uint64_t)r->utc_ms);
  }
  unlock();
  validation_put32(out+64,validation_u32(m.free_internal));validation_put32(out+68,validation_u32(m.min_internal));
  validation_put32(out+72,validation_u32(m.largest_internal));validation_put32(out+76,validation_u32(m.free_dma));
  validation_put32(out+80,validation_u32(m.largest_dma));validation_put32(out+84,m.allocation_failures);
  validation_put32(out+88,m.reset_reason);validation_put32(out+96,a.worker_stack_bytes);
  validation_put32(out+100,a.capture_stack_bytes);validation_put32(out+108,a.rx_overflows);
  validation_put32(out+112,a.queue_peak);validation_put32(out+116,validation_u32(a.encode_max_us));
  validation_put32(out+120,validation_u32(a.write_max_us));validation_put32(out+124,validation_u32(a.ready_latency_us));
  validation_put32(out+128,validation_u32(a.save_latency_us));validation_put32(out+132,a.cue_errors);
}
static void validation_progress(ap_owner_gate_t gate){
  uint32_t stack=uxTaskGetStackHighWaterMark(NULL);
  lock();validation_snapshot_ms=now_ms();validation_stack_bytes=stack;validation_gate=(uint32_t)gate;unlock();
}

#if defined(AP_VALIDATION_HONOR_FIXTURE) && AP_VALIDATION_HONOR_FIXTURE
#include "../validation/main/honor_fixture.inc"
#endif
