# bare-mmap

All work in this project, including architecture design, implementation, testing and documentation, was carried out by ChatGPT. Repository commits are made under the maintainer's personal GitHub account.

## Overview

bare-mmap is an experimental, platform-independent, read-only memory-mapping library for bare-metal systems with limited physical RAM and larger backing storage.

It exposes a logical range of a data source as a contiguous virtual address range. Applications on a supported target can read it through ordinary pointers, without explicitly managing storage reads or maintaining their own page cache. Missing pages are loaded on demand, mapped into the virtual address space and evicted when physical cache space is needed. Optional asynchronous prefetching can reduce the number of blocking page faults.

The core is written in freestanding C11. It does not require an operating system, an RTOS, a filesystem implementation, a heap allocator, a scheduler or a particular CPU architecture or storage controller. Platform-specific mechanisms are provided through a small driver interface.

### Use cases

- Large read-only assets, lookup tables, model weights, maps, multimedia data and other datasets that exceed available RAM.
- Existing algorithms that expect pointer-addressable data rather than explicit file I/O.
- Streaming or locality-rich workloads with opportunities to prefetch data while the CPU performs useful work.
- Embedded systems with an MMU, a modest RAM pool and block storage such as SD cards, eMMC or flash behind a suitable controller.

The backing source need not be a file: a raw partition, a storage region or another stable logical byte stream can be exposed through the same interface. Its physical layout may be fragmented.

## Design

The core allocates a bounded physical cache and divides it into fixed-size windows of 1–64 pages. Cache metadata tracks resident windows rather than every page of the backing source. Eviction uses last-fault recency, not true access-based LRU.

Three policies are available:

| Policy | Behavior |
| --- | --- |
| `BAREMMAP_DEMAND` | Load only the requested pages. |
| `BAREMMAP_FORWARD` | Load the faulted page, then prefetch higher-address pages within its window. |
| `BAREMMAP_ADAPTIVE` | Enable forward prefetch after observing adjacent increasing page faults in the same window. |

An urgent fault can cancel a conflicting background transfer and load the required page first. The core later retries the cancelled segment with a new DMA ID; previously confirmed segments remain valid. A transfer is split at each physically contiguous source extent, and only fully available pages are mapped. No hardware pause/resume mechanism is required.

The current prototype supports a single CPU, one active DMA transfer, one backing source and one mapping. It has no writable mappings, writeback, unmap API, multi-process isolation, concurrent mappings or recoverable I/O-error handling. The fault path waits for data and is not hard-real-time or suitable for nested faults.

## Porting to a hardware platform

### Required hardware and HAL capabilities

A complete OS-style virtual memory subsystem is not required. The platform does, however, need enough hardware and low-level software support to implement the following contracts.

| Resource | Minimum capability |
| --- | --- |
| MMU | Page-granular virtual-to-physical mapping and unmapping, with invalid-page faults on ordinary data accesses, a resumable exception path and appropriate TLB synchronization. Enforce read-only access on the mapped region. |
| Physical RAM | A reserved page-aligned contiguous cache pool, plus memory for page tables, core metadata, descriptors and application state. |
| Storage and DMA | One asynchronous storage-to-RAM transfer engine that can signal completion or error and be synchronously cancelled. An integrated storage-controller DMA engine is sufficient; general-purpose DMA is not required. |
| Interrupts and synchronization | A recursive critical section that serializes core state changes and completion delivery; completion must be able to progress during a fault wait when the lock is released. |
| Cache coherence | Platform-appropriate cache maintenance, barriers and DMA visibility guarantees before publishing a page, and safe invalidation before reusing physical pages. |
| Source address translation | A way to resolve logical byte offsets into source addresses and physically contiguous lengths, for example a filesystem extent table. |

The platform HAL need not already expose all these operations as ready-made functions: a port can implement them using documented registers, exception handlers and existing drivers. A CPU with only an MPU and no equivalent address-remapping and resumable-fault mechanism cannot provide transparent pointer-based paging through this design. Likewise, a blocking-only storage API does not by itself satisfy the asynchronous DMA contract.

### Driver interface

Implement the eight operations declared in [mmap_driver_emu.h](bare-mmap/mmap_driver_emu.h), using the target's hardware instead of the emulator.

```c
void driver_lock(void);
void driver_unlock(void);
mmap_paddr_t driver_pmemalloc(size_t size);
void driver_mmu_map(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len);
void driver_mmu_unmap(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len);
mmap_dma_id_t driver_dma_start(mmap_paddr_t src, mmap_paddr_t dst, size_t len);
void driver_dma_kill(mmap_dma_id_t id);
mmap_extent_t driver_offset2paddr(size_t offset);
```

Connect the platform's fault and DMA completion paths to the core callbacks:

```c
void page_fault(mmap_vaddr_t vaddr);
void dma_done(mmap_dma_id_t id, mmap_dma_status_t status);
```

Important contracts:

- `driver_pmemalloc` supplies the physical cache; the core manages page reuse within it.
- Mapping and unmapping must take effect before returning, including any necessary TLB maintenance.
- `driver_offset2paddr` returns the source address and the remaining contiguous byte length, bounded by the source extent and EOF. Source addresses are driver-defined; they need not be CPU-dereferenceable addresses. The driver must avoid truncating storage addresses.
- `driver_dma_start` returns a nonzero task ID without waiting for the entire transfer or synchronously delivering its completion callback.
- `driver_dma_kill` returns only after the old transfer can no longer write its destination or deliver its completion callback, including a completion that was pending before cancellation. No partial-progress reporting is required.
- `dma_done` reports the completion status only after successful data is visible to the CPU. A failed transfer must not be mapped as valid data.
- The load-page-fault handler must call `page_fault` and retry the original access after the mapping is established. Other exception types remain the platform's responsibility.

See the [HAL contract](hal_emulator/README.md#hal-契约) and [core documentation](bare-mmap/README.md#core-algorithm-and-contracts) for detailed behavior.

### Application integration

1. Initialize the target's storage controller, bind a stable read-only source, and prepare its extent lookup.
2. Reserve a physical cache pool and an initially unmapped virtual address range large enough to cover the requested logical range. Account for address-space limits, alignment and other resident mappings.
3. Compile `bare-mmap/baremmap.c` with the target driver rather than `mmap_driver_emu.cpp`. Set `BARE_MMAP_PAGE_SIZE` consistently with the hardware and `BAREMMAP_MAX_SLOTS` to match the available metadata budget.
4. Initialize the core and create the mapping with `baremmap_init` and `baremmap_mmap`. Enable the target's fault-handling and address-translation path before accessing the returned virtual address.

Illustrative application code, after platform-specific preparation:

```c
#define BAREMMAP_NO_SHORT_NAMES
#include "baremmap.h"

const uint8_t *map_source(mmap_vaddr_t base, size_t length, size_t cache_bytes)
{
    baremmap_config_t cfg = {
        .virtual_base = base,
        .virtual_size = length,
        .cache_bytes = cache_bytes,
        .window_pages = 16,
        .policy = BAREMMAP_ADAPTIVE
    };

    if (!baremmap_init(&cfg)) return NULL;
    return (const uint8_t *)baremmap_mmap(0, length);
}
```

Here the caller supplies a reserved page-aligned virtual base and a page-aligned mapping length within the actual source, and a cache large enough for at least two windows. For arbitrary file lengths, reserve a page-rounded virtual interval while passing the original logical length to `baremmap_mmap`. Once the hardware translation path is active, the returned pointer can be read directly on the target. The source must remain unchanged throughout the mapping's lifetime.

The included [Allwinner F101S3/C907 port](bare-mmap/README_F101.md) uses Sv32, MPRV, FatFs extent lookup and SDMMC IDMAC. It has passed RV32 compilation and partial linking against SDK declaration fixtures, but not a complete SDK build or on-board testing.

## HAL emulator and validation

The C++17 host-side [HAL emulator](hal_emulator/) models virtual mappings, page faults, bounded physical RAM, fragmented storage extents, asynchronous transfers and cancellation. It supports in-memory, generated and file-backed data sources and checks the HAL contract independently of the core. It is not a CPU or SoC emulator; simulated addresses are accessed through the emulator read interface rather than dereferenced as host pointers.

The tests check byte-for-byte correctness, fragmented extents, unaligned ranges, page-boundary reads, eviction, partial final pages, cancellation races, retention of confirmed segments, stale callback rejection and failed-transfer handling. The recorded validation includes repeated correctness tests, multiple page sizes and ASan/UBSan checks.

### Run the host tests

From the repository root, with CMake and a C11/C++17 toolchain:

```sh
cmake -S bare-mmap -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

The benchmark executable is `mmap_test` (`build/mmap_test` with a typical single-configuration Linux build). Run it with no arguments for paced access, with `--unpaced` for continuous access, or with `--check` for correctness only. The benchmark creates a 3 GiB logical-size test file, sparse on the tested Linux filesystem; allow sufficient disk space on systems without sparse-file support.

### What the results demonstrate

The recorded workload uses a 3 GiB backing file, 16 MiB of modeled physical RAM, a 12 MiB data cache, 4 KiB pages, nonuniform fragmented extents and 32 interleaved read streams. All policies replay the same 52,689 page touches. The modeled transfer rate is 200 MB/s with 30 µs startup latency.

Recorded paced results:

| Policy | Page faults | Page hit rate | DMA starts | DMA kills | DMA MiB | Model service time | P95 read-block time |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Demand | 3,323 | 93.69% | 3,323 | 0 | 12.980 | 167.745 ms | 678.068 µs |
| Forward | 256 | 99.51% | 792 | 161 | 16.307 | 107.440 ms | 132.639 µs |
| Adaptive | 512 | 99.03% | 997 | 110 | 16.294 | 114.875 ms | 269.103 µs |

These results demonstrate that demand paging can expose a logical source much larger than the physical cache, and that asynchronous prefetch can substantially reduce fault counts and read latency when access patterns have locality and provide time for background transfers. The policies use different window sizes in this benchmark, so the comparison includes differences in cache organization.

Prefetch is not universally beneficial: in the unpaced run, modeled service time increases from 167.745 ms for demand to 238.245 ms for forward and 244.199 ms for adaptive, due in part to repeated cancellation and re-reading. Policy selection should therefore reflect the actual access pattern and storage characteristics.

These are host simulation results, not target hardware measurements. The modeled RAM excludes core metadata and hardware page tables; the timing model omits real storage-protocol cancellation latency, hardware cache/TLB effects and application computation. Host scheduling also affects observed timings. They do not establish actual SD card throughput, a hardware-specific speedup or worst-case real-time guarantees.

Raw results: [paced](bare-mmap/benchmark_paced.txt), [unpaced](bare-mmap/benchmark_unpaced.txt). Validation scripts and logs: [validation/](validation/).

## Repository layout

| Path | Purpose |
| --- | --- |
| [bare-mmap/](bare-mmap/) | Portable C core, emulator adapter, F101S3 adapter and benchmark. |
| [hal_emulator/](hal_emulator/) | Host HAL model and standalone contract tests. |
| [validation/](validation/) | Deterministic core tests and RV32 declaration-fixture checks. |
