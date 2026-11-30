#pragma once
#include <cstddef>
#include <cstdint>

#ifndef BARE_MMAP_PAGE_SIZE
#define BARE_MMAP_PAGE_SIZE 4096
#endif
using paddr_t = std::uintptr_t;
using vaddr_t = std::uintptr_t;
using dma_id_t = std::uint64_t;
inline constexpr std::size_t HAL_PAGE_SIZE = BARE_MMAP_PAGE_SIZE;
static_assert(HAL_PAGE_SIZE && !(HAL_PAGE_SIZE & (HAL_PAGE_SIZE - 1)), "page size must be a power of two");

enum class DmaStatus { OK };
struct PhysicalExtent {
    paddr_t paddr;
    std::size_t contiguous_len;
};
using PageFaultCallback = void (*)(vaddr_t);
using DmaDoneCallback = void (*)(dma_id_t, DmaStatus);

void lock();
void unlock();
paddr_t pmemalloc(std::size_t size);
void mmu_map(paddr_t paddr, vaddr_t vaddr, std::size_t len);
void mmu_unmap(paddr_t paddr, vaddr_t vaddr, std::size_t len);
dma_id_t dma_start(paddr_t src, paddr_t dst, std::size_t len);
void dma_pause(dma_id_t id);
void dma_restart(dma_id_t id);
PhysicalExtent offset2paddr(std::size_t offset);
