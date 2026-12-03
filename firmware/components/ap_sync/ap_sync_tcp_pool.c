/* Selective pools for IDF 5.5.3 lwIP objects that outlive a closed socket.
 * TCP/TIME_WAIT behavior is unchanged. Exhaustion never falls back to heap.
 * Other memp types retain the SDK implementation. No initialization allocation.
 */
#include "sdkconfig.h"
#include "ap_sync_tcp_pool.h"
#include "esp_idf_version.h"
#include "freertos/FreeRTOS.h"
#include "lwip/memp.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#if ESP_IDF_VERSION != ESP_IDF_VERSION_VAL(5, 5, 3) || !CONFIG_IDF_TARGET_ESP32C3
#error "Selective pools require the reviewed ESP32-C3 IDF 5.5.3 implementation"
#endif
#if !MEMP_MEM_MALLOC || MEMP_OVERFLOW_CHECK || MEMP_STATS || ESP_STATS_MEM
#error "Selective pools require the reviewed heap-backed memp without hidden headers/stats"
#endif
#ifdef LWIP_HOOK_MEMP_AVAILABLE
#error "Pool availability hooks require a separate compatibility review"
#endif
#define PCB_COUNT 16u
#define TIMEOUT_COUNT 32u
_Static_assert(CONFIG_LWIP_MAX_ACTIVE_TCP == PCB_COUNT && MEMP_NUM_TCP_PCB == PCB_COUNT,
               "Preserve SDK total PCB capacity, including TIME_WAIT");
_Static_assert(sizeof(struct tcp_pcb) == 208 && sizeof(struct sys_timeo) == 16,
               "Re-review object layouts when configuration or SDK changes");
_Static_assert(MEM_ALIGNMENT == 4 && _Alignof(struct tcp_pcb) >= MEM_ALIGNMENT &&
               _Alignof(struct sys_timeo) >= MEM_ALIGNMENT, "Pool alignment mismatch");

static struct tcp_pcb pcb_pool[PCB_COUNT];
static struct sys_timeo timeout_pool[TIMEOUT_COUNT];
static uint32_t pcb_bitmap, timeout_bitmap;
static ap_sync_tcp_pool_stats_t stats;
static portMUX_TYPE pool_lock = portMUX_INITIALIZER_UNLOCKED;

void *__real_memp_malloc(memp_t type);
void __real_memp_free(memp_t type, void *memory);
void *__real_memp_malloc_pool(const struct memp_desc *descriptor);
void __real_memp_free_pool(const struct memp_desc *descriptor, void *memory);

typedef enum { POOL_OTHER, POOL_PCB, POOL_TIMEOUT } pool_kind_t;
static pool_kind_t typed_pool(memp_t type) {
    return type == MEMP_TCP_PCB ? POOL_PCB :
           type == MEMP_SYS_TIMEOUT ? POOL_TIMEOUT : POOL_OTHER;
}
static pool_kind_t described_pool(const struct memp_desc *descriptor) {
    return descriptor == memp_pools[MEMP_TCP_PCB] ? POOL_PCB :
           descriptor == memp_pools[MEMP_SYS_TIMEOUT] ? POOL_TIMEOUT : POOL_OTHER;
}
static void saturating_increment(uint32_t *value) {
    if (*value != UINT32_MAX) ++*value;
}
static void *pool_allocate(pool_kind_t kind) {
    uint32_t *bitmap = kind == POOL_PCB ? &pcb_bitmap : &timeout_bitmap;
    uint32_t *used = kind == POOL_PCB ? &stats.pcb_used : &stats.timeout_used;
    uint32_t *peak = kind == POOL_PCB ? &stats.pcb_high_water : &stats.timeout_high_water;
    uint32_t *failed = kind == POOL_PCB ? &stats.pcb_exhaustions : &stats.timeout_exhaustions;
    unsigned count = kind == POOL_PCB ? PCB_COUNT : TIMEOUT_COUNT;
    void *result = NULL;
    portENTER_CRITICAL(&pool_lock);
    for (unsigned i = 0; i < count; ++i) {
        uint32_t bit = UINT32_C(1) << i;
        if (!(*bitmap & bit)) {
            *bitmap |= bit;
            ++*used;
            if (*used > *peak) *peak = *used;
            result = kind == POOL_PCB ? (void *)&pcb_pool[i] : (void *)&timeout_pool[i];
            break;
        }
    }
    if (!result) saturating_increment(failed);
    portEXIT_CRITICAL(&pool_lock);
    return result;
}
/* Use integer ranges: comparing unrelated C object pointers is not defined.
 * Any interior pointer is owned by the range but rejected by the stride check. */
static pool_kind_t address_pool(const void *memory) {
    uintptr_t address = (uintptr_t)memory;
    if (address >= (uintptr_t)pcb_pool && address - (uintptr_t)pcb_pool < sizeof(pcb_pool))
        return POOL_PCB;
    if (address >= (uintptr_t)timeout_pool && address - (uintptr_t)timeout_pool < sizeof(timeout_pool))
        return POOL_TIMEOUT;
    return POOL_OTHER;
}
static void pool_release(pool_kind_t requested, void *memory) {
    pool_kind_t actual = address_pool(memory);
    if (actual == POOL_OTHER || actual != requested) abort();
    uintptr_t base = actual == POOL_PCB ? (uintptr_t)pcb_pool : (uintptr_t)timeout_pool;
    size_t stride = actual == POOL_PCB ? sizeof(pcb_pool[0]) : sizeof(timeout_pool[0]);
    uintptr_t offset = (uintptr_t)memory - base;
    if (offset % stride) abort();
    uint32_t bit = UINT32_C(1) << (offset / stride);
    uint32_t *bitmap = actual == POOL_PCB ? &pcb_bitmap : &timeout_bitmap;
    uint32_t *used = actual == POOL_PCB ? &stats.pcb_used : &stats.timeout_used;
    bool valid;
    portENTER_CRITICAL(&pool_lock);
    valid = (*bitmap & bit) != 0;
    if (valid) { *bitmap &= ~bit; --*used; }
    portEXIT_CRITICAL(&pool_lock);
    /* Never log, allocate, assert or call the SDK allocator under pool_lock. */
    if (!valid) abort();
}
void *__wrap_memp_malloc(memp_t type) {
    pool_kind_t kind = typed_pool(type);
    return kind == POOL_OTHER ? __real_memp_malloc(type) : pool_allocate(kind);
}
void *__wrap_memp_malloc_pool(const struct memp_desc *descriptor) {
    pool_kind_t kind = described_pool(descriptor);
    return kind == POOL_OTHER ? __real_memp_malloc_pool(descriptor) : pool_allocate(kind);
}
void __wrap_memp_free(memp_t type, void *memory) {
    if (!memory) return;
    pool_kind_t requested = typed_pool(type);
    if (requested != POOL_OTHER || address_pool(memory) != POOL_OTHER)
        pool_release(requested, memory);
    else __real_memp_free(type, memory);
}
void __wrap_memp_free_pool(const struct memp_desc *descriptor, void *memory) {
    if (!memory) return;
    pool_kind_t requested = described_pool(descriptor);
    if (requested != POOL_OTHER || address_pool(memory) != POOL_OTHER)
        pool_release(requested, memory);
    else __real_memp_free_pool(descriptor, memory);
}
ap_sync_tcp_pool_stats_t ap_sync_tcp_pool_snapshot(void) {
    portENTER_CRITICAL(&pool_lock);
    ap_sync_tcp_pool_stats_t result = stats;
    portEXIT_CRITICAL(&pool_lock);
    return result;
}
