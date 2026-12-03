#include "recovery_clock.h"
#include <string.h>
static uint32_t le32(const uint8_t *p)
{ return (uint32_t)p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24; }
static uint64_t le64(const uint8_t *p)
{ return (uint64_t)le32(p) | (uint64_t)le32(p+4)<<32; }
void ap_recovery_clock_init(ap_recovery_clock_t *clock, uint32_t nonce)
{
    if (!clock) return;
    memset(clock,0,sizeof(*clock));
    clock->nonce=nonce;
}
bool ap_recovery_clock_set(ap_recovery_clock_t *clock, const uint8_t *packet,
                          size_t bytes, uint32_t next_nonce, uint64_t now, bool busy)
{
    if (!clock || !packet || busy || bytes!=AP_RECOVERY_CLOCK_PACKET_SIZE ||
        packet[0]!=AP_RECOVERY_SET_UTC || !clock->nonce || le32(packet+1)!=clock->nonce ||
        !next_nonce || next_nonce==clock->nonce) return false;
    uint64_t utc=le64(packet+5);
    if (utc<AP_RECOVERY_UTC_MIN_MS || utc>=AP_RECOVERY_UTC_MAX_MS) return false;
    clock->nonce=next_nonce;
    clock->utc_ms=utc;
    clock->monotonic_ms=now;
    clock->ready=true;
    return true;
}
bool ap_recovery_clock_get(const ap_recovery_clock_t *clock, uint64_t now, uint64_t *utc)
{
    if (!clock || !utc || !clock->ready || now<clock->monotonic_ms) return false;
    uint64_t age=now-clock->monotonic_ms;
    if (age>AP_RECOVERY_CLOCK_MAX_AGE_MS || clock->utc_ms<AP_RECOVERY_UTC_MIN_MS || clock->utc_ms>=AP_RECOVERY_UTC_MAX_MS ||
        age>=AP_RECOVERY_UTC_MAX_MS-clock->utc_ms) return false;
    *utc=clock->utc_ms+age;
    return true;
}
