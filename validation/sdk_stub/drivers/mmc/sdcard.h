#ifndef F101_STUB_SDCARD_H
#define F101_STUB_SDCARD_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <drivers/mmc/reg.h>
#define SMHC_DES_BUFFER_MAX_LEN (1 << 12)
#define MMC_CMD_STOP_TRANSMISSION 12
#define MMC_CMD_SEND_STATUS 13
#define MMC_CMD_READ_SINGLE_BLOCK 17
#define MMC_CMD_READ_MULTIPLE_BLOCK 18
#define MMC_STATUS_MASK (~0x0206BF7F)
#define MMC_STATUS_RDY_FOR_DATA (1 << 8)
typedef struct sunxi_sdhci_desc {
    uint32_t : 1, dic : 1, last_desc : 1, first_desc : 1, des_chain : 1, end_of_ring : 1, : 24, err_flag : 1, own : 1;
    uint32_t data_buf_sz : 16, data_buf_dummy : 16;
    uint32_t buf_addr;
    uint32_t next_desc_addr;
} sunxi_sdhci_desc_t __attribute__((aligned(8)));
typedef struct { sdhci_reg_t *reg; uint32_t commreg; uint8_t fatal_err, timing_mode; sunxi_sdhci_desc_t *sdhci_desc; } sunxi_sdhci_host_t;
typedef struct { int high_capacity; uint32_t rca, read_bl_len, lba; } mmc_t;
typedef struct { uint32_t dma_des_addr, dma_des_size; sunxi_sdhci_host_t mmc_host; mmc_t mmc; } sunxi_sdhci_t;
typedef struct sdmmc_pdata { sunxi_sdhci_t *hci; bool online; } sdmmc_pdata_t;
#endif
