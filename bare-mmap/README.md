# bare-mmap core experiment

This experiment uses the unchanged HAL Emulator V2 from `hiirofox/bare-mmap` at `f4cb58dcbf8dc41a1ec44321bd9ace5d9aadf48f`. It is a read-only, single-CPU, single-DMA, single-source and single-mapping prototype, with no I/O failure recovery or writeback. No FAT32 filesystem or SoundFont synthesizer is implemented.

## Files

- `baremmap.h`, `baremmap.c`: platform-independent C11 core; only includes the C-compatible driver interface and uses the nine driver operations. No OS, thread, heap allocation, clock or C++ calls in the core. `mmap` and `offset2paddr` are short-name macros for the `baremmap_mmap` and `baremmap_offset2paddr` C symbols to avoid conflicts with the host libc and C++ HAL. Define `BAREMMAP_NO_SHORT_NAMES` before including the header to disable the macros.
- `mmap_driver_emu.h`, `mmap_driver_emu.cpp`: C ABI adapter for HAL Emulator V2; registers `page_fault` and `dma_done`, translates the extent type and forwards all nine driver operations. Host-only test helpers are guarded by `MMAP_DRIVER_EMU_HOST`. The implementation uses C++ solely because V2 uses C++17; the algorithm and test are C.
- `test.c`: creates a real 3 GiB logical-size file, populates sample ranges, mounts it through `hal_init_file`, and reads deterministic synthetic data. Host test code verifies every returned byte. No actual FAT32 or SF2 implementation.
- `../hal_emulator/`: original six V2 files, reused from the repository root without duplication.
- `benchmark_paced.txt`, `benchmark_unpaced.txt`: measured outputs from the default 4 KiB configuration.

## Build and run

CMake, GCC/Clang or a recent MSVC with C11/C++17 support. Use a 64-bit host. GCC and Linux were tested here; Windows/MSVC was not executed.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

From the build directory, run `./mmap_test` (Linux) or `Release\mmap_test.exe` (Visual Studio multi-config generator). The default runs correctness checks and paced 48 kHz access traces. Use `--unpaced` for a trace with no block-to-block pacing, or `--check` for correctness only. The program exclusively creates `baremmap-test-source.bin` in its working directory and deletes it after success. The file is sparse on the tested Linux filesystem; some Windows filesystems/configurations may allocate its full 3 GiB. An existing test file is never overwritten; remove it manually after an interrupted run.

To change the platform page size and static cache-slot limit:

```sh
cmake -S . -B build16k -DBARE_MMAP_PAGE_SIZE=16384 -DBAREMMAP_MAX_SLOTS=4096
cmake --build build16k --config Release
ctest --test-dir build16k -C Release --output-on-failure
```

Default slot limit is 4096. For the 12 MiB, 1 KiB-page demand-only benchmark, use `-DBAREMMAP_MAX_SLOTS=16384`; otherwise the configured cache exceeds the static metadata limit. Both policies and page sizes are independent of the HAL implementation.

A freestanding check (compiler-provided standard C types only):

```sh
gcc -std=c11 -ffreestanding -pedantic-errors -Wall -Wextra -Werror -O2 -c baremmap.c -o baremmap.o
nm -u baremmap.o
```

In the tested GCC build the only undefined symbols were `driver_lock`, `driver_unlock`, `driver_pmemalloc`, `driver_mmu_map`, `driver_mmu_unmap`, `driver_dma_start`, `driver_dma_pause`, `driver_dma_restart`, `driver_offset2paddr`. No newlib toolchain is required for these host tests. A different target compiler may emit ordinary freestanding runtime helpers such as `memcpy` or integer arithmetic helpers.

## Core algorithm and contracts

`baremmap_init` receives the available virtual-address interval, cache bytes, window size in pages (1 to 64) and policy. It allocates one contiguous, bounded physical cache using `driver_pmemalloc`; all physical pages are reused inside this pool. The caller owns the virtual interval and must make it initially unmapped. A new init requires an idle, fresh HAL and reset mappings; there is no munmap in this prototype.

`mmap(offset,len)` records a logical range, returns the corresponding virtual base plus the within-page offset, and does not start I/O. Unaligned offset is supported. The first page includes its file-aligned prefix; the last page is mapped after valid bytes arrive. Bytes outside the requested range in those boundary pages are not part of the API and have unspecified content.

The physical cache is divided into equal windows, each assigned a logical window tag. A 64-bit ready mask tracks mapped pages and a 64-bit want mask tracks pending prefetch. Only resident windows have metadata; the number of file pages does not determine metadata size. The replacement policy is oldest last fault (not true LRU, as cache hits are not visible to these callbacks). On eviction all mapped pages in the chosen window are unmapped. An active or paused DMA window cannot be evicted. Lookup and selection are linear scans over the bounded slot array. The configured maximum slot count determines BSS usage, not the file length. The default 64-bit GCC build uses 164,144 bytes of static core data (~160.3 KiB); real page tables, stack, application, filesystem metadata and HAL memory are not included.

- `DEMAND`: benchmark uses one-page windows; only faulted pages are loaded.
- `FORWARD`: benchmark uses 16-page windows; load the faulted page first, then asynchronously prefetch the remaining higher-address pages in that aligned window.
- `ADAPTIVE`: same 16-page windows, but only request forward prefetch after two adjacent increasing page faults in the same window. No cache-hit observation, reverse prediction or global stream predictor is assumed.

There is at most one urgent logical job and one background logical job. An urgent fault outside the background job pauses its current DMA segment, loads the requested page and resumes the background job. A fault in the background job waits for the existing job to publish that page; the hardware contract does not permit remapping an unfinished DMA destination. A background job never allocates or evicts a cache window; only a CPU fault can do so. Pending prefetch lives in the resident slot masks and disappears on eviction. After the urgent job, the paused job is resumed first, then pending windows are selected by last-fault recency.

Every job is split by `offset2paddr`: `min(remaining, contiguous_len)`. In this experiment the core forwards offset translation to the driver, and the unchanged HAL simulates a chain of variable-length contiguous physical runs. If an extent ends inside an MMU page, the next segment completes that page before the mapping is published. Complete pages are mapped after each DMA completion, not before. A completed-but-not-yet-delivered callback is matched by DMA ID even when a different job is active. Task setup and callback processing are protected by the driver lock. The fault handler waits by repeatedly releasing and reacquiring that lock; interrupts/callbacks must run while unlocked. This is intentionally a minimal polling prototype, not an efficient platform sleep primitive. The lock must support the recursive behavior already defined by V2.

## Test workload

- 3 GiB file; 128 distinct sample ranges at widely separated offsets, 256 KiB per range (32 MiB populated plus EOF fixture).
- 16 MiB modeled physical RAM; 12 MiB data cache in every benchmark policy. Core metadata is separate from the HAL pool.
- 4 KiB page size, 200 MB/s transfer bandwidth, 30 us startup and 30 us restart. Physical runs repeat 32, 96, 64, 128, 32 KiB, separated by 16 KiB physical gaps. This represents fragmented file extents, not actual FAT traversal or NAND address-dependent latency.
- 32 interleaved mono 16-bit PCM read streams; 128 frames per 48 kHz block; pitches of 0.75, 1, 1.25, 1.5; one quarter of voices sustain-loop. Four banks of 384 blocks each switch the working set; the 12 MiB cache is forced to reuse pages. Reads include two lookahead samples but do not perform interpolation or audio synthesis.
- Correctness tests also use much smaller extents (1536, 5120, 3072, 8192 bytes) to exercise splits inside MMU pages, partial final pages, unaligned mapping, forced eviction, cross-page access, and 64-page masks.
- Paced mode sleeps for the remainder of each nominal 2.667 ms block; unpaced mode omits that sleep. This is a host scheduler test, not a hard-real-time guarantee. If a block overruns its budget, the next block begins after it finishes (no absolute audio clock catch-up). Timing includes byte validation, polling and host scheduling, but no synthesis or DSP workload.

## Results (one final run per timing mode; see raw logs)

| Policy | Paced faults | DMA starts | DMA MiB | Model service ms | Total measured fault wait ms | P95 block us | Blocks over 2.667 ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Demand | 3323 | 3323 | 12.980 | 167.745 | 362.051 | 611.603 | 11 |
| Forward | 256 | 631 | 16.000 | 107.556 | 33.978 | 150.382 | 5 |
| Adaptive | 512 | 887 | 16.000 | 113.736 | 57.614 | 266.985 | 5 |

All three use the same 52,689 page-touch events and 14,352,384 requested bytes, including repeated data. `page_hit_pct` is the fraction of these emulated page touches that did not cause a fault; it is not a per-byte hit rate. `dma_MiB` includes completed prefetch during the final drain, even when never consumed by the workload. The table compares complete policies, not an isolated read-ahead parameter: group replacement also changes between 1-page and 16-page windows.

Unpaced model service: demand 167.745 ms, forward 279.716 ms, adaptive 278.328 ms. Forward and adaptive incurred 3261 and 3227 actual pauses/restarts, respectively. Without inter-block idle time, speculative reads repeatedly get preempted; prefetch is not universally beneficial. In the paced trace forward reduces faults by about 92% and modeled DMA service by about 36%, while transferring more bytes. All four cold bank-switch blocks exceeded the nominal deadline under both prefetch policies in this run. Real target performance depends on driver interrupt behavior, storage latency distribution, MMU overhead, CPU/DSP work and buffer depth.

Validation: default 4 KiB CTest and original HAL smoke passed; correctness passed 20 consecutive runs; ASan/UBSan CTest passed; 1, 16, 64 KiB page-size CTests passed (with a larger compile-time slot limit). The actual timing logs are from optimized Linux builds. No Git commit or push was performed.
