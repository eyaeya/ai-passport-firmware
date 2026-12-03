#ifndef AP_SYNC_TCP_POOL_H
#define AP_SYNC_TCP_POOL_H
#include <stdint.h>
/* Read-only counters; snapshot does not allocate or print. */
typedef struct {
    uint32_t pcb_used, pcb_high_water, pcb_exhaustions;
    uint32_t timeout_used, timeout_high_water, timeout_exhaustions;
} ap_sync_tcp_pool_stats_t;
ap_sync_tcp_pool_stats_t ap_sync_tcp_pool_snapshot(void);
#endif
