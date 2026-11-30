#include "baremmap.h"

_Static_assert(BARE_MMAP_PAGE_SIZE > 0 && (BARE_MMAP_PAGE_SIZE & (BARE_MMAP_PAGE_SIZE - 1)) == 0, "page size must be a power of two");
_Static_assert(BAREMMAP_MAX_SLOTS > 1, "at least two cache slots required");

typedef struct {
    size_t tag;
    uint64_t ready, want, stamp;
    unsigned last_fault;
} slot_t;
typedef struct {
    size_t slot, first, count, total, copied, segment, published;
    mmap_dma_id_t id;
    int valid;
} job_t;
typedef struct {
    baremmap_config_t cfg;
    mmap_paddr_t physical;
    size_t slots, window_bytes, source_start, data_len, pages;
    int mounted, failed;
    uint64_t clock;
    slot_t slot[BAREMMAP_MAX_SLOTS];
    job_t urgent, background;
    baremmap_stats_t stats;
} core_t;
static core_t core;

static size_t min_size(size_t a, size_t b) { return a < b ? a : b; }
static size_t page_count(size_t bytes) { return bytes / MMAP_PAGE_SIZE + (bytes % MMAP_PAGE_SIZE != 0); }
static uint64_t low_bits(size_t n) { return n == 64 ? UINT64_MAX : (UINT64_C(1) << n) - 1; }
static uint64_t bit_range(size_t first, size_t count) { return low_bits(count) << first; }
static size_t first_bit(uint64_t bits) {
    size_t n = 0;
    while (!(bits & 1)) { bits >>= 1; ++n; }
    return n;
}
static size_t run_length(uint64_t bits, size_t first) {
    size_t n = 0;
    bits >>= first;
    while (bits & 1) { ++n; bits >>= 1; }
    return n;
}
static size_t group_pages(size_t tag) { return min_size(core.cfg.window_pages, core.pages - tag * core.cfg.window_pages); }
static mmap_vaddr_t virtual_page(size_t slot, size_t page) {
    return core.cfg.virtual_base + (core.slot[slot].tag * core.cfg.window_pages + page) * MMAP_PAGE_SIZE;
}
static mmap_paddr_t physical_page(size_t slot, size_t page) {
    return core.physical + slot * core.window_bytes + page * MMAP_PAGE_SIZE;
}
static int protected_slot(size_t slot) {
    return (core.urgent.valid && core.urgent.slot == slot) || (core.background.valid && core.background.slot == slot);
}
static void evict(size_t slot) {
    uint64_t mask = core.slot[slot].ready;
    while (mask) {
        size_t first = first_bit(mask), n = run_length(mask, first);
        driver_mmu_unmap(physical_page(slot, first), virtual_page(slot, first), n * MMAP_PAGE_SIZE);
        core.stats.evicted_pages += n;
        mask &= ~bit_range(first, n);
    }
    core.slot[slot].ready = core.slot[slot].want = 0;
}
static size_t find_or_allocate(size_t tag) {
    size_t victim = SIZE_MAX;
    for (size_t i = 0; i < core.slots; ++i) {
        if (core.slot[i].tag == tag) return i;
        if (!protected_slot(i) && (victim == SIZE_MAX || core.slot[i].stamp < core.slot[victim].stamp)) victim = i;
    }
    evict(victim);
    core.slot[victim].tag = tag;
    core.slot[victim].last_fault = 64;
    return victim;
}
static int covers(const job_t *j, size_t slot, size_t page) {
    return j->valid && j->slot == slot && page >= j->first && page - j->first < j->count;
}
static void make_job(job_t *j, size_t slot, size_t first, size_t count) {
    size_t start = (core.slot[slot].tag * core.cfg.window_pages + first) * MMAP_PAGE_SIZE;
    *j = (job_t){0};
    j->slot = slot;
    j->first = first;
    j->count = count;
    j->total = min_size(count * MMAP_PAGE_SIZE, core.data_len - start);
    j->valid = 1;
    core.slot[slot].want &= ~bit_range(first, count);
}
mmap_extent_t offset2paddr(size_t offset) { return driver_offset2paddr(offset); }
static void submit(job_t *j) {
    size_t offset = core.source_start + (core.slot[j->slot].tag * core.cfg.window_pages + j->first) * MMAP_PAGE_SIZE + j->copied;
    mmap_extent_t e = offset2paddr(offset);
    j->segment = min_size(e.contiguous_len, j->total - j->copied);
    j->id = driver_dma_start(e.paddr, physical_page(j->slot, j->first) + j->copied, j->segment);
}
static void dispatch(void) {
    job_t *j = &core.background;
    size_t next = SIZE_MAX;
    if (core.failed) return;
    if (core.urgent.valid) {
        if (!core.urgent.id) submit(&core.urgent);
        return;
    }
    if (j->valid) {
        if (!j->id) submit(j);
        return;
    }
    if (core.cfg.policy == BAREMMAP_DEMAND) return;
    for (size_t i = 0; i < core.slots; ++i) {
        if (core.slot[i].want && (next == SIZE_MAX || core.slot[i].stamp > core.slot[next].stamp)) next = i;
    }
    if (next != SIZE_MAX) {
        uint64_t mask = core.slot[next].want;
        size_t first = first_bit(mask);
        make_job(j, next, first, run_length(mask, first));
        submit(j);
    }
}
int baremmap_init(const baremmap_config_t *cfg) {
    size_t windows;
    if (!cfg || !cfg->virtual_base || cfg->virtual_base % MMAP_PAGE_SIZE || !cfg->virtual_size || cfg->virtual_size - 1 > UINTPTR_MAX - cfg->virtual_base || !cfg->window_pages || cfg->window_pages > 64 || cfg->window_pages > SIZE_MAX / MMAP_PAGE_SIZE || cfg->policy < BAREMMAP_DEMAND || cfg->policy > BAREMMAP_ADAPTIVE) return 0;
    windows = cfg->cache_bytes / (cfg->window_pages * MMAP_PAGE_SIZE);
    if (windows < 2 || windows > BAREMMAP_MAX_SLOTS) return 0;
    core.cfg = *cfg;
    core.slots = windows;
    core.window_bytes = cfg->window_pages * MMAP_PAGE_SIZE;
    core.physical = driver_pmemalloc(windows * core.window_bytes);
    core.mounted = core.failed = 0;
    core.clock = 0;
    core.urgent = core.background = (job_t){0};
    core.stats = (baremmap_stats_t){0};
    core.stats.cache_bytes = windows * core.window_bytes;
    core.stats.metadata_bytes = sizeof(core);
    for (size_t i = 0; i < windows; ++i) core.slot[i] = (slot_t){SIZE_MAX, 0, 0, 0, 64};
    return 1;
}
mmap_vaddr_t mmap(size_t offset, size_t len) {
    size_t prefix = offset % MMAP_PAGE_SIZE;
    if (!core.slots || core.mounted || !len || len > SIZE_MAX - offset || len > SIZE_MAX - prefix || page_count(prefix + len) > core.cfg.virtual_size / MMAP_PAGE_SIZE) return 0;
    core.source_start = offset - prefix;
    core.data_len = prefix + len;
    core.pages = page_count(core.data_len);
    core.mounted = 1;
    return core.cfg.virtual_base + prefix;
}
void page_fault(mmap_vaddr_t vaddr) {
    size_t page, tag, local, slot;
    uint64_t bit;
    if (!core.mounted || vaddr < core.cfg.virtual_base || vaddr - core.cfg.virtual_base >= core.data_len) return;
    page = (vaddr - core.cfg.virtual_base) / MMAP_PAGE_SIZE;
    tag = page / core.cfg.window_pages;
    local = page % core.cfg.window_pages;
    bit = UINT64_C(1) << local;
    driver_lock();
    if (core.failed) { driver_unlock(); return; }
    ++core.stats.faults;
    slot = find_or_allocate(tag);
    slot_t *s = &core.slot[slot];
    s->stamp = ++core.clock;
    if (core.cfg.policy == BAREMMAP_FORWARD || (core.cfg.policy == BAREMMAP_ADAPTIVE && s->last_fault < 64 && local == (size_t)s->last_fault + 1)) {
        uint64_t mask = low_bits(group_pages(tag)) & ~low_bits(local + 1) & ~s->ready;
        if (core.background.valid && core.background.slot == slot) mask &= ~bit_range(core.background.first, core.background.count);
        s->want |= mask;
    }
    s->last_fault = (unsigned)local;
    if (!(s->ready & bit)) {
        if (covers(&core.background, slot, local)) ++core.stats.prefetch_waits;
        else {
            if (core.background.valid && core.background.id) {
                driver_dma_kill(core.background.id);
                core.background.id = 0;
            }
            make_job(&core.urgent, slot, local, 1);
        }
    }
    dispatch();
    while (!(s->ready & bit) && !core.failed) {
        driver_unlock();
        driver_lock();
    }
    driver_unlock();
}
void dma_done(mmap_dma_id_t id, mmap_dma_status_t status) {
    job_t *j;
    size_t complete, n;
    driver_lock();
    if (core.urgent.valid && core.urgent.id == id) j = &core.urgent;
    else if (core.background.valid && core.background.id == id) j = &core.background;
    else { driver_unlock(); return; }
    if (status != MMAP_DMA_OK) {
        j->id = 0;
        j->valid = 0;
        core.failed = 1;
        ++core.stats.dma_errors;
        driver_unlock();
        return;
    }
    j->copied += j->segment;
    j->id = 0;
    complete = j->copied == j->total ? j->count : j->copied / MMAP_PAGE_SIZE;
    n = complete - j->published;
    if (n) {
        size_t first = j->first + j->published;
        driver_mmu_map(physical_page(j->slot, first), virtual_page(j->slot, first), n * MMAP_PAGE_SIZE);
        core.slot[j->slot].ready |= bit_range(first, n);
        if (j == &core.urgent) core.stats.demand_pages += n;
        else core.stats.prefetch_pages += n;
        j->published = complete;
    }
    if (j->copied == j->total) j->valid = 0;
    dispatch();
    driver_unlock();
}
baremmap_stats_t baremmap_stats(void) {
    baremmap_stats_t result;
    driver_lock();
    result = core.stats;
    driver_unlock();
    return result;
}
