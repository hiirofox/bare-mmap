#define MMAP_DRIVER_EMU_HOST
#define BAREMMAP_NO_SHORT_NAMES
#include "baremmap.h"
#include "hal_emulator/hal_sim.h"
#include <chrono>
#include <thread>

static void on_fault(vaddr_t vaddr) { page_fault(vaddr); }
static void on_done(dma_id_t id, DmaStatus status) { dma_done(id, static_cast<mmap_dma_status_t>(status)); }

void driver_lock(void) { lock(); }
void driver_unlock(void) { unlock(); }
mmap_paddr_t driver_pmemalloc(size_t size) { return pmemalloc(size); }
void driver_mmu_map(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len) { mmu_map(paddr, vaddr, len); }
void driver_mmu_unmap(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len) { mmu_unmap(paddr, vaddr, len); }
mmap_dma_id_t driver_dma_start(mmap_paddr_t src, mmap_paddr_t dst, size_t len) { return dma_start(src, dst, len); }
void driver_dma_pause(mmap_dma_id_t id) { dma_pause(id); }
void driver_dma_restart(mmap_dma_id_t id) { dma_restart(id); }
mmap_extent_t driver_offset2paddr(size_t offset) {
    auto e = ::offset2paddr(offset);
    return {e.paddr, e.contiguous_len};
}

void emu_open_file(const emu_config_t *cfg, const char *path) {
    HalConfig c;
    c.physical_memory_size = cfg->physical_memory_size;
    c.bandwidth_MBps = cfg->bandwidth_MBps;
    c.startup_us = cfg->startup_us;
    c.resume_us = cfg->resume_us;
    c.extent_gap = cfg->extent_gap;
    c.precise_timing = cfg->precise_timing != 0;
    if (cfg->extent_count) c.extent_pattern.assign(cfg->extent_pattern, cfg->extent_pattern + cfg->extent_count);
    hal_init_file(c, path, on_fault, on_done);
}
void emu_close(void) { hal_shutdown(); }
void emu_read(mmap_vaddr_t addr, void *dst, size_t len) { hal_read(addr, dst, len); }
void emu_wait_idle(void) { hal_wait_idle(); }
emu_stats_t emu_stats(void) {
    auto s = hal_stats();
    return {s.page_faults, s.dma_starts, s.dma_completions, s.dma_pauses, s.dma_restarts, s.dma_bytes, s.page_fault_wait_ns, s.page_fault_max_ns, s.dma_model_ns, s.dma_busy_ns, s.dma_idle_ns, s.physical_memory_used, s.physical_memory_peak, s.mapped_pages, s.mapped_pages_peak};
}
uint64_t emu_now_ns(void) {
    using namespace std::chrono;
    return static_cast<uint64_t>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}
void emu_sleep_until(uint64_t ns) {
    using namespace std::chrono;
    const auto deadline = steady_clock::time_point(duration_cast<steady_clock::duration>(nanoseconds(ns)));
    std::this_thread::sleep_until(deadline);
}
