#ifndef ESP32P4_SDMMC_H
#define ESP32P4_SDMMC_H

#include <stdint.h>

/*
 * The SD/MMC host controller of the ESP32-P4 (rev 3.x): the Synopsys DesignWare mobile storage host of the ESP32-S3 with two slots.
 * Slot 0 = instance 1 has fixed pads of the IO MUX (GPIO39..44), slot 1 = instance 2 goes to any pads through the GPIO matrix. Unlike
 * on the ESP32-S3 the clock of the host (its divider, its phases) is in HP_SYS_CLKRST, not in the controller.
 * Registers: ESP32-P4 TRM, chapter SD/MMC Host Controller; the names follow soc/sdmmc_reg.h and hp_sys_clkrst_reg.h (hw_ver3) of
 * ESP-IDF 6.1.
 */

#define ESP32P4_SDMMC_BASE              0x50083000UL
#define SDMMC_REG(off)                  (*(volatile uint32_t *)(ESP32P4_SDMMC_BASE + (off)))

#define SDMMC_CTRL                      0x000
#define SDMMC_PWREN                     0x004
#define SDMMC_CLKDIV                    0x008
#define SDMMC_CLKSRC                    0x00C
#define SDMMC_CLKENA                    0x010
#define SDMMC_TMOUT                     0x014
#define SDMMC_CTYPE                     0x018
#define SDMMC_BLKSIZ                    0x01C
#define SDMMC_BYTCNT                    0x020
#define SDMMC_INTMASK                   0x024
#define SDMMC_CMDARG                    0x028
#define SDMMC_CMD                       0x02C
#define SDMMC_RESP(i)                   (0x030 + 4 * (i))
#define SDMMC_MINTSTS                   0x040
#define SDMMC_RINTSTS                   0x044
#define SDMMC_STATUS                    0x048
#define SDMMC_BMOD                      0x080
#define SDMMC_PLDMND                    0x084
#define SDMMC_DBADDR                    0x088
#define SDMMC_IDSTS                     0x08C
#define SDMMC_IDINTEN                   0x090
#define SDMMC_CLK_EDGE_SEL              0x800       /* the phases of the controller's own divider: not used (the divider is HP_SYS_CLKRST's) */

/* CTRL */
#define SDMMC_CTRL_CONTROLLER_RESET     (1UL << 0)
#define SDMMC_CTRL_FIFO_RESET           (1UL << 1)
#define SDMMC_CTRL_DMA_RESET            (1UL << 2)
#define SDMMC_CTRL_INT_ENABLE           (1UL << 4)
#define SDMMC_CTRL_DMA_ENABLE           (1UL << 5)
#define SDMMC_CTRL_USE_INTERNAL_DMA     (1UL << 25)

/* CMD */
#define SDMMC_CMD_RESPONSE_EXPECT       (1UL << 6)
#define SDMMC_CMD_RESPONSE_LONG         (1UL << 7)
#define SDMMC_CMD_CHECK_RESPONSE_CRC    (1UL << 8)
#define SDMMC_CMD_DATA_EXPECTED         (1UL << 9)
#define SDMMC_CMD_WRITE                 (1UL << 10)
#define SDMMC_CMD_WAIT_COMPLETE         (1UL << 13)
#define SDMMC_CMD_STOP_ABORT            (1UL << 14)
#define SDMMC_CMD_SEND_INIT             (1UL << 15)
#define SDMMC_CMD_CARD_NUM(n)           ((uint32_t)(n) << 16)
#define SDMMC_CMD_UPDATE_CLOCK          (1UL << 21)
#define SDMMC_CMD_USE_HOLD              (1UL << 29)
#define SDMMC_CMD_START                 (1UL << 31)

/* RINTSTS / INTMASK */
#define SDMMC_INT_RESP_ERR              (1UL << 1)
#define SDMMC_INT_CMD_DONE              (1UL << 2)
#define SDMMC_INT_DATA_OVER             (1UL << 3)
#define SDMMC_INT_RCRC                  (1UL << 6)
#define SDMMC_INT_DCRC                  (1UL << 7)
#define SDMMC_INT_RTO                   (1UL << 8)
#define SDMMC_INT_DRTO                  (1UL << 9)
#define SDMMC_INT_HTO                   (1UL << 10)
#define SDMMC_INT_FRUN                  (1UL << 11)
#define SDMMC_INT_HLE                   (1UL << 12)
#define SDMMC_INT_SBE                   (1UL << 13)
#define SDMMC_INT_EBE                   (1UL << 15)
#define SDMMC_INT_SDIO(card)            (1UL << (16U + (card)))   /* the interrupt of an SDIO card (DAT1 low) */

/* STATUS */
#define SDMMC_STATUS_DATA_BUSY          (1UL << 9)
#define SDMMC_STATUS_RESPONSE_INDEX(s)  (((s) >> 11) & 0x3FU)

/* BMOD */
#define SDMMC_BMOD_SW_RESET             (1UL << 0)
#define SDMMC_BMOD_FB                   (1UL << 1)
#define SDMMC_BMOD_ENABLE               (1UL << 7)

/* IDSTS / IDINTEN */
#define SDMMC_IDINT_TI                  (1UL << 0)
#define SDMMC_IDINT_RI                  (1UL << 1)
#define SDMMC_IDINT_FBE                 (1UL << 2)
#define SDMMC_IDINT_DU                  (1UL << 4)
#define SDMMC_IDINT_NIS                 (1UL << 8)
#define SDMMC_IDINT_AIS                 (1UL << 9)

/* The descriptors of the IDMAC: 4 words (des0 flags, des1 size, des2 buffer, des3 next) */
#define SDMMC_DESC_BYTES                16U
#define SDMMC_DESC_OWNED                (1UL << 31)
#define SDMMC_DESC_CHAINED              (1UL << 4)
#define SDMMC_DESC_FIRST                (1UL << 3)
#define SDMMC_DESC_LAST                 (1UL << 2)
#define SDMMC_DESC_MAX_CHUNK            4096U

/*
 * The clock of the host: PLL_F160M through the divider of HP_SYS_CLKRST ("sdio_ls"). The port keeps it at 160 / 4 = 40 MHz (cclk_in);
 * each card divides it by its own divider of the controller (CLKDIV: div0 for slot 0, div1 for slot 1; 2 * n, or none).
 */
#define ESP32P4_CLKRST_BASE             0x500E6000UL
#define ESP32P4_SOC_CLK_CTRL1_REG       (ESP32P4_CLKRST_BASE + 0x18UL)
#define ESP32P4_SDMMC_SYS_CLK_EN        (1UL << 14)
#define ESP32P4_REF_CLK_CTRL2_REG       (ESP32P4_CLKRST_BASE + 0x2CUL)
#define ESP32P4_REF_160M_CLK_EN         (1UL << 0)
#define ESP32P4_PERI_CLK_CTRL01_REG     (ESP32P4_CLKRST_BASE + 0x34UL)
#define ESP32P4_SDIO_HS_MODE            (1UL << 22)
#define ESP32P4_SDIO_LS_CLK_SRC_SEL     (1UL << 23)     /* 0: PLL_F160M */
#define ESP32P4_SDIO_LS_CLK_EN          (1UL << 24)
#define ESP32P4_PERI_CLK_CTRL02_REG     (ESP32P4_CLKRST_BASE + 0x38UL)
#define ESP32P4_SDIO_EDGE_CFG_UPDATE    (1UL << 8)
#define ESP32P4_SDIO_EDGE_L_S           9U
#define ESP32P4_SDIO_EDGE_H_S           13U
#define ESP32P4_SDIO_EDGE_N_S           17U
#define ESP32P4_SDIO_EDGE_M             0xFUL
#define ESP32P4_SDIO_SLF_EDGE_SEL_S     21U
#define ESP32P4_SDIO_DRV_EDGE_SEL_S     23U
#define ESP32P4_SDIO_SAM_EDGE_SEL_S     25U
#define ESP32P4_SDIO_EDGE_SEL_M         3UL
#define ESP32P4_SDIO_SLF_CLK_EN         (1UL << 27)
#define ESP32P4_SDIO_DRV_CLK_EN         (1UL << 28)
#define ESP32P4_SDIO_SAM_CLK_EN         (1UL << 29)
#define SDMMC_SOURCE_CLOCK_HZ           160000000UL
#define SDMMC_HOST_DIVIDER              4U
#define SDMMC_CCLK_IN_HZ                (SDMMC_SOURCE_CLOCK_HZ / SDMMC_HOST_DIVIDER)

/* The reset of the controller (LP_CLKRST, the LP always-on domain) */
#define ESP32P4_LP_CLKRST_BASE          0x50111000UL
#define ESP32P4_HP_SDMMC_EMAC_RST_REG   (ESP32P4_LP_CLKRST_BASE + 0x4CUL)
#define ESP32P4_RST_EN_SDMMC            (1UL << 28)

/* GPIO matrix and IO MUX */
#define ESP32P4_GPIO_BASE               0x500E0000UL
#define ESP32P4_GPIO_OUT_W1TS_REG       (ESP32P4_GPIO_BASE + 0x08UL)
#define ESP32P4_GPIO_OUT1_W1TS_REG      (ESP32P4_GPIO_BASE + 0x14UL)
#define ESP32P4_GPIO_ENABLE_W1TS_REG    (ESP32P4_GPIO_BASE + 0x24UL)
#define ESP32P4_GPIO_ENABLE_W1TC_REG    (ESP32P4_GPIO_BASE + 0x28UL)
#define ESP32P4_GPIO_ENABLE1_W1TS_REG   (ESP32P4_GPIO_BASE + 0x30UL)
#define ESP32P4_GPIO_ENABLE1_W1TC_REG   (ESP32P4_GPIO_BASE + 0x34UL)
#define ESP32P4_GPIO_FUNC_IN_SEL_REG(s) (ESP32P4_GPIO_BASE + 0x158UL + 4UL * (s))
#define ESP32P4_GPIO_IN_SEL_ROUTED      (1UL << 7)
#define ESP32P4_GPIO_CONST_ZERO_INPUT   0x3EUL
#define ESP32P4_GPIO_FUNC_OUT_SEL_REG(p) (ESP32P4_GPIO_BASE + 0x558UL + 4UL * (p))
#define ESP32P4_GPIO_OUT_SEL_GPIO       256UL           /* the pad is the GPIO output register's */
#define ESP32P4_GPIO_OEN_SEL_REGISTER   (1UL << 10)     /* the output enable of the pad is the GPIO enable register */
#define ESP32P4_IO_MUX_REG(pad)         (0x500E1004UL + 4UL * (pad))
#define ESP32P4_IO_MUX_PU               (1UL << 8)
#define ESP32P4_IO_MUX_IE               (1UL << 9)
#define ESP32P4_IO_MUX_DRV_S            10U
#define ESP32P4_IO_MUX_DRV_M            (3UL << ESP32P4_IO_MUX_DRV_S)
#define ESP32P4_IO_MUX_MCU_SEL_S        12U
#define ESP32P4_IO_MUX_MCU_SEL_M        (7UL << ESP32P4_IO_MUX_MCU_SEL_S)
#define ESP32P4_IO_MUX_FUNC_SDMMC       0UL             /* slot 0 on its own pads */
#define ESP32P4_IO_MUX_FUNC_GPIO        1UL

/* The pads of slot 0 (IO MUX function 0) */
#define ESP32P4_SLOT0_CLK               43
#define ESP32P4_SLOT0_CMD               44
#define ESP32P4_SLOT0_D0                39
#define ESP32P4_SLOT0_D1                40
#define ESP32P4_SLOT0_D2                41
#define ESP32P4_SLOT0_D3                42

/* The signals of slot 1 in the GPIO matrix: the same index for the input and the output */
#define ESP32P4_SD2_CCLK                0UL
#define ESP32P4_SD2_CCMD                1UL
#define ESP32P4_SD2_CDATA(n)            (2UL + (n))
/* The card detect and the write protect inputs of the slots (not wired: held "present" and "not protected") */
#define ESP32P4_SD_CARD_DETECT_N(slot)  (126UL + (slot))
#define ESP32P4_SD_CARD_WRITE_PRT(slot) (130UL + (slot))

/*
 * The interrupt of the controller is the source 23 (SDIO_HOST) of the interrupt matrix; it goes to the line 12 of the CLIC, which
 * nothing else of the firmware takes (the tick has 1, the UARTs 3..7, the GDMA 8, the I2Cs 9 and 10, the DW-GDMA of dmdsi 11).
 */
#define ESP32P4_SDMMC_LINE              12U
#define ESP32P4_INTMTX_SDMMC_MAP_REG    (0x500D6000UL + 4UL * 23UL)
#define ESP32P4_CLIC_EXT_OFFSET         16U             /* the line n is the id 16 + n */
#define ESP32P4_CLIC_INT_CTRL_REG(id)   (0x20801000UL + 4UL * (id))
#define ESP32P4_CLIC_INT_IE             (1UL << 8)

/*
 * The memory the IDMAC reaches: the internal RAM (L2MEM). It is cached on the CPU's side, so the port uses it only through its
 * uncached alias (+0x40000000, where dmod-boot's "dma" heap is): the descriptors and the buffers are written there by the CPU, the
 * IDMAC is given the physical address (the alias - 0x40000000).
 */
#define ESP32P4_L2MEM_START             0x4FF00000UL
#define ESP32P4_L2MEM_END               0x4FFC0000UL
#define ESP32P4_UNCACHED_OFFSET         0x40000000UL

#endif /* ESP32P4_SDMMC_H */
