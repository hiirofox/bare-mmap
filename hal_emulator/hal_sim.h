#pragma once
#include "hal.h"
#include <string>
#include <vector>

struct HalConfig {
    double bandwidth_MBps = 100.0;
    double startup_us = 20.0;
    double resume_us = 20.0;
    std::size_t extent_bytes = 0;
    bool precise_timing = true;
    std::size_t physical_memory_size = 16 * 1024 * 1024;
    std::size_t extent_gap = 512;
    std::vector<std::size_t> extent_pattern;
};

struct HalStats {
    std::uint64_t page_faults = 0;
    std::uint64_t dma_starts = 0;
    std::uint64_t dma_completions = 0;
    std::uint64_t dma_pauses = 0;
    std::uint64_t dma_restarts = 0;
    std::uint64_t dma_bytes = 0;
    std::uint64_t page_fault_wait_ns = 0;
    std::uint64_t page_fault_max_ns = 0;
    std::uint64_t dma_model_ns = 0;
    std::uint64_t dma_busy_ns = 0;
    std::uint64_t dma_idle_ns = 0;
    std::uint64_t physical_memory_used = 0;
    std::uint64_t physical_memory_peak = 0;
    std::uint64_t mapped_pages = 0;
    std::uint64_t mapped_pages_peak = 0;
};

void hal_init(HalConfig config, std::vector<std::uint8_t> source, PageFaultCallback page_fault, DmaDoneCallback dma_done);
void hal_init_file(HalConfig config, const std::string& path, PageFaultCallback page_fault, DmaDoneCallback dma_done);
void hal_init_generated(HalConfig config, std::size_t source_size, PageFaultCallback page_fault, DmaDoneCallback dma_done);
std::uint8_t hal_generated_byte(std::size_t offset);
void hal_shutdown();
void hal_read(vaddr_t vaddr, void* dst, std::size_t len);
void hal_wait_idle();
HalStats hal_stats();
