#define BAREMMAP_NO_SHORT_NAMES
#include "mmap_driver_aw_f101.h"
#include "baremmap.h"
#include <cache.h>
#include <timer.h>
#include <drivers/intc/intc.h>

#if !defined(__riscv) || __riscv_xlen != 32
#error F101 driver requires RV32
#endif
_Static_assert(MMAP_PAGE_SIZE == 4096, "Sv32 requires 4 KiB pages");
_Static_assert(FF_MIN_SS == 512 && FF_MAX_SS == 512 && FF_USE_FASTSEEK, "512-byte FatFs with Fast Seek required");

#define PGSZ 4096u
#define BIGPG (4u * 1024u * 1024u)
#define PTE_V 1u
#define PTE_R 2u
#define PTE_W 4u
#define PTE_X 8u
#define PTE_U 16u
#define PTE_A 64u
#define PTE_D 128u
#define MIE_BIT 8u
#define MPP_MASK (3u << 11)
#define MPP_M (3u << 11)
#define MPRV_BIT (1u << 17)
#define SMHC0_IRQ 40
#define SMHC0_BASE 0x04020000u
#define SECTOR 512u
#define CSR_READ(reg) ({ uint32_t v; __asm__ volatile("csrr %0, " #reg : "=r"(v)); v; })
#define CSR_WRITE(reg,v) __asm__ volatile("csrw " #reg ", %0" :: "r"((uint32_t)(v)) : "memory")

typedef struct {
    mmap_dma_id_t id;
    size_t len, direct;
    uintptr_t dst;
    uint32_t blocks, events, dma_events;
    uint64_t started;
} job_t;

typedef struct {
    uint32_t x[32], status, epc, badvaddr, cause, insn;
} trap_frame_t;

static struct {
    aw_f101_config_t cfg;
    sdmmc_pdata_t *card;
    size_t file_size, extent_count, physical_used, tables;
    uint32_t *root, *l0;
    uint8_t table_used[1024];
    uint16_t table_live[1024];
    job_t job;
    sdhci_reg_t *reg;
    sunxi_sdhci_desc_t *desc;
    size_t desc_capacity;
    mmap_dma_id_t next_id;
    unsigned depth, saved_status, servicing, faulting, prepared, enabled;
    uintptr_t fault_addr;
} d;
static uint8_t bounce[SECTOR] __attribute__((aligned(64)));

static void die(void) __attribute__((noreturn));
static void die(void) { __asm__ volatile("csrci mstatus, 8" ::: "memory"); for (;;) __asm__ volatile("wfi"); }
static void require(int ok) { if (!ok) die(); }
static size_t min_size(size_t a, size_t b) { return a < b ? a : b; }
static uint64_t end(aw_f101_range_t r) { return (uint64_t)r.base + r.size; }
static int aligned_range(aw_f101_range_t r, size_t align) {
    return r.size && !(r.base % align) && !(r.size % align) && end(r) <= (UINT64_C(1) << 32);
}
static int intersects(aw_f101_range_t a, aw_f101_range_t b) { return (uint64_t)a.base < end(b) && (uint64_t)b.base < end(a); }
static int contains(aw_f101_range_t r, uintptr_t base, size_t len) { return base >= r.base && len && (uint64_t)base + len <= end(r); }
static int identity_covers(const aw_f101_config_t *cfg, aw_f101_range_t r) {
    for (size_t i = 0; i < cfg->identity_count; ++i)
        if (contains(cfg->identity[i], r.base, r.size)) return 1;
    return 0;
}
static void clear_page(uint32_t *p) { for (unsigned i = 0; i < 1024; ++i) p[i] = 0; }
static uint32_t pte_addr(uintptr_t p) { return (uint32_t)(p >> 12) << 10; }
static uintptr_t pte_phys(uint32_t pte) { return (uintptr_t)(pte >> 10) << 12; }
static void clean(uintptr_t p, size_t n) { if (n) flush_dcache_range(p, (uint64_t)p + n); }
static void invalidate(uintptr_t p, size_t n) { if (n) invalidate_dcache_range(p, (uint64_t)p + n); }
static void tlb_sync(void) { __asm__ volatile("fence rw,rw\nsfence.vma x0,x0" ::: "memory"); }
static uint32_t *table(uintptr_t v, int create, size_t *index) {
    uint32_t *r = &d.root[v >> 22];
    if (!(*r & PTE_V)) {
        if (!create) return 0;
        size_t k;
        for (k = 0; k < d.tables && d.table_used[k]; ++k) {}
        require(k < d.tables);
        uint32_t *t = d.l0 + k * 1024;
        clear_page(t);
        clean((uintptr_t)t, PGSZ);
        d.table_used[k] = 1;
        d.table_live[k] = 0;
        *r = pte_addr((uintptr_t)t) | PTE_V;
        clean((uintptr_t)r, sizeof(*r));
    }
    require(!(*r & (PTE_R | PTE_W | PTE_X)));
    uintptr_t p = pte_phys(*r);
    require(p >= (uintptr_t)d.l0 && (p - (uintptr_t)d.l0) / PGSZ < d.tables);
    *index = (p - (uintptr_t)d.l0) / PGSZ;
    return (uint32_t *)p;
}
static int page_present(uintptr_t v) {
    size_t k;
    uint32_t *t = table(v, 0, &k);
    return t && (t[(v >> 12) & 1023] & PTE_V);
}
static int build_extents(const aw_f101_config_t *cfg, FIL *file, sdmmc_pdata_t *card) {
    if (!file || !file->obj.fs || !card || !card->online || !card->hci || card->hci->mmc.read_bl_len != SECTOR || !file->obj.objsize || file->obj.objsize > SIZE_MAX) return 0;
    FATFS *fs = file->obj.fs;
    if (!fs->csize || !cfg->clmt || cfg->clmt_words < 2 || cfg->clmt_words > UINT32_MAX || !cfg->extents || !cfg->extent_capacity) return 0;
    DWORD *old = file->cltbl;
    cfg->clmt[0] = (DWORD)cfg->clmt_words;
    file->cltbl = cfg->clmt;
    FRESULT result = f_lseek(file, CREATE_LINKMAP);
    file->cltbl = old;
    if (result != FR_OK || cfg->clmt[0] > cfg->clmt_words || cfg->clmt[0] < 2) return 0;
    size_t left = (size_t)file->obj.objsize, off = 0, n = 0;
    for (size_t i = 1; i < cfg->clmt[0]; i += 2) {
        uint32_t count = cfg->clmt[i];
        if (!count) break;
        if (i + 1 >= cfg->clmt[0] || n == cfg->extent_capacity) return 0;
        uint32_t first = cfg->clmt[i + 1];
        if (first < 2 || first >= fs->n_fatent || count > fs->n_fatent - first) return 0;
        uint64_t sectors = (uint64_t)count * fs->csize;
        uint64_t relative = (uint64_t)(first - 2) * fs->csize;
        if ((uint64_t)fs->database > UINT64_MAX - relative) return 0;
        uint64_t lba = (uint64_t)fs->database + relative;
        if (lba > card->hci->mmc.lba || sectors > (uint64_t)card->hci->mmc.lba - lba) return 0;
        size_t len = sectors * SECTOR > left ? left : (size_t)(sectors * SECTOR);
        if (!len) break;
        cfg->extents[n++] = (aw_f101_extent_t){off, len, lba};
        off += len;
        left -= len;
        if (!left) break;
    }
    if (left) return 0;
    d.file_size = off;
    d.extent_count = n;
    return 1;
}
static const aw_f101_extent_t *locate(size_t offset) {
    require(d.prepared && offset < d.file_size);
    size_t lo = 0, hi = d.extent_count;
    while (hi - lo > 1) {
        size_t mid = lo + (hi - lo) / 2;
        if (d.cfg.extents[mid].offset <= offset) lo = mid; else hi = mid;
    }
    const aw_f101_extent_t *e = &d.cfg.extents[lo];
    require(offset - e->offset < e->len);
    return e;
}
int aw_f101_prepare(const aw_f101_config_t *cfg, FIL *file, sdmmc_pdata_t *card) {
    if (d.prepared || !cfg || !cfg->physical_pool.base || !cfg->page_table_pool.base || !cfg->virtual_window.base || !cfg->identity || !cfg->identity_count || !aligned_range(cfg->physical_pool, PGSZ) || !aligned_range(cfg->page_table_pool, PGSZ) || !aligned_range(cfg->virtual_window, PGSZ)) return 0;
    if (cfg->page_table_pool.size < 2 * PGSZ || cfg->page_table_pool.size > 1025u * PGSZ || intersects(cfg->physical_pool, cfg->page_table_pool)) return 0;
    if (!identity_covers(cfg, cfg->physical_pool) || !identity_covers(cfg, cfg->page_table_pool)) return 0;
    if (!cfg->max_dma_bytes || cfg->max_dma_bytes % PGSZ || cfg->max_dma_bytes > 1024u * 1024u || !cfg->timeout_us) return 0;
    if (!card || !card->hci || !card->online || (uintptr_t)card->hci->mmc_host.reg != SMHC0_BASE || !card->hci->mmc_host.sdhci_desc || card->hci->mmc_host.fatal_err) return 0;
    uintptr_t desc_base = (uintptr_t)card->hci->mmc_host.sdhci_desc;
    size_t desc_needed = (cfg->max_dma_bytes / SMHC_DES_BUFFER_MAX_LEN + 2) * sizeof(sunxi_sdhci_desc_t);
    aw_f101_range_t desc_range = {desc_base, desc_needed};
    if ((desc_base & 63u) || card->hci->dma_des_size < desc_needed || !identity_covers(cfg, desc_range) || intersects(desc_range, cfg->physical_pool) || intersects(desc_range, cfg->page_table_pool)) return 0;
    for (size_t i = 0; i < cfg->identity_count; ++i) {
        if (!aligned_range(cfg->identity[i], BIGPG) || intersects(cfg->identity[i], cfg->virtual_window)) return 0;
        for (size_t j = 0; j < i; ++j) if (intersects(cfg->identity[i], cfg->identity[j])) return 0;
    }
    if (!build_extents(cfg, file, card)) return 0;
    d.cfg = *cfg;
    d.card = card;
    d.reg = card->hci->mmc_host.reg;
    d.desc = card->hci->mmc_host.sdhci_desc;
    d.desc_capacity = desc_needed / sizeof(*d.desc);
    d.root = (uint32_t *)cfg->page_table_pool.base;
    d.l0 = d.root + 1024;
    d.tables = cfg->page_table_pool.size / PGSZ - 1;
    clear_page(d.root);
    for (size_t i = 0; i < cfg->identity_count; ++i) {
        aw_f101_range_t r = cfg->identity[i];
        for (uint64_t p = r.base; p < end(r); p += BIGPG)
            d.root[p >> 22] = pte_addr((uintptr_t)p) | PTE_V | PTE_R | PTE_W | PTE_X | PTE_U | PTE_A | PTE_D;
    }
    clean((uintptr_t)d.root, PGSZ);
    d.next_id = 1;
    d.prepared = 1;
    return 1;
}
size_t aw_f101_extent_count(void) { return d.extent_count; }

#define DMA_ERROR_BITS (SMHC_IDMAC_FATAL_BUS_ERROR | SMHC_IDMAC_DESTINATION_INVALID | SMHC_IDMAC_CARD_ERROR_SUM | SMHC_IDMAC_ABNORMAL_INTERRUPT_SUM | SMHC_IDMAC_HOST_ABORT_INTERRUPT)
#define CARD_ERROR_BITS ((uint32_t)MMC_STATUS_MASK)
#define CMD_FLAGS ((uint32_t)SMHC_CMD_START | SMHC_CMD_RESP_EXPIRE | SMHC_CMD_CHECK_RESPONSE_CRC)

static void io_sync(void) { __asm__ volatile("fence iorw,iorw" ::: "memory"); }
static int expired(uint64_t start) { return time_us() - start >= d.cfg.timeout_us; }
static int wait_clear(volatile uint32_t *reg, uint32_t bits) {
    uint64_t start = time_us();
    while (*reg & bits) if (expired(start)) return 0;
    return 1;
}
static void clear_irq(void) {
    d.reg->rint = UINT32_MAX;
    d.reg->idst = 0x337u | SMHC_IDMAC_HOST_ABORT_INTERRUPT;
    io_sync();
}
static void mask_irq(void) {
    d.reg->imask = 0;
    d.reg->idie = 0;
    d.reg->gctrl &= ~SMHC_GCTRL_INTERRUPT_ENABLE;
    io_sync();
}
static int command(uint32_t index, uint32_t arg, uint32_t flags, uint32_t *response) {
    sdhci_reg_t *r = d.reg;
    if (!wait_clear(&r->cmd, (uint32_t)SMHC_CMD_START)) return 0;
    r->rint = UINT32_MAX;
    r->arg = arg;
    io_sync();
    r->cmd = CMD_FLAGS | flags | index;
    uint64_t start = time_us();
    for (;;) {
        uint32_t status = r->rint;
        if (status & SMHC_RINT_INTERRUPT_ERROR_BIT) return 0;
        if (status & SMHC_RINT_COMMAND_DONE) break;
        if (expired(start)) return 0;
    }
    *response = r->resp0;
    r->rint = UINT32_MAX;
    return 1;
}
static int card_ready(void) {
    uint64_t start = time_us();
    if (!wait_clear(&d.reg->status, SMHC_STATUS_CARD_DATA_BUSY)) return 0;
    do {
        uint32_t status;
        if (!command(MMC_CMD_SEND_STATUS, d.card->hci->mmc.rca << 16, SMHC_CMD_WAIT_PRE_OVER, &status)) return 0;
        if (status & CARD_ERROR_BITS) return 0;
        if ((status & MMC_STATUS_RDY_FOR_DATA) && ((status >> 9) & 15u) == 4u) return 1;
    } while (!expired(start));
    return 0;
}
static int stop_engine(void) {
    sdhci_reg_t *r = d.reg;
    mask_irq();
    r->dmac = 0;
    r->gctrl |= SMHC_GCTRL_DMA_RESET;
    if (!wait_clear(&r->gctrl, SMHC_GCTRL_DMA_RESET)) return 0;
    r->gctrl &= ~SMHC_GCTRL_DMA_ENABLE;
    r->gctrl |= SMHC_GCTRL_FIFO_RESET;
    if (!wait_clear(&r->gctrl, SMHC_GCTRL_FIFO_RESET)) return 0;
    if (!wait_clear(&r->idst, 15u << 13)) return 0;
    io_sync();
    clear_irq();
    return 1;
}
static void release_buffers(const job_t *j) {
    invalidate(j->dst, j->direct);
    if (j->len != j->direct) invalidate((uintptr_t)bounce, SECTOR);
}
static int abort_transfer(void) {
    uint32_t events = d.job.events | d.reg->rint;
    uint32_t ended = d.job.blocks > 1 ? SMHC_RINT_AUTO_COMMAND_DONE : SMHC_RINT_DATA_OVER;
    if (!stop_engine()) return 0;
    if (!(events & ended)) {
        uint32_t response;
        (void)command(MMC_CMD_STOP_TRANSMISSION, 0, SMHC_CMD_STOP_ABORT_CMD, &response);
    }
    if (!card_ready()) return 0;
    clear_irq();
    release_buffers(&d.job);
    return 1;
}
static void finish_transfer(int ok) {
    job_t j = d.job;
    if (ok) {
        if (!stop_engine() || !card_ready()) ok = 0;
        if (ok) {
            release_buffers(&j);
            if (j.len != j.direct) {
                uint8_t *dst = (uint8_t *)(j.dst + j.direct);
                for (size_t i = 0; i < j.len - j.direct; ++i) dst[i] = bounce[i];
                clean((uintptr_t)dst, j.len - j.direct);
            }
        }
    }
    if (!ok) require(abort_transfer());
    d.job.id = 0;
    dma_done(j.id, ok ? MMAP_DMA_OK : MMAP_DMA_ERROR);
}
static void service(void) {
    if (d.servicing || !d.job.id) return;
    d.servicing = 1;
    sdhci_reg_t *r = d.reg;
    uint32_t events = r->rint, dma_events = r->idst;
    d.job.events |= events;
    d.job.dma_events |= dma_events;
    r->rint = events;
    r->idst = dma_events & (0x337u | SMHC_IDMAC_HOST_ABORT_INTERRUPT);
    io_sync();
    uint32_t ended = d.job.blocks > 1 ? SMHC_RINT_AUTO_COMMAND_DONE : SMHC_RINT_DATA_OVER;
    if ((d.job.events & SMHC_RINT_INTERRUPT_ERROR_BIT) || (d.job.dma_events & DMA_ERROR_BITS)) finish_transfer(0);
    else if ((d.job.events & (ended | SMHC_RINT_COMMAND_DONE)) == (ended | SMHC_RINT_COMMAND_DONE) && (d.job.dma_events & SMHC_IDMAC_RECEIVE_INTERRUPT)) {
        finish_transfer(!(r->resp0 & CARD_ERROR_BITS));
    } else if (expired(d.job.started)) finish_transfer(0);
    d.servicing = 0;
}
static void smhc_irq(void *unused) {
    (void)unused;
    driver_lock();
    if (d.job.id) service(); else clear_irq();
    driver_unlock();
}
void driver_lock(void) {
    uint32_t previous;
    __asm__ volatile("csrrc %0, mstatus, %1" : "=r"(previous) : "r"(MIE_BIT | MPRV_BIT) : "memory");
    if (!d.depth++) d.saved_status = previous & (MIE_BIT | MPRV_BIT);
}
void driver_unlock(void) {
    require(d.depth != 0);
    if (--d.depth) return;
    unsigned saved = d.saved_status;
    if (d.faulting && !d.servicing && !page_present(d.fault_addr)) service();
    __asm__ volatile("csrs mstatus, %0" :: "r"(saved) : "memory");
}
mmap_paddr_t driver_pmemalloc(size_t size) {
    require(d.prepared && size && size <= SIZE_MAX - (PGSZ - 1));
    size = (size + PGSZ - 1) & ~(size_t)(PGSZ - 1);
    require(size <= d.cfg.physical_pool.size - d.physical_used);
    uintptr_t p = d.cfg.physical_pool.base + d.physical_used;
    d.physical_used += size;
    return p;
}
static void check_mapping(uintptr_t p, uintptr_t v, size_t len) {
    require(!((p | v | len) & (PGSZ - 1)) && contains((aw_f101_range_t){d.cfg.physical_pool.base, d.physical_used}, p, len) && contains(d.cfg.virtual_window, v, len));
}
void driver_mmu_map(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len) {
    check_mapping(paddr, vaddr, len);
    for (size_t off = 0; off < len; off += PGSZ) {
        uintptr_t v = vaddr + off;
        size_t k;
        uint32_t *t = table(v, 1, &k), *p = &t[(v >> 12) & 1023];
        if (!(*p & PTE_V)) ++d.table_live[k];
        *p = pte_addr(paddr + off) | PTE_V | PTE_R | PTE_U | PTE_A;
        clean((uintptr_t)p, sizeof(*p));
    }
    tlb_sync();
}
void driver_mmu_unmap(mmap_paddr_t paddr, mmap_vaddr_t vaddr, size_t len) {
    check_mapping(paddr, vaddr, len);
    for (size_t off = 0; off < len; off += PGSZ) {
        uintptr_t v = vaddr + off;
        size_t k;
        uint32_t *t = table(v, 0, &k);
        require(t != 0);
        uint32_t *p = &t[(v >> 12) & 1023];
        require((*p & PTE_V) && pte_phys(*p) == paddr + off);
        *p = 0;
        clean((uintptr_t)p, sizeof(*p));
        if (!--d.table_live[k]) {
            uint32_t *r = &d.root[v >> 22];
            *r = 0;
            clean((uintptr_t)r, sizeof(*r));
            d.table_used[k] = 0;
        }
    }
    tlb_sync();
}
mmap_extent_t driver_offset2paddr(size_t offset) {
    const aw_f101_extent_t *e = locate(offset);
    return (mmap_extent_t){offset, min_size(e->len - (offset - e->offset), d.cfg.max_dma_bytes)};
}
static void prepare_desc(size_t i, uintptr_t dst, uint32_t bytes) {
    sunxi_sdhci_desc_t *p = &d.desc[i];
    *p = (sunxi_sdhci_desc_t){0};
    p->own = 1;
    p->des_chain = 1;
    p->dic = 1;
    p->first_desc = i == 0;
    p->data_buf_sz = bytes;
    p->buf_addr = (uint32_t)(dst >> 2);
    p->next_desc_addr = (uint32_t)((uintptr_t)(p + 1) >> 2);
}
mmap_dma_id_t driver_dma_start(mmap_paddr_t src, mmap_paddr_t dst, size_t len) {
    const aw_f101_extent_t *e = locate(src);
    size_t rel = src - e->offset;
    require(d.depth && !d.job.id && len && len <= e->len - rel && len <= d.cfg.max_dma_bytes && !(rel % SECTOR) && !(dst % SECTOR) && contains((aw_f101_range_t){d.cfg.physical_pool.base, d.physical_used}, dst, len));
    uint64_t lba = e->lba + rel / SECTOR;
    uint32_t blocks = (uint32_t)(len / SECTOR + (len % SECTOR != 0));
    require(lba <= d.card->hci->mmc.lba && blocks <= (uint64_t)d.card->hci->mmc.lba - lba && d.next_id != UINT64_MAX);
    uint64_t arg = d.card->hci->mmc.high_capacity ? lba : lba * SECTOR;
    require(arg <= UINT32_MAX);
    size_t direct = len / SECTOR * SECTOR, n = 0;
    clean(dst, direct);
    invalidate(dst, direct);
    for (size_t off = 0; off < direct;) {
        uint32_t part = (uint32_t)min_size(direct - off, SMHC_DES_BUFFER_MAX_LEN);
        require(n < d.desc_capacity);
        prepare_desc(n++, dst + off, part);
        off += part;
    }
    if (len != direct) {
        require(n < d.desc_capacity);
        clean((uintptr_t)bounce, SECTOR);
        invalidate((uintptr_t)bounce, SECTOR);
        prepare_desc(n++, (uintptr_t)bounce, SECTOR);
    }
    require(n != 0);
    d.desc[n - 1].dic = 0;
    d.desc[n - 1].last_desc = 1;
    d.desc[n - 1].end_of_ring = 1;
    d.desc[n - 1].next_desc_addr = 0;
    clean((uintptr_t)d.desc, n * sizeof(*d.desc));
    sdhci_reg_t *r = d.reg;
    require(wait_clear(&r->cmd, (uint32_t)SMHC_CMD_START));
    mask_irq();
    clear_irq();
    r->gctrl &= ~(uint32_t)SMHC_GCTRL_ACCESS_BY_AHB;
    r->gctrl |= SMHC_GCTRL_DMA_ENABLE | SMHC_GCTRL_DMA_RESET;
    require(wait_clear(&r->gctrl, SMHC_GCTRL_DMA_RESET));
    r->dmac = SMHC_IDMAC_SOFT_RESET;
    require(wait_clear(&r->dmac, SMHC_IDMAC_SOFT_RESET));
    r->dlba = (uint32_t)((uintptr_t)d.desc >> 2);
    r->ftrglevel = (3u << 28) | (15u << 16) | 240u;
    r->blksz = SECTOR;
    r->bytecnt = blocks * SECTOR;
    r->arg = (uint32_t)arg;
    r->idie = SMHC_IDMAC_RECEIVE_INTERRUPT | DMA_ERROR_BITS;
    r->imask = SMHC_RINT_INTERRUPT_ERROR_BIT | SMHC_RINT_COMMAND_DONE | (blocks > 1 ? SMHC_RINT_AUTO_COMMAND_DONE : SMHC_RINT_DATA_OVER);
    r->gctrl |= SMHC_GCTRL_INTERRUPT_ENABLE;
    d.job = (job_t){.id = d.next_id++, .len = len, .direct = direct, .dst = dst, .blocks = blocks, .started = time_us()};
    r->dmac = SMHC_IDMAC_FIX_BURST | SMHC_IDMAC_IDMA_ON;
    io_sync();
    r->cmd = CMD_FLAGS | SMHC_CMD_DATA_EXPIRE | SMHC_CMD_WAIT_PRE_OVER | (blocks > 1 ? SMHC_CMD_SEND_AUTO_STOP | MMC_CMD_READ_MULTIPLE_BLOCK : MMC_CMD_READ_SINGLE_BLOCK);
    io_sync();
    return d.job.id;
}
void driver_dma_kill(mmap_dma_id_t id) {
    require(d.depth && id && id < d.next_id);
    if (d.job.id != id) return;
    require(abort_transfer());
    d.job.id = 0;
}

extern void __real_riscv_handle_exception(void *regs);
void __wrap_riscv_handle_exception(void *frame) {
    trap_frame_t *r = frame;
    if (d.enabled && (r->status & MPP_MASK) == MPP_M && r->cause == 13 && contains(d.cfg.virtual_window, r->badvaddr, 1) && !page_present(r->badvaddr)) {
        require(!d.depth && !d.faulting);
        d.faulting = 1;
        d.fault_addr = r->badvaddr;
        page_fault(r->badvaddr);
        d.faulting = 0;
        require(page_present(r->badvaddr));
        return;
    }
    __real_riscv_handle_exception(frame);
}
int aw_f101_enable(void) {
    if (!d.prepared || d.enabled || d.depth || d.job.id) return 0;
    uintptr_t sp;
    __asm__ volatile("mv %0, sp" : "=r"(sp));
    if (!identity_covers(&d.cfg, (aw_f101_range_t){sp - 1, 1}) || !identity_covers(&d.cfg, (aw_f101_range_t){(uintptr_t)&d, sizeof(d)}) || !identity_covers(&d.cfg, (aw_f101_range_t){(uintptr_t)bounce, sizeof(bounce)})) return 0;
    uint32_t old_status;
    __asm__ volatile("csrrc %0, mstatus, %1" : "=r"(old_status) : "r"(MIE_BIT | MPRV_BIT) : "memory");
    mask_irq();
    clear_irq();
    irq_install_handler(SMHC0_IRQ, smhc_irq, 0);
    if (irq_enable(SMHC0_IRQ) != 0) { CSR_WRITE(mstatus, old_status); return 0; }
    CSR_WRITE(pmpaddr0, 0x3fffffffu);
    CSR_WRITE(pmpcfg0, (CSR_READ(pmpcfg0) & ~0xffu) | 0x1fu);
    if ((CSR_READ(pmpcfg0) & 0x1fu) != 0x1fu || CSR_READ(pmpaddr0) < 0x1fffffffu) die();
    CSR_WRITE(medeleg, CSR_READ(medeleg) & ~(1u << 13));
    uint32_t satp = (1u << 31) | ((uintptr_t)d.root >> 12);
    tlb_sync();
    CSR_WRITE(satp, satp);
    tlb_sync();
    if (CSR_READ(satp) != satp) die();
    d.enabled = 1;
    CSR_WRITE(mstatus, (old_status & ~(MPP_MASK | MIE_BIT)) | MPRV_BIT);
    __asm__ volatile("csrs mie, %0\ncsrsi mstatus, 8" :: "r"(1u << 11) : "memory");
    return 1;
}
