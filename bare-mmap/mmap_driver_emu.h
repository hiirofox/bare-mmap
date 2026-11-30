#ifndef MMAP_DRIVER_EMU_H
#define MMAP_DRIVER_EMU_H
#include <stddef.h>
#include <stdint.h>

#ifndef BARE_MMAP_PAGE_SIZE
#define BARE_MMAP_PAGE_SIZE 4096
#endif
#define MMAP_PAGE_SIZE ((size_t)BARE_MMAP_PAGE_SIZE)

typedef uintptr_t mmap_paddr_t;
typedef uintptr_t mmap_vaddr_t;
typedef uint64_t mmap_dma_id_t;
typedef enum { MMAP_DMA_OK = 0 } mmap_dma_status_t;
typedef struct {
    mmap_paddr_t paddr;
    size_t contiguous_len;
} mmap_extent_t;

#ifdef __cplusplus
extern "C" {
#endif
void driver_lock(void);
void driver_unlock(void);
mmap_paddr_t driver_pmemalloc(size_t size);
void driver_mmu_map(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len);
void driver_mmu_unmap(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len);
mmap_dma_id_t driver_dma_start(mmap_paddr_t src, mmap_paddr_t dst, size_t len);
void driver_dma_pause(mmap_dma_id_t id);
void driver_dma_restart(mmap_dma_id_t id);
mmap_extent_t driver_offset2paddr(size_t offset);

#ifdef MMAP_DRIVER_EMU_HOST
typedef struct {
    size_t physical_memory_size;
    double bandwidth_MBps, startup_us, resume_us;
    size_t extent_gap;
    const size_t *extent_pattern;
    size_t extent_count;
    int precise_timing;
} emu_config_t;
typedef struct {
    uint64_t page_faults, dma_starts, dma_completions, dma_pauses, dma_restarts, dma_bytes;
    uint64_t page_fault_wait_ns, page_fault_max_ns, dma_model_ns, dma_busy_ns, dma_idle_ns;
    uint64_t physical_memory_used, physical_memory_peak, mapped_pages, mapped_pages_peak;
} emu_stats_t;
void emu_open_file(const emu_config_t *cfg, const char *path);
void emu_close(void);
void emu_read(mmap_vaddr_t addr, void *dst, size_t len);
void emu_wait_idle(void);
emu_stats_t emu_stats(void);
uint64_t emu_now_ns(void);
void emu_sleep_until(uint64_t ns);
#endif
#ifdef __cplusplus
}
#endif
#endif
