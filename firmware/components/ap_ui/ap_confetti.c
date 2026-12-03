/* Fixed-point adaptation of canvas-confetti-inspired prototype physics.
 * See THIRD-PARTY.md and LICENSE.confetti (ISC). No browser runtime copied. */
#include "ap_confetti.h"
#include <string.h>
static const int16_t sine[256] = {
  0,804,1608,2410,3212,4011,4808,5602,6393,7179,7962,8739,9512,10278,11039,11793,
  12539,13279,14010,14732,15446,16151,16846,17530,18204,18868,19519,20159,20787,21403,22005,22594,
  23170,23731,24279,24811,25329,25832,26319,26790,27245,27683,28105,28510,28898,29268,29621,29956,
  30273,30571,30852,31113,31356,31580,31785,31971,32137,32285,32412,32521,32609,32678,32728,32757,
  32767,32757,32728,32678,32609,32521,32412,32285,32137,31971,31785,31580,31356,31113,30852,30571,
  30273,29956,29621,29268,28898,28510,28105,27683,27245,26790,26319,25832,25329,24811,24279,23731,
  23170,22594,22005,21403,20787,20159,19519,18868,18204,17530,16846,16151,15446,14732,14010,13279,
  12539,11793,11039,10278,9512,8739,7962,7179,6393,5602,4808,4011,3212,2410,1608,804,
  0,-804,-1608,-2410,-3212,-4011,-4808,-5602,-6393,-7179,-7962,-8739,-9512,-10278,-11039,-11793,
  -12539,-13279,-14010,-14732,-15446,-16151,-16846,-17530,-18204,-18868,-19519,-20159,-20787,-21403,-22005,-22594,
  -23170,-23731,-24279,-24811,-25329,-25832,-26319,-26790,-27245,-27683,-28105,-28510,-28898,-29268,-29621,-29956,
  -30273,-30571,-30852,-31113,-31356,-31580,-31785,-31971,-32137,-32285,-32412,-32521,-32609,-32678,-32728,-32757,
  -32767,-32757,-32728,-32678,-32609,-32521,-32412,-32285,-32137,-31971,-31785,-31580,-31356,-31113,-30852,-30571,
  -30273,-29956,-29621,-29268,-28898,-28510,-28105,-27683,-27245,-26790,-26319,-25832,-25329,-24811,-24279,-23731,
  -23170,-22594,-22005,-21403,-20787,-20159,-19519,-18868,-18204,-17530,-16846,-16151,-15446,-14732,-14010,-13279,
  -12539,-11793,-11039,-10278,-9512,-8739,-7962,-7179,-6393,-5602,-4808,-4011,-3212,-2410,-1608,-804
};
_Static_assert(sizeof(ap_confetti_particle_t) <= 32, "bounded particle");
_Static_assert(sizeof(ap_confetti_t) <= 3072, "animation state budget");
int16_t ap_confetti_sin(uint16_t angle) { return sine[angle >> 8]; }
static uint32_t random_next(ap_confetti_t *s) {
  uint32_t x=s->random; x^=x<<13; x^=x>>17; x^=x<<5;
  s->random=x?x:1; return s->random;
}
static unsigned between(ap_confetti_t *s,unsigned low,unsigned high) {
  return low+random_next(s)%(high-low+1);
}
static ap_confetti_particle_t *slot(ap_confetti_t *s) {
  unsigned oldest=s->cursor;
  for(unsigned offset=0;offset<AP_CONFETTI_CAPACITY;offset++) {
    unsigned i=(s->cursor+offset)%AP_CONFETTI_CAPACITY;
    if(!s->particles[i].life_ms){s->cursor=(uint8_t)((i+1)%AP_CONFETTI_CAPACITY);return &s->particles[i];}
    if(s->particles[i].age_ms>s->particles[oldest].age_ms) oldest=i;
  }
  s->cursor=(uint8_t)((oldest+1)%AP_CONFETTI_CAPACITY);
  return &s->particles[oldest];
}
static void burst(ap_confetti_t *s,bool down,bool automatic,uint64_t now) {
  if(!s->active)return;
  unsigned count=down?32:24;
  int center=down?(int)between(s,100,140):automatic?(int)between(s,35,205):120;
  for(unsigned i=0;i<count;i++) {
    ap_confetti_particle_t *p=slot(s);
    int degrees=down?150-(int)((i*120+between(s,0,119))/count):249+(int)between(s,0,42);
    int speed=(int)between(s,down?8:23,down?12:28)*256;
    speed=speed*(int)between(s,86,110)/100;
    uint16_t angle=(uint16_t)(degrees*65536/360);
    *p=(ap_confetti_particle_t){
      .x=(center+(down?((int)(i*84/count)-42):(int)between(s,0,28)-14))*256,
      .y=(down?1:277)*256,
      .vx=speed*ap_confetti_sin((uint16_t)(angle+16384))/32768,
      .vy=speed*ap_confetti_sin(angle)/32768,
      .life_ms=(uint16_t)between(s,2200,2500),
      .angle=(uint16_t)random_next(s),.flip=(uint16_t)random_next(s),
      .spin=(uint8_t)between(s,3,9),.flip_step=(uint8_t)between(s,6,10),
      .width=(uint8_t)between(s,4,8),.height=(uint8_t)between(s,6,12),
      .color=(uint8_t)(i%5),.downward=(uint8_t)down};
  }
  s->auto_ms=now;
}
void ap_confetti_start(ap_confetti_t *s,uint64_t now,uint32_t seed) {
  memset(s,0,sizeof(*s));s->active=true;s->random=seed?seed:1;s->last_ms=now;
  burst(s,false,true,now);
}
void ap_confetti_stop(ap_confetti_t *s) { memset(s,0,sizeof(*s)); }
void ap_confetti_burst(ap_confetti_t *s,bool down,uint64_t now) { burst(s,down,false,now); }
void ap_confetti_step(ap_confetti_t *s,uint64_t now) {
  if(!s->active)return;
  uint64_t elapsed=now>=s->last_ms?now-s->last_ms:0;s->last_ms=now;
  for(unsigned i=0;i<AP_CONFETTI_CAPACITY;i++) {
    ap_confetti_particle_t *p=&s->particles[i];if(!p->life_ms)continue;
    if(elapsed>=p->life_ms-p->age_ms){p->life_ms=0;continue;}
    p->age_ms+=(uint16_t)elapsed;
    /* At most 50 bounded physics substeps, never render/catch up extra frames. */
    uint32_t remain=(uint32_t)elapsed;
    while(remain){uint32_t dt=remain>50?50:remain;remain-=dt;
      p->x+=(int32_t)((int64_t)p->vx*dt/50);
      p->y+=(int32_t)((int64_t)p->vy*dt/50);
      p->vx=p->vx*(int32_t)(5000-6*dt)/5000;
      p->vy=p->vy*(int32_t)(5000-4*dt)/5000+(int32_t)((p->downward?92:179)*dt/50);
      p->angle+=(uint16_t)(p->spin*256u*dt/50);p->flip+=(uint16_t)(p->flip_step*256u*dt/50);
    }
  }
  if(now>=s->auto_ms && now-s->auto_ms>=3000)burst(s,false,true,now);
}
unsigned ap_confetti_count(const ap_confetti_t *s) {
  unsigned n=0;for(unsigned i=0;i<AP_CONFETTI_CAPACITY;i++)n+=s->particles[i].life_ms!=0;return n;
}
