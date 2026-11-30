#ifndef MMAP_DRIVER_AW_F101_H
#define MMAP_DRIVER_AW_F101_H
#include "mmap_driver_emu.h"
#include <drivers/mmc/sdcard.h>
#include <lib/fatfs/ff.h>

typedef struct {
    uintptr_t base;
    size_t size;
} aw_f101_range_t;

typedef struct {
    size_t offset, len;
    uint64_t lba;
} aw_f101_extent_t;

typedef struct {
    aw_f101_range_t physical_pool;
    aw_f101_range_t page_table_pool;
    aw_f101_range_t virtual_window;
    const aw_f101_range_t *identity;
    size_t identity_count;
    uint32_t max_dma_bytes;
    uint32_t timeout_us;
    DWORD *clmt;
    size_t clmt_words;
    aw_f101_extent_t *extents;
    size_t extent_capacity;
} aw_f101_config_t;

int aw_f101_prepare(const aw_f101_config_t *cfg, FIL *file, sdmmc_pdata_t *card);
size_t aw_f101_extent_count(void);
int aw_f101_enable(void);

#endif
