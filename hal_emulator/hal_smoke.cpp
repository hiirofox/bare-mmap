#include "hal_sim.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
constexpr auto P = HAL_PAGE_SIZE;
constexpr vaddr_t V = 0x10000000;
paddr_t phys;
dma_id_t fault_id;
vaddr_t fault_page;
std::atomic<bool> fault_ready{false};
std::atomic<bool> allow_fault{true};
std::size_t faults = 0;
std::vector<dma_id_t> done;
std::size_t fault_offset = 0;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class F> void rejected(F f, const char* message) {
    try { f(); } catch (const std::logic_error&) { return; }
    throw std::runtime_error(message);
}
template<class F> void until(F f) {
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (!f()) {
        if (Clock::now() >= deadline) throw std::runtime_error("test wait timed out");
        std::this_thread::yield();
    }
}
void reset() {
    done.clear();
    faults = 0;
    fault_id = 0;
    fault_ready = false;
    allow_fault = true;
    fault_offset = 0;
}
void page_fault(vaddr_t addr) {
    check(allow_fault, "unexpected fault");
    ++faults;
    fault_page = addr - addr % P;
    fault_ready = false;
    lock();
    const auto extent = offset2paddr(fault_offset);
    fault_id = dma_start(extent.paddr, phys, P);
    unlock();
    until([] { return fault_ready.load(); });
}
void dma_done(dma_id_t id, DmaStatus status) {
    lock();
    check(status == DmaStatus::OK, "unexpected DMA status");
    done.push_back(id);
    if (id == fault_id) {
        mmu_map(phys, fault_page, P);
        fault_ready = true;
    }
    unlock();
}
std::vector<std::uint8_t> bytes(std::size_t offset, std::size_t len) {
    std::vector<std::uint8_t> result(len);
    for (std::size_t i = 0; i < len; ++i) result[i] = hal_generated_byte(offset + i);
    return result;
}
void read_equal(vaddr_t vaddr, std::size_t offset, std::size_t len) {
    std::vector<std::uint8_t> actual(len);
    hal_read(vaddr, actual.data(), len);
    check(actual == bytes(offset, len), "read data mismatch");
}
HalConfig config() {
    HalConfig cfg;
    cfg.physical_memory_size = 3 * P;
    cfg.bandwidth_MBps = 100;
    cfg.startup_us = 2;
    cfg.resume_us = 3;
    return cfg;
}
void test_fault_and_reuse() {
    reset();
    auto cfg = config();
    cfg.extent_bytes = 2 * P;
    hal_init(cfg, bytes(0, 5 * P), page_fault, dma_done);
    phys = pmemalloc(P - 1);
    auto other = pmemalloc(2 * P);
    check(other == phys + P, "allocation rounding");
    rejected([] { pmemalloc(1); }, "RAM overflow allowed");
    rejected([&] { mmu_map(other + 2 * P, V, P); }, "invalid map allowed");
    rejected([&] { mmu_map(phys + 1, V, P); }, "unaligned map allowed");
    const auto a = offset2paddr(P);
    check(a.contiguous_len == P, "incorrect contiguous length");
    rejected([&] { dma_start(a.paddr, other, P + 1); }, "cross-extent DMA allowed");
    rejected([&] { dma_start(a.paddr + P, other, 1); }, "gap DMA allowed");
    rejected([&] { dma_start(a.paddr, other + 2 * P - 1, 2); }, "out-of-range DMA allowed");
    rejected([&] { offset2paddr(5 * P); }, "EOF offset allowed");
    read_equal(V + 7, 7, P - 7);
    hal_wait_idle();
    check(faults == 1 && done.size() == 1, "fault DMA did not complete");
    rejected([&] { dma_start(a.paddr, phys, P); }, "DMA overwrote mapped page");
    mmu_map(phys, V + P, P);
    rejected([&] { mmu_unmap(phys, V, 2 * P); }, "invalid multi-page unmap allowed");
    mmu_unmap(phys, V, P);
    rejected([&] { dma_start(a.paddr, phys, P); }, "DMA overwrote alias");
    mmu_unmap(phys, V + P, P);
    fault_offset = P;
    read_equal(V + 2 * P, P, P);
    hal_wait_idle();
    check(faults == 2, "missing second fault");
    const auto st = hal_stats();
    check(st.physical_memory_used == 3 * P && st.physical_memory_peak == 3 * P, "RAM stats");
    check(st.page_faults == 2 && st.dma_completions == 2 && st.dma_bytes == 2 * P, "DMA/fault stats");
    check(st.page_fault_wait_ns >= st.page_fault_max_ns && st.page_fault_max_ns > 0, "fault timing stats");
    check(st.dma_model_ns > 0 && st.dma_busy_ns > 0, "DMA timing stats");
    check(st.mapped_pages == 1 && st.mapped_pages_peak == 2, "mapping stats");
    hal_shutdown();
}
void test_preemption() {
    reset();
    auto cfg = config();
    cfg.bandwidth_MBps = static_cast<double>(P) / 100000.0;
    cfg.startup_us = 200;
    cfg.resume_us = 100;
    cfg.extent_bytes = P;
    hal_init_generated(cfg, 3 * P, page_fault, dma_done);
    phys = pmemalloc(3 * P);
    lock();
    const auto background = dma_start(offset2paddr(0).paddr, phys, P);
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    dma_pause(background);
    const auto partial = hal_stats().dma_bytes;
    check(partial < P && hal_stats().dma_pauses == 1, "background did not pause in time");
    rejected([&] { mmu_map(phys, V, P); }, "mapped paused DMA destination");
    rejected([&] { dma_start(offset2paddr(P).paddr, phys + P / 2, P); }, "overlapping paused DMA allowed");
    const auto urgent = dma_start(offset2paddr(P).paddr, phys + P, P);
    rejected([&] { dma_start(offset2paddr(2 * P).paddr, phys + 2 * P, P); }, "second active DMA allowed");
    until([] { return hal_stats().dma_completions == 1; });
    check(done.empty(), "callback escaped lock");
    dma_pause(urgent);
    dma_restart(urgent);
    dma_restart(background);
    unlock();
    hal_wait_idle();
    check(done == std::vector<dma_id_t>{urgent, background}, "callback order or multiplicity");
    check(hal_stats().dma_pauses == 1 && hal_stats().dma_restarts == 1, "pause/restart stats");
    const auto stats = hal_stats();
    check(stats.dma_bytes == 2 * P, "DMA progress was lost or duplicated");
    const auto expected_ns = 200500000ULL;
    check(stats.dma_model_ns >= expected_ns - 10 && stats.dma_model_ns <= expected_ns + 10, "modeled transfer time incorrect");
    mmu_map(phys, V, 2 * P);
    allow_fault = false;
    read_equal(V + P - 11, P - 11, 22);
    read_equal(V, 0, 2 * P);
    hal_shutdown();
}
void test_extent_pattern_and_large_source() {
    reset();
    auto cfg = config();
    cfg.extent_pattern = {P, 2 * P, P / 2};
    cfg.extent_gap = 17;
    cfg.precise_timing = false;
    const std::size_t source_size = sizeof(std::size_t) >= 8 ? static_cast<std::size_t>(3ULL * 1024 * 1024 * 1024 + 31) : 64 * P + 31;
    hal_init_generated(cfg, source_size, page_fault, dma_done);
    phys = pmemalloc(P);
    const auto a = offset2paddr(0);
    const auto b = offset2paddr(P);
    const auto c = offset2paddr(3 * P);
    const auto d = offset2paddr(3 * P + P / 2);
    check(b.paddr == a.paddr + P + 17 && c.paddr == b.paddr + 2 * P + 17 && d.paddr == c.paddr + P / 2 + 17, "extent pattern layout");
    check(offset2paddr(source_size - 1).contiguous_len == 1, "tail extent");
    const auto offset = source_size - P;
    lock();
    for (std::size_t copied = 0; copied < P;) {
        const auto e = offset2paddr(offset + copied);
        const auto n = std::min(P - copied, e.contiguous_len);
        const auto id = dma_start(e.paddr, phys + copied, n);
        unlock();
        hal_wait_idle();
        check(done.back() == id, "missing generated DMA callback");
        lock();
        copied += n;
    }
    unlock();
    mmu_map(phys, V, P);
    read_equal(V, offset, P);
    hal_shutdown();
}
void test_file_and_fast_completion() {
    reset();
    const char* path = "hal_smoke_source.bin";
    auto content = bytes(0, 2 * P + 9);
    {
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(content.data()), static_cast<std::streamsize>(content.size()));
        check(static_cast<bool>(out), "cannot create test source");
    }
    auto cfg = config();
    cfg.startup_us = 0;
    cfg.bandwidth_MBps = 1e6;
    hal_init_file(cfg, path, page_fault, dma_done);
    phys = pmemalloc(2 * P);
    lock();
    lock();
    const auto id = dma_start(offset2paddr(P).paddr, phys, P + 9);
    until([] { return hal_stats().dma_completions == 1; });
    unlock();
    check(done.empty(), "nested unlock delivered callback early");
    dma_pause(id);
    dma_restart(id);
    check(done.empty(), "completed task callback escaped lock");
    unlock();
    hal_wait_idle();
    check(done == std::vector<dma_id_t>{id}, "fast callback duplicated");
    mmu_map(phys, V, 2 * P);
    read_equal(V, P, P + 9);
    rejected([&] { dma_start(offset2paddr(2 * P).paddr, phys, 10); }, "EOF overrun allowed");
    hal_shutdown();
    std::remove(path);
}
void test_stranded_pause() {
    reset();
    auto cfg = config();
    cfg.startup_us = 1000000;
    hal_init_generated(cfg, P, page_fault, dma_done);
    phys = pmemalloc(P);
    auto id = dma_start(offset2paddr(0).paddr, phys, P);
    dma_pause(id);
    rejected([] { hal_wait_idle(); }, "stranded pause did not fail");
    rejected([] { hal_shutdown(); }, "shutdown silently abandoned a task");
}
}
int main() {
    try {
        test_fault_and_reuse();
        test_preemption();
        test_extent_pattern_and_large_source();
        test_file_and_fast_completion();
        test_stranded_pause();
        std::cout << "HAL validation passed (page size " << P << ")\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
