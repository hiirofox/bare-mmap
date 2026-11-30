#define BAREMMAP_NO_SHORT_NAMES
#include "baremmap.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

#define P MMAP_PAGE_SIZE
#define V ((mmap_vaddr_t)0x80000000u)
#define R ((mmap_paddr_t)0x40000000u)

typedef struct {
    mmap_dma_id_t id;
    mmap_paddr_t src, dst;
    size_t len;
} transfer_t;
static transfer_t active, cancelled;
static mmap_dma_id_t next_id;
static unsigned depth, kills, maps;
static uint64_t ready;
static mmap_paddr_t demand;

static void check(int ok) { if (!ok) abort(); }
static void complete(mmap_dma_status_t status) {
    check(active.id != 0 && depth == 0);
    mmap_dma_id_t id = active.id;
    active.id = 0;
    dma_done(id, status);
}
void driver_lock(void) { ++depth; }
void driver_unlock(void) {
    check(depth != 0);
    if (!--depth && active.id && active.src == demand) {
        demand = UINTPTR_MAX;
        complete(MMAP_DMA_OK);
    }
}
mmap_paddr_t driver_pmemalloc(size_t size) { check(size == 8 * P); return R; }
void driver_mmu_map(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len) {
    check(depth && paddr >= R && vaddr >= V && len % P == 0);
    for (size_t off = 0; off < len; off += P) {
        unsigned page = (unsigned)((vaddr + off - V) / P);
        check(page < 8 && !(ready & (UINT64_C(1) << page)));
        ready |= UINT64_C(1) << page;
        ++maps;
    }
}
void driver_mmu_unmap(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len) {
    (void)paddr;
    check(depth && len % P == 0);
    for (size_t off = 0; off < len; off += P) ready &= ~(UINT64_C(1) << ((vaddr + off - V) / P));
}
mmap_extent_t driver_offset2paddr(size_t offset) {
    return (mmap_extent_t){offset, offset < 2 * P ? P : 8 * P - offset};
}
mmap_dma_id_t driver_dma_start(mmap_paddr_t src, mmap_paddr_t dst, size_t len) {
    check(depth && !active.id && len);
    active = (transfer_t){++next_id, src, dst, len};
    return active.id;
}
void driver_dma_kill(mmap_dma_id_t id) {
    check(depth && id && active.id == id);
    cancelled = active;
    active.id = 0;
    ++kills;
}
int main(void) {
    baremmap_config_t cfg = {V, 8 * P, 8 * P, 4, BAREMMAP_FORWARD};
    check(baremmap_init(&cfg));
    check(baremmap_mmap(0, 8 * P) == V);
    demand = 0;
    page_fault(V);
    check(ready == 1 && active.src == P && active.len == P);
    complete(MMAP_DMA_OK);
    check(ready == 3 && active.src == 2 * P && active.len == 2 * P);
    demand = 4 * P;
    page_fault(V + 4 * P);
    check(kills == 1 && ready == 0x13 && maps == 3);
    check(active.id && active.id != cancelled.id && active.src == cancelled.src && active.dst == cancelled.dst && active.len == cancelled.len);
    dma_done(cancelled.id, MMAP_DMA_OK);
    check(ready == 0x13 && maps == 3);
    complete(MMAP_DMA_OK);
    check(ready == 0x1f && maps == 5 && active.src == 5 * P);
    complete(MMAP_DMA_ERROR);
    check(ready == 0x1f && maps == 5 && !active.id && baremmap_stats().dma_errors == 1);
    page_fault(V + 5 * P);
    check(!active.id && ready == 0x1f);
    puts("core kill: PASS (confirmed extent retained, cancelled segment retried, stale callback ignored, failure not mapped)");
    return 0;
}
