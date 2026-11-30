#ifndef F101_STUB_REG_H
#define F101_STUB_REG_H
#include <stdint.h>
#define BIT(n) (1u << (n))
#define SMHC_GCTRL_SOFT_RESET BIT(0)
#define SMHC_GCTRL_FIFO_RESET BIT(1)
#define SMHC_GCTRL_DMA_RESET BIT(2)
#define SMHC_GCTRL_INTERRUPT_ENABLE BIT(4)
#define SMHC_GCTRL_DMA_ENABLE BIT(5)
#define SMHC_GCTRL_ACCESS_BY_AHB BIT(31)
#define SMHC_CMD_RESP_EXPIRE BIT(6)
#define SMHC_CMD_CHECK_RESPONSE_CRC BIT(8)
#define SMHC_CMD_DATA_EXPIRE BIT(9)
#define SMHC_CMD_SEND_AUTO_STOP BIT(12)
#define SMHC_CMD_WAIT_PRE_OVER BIT(13)
#define SMHC_CMD_STOP_ABORT_CMD BIT(14)
#define SMHC_CMD_START BIT(31)
#define SMHC_RINT_COMMAND_DONE BIT(2)
#define SMHC_RINT_DATA_OVER BIT(3)
#define SMHC_RINT_AUTO_COMMAND_DONE BIT(14)
#define SMHC_RINT_INTERRUPT_ERROR_BIT 0xbbc2u
#define SMHC_STATUS_CARD_DATA_BUSY BIT(9)
#define SMHC_IDMAC_SOFT_RESET BIT(0)
#define SMHC_IDMAC_FIX_BURST BIT(1)
#define SMHC_IDMAC_IDMA_ON BIT(7)
#define SMHC_IDMAC_RECEIVE_INTERRUPT BIT(1)
#define SMHC_IDMAC_FATAL_BUS_ERROR BIT(2)
#define SMHC_IDMAC_DESTINATION_INVALID BIT(4)
#define SMHC_IDMAC_CARD_ERROR_SUM BIT(5)
#define SMHC_IDMAC_ABNORMAL_INTERRUPT_SUM BIT(9)
#define SMHC_IDMAC_HOST_ABORT_INTERRUPT BIT(10)
typedef struct {
    volatile uint32_t gctrl, clkcr, timeout, width, blksz, bytecnt, cmd, arg;
    volatile uint32_t resp0, resp1, resp2, resp3, imask, mint, rint, status;
    volatile uint32_t ftrglevel, funcsel, cbcr, bbcr, dbgc, csdc, a12a, ntsr;
    volatile uint32_t res1[6], hwrst, res2, dmac, dlba, idst, idie;
} sdhci_reg_t;
#endif
