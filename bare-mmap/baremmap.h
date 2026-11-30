#ifndef BAREMMAP_H
#define BAREMMAP_H
#include "mmap_driver_emu.h"

#ifndef BAREMMAP_MAX_SLOTS
#define BAREMMAP_MAX_SLOTS 4096
#endif

typedef enum {
    BAREMMAP_DEMAND = 0,
    BAREMMAP_FORWARD = 1,
    BAREMMAP_ADAPTIVE = 2
} baremmap_policy_t;
typedef struct {
    mmap_vaddr_t virtual_base;
    size_t virtual_size;
    size_t cache_bytes;
    size_t window_pages;
    baremmap_policy_t policy;
} baremmap_config_t;
typedef struct {
    uint64_t faults, evicted_pages, demand_pages, prefetch_pages, prefetch_waits, dma_errors;
    size_t cache_bytes, metadata_bytes;
} baremmap_stats_t;

#ifdef __cplusplus
extern "C" {
#endif
int baremmap_init(const baremmap_config_t *cfg);
mmap_vaddr_t baremmap_mmap(size_t offset, size_t len);
void page_fault(mmap_vaddr_t vaddr);
void dma_done(mmap_dma_id_t id, mmap_dma_status_t status);
mmap_extent_t baremmap_offset2paddr(size_t offset);
baremmap_stats_t baremmap_stats(void);
#ifdef __cplusplus
}
#endif
#ifndef BAREMMAP_NO_SHORT_NAMES
#define mmap baremmap_mmap
#define offset2paddr baremmap_offset2paddr
#endif
#endif
