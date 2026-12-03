#include "bsp_display_perf.h"
#include <limits.h>
#include <string.h>
#if !defined(AP_VALIDATION_BUILD) || AP_VALIDATION_BUILD != 1
#error "Display perf is validation-only"
#endif
enum { READY=1, ACTIVE=2, PENDING=4, SATURATED=8 };
static void inc(bsp_display_perf_state_t *s,uint32_t *v) {
    if(*v==UINT32_MAX)s->value.flags|=SATURATED;else ++*v;
}
static uint32_t elapsed(bsp_display_perf_state_t *s,uint64_t from,uint64_t now) {
    if(now<from){inc(s,&s->value.anomalies);return 0;}
    if(now-from>UINT32_MAX){s->value.flags|=SATURATED;return UINT32_MAX;}
    return (uint32_t)(now-from);
}
static void maximum(uint32_t *v,uint32_t n){if(n>*v)*v=n;}
static void add_total(bsp_display_perf_state_t *s,uint64_t *v,uint32_t n) {
    if(UINT64_MAX-*v<n){*v=UINT64_MAX;s->value.flags|=SATURATED;}else *v+=n;
}
void bsp_display_perf_init(bsp_display_perf_state_t *s,uint16_t w,uint16_t h,uint16_t lines) {
    memset(s,0,sizeof(*s));s->value.width=w;s->value.height=h;s->value.buffer_lines=lines;s->value.flags=READY;
}
void bsp_display_perf_render(bsp_display_perf_state_t *s,uint64_t now,uint32_t cpu_mhz){
    s->render_start_us=now;s->value.last_render_cpu_mhz=cpu_mhz;
}
void bsp_display_perf_submit(bsp_display_perf_state_t *s,uint64_t now,int32_t x1,int32_t y1,int32_t x2,int32_t y2,bool last) {
    if(s->value.flags&PENDING){inc(s,&s->value.anomalies);return;}
    if(!(s->value.flags&ACTIVE)) {
        s->value.flags|=ACTIVE;s->value.active_start_us=s->render_start_us;
        s->cycle_flushes=0;s->cycle_pixels=0;s->next_row=0;s->full_coverage=true;
        inc(s,&s->value.refresh_cycles_started);
    }
    if(x1!=0||x2!=(int32_t)s->value.width-1||y1!=s->next_row||y2<y1||y2>=s->value.height)s->full_coverage=false;
    s->next_row=y2+1;
    if(x1>=0&&y1>=0&&x2>=x1&&y2>=y1&&x2<s->value.width&&y2<s->value.height) {
        uint32_t pixels=(uint32_t)(x2-x1+1)*(uint32_t)(y2-y1+1);
        if(UINT32_MAX-s->cycle_pixels<pixels){s->cycle_pixels=UINT32_MAX;s->value.flags|=SATURATED;}
        else s->cycle_pixels+=pixels;
    } else inc(s,&s->value.anomalies);
    inc(s,&s->cycle_flushes);inc(s,&s->value.flush_submitted);
    s->flush_start_us=now;s->last=last;s->value.flags|=PENDING;
}
void bsp_display_perf_complete(bsp_display_perf_state_t *s,uint64_t now) {
    if(!(s->value.flags&PENDING)){inc(s,&s->value.anomalies);return;}
    s->value.flags&=~PENDING;inc(s,&s->value.flush_completed);
    uint32_t flush_us=elapsed(s,s->flush_start_us,now);
    maximum(&s->value.flush_max_us,flush_us);add_total(s,&s->value.flush_total_us,flush_us);
    if(!s->last)return;
    uint32_t duration=elapsed(s,s->value.active_start_us,now);
    s->value.last_cycle_us=duration;maximum(&s->value.max_cycle_us,duration);
    add_total(s,&s->value.completed_total_us,duration);
    if(s->value.refresh_cycles_completed) {
        s->value.last_complete_gap_us=elapsed(s,s->value.last_completed_us,now);
        maximum(&s->value.max_complete_gap_us,s->value.last_complete_gap_us);
    }
    s->value.last_completed_us=now;s->value.last_cycle_flushes=s->cycle_flushes;s->value.last_cycle_pixels=s->cycle_pixels;
    inc(s,&s->value.refresh_cycles_completed);
    if(s->full_coverage&&s->next_row==s->value.height)inc(s,&s->value.fullscreen_cycles_completed);
    s->value.flags&=~ACTIVE;s->value.active_start_us=0;
}
void bsp_display_perf_draw(bsp_display_perf_state_t *s){inc(s,&s->value.draw_main_calls);}
void bsp_display_perf_draw_duration(bsp_display_perf_state_t *s,uint64_t start,uint64_t end){
    uint32_t us=elapsed(s,start,end);add_total(s,&s->value.draw_total_us,us);maximum(&s->value.draw_max_us,us);
}
void bsp_display_perf_lock_timeout(bsp_display_perf_state_t *s){inc(s,&s->value.lock_timeouts);}

static void phase_inc(bsp_display_phase_state_t *s,uint32_t *value) {
    if(*value==UINT32_MAX)s->value.flags|=BSP_DISPLAY_PHASE_SATURATED;else ++*value;
}
void bsp_display_phase_init(bsp_display_phase_state_t *s,bool enabled) {
    memset(s,0,sizeof(*s));
    if(enabled)s->value.flags=BSP_DISPLAY_PHASE_ENABLED;
}
void bsp_display_phase_begin(bsp_display_phase_state_t *s,unsigned phase,uint64_t now) {
    if(!(s->value.flags&BSP_DISPLAY_PHASE_ENABLED))return;
    if(phase>=BSP_DISPLAY_PHASE_COUNT){phase_inc(s,&s->value.pair_errors);return;}
    uint32_t bit=UINT32_C(1)<<phase;
    if(s->value.open_mask&bit) {
        /* Discard this new start and poison the original pair. Its end cannot
         * accidentally commit a nested duration as a successful observation. */
        phase_inc(s,&s->value.pair_errors);phase_inc(s,&s->value.discarded_pairs);
        s->poisoned_mask|=bit;return;
    }
    s->start_us[phase]=now;s->value.open_mask|=bit;
}
void bsp_display_phase_end(bsp_display_phase_state_t *s,unsigned phase,uint64_t now) {
    if(!(s->value.flags&BSP_DISPLAY_PHASE_ENABLED))return;
    if(phase>=BSP_DISPLAY_PHASE_COUNT){phase_inc(s,&s->value.pair_errors);return;}
    uint32_t bit=UINT32_C(1)<<phase;
    if(!(s->value.open_mask&bit)){phase_inc(s,&s->value.pair_errors);return;}
    s->value.open_mask&=~bit;
    if(s->poisoned_mask&bit) {
        s->poisoned_mask&=~bit;phase_inc(s,&s->value.discarded_pairs);return;
    }
    if(now<s->start_us[phase]) {
        phase_inc(s,&s->value.pair_errors);phase_inc(s,&s->value.discarded_pairs);return;
    }
    uint64_t elapsed_us=now-s->start_us[phase];
    bsp_display_phase_metric_t *m=&s->value.metrics[phase];phase_inc(s,&m->count);
    uint32_t maximum_us=elapsed_us>UINT32_MAX?UINT32_MAX:(uint32_t)elapsed_us;
    if(elapsed_us>UINT32_MAX)s->value.flags|=BSP_DISPLAY_PHASE_SATURATED;
    if(maximum_us>m->max_us)m->max_us=maximum_us;
    if(UINT64_MAX-m->total_us<elapsed_us){m->total_us=UINT64_MAX;s->value.flags|=BSP_DISPLAY_PHASE_SATURATED;}
    else m->total_us+=elapsed_us;
}
void bsp_display_phase_boundary(bsp_display_phase_state_t *s) {
    if(!(s->value.flags&BSP_DISPLAY_PHASE_ENABLED))return;
    for(unsigned i=0;i<BSP_DISPLAY_PHASE_COUNT;i++)if(s->value.open_mask&(UINT32_C(1)<<i)) {
        phase_inc(s,&s->value.pair_errors);phase_inc(s,&s->value.discarded_pairs);
    }
    s->value.open_mask=0;s->poisoned_mask=0;
}
