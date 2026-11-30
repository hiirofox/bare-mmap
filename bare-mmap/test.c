#ifndef _WIN32
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#endif
#define MMAP_DRIVER_EMU_HOST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "baremmap.h"

#define MIB ((size_t)1024 * 1024)
#define FILE_SIZE (3 * MIB * 1024)
#define VOICES 32
#define PHASES 4
#define BLOCKS 384
#define FRAMES 128
#define RATE 48000
#define SAMPLE_BYTES (256 * 1024)
#define BLOCK_NS (UINT64_C(1000000000) * FRAMES / RATE)
#define VBASE ((mmap_vaddr_t)0x10000000)

static const char *path = "baremmap-test-source.bin";
static const size_t fragmented[] = {32 * 1024, 96 * 1024, 64 * 1024, 128 * 1024, 32 * 1024};
static const size_t split_extents[] = {1536, 5120, 3072, 8192};
static int failed;
static uint64_t logical_bytes, page_touches;

static void check(int cond, const char *message) {
    if (!cond) { fprintf(stderr, "%s\n", message); failed = 1; exit(1); }
}
static size_t sample_offset(size_t i) { return 8 * MIB + i * 23 * MIB + (i % 7) * 256; }
static uint8_t sample_byte(size_t offset) {
    uint64_t v = (uint64_t)offset;
    return (uint8_t)((v ^ (v >> 7) ^ (v >> 19) ^ (v >> 27)) * UINT64_C(0x9d));
}
static void seek_file(FILE *f, size_t offset) {
#ifdef _WIN32
    check(_fseeki64(f, (__int64)offset, SEEK_SET) == 0, "file seek failed");
#else
    check(fseeko(f, (off_t)offset, SEEK_SET) == 0, "file seek failed");
#endif
}
static void write_region(FILE *f, size_t offset, size_t len) {
    uint8_t buf[4096];
    seek_file(f, offset);
    while (len) {
        size_t n = len < sizeof(buf) ? len : sizeof(buf);
        for (size_t i = 0; i < n; ++i) buf[i] = sample_byte(offset + i);
        check(fwrite(buf, 1, n, f) == n, "file write failed");
        offset += n;
        len -= n;
    }
}
static void create_source(void) {
    FILE *f = fopen(path, "wbx");
    check(f != NULL, "cannot create test source; existing file is not overwritten");
    for (size_t i = 0; i < VOICES * PHASES; ++i) write_region(f, sample_offset(i), SAMPLE_BYTES);
    write_region(f, FILE_SIZE - 2 * MMAP_PAGE_SIZE - 17, 2 * MMAP_PAGE_SIZE + 17);
    check(fclose(f) == 0, "file close failed");
}
static void checked_read(mmap_vaddr_t addr, size_t offset, size_t len, uint8_t *buf) {
    emu_read(addr, buf, len);
    for (size_t i = 0; i < len; ++i) {
        if (buf[i] != sample_byte(offset + i)) {
            fprintf(stderr, "data mismatch offset=%zu expected=%u got=%u\n", offset + i, (unsigned)sample_byte(offset + i), (unsigned)buf[i]);
            exit(1);
        }
    }
    logical_bytes += len;
    page_touches += (addr % MMAP_PAGE_SIZE + len - 1) / MMAP_PAGE_SIZE + 1;
}
static mmap_vaddr_t mount_file(baremmap_policy_t policy, size_t window_pages, size_t cache_bytes, const size_t *pattern, size_t pattern_count, size_t offset, size_t len) {
    emu_config_t hw = {16 * MIB, 200, 30, 16 * 1024, pattern, pattern_count, 1};
    baremmap_config_t config = {VBASE, FILE_SIZE + MMAP_PAGE_SIZE, cache_bytes, window_pages, policy};
    emu_open_file(&hw, path);
    check(baremmap_init(&config), "core init failed");
    mmap_vaddr_t addr = mmap(offset, len);
    check(addr != 0, "mmap failed");
    return addr;
}
static void correctness(void) {
    const size_t P = MMAP_PAGE_SIZE;
    uint8_t *buf = malloc(2 * P + 17);
    check(buf != NULL, "test buffer allocation failed");
    for (int policy = BAREMMAP_DEMAND; policy <= BAREMMAP_ADAPTIVE; ++policy) {
        const size_t window = policy == BAREMMAP_DEMAND ? 1 : 2;
        mmap_vaddr_t addr = mount_file((baremmap_policy_t)policy, window, 4 * P, split_extents, sizeof(split_extents) / sizeof(split_extents[0]), 0, FILE_SIZE);
        for (size_t round = 0; round < 12; ++round) {
            size_t i = (round * 13) % (VOICES * PHASES);
            size_t off = sample_offset(i) + 33;
            checked_read(addr + off, off, 2 * P + 17, buf);
            checked_read(addr + off + P, off + P, P, buf);
        }
        checked_read(addr + FILE_SIZE - 2 * P - 17, FILE_SIZE - 2 * P - 17, 2 * P + 17, buf);
        emu_wait_idle();
        baremmap_stats_t s = baremmap_stats();
        emu_stats_t h = emu_stats();
        check(s.evicted_pages > 0, "eviction was not exercised");
        check(s.faults == h.page_faults && h.dma_starts == h.dma_completions + h.dma_kills - h.dma_suppressed && !s.dma_errors, "inconsistent callback stats");
        check(h.physical_memory_used <= 4 * P && h.mapped_pages_peak <= 4, "cache limit exceeded");
        emu_close();
        const size_t start = sample_offset(0) + 3;
        const size_t len = 2 * P + 133;
        addr = mount_file((baremmap_policy_t)policy, window, 4 * P, split_extents, sizeof(split_extents) / sizeof(split_extents[0]), start, len);
        check(addr == VBASE + start % P, "unaligned mapping address");
        checked_read(addr, start, 2 * P + 17, buf);
        checked_read(addr + len - 31, start + len - 31, 31, buf);
        emu_wait_idle();
        emu_close();
    }
    mmap_vaddr_t addr = mount_file(BAREMMAP_FORWARD, 64, 128 * P, fragmented, sizeof(fragmented) / sizeof(fragmented[0]), 0, FILE_SIZE);
    checked_read(addr + sample_offset(0), sample_offset(0), P, buf);
    emu_wait_idle();
    check(baremmap_stats().prefetch_pages > 0, "64-page window prefetch was not exercised");
    emu_close();
    free(buf);
    puts("correctness: PASS (fragmentation, unaligned map, eviction, partial EOF, 64-page window)");
}

typedef struct {
    size_t base;
    uint64_t phase, step;
    size_t loop_start, loop_end;
} voice_t;
static voice_t make_voice(size_t bank, size_t voice) {
    static const unsigned rates[] = {49152, 65536, 81920, 98304};
    voice_t v = {0};
    v.base = sample_offset(bank * VOICES + voice);
    v.step = rates[voice % 4];
    if (voice % 4 == 0) { v.loop_start = 12288; v.loop_end = 20480; }
    return v;
}
static void voice_read(mmap_vaddr_t addr, voice_t *v) {
    uint8_t buf[FRAMES * 4 + 16];
    uint64_t next = v->phase + v->step * FRAMES;
    size_t start = (size_t)(v->phase >> 16), end = (size_t)(next >> 16) + 2;
    if (v->loop_end && end > v->loop_end) {
        size_t off = v->base + 2 * start;
        if (start < v->loop_end) checked_read(addr + off, off, 2 * (v->loop_end - start), buf);
        off = v->base + 2 * v->loop_start;
        checked_read(addr + off, off, 2 * (end - v->loop_end), buf);
    } else {
        size_t off = v->base + 2 * start;
        checked_read(addr + off, off, 2 * (end - start), buf);
    }
    if (v->loop_end && next >= ((uint64_t)v->loop_end << 16)) next -= (uint64_t)(v->loop_end - v->loop_start) << 16;
    v->phase = next;
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void benchmark(baremmap_policy_t policy, const char *name, size_t window, int paced) {
    mmap_vaddr_t addr = mount_file(policy, window, 12 * MIB, fragmented, sizeof(fragmented) / sizeof(fragmented[0]), 0, FILE_SIZE);
    uint64_t durations[PHASES * BLOCKS], sum = 0, worst = 0, missed = 0, cold_missed = 0;
    uint64_t cold_max = 0;
    logical_bytes = page_touches = 0;
    uint64_t start = emu_now_ns();
    for (size_t phase = 0; phase < PHASES; ++phase) {
        voice_t voices[VOICES];
        for (size_t v = 0; v < VOICES; ++v) voices[v] = make_voice(phase, v);
        for (size_t block = 0; block < BLOCKS; ++block) {
            uint64_t t0 = emu_now_ns();
            for (size_t v = 0; v < VOICES; ++v) voice_read(addr, &voices[v]);
            uint64_t dt = emu_now_ns() - t0;
            durations[phase * BLOCKS + block] = dt;
            sum += dt;
            if (dt > worst) worst = dt;
            if (dt > BLOCK_NS) ++missed;
            if (!block) {
                if (dt > BLOCK_NS) ++cold_missed;
                if (dt > cold_max) cold_max = dt;
            }
            if (paced) emu_sleep_until(t0 + BLOCK_NS);
        }
    }
    uint64_t workload_end = emu_now_ns();
    emu_wait_idle();
    uint64_t end = emu_now_ns();
    emu_stats_t h = emu_stats();
    baremmap_stats_t s = baremmap_stats();
    qsort(durations, PHASES * BLOCKS, sizeof(durations[0]), cmp_u64);
    check(h.page_faults == s.faults && h.dma_starts == h.dma_completions + h.dma_kills - h.dma_suppressed && !s.dma_errors, "benchmark callback stats inconsistent");
    check(h.physical_memory_used == s.cache_bytes && h.physical_memory_used <= 12 * MIB, "benchmark RAM limit");
    printf("%s,%s,%zu,%zu,%zu,%" PRIu64 ",%" PRIu64 ",%.4f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%" PRIu64 ",%" PRIu64 ",%.3f,%.3f\n",
        name, paced ? "paced" : "unpaced", window, s.cache_bytes, s.metadata_bytes, logical_bytes, page_touches,
        100.0 * (double)(page_touches - h.page_faults) / (double)page_touches,
        h.page_faults, s.demand_pages, s.prefetch_pages, s.prefetch_waits, s.evicted_pages, h.dma_starts,
        (double)h.dma_bytes / MIB, (double)h.dma_model_ns / 1e6, (double)h.page_fault_wait_ns / 1e6,
        h.page_faults ? (double)h.page_fault_wait_ns / h.page_faults / 1e3 : 0.0, (double)h.page_fault_max_ns / 1e3,
        (double)sum / (PHASES * BLOCKS) / 1e3, (double)durations[(PHASES * BLOCKS * 95 + 99) / 100 - 1] / 1e3,
        (double)worst / 1e3, (double)cold_max / 1e3, missed, cold_missed,
        (double)(workload_end - start) / 1e6, (double)(end - workload_end) / 1e6);
    printf("# %s: kills=%" PRIu64 ", suppressed=%" PRIu64 ", mapped_peak=%" PRIu64 ", busy_ms=%.3f, idle_ms=%.3f\n", name, h.dma_kills, h.dma_suppressed, h.mapped_pages_peak, (double)h.dma_busy_ns / 1e6, (double)h.dma_idle_ns / 1e6);
    fflush(stdout);
    emu_close();
}
int main(int argc, char **argv) {
    int check_only = argc == 2 && strcmp(argv[1], "--check") == 0;
    int paced = !(argc == 2 && strcmp(argv[1], "--unpaced") == 0);
    check(argc == 1 || (argc == 2 && (check_only || !paced)), "usage: mmap_test [--check|--unpaced]");
    create_source();
    correctness();
    if (!check_only) {
        puts("policy,timing,window_pages,cache_bytes,metadata_bytes,logical_bytes,page_touches,page_hit_pct,faults,demand_pages,prefetch_pages,prefetch_waits,evicted_pages,dma_starts,dma_MiB,dma_model_ms,fault_wait_ms,fault_avg_us,fault_max_us,block_avg_us,block_p95_us,block_max_us,cold_max_us,blocks_over_budget,cold_over_budget,workload_ms,drain_ms");
        benchmark(BAREMMAP_DEMAND, "demand", 1, paced);
        benchmark(BAREMMAP_FORWARD, "forward", 16, paced);
        benchmark(BAREMMAP_ADAPTIVE, "adaptive", 16, paced);
    }
    check(remove(path) == 0, "cannot remove test source");
    return failed;
}
