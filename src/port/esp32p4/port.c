#define DMOD_ENABLE_REGISTRATION    ON
#include "dmsdio_port.h"
#include "dmod.h"
#include "dmosi.h"
#include "dmheap.h"
#include "esp32p4_sdmmc.h"
#include <errno.h>
#include <string.h>

/*
 * dmsdio_port for the ESP32-P4 (rev 3.x): the SD/MMC host controller, its slot 0 = instance 1, its slot 1 = instance 2. Protocol-free
 * primitives only.
 *
 * Both slots share the controller: its registers, its interrupt and its DMA. Each instance has its own card number (the CMD register),
 * power and clock enable bits, bus width and card divider; a command of one instance excludes the other (the port's mutex). The
 * command goes out through the CMD register and its end is the interrupt (CMD_DONE, or the error flags); the data of a block goes by the
 * internal DMA of the host (IDMAC): a chain of descriptors, up to 4096 bytes each, on a buffer in the internal RAM seen through its
 * uncached alias (the "dma" heap of dmod-boot; the L1/L2 caches never hold what the IDMAC moves). Other buffers are bounced by the core
 * through the one of _buffer_alloc. No interrupt is a timeout: every wait is bounded.
 *
 * Slot 0 has fixed pads (IO MUX function 0: GPIO43 CLK, 44 CMD, 39..42 D0..D3); slot 1 goes to any pads through the GPIO matrix. The
 * pads are given by the keys clk_pin, cmd_pin, d0_pin.. of the core; only the 1-bit bus is used when no d1_pin..d3_pin is given. The
 * card detect and the write protect are not wired to the host (the core polls for the card). The power of a card (e.g. an LDO of the
 * board for the SD slot) is not the port's business.
 *
 * The interrupt of an SDIO card (DAT1 low) is the SDIO interrupt of the card's slot (bit 16 + slot of the interrupt registers): armed by
 * _io_interrupt_wait, disarmed by the handler as soon as it fires (the line stays low until the card is served).
 *
 * The clock: PLL_F160M / 4 = 40 MHz for the controller (HP_SYS_CLKRST), each card divides it by 2 * n (or not at all): 400 kHz for the
 * identification, up to 40 MHz.
 */

#define SLOT_COUNT                  2U
#define CMD_TIMEOUT_MS              100U
#define BUSY_TIMEOUT_MS             3000U
#define RESET_GUARD                 100000U
#define MAX_CLOCK_HZ                SDMMC_CCLK_IN_HZ
#define DESC_COUNT                  33U                 /* 128 blocks of 512 bytes and one for a start that is not aligned */
#define DMA_HEAP_NAME               "dma"
#define DESC_ALIGNMENT              16U
#define BUFFER_ALIGNMENT            DMSDIO_TRANSFER_ALIGNMENT
#define MAX_PAD                     54

#define INT_CMD_ERRORS              (SDMMC_INT_RTO | SDMMC_INT_RCRC | SDMMC_INT_RESP_ERR | SDMMC_INT_HLE)
#define INT_DATA_ERRORS             (SDMMC_INT_DCRC | SDMMC_INT_DRTO | SDMMC_INT_HTO | SDMMC_INT_FRUN | SDMMC_INT_SBE | SDMMC_INT_EBE)
#define INT_SDIO_ALL                (SDMMC_INT_SDIO(0) | SDMMC_INT_SDIO(1))
#define IDINT_ERRORS                (SDMMC_IDINT_FBE | SDMMC_IDINT_DU)

typedef struct
{
    bool                initialised;
    int                 clk, cmd, d0, d1, d2, d3;
    bool                wide_pins;              /* d1..d3 given: a 4-bit bus is possible */
    bool                routed;
    uint32_t            clock_khz;
    dmosi_semaphore_t   io_irq;                 /* the SDIO interrupt of the card came */
} slot_t;

typedef struct
{
    uint32_t            users;                  /* slots initialised: the controller is up while > 0 */
    dmosi_mutex_t       lock;                   /* one command (of either slot) at a time */
    dmosi_semaphore_t   done;
    volatile uint32_t   rint;                   /* flags of RINTSTS gathered by the interrupt (but the SDIO ones) */
    volatile uint32_t   idsts;                  /* the same of IDSTS */
    uint32_t           *desc;                   /* DESC_COUNT * 4 words, internal RAM through its uncached alias */
    slot_t              slot[SLOT_COUNT];
} sdmmc_t;

static sdmmc_t host;

static inline volatile uint32_t *reg(uintptr_t address)
{
    return (volatile uint32_t *)address;
}

static inline void regs_settle(void)
{
    __asm__ __volatile__("fence" ::: "memory");
}

static bool instance_valid(dmsdio_instance_t instance)
{
    return instance >= 1U && instance <= SLOT_COUNT;
}

static slot_t *slot_of(dmsdio_instance_t instance)
{
    return &host.slot[instance - 1U];
}

static uint32_t card_of(dmsdio_instance_t instance)
{
    return (uint32_t)instance - 1U;
}

/* ---- Memory the IDMAC reaches ---- */

static bool dma_region(const void *buffer, size_t length)
{
    const uintptr_t low = ESP32P4_L2MEM_START + ESP32P4_UNCACHED_OFFSET;
    const uintptr_t high = ESP32P4_L2MEM_END + ESP32P4_UNCACHED_OFFSET;
    uintptr_t start = (uintptr_t)buffer;
    return start >= low && length <= high - low && start <= high - length;
}

/* The address the IDMAC is given for the memory the CPU sees at `address` (the uncached alias) */
static uint32_t hw_address(const void *address)
{
    return (uint32_t)((uintptr_t)address - ESP32P4_UNCACHED_OFFSET);
}

/* ---- Pads ---- */

static bool pad_valid(int pad)
{
    return pad >= 0 && pad <= MAX_PAD;
}

static void pad_enable(int pad, bool enable)
{
    uint32_t bit = 1UL << ((uint32_t)pad & 31U);
    if (pad < 32)
        *reg(enable ? ESP32P4_GPIO_ENABLE_W1TS_REG : ESP32P4_GPIO_ENABLE_W1TC_REG) = bit;
    else
        *reg(enable ? ESP32P4_GPIO_ENABLE1_W1TS_REG : ESP32P4_GPIO_ENABLE1_W1TC_REG) = bit;
}

static void pad_set_high(int pad)
{
    uint32_t bit = 1UL << ((uint32_t)pad & 31U);
    *reg(pad < 32 ? ESP32P4_GPIO_OUT_W1TS_REG : ESP32P4_GPIO_OUT1_W1TS_REG) = bit;
}

static void pad_function(int pad, uint32_t function, bool pull_up)
{
    volatile uint32_t *mux = reg(ESP32P4_IO_MUX_REG((uint32_t)pad));
    uint32_t value = (*mux & ~(ESP32P4_IO_MUX_MCU_SEL_M | ESP32P4_IO_MUX_PU)) | (function << ESP32P4_IO_MUX_MCU_SEL_S) | ESP32P4_IO_MUX_IE;
    if (pull_up)
        value |= ESP32P4_IO_MUX_PU;                                         /* the lines of an SD bus idle high */
    *mux = value;
}

/* Slot 1: the signals through the GPIO matrix */
static void route_clock(int pad)
{
    pad_function(pad, ESP32P4_IO_MUX_FUNC_GPIO, false);
    *reg(ESP32P4_GPIO_FUNC_OUT_SEL_REG((uint32_t)pad)) = ESP32P4_SD2_CCLK | ESP32P4_GPIO_OEN_SEL_REGISTER;
    pad_enable(pad, true);                                                  /* a pure output: the pad drives whatever the signal says */
}

static void route_bidirectional(int pad, uint32_t signal)
{
    pad_function(pad, ESP32P4_IO_MUX_FUNC_GPIO, true);
    *reg(ESP32P4_GPIO_FUNC_OUT_SEL_REG((uint32_t)pad)) = signal;          /* the output enable is the signal's own */
    *reg(ESP32P4_GPIO_FUNC_IN_SEL_REG(signal)) = ESP32P4_GPIO_IN_SEL_ROUTED | (uint32_t)pad;
}

static void unroute_input(uint32_t signal)
{
    *reg(ESP32P4_GPIO_FUNC_IN_SEL_REG(signal)) = ESP32P4_GPIO_IN_SEL_ROUTED | ESP32P4_GPIO_CONST_ZERO_INPUT;
}

static void unroute_pad(int pad)
{
    if (pad < 0)
        return;
    pad_enable(pad, false);
    *reg(ESP32P4_GPIO_FUNC_OUT_SEL_REG((uint32_t)pad)) = ESP32P4_GPIO_OUT_SEL_GPIO;
    pad_function(pad, ESP32P4_IO_MUX_FUNC_GPIO, false);
}

/* D3 is the CS of the SPI mode of a memory card: low at the first command it would take the card there. Held high as a plain output until a
 * 4-bit bus uses the line for data (the way ESP-IDF does it too) */
static void d3_hold_high(slot_t *s)
{
    if (s->d3 < 0)
        return;
    pad_function(s->d3, ESP32P4_IO_MUX_FUNC_GPIO, true);
    *reg(ESP32P4_GPIO_FUNC_OUT_SEL_REG((uint32_t)s->d3)) = ESP32P4_GPIO_OUT_SEL_GPIO;
    pad_set_high(s->d3);
    pad_enable(s->d3, true);
}

/* The data lines 1..3: D1 is connected to the host even on a 1-bit bus (it carries the interrupt of an SDIO card there), D2/D3 only on a
 * 4-bit one */
static void data_lines(dmsdio_instance_t instance, bool wide)
{
    slot_t *s = slot_of(instance);
    if (instance == 1U)
    {
        if (s->d1 >= 0)
            pad_function(s->d1, ESP32P4_IO_MUX_FUNC_SDMMC, true);
        if (wide)
        {
            pad_function(s->d2, ESP32P4_IO_MUX_FUNC_SDMMC, true);
            pad_function(s->d3, ESP32P4_IO_MUX_FUNC_SDMMC, true);
        }
        else
        {
            if (s->d2 >= 0)
                pad_function(s->d2, ESP32P4_IO_MUX_FUNC_GPIO, true);
            d3_hold_high(s);
        }
        return;
    }
    if (s->d1 >= 0)
        route_bidirectional(s->d1, ESP32P4_SD2_CDATA(1));
    if (wide)
    {
        pad_enable(s->d3, false);
        route_bidirectional(s->d2, ESP32P4_SD2_CDATA(2));
        route_bidirectional(s->d3, ESP32P4_SD2_CDATA(3));
    }
    else
    {
        if (s->d2 >= 0)
        {
            unroute_input(ESP32P4_SD2_CDATA(2));
            unroute_pad(s->d2);
        }
        unroute_input(ESP32P4_SD2_CDATA(3));
        d3_hold_high(s);
    }
}

static void unroute_pads(dmsdio_instance_t instance)
{
    slot_t *s = slot_of(instance);
    if (!s->routed)
        return;
    if (instance == 2U)
    {
        unroute_input(ESP32P4_SD2_CCMD);
        for (uint32_t i = 0; i < 4U; i++)
            unroute_input(ESP32P4_SD2_CDATA(i));
    }
    unroute_pad(s->clk);
    unroute_pad(s->cmd);
    unroute_pad(s->d0);
    unroute_pad(s->d1);
    unroute_pad(s->d2);
    unroute_pad(s->d3);
    s->routed = false;
    s->wide_pins = false;
    s->clk = s->cmd = s->d0 = s->d1 = s->d2 = s->d3 = -1;
}

/* ---- The controller ---- */

static bool wait_bits_clear(uint32_t offset, uint32_t bits)
{
    uint32_t guard = RESET_GUARD;
    while ((SDMMC_REG(offset) & bits) != 0U && --guard != 0U) { }
    return guard != 0U;
}

/* The reset of the controller, the FIFO and the DMA: the bits clear themselves */
static bool controller_reset(uint32_t bits)
{
    SDMMC_REG(SDMMC_CTRL) |= bits;
    return wait_bits_clear(SDMMC_CTRL, bits);
}

/* The clock registers go to the card interface through a command that is not sent to the card */
static bool clock_update(uint32_t card)
{
    for (unsigned attempt = 0; attempt < 8U; attempt++)
    {
        if (!wait_bits_clear(SDMMC_CMD, SDMMC_CMD_START))
            return false;
        SDMMC_REG(SDMMC_CMDARG) = 0;
        SDMMC_REG(SDMMC_RINTSTS) = SDMMC_INT_HLE;
        SDMMC_REG(SDMMC_CMD) = SDMMC_CMD_UPDATE_CLOCK | SDMMC_CMD_WAIT_COMPLETE | SDMMC_CMD_USE_HOLD | SDMMC_CMD_CARD_NUM(card) |
                               SDMMC_CMD_START;
        uint32_t guard = RESET_GUARD;
        while ((SDMMC_REG(SDMMC_CMD) & SDMMC_CMD_START) != 0U && (SDMMC_REG(SDMMC_RINTSTS) & SDMMC_INT_HLE) == 0U && --guard != 0U) { }
        if ((SDMMC_REG(SDMMC_RINTSTS) & SDMMC_INT_HLE) != 0U)
        {
            SDMMC_REG(SDMMC_RINTSTS) = SDMMC_INT_HLE;                      /* the manual: it is fine, again */
            continue;
        }
        return guard != 0U;
    }
    return false;
}

static void card_clock_enable(uint32_t card, bool enable)
{
    uint32_t bit = 1UL << card;                                             /* cclk_enable[card]; no clock gating when the card is idle */
    if (enable)
        SDMMC_REG(SDMMC_CLKENA) |= bit;
    else
        SDMMC_REG(SDMMC_CLKENA) &= ~bit;
    (void)clock_update(card);
}

/* The clock of the controller: PLL_F160M divided by SDMMC_HOST_DIVIDER (HP_SYS_CLKRST), the phases of ESP-IDF's (the output on its 90°) */
static void host_clock_start(void)
{
    const uint32_t div = SDMMC_HOST_DIVIDER;
    const uint32_t edges = (ESP32P4_SDIO_EDGE_M << ESP32P4_SDIO_EDGE_L_S) | (ESP32P4_SDIO_EDGE_M << ESP32P4_SDIO_EDGE_H_S) |
                           (ESP32P4_SDIO_EDGE_M << ESP32P4_SDIO_EDGE_N_S);
    const uint32_t phases = (ESP32P4_SDIO_EDGE_SEL_M << ESP32P4_SDIO_SLF_EDGE_SEL_S) | (ESP32P4_SDIO_EDGE_SEL_M << ESP32P4_SDIO_DRV_EDGE_SEL_S) |
                            (ESP32P4_SDIO_EDGE_SEL_M << ESP32P4_SDIO_SAM_EDGE_SEL_S);

    Dmod_EnterCritical();
    *reg(ESP32P4_REF_CLK_CTRL2_REG) |= ESP32P4_REF_160M_CLK_EN;
    uint32_t v = *reg(ESP32P4_PERI_CLK_CTRL02_REG) & ~(edges | phases);
    v |= ((div / 2U - 1U) << ESP32P4_SDIO_EDGE_H_S) | ((div - 1U) << ESP32P4_SDIO_EDGE_N_S) | ((div - 1U) << ESP32P4_SDIO_EDGE_L_S);
    v |= (1UL << ESP32P4_SDIO_DRV_EDGE_SEL_S) | ESP32P4_SDIO_DRV_CLK_EN | ESP32P4_SDIO_SAM_CLK_EN | ESP32P4_SDIO_SLF_CLK_EN;
    *reg(ESP32P4_PERI_CLK_CTRL02_REG) = v;
    *reg(ESP32P4_PERI_CLK_CTRL02_REG) = v | ESP32P4_SDIO_EDGE_CFG_UPDATE;
    *reg(ESP32P4_PERI_CLK_CTRL02_REG) = v;
    uint32_t c = *reg(ESP32P4_PERI_CLK_CTRL01_REG) & ~(ESP32P4_SDIO_HS_MODE | ESP32P4_SDIO_LS_CLK_SRC_SEL);
    *reg(ESP32P4_PERI_CLK_CTRL01_REG) = c | ESP32P4_SDIO_LS_CLK_EN;         /* the source: PLL_F160M */
    Dmod_ExitCritical();
    dmosi_thread_sleep(1);                                                  /* the clock propagates (ESP-IDF waits 10 us) */
}

static void host_clock_stop(void)
{
    Dmod_EnterCritical();
    *reg(ESP32P4_PERI_CLK_CTRL01_REG) &= ~ESP32P4_SDIO_LS_CLK_EN;
    *reg(ESP32P4_SOC_CLK_CTRL1_REG) &= ~ESP32P4_SDMMC_SYS_CLK_EN;
    Dmod_ExitCritical();
}

/* The highest clock not above max_hz: 40 MHz / (2 * card divider (1..255), or 1) */
static bool card_divider(uint32_t max_hz, uint32_t *card_div, uint32_t *actual_hz)
{
    if (max_hz >= SDMMC_CCLK_IN_HZ)
    {
        *card_div = 0;
        *actual_hz = SDMMC_CCLK_IN_HZ;
        return true;
    }
    uint32_t div = (SDMMC_CCLK_IN_HZ + 2UL * max_hz - 1UL) / (2UL * max_hz);
    if (div == 0U || div > 255U)
        return false;
    *card_div = div;
    *actual_hz = SDMMC_CCLK_IN_HZ / (2UL * div);
    return true;
}

static void data_timeout_set(uint32_t clock_khz)
{
    /* The read timeout of the controller: 100 ms of cycles of the card clock (the core bounds each block itself); the response one: 255 */
    uint32_t cycles = 100UL * (clock_khz != 0U ? clock_khz : 400UL);
    if (cycles > 0xFFFFFFUL)
        cycles = 0xFFFFFFUL;
    SDMMC_REG(SDMMC_TMOUT) = (cycles << 8) | 0xFFUL;
}

/* ---- Interrupt ---- */

static void sdmmc_irq(void)
{
    uint32_t pending = SDMMC_REG(SDMMC_MINTSTS) & 0xFFFFFFFFUL;
    uint32_t dma = SDMMC_REG(SDMMC_IDSTS);
    uint32_t sdio = pending & INT_SDIO_ALL;

    if (sdio != 0U)
    {
        /* Level: the card holds DAT1 low until it is served - the detection is disarmed here, the waiter clears the flag */
        SDMMC_REG(SDMMC_INTMASK) &= ~sdio;
        for (uint32_t card = 0; card < SLOT_COUNT; card++)
        {
            if ((sdio & SDMMC_INT_SDIO(card)) != 0U && host.slot[card].io_irq != NULL)
                (void)dmosi_semaphore_post(host.slot[card].io_irq, 1);
        }
        pending &= ~sdio;
    }

    SDMMC_REG(SDMMC_RINTSTS) = pending;
    SDMMC_REG(SDMMC_IDSTS) = dma;
    if (pending != 0U || (dma & 0x3FFUL) != 0U)
    {
        host.rint |= pending;
        host.idsts |= dma & 0x3FFUL;
        if (host.done != NULL)
            (void)dmosi_semaphore_post(host.done, 1);
    }
}

DMOD_IRQ_HANDLER(12)
{
    sdmmc_irq();
}

static void irq_route(bool on)
{
    uint32_t id = ESP32P4_CLIC_EXT_OFFSET + ESP32P4_SDMMC_LINE;
    if (on)
    {
        *reg(ESP32P4_INTMTX_SDMMC_MAP_REG) = id;
        *reg(ESP32P4_CLIC_INT_CTRL_REG(id)) |= ESP32P4_CLIC_INT_IE;
    }
    else
    {
        *reg(ESP32P4_CLIC_INT_CTRL_REG(id)) &= ~ESP32P4_CLIC_INT_IE;
    }
}

static void drain_semaphore(dmosi_semaphore_t semaphore)
{
    while (dmosi_semaphore_wait(semaphore, 1, 0) == 0) { }
}

/* Waits until all of rint_done (and idsts_done) are there, or an error; the flags are those of the interrupt */
static bool wait_events(uint32_t rint_done, uint32_t idsts_done, uint32_t errors, uint32_t timeout_ms)
{
    uint64_t start = Dmod_GetUptime();
    uint64_t elapsed = 0;
    bool finished = false;
    while (!finished && elapsed < timeout_ms)
    {
        uint32_t rint = host.rint, idsts = host.idsts;
        finished = (rint & errors) != 0U || (idsts & IDINT_ERRORS) != 0U ||
                   ((rint & rint_done) == rint_done && (idsts & idsts_done) == idsts_done);
        if (!finished)
        {
            (void)dmosi_semaphore_wait(host.done, 1, (int32_t)(timeout_ms - elapsed));
            elapsed = Dmod_GetUptime() - start;
        }
    }
    if (!finished)
    {
        uint32_t rint = host.rint, idsts = host.idsts;
        finished = (rint & errors) != 0U || (idsts & IDINT_ERRORS) != 0U ||
                   ((rint & rint_done) == rint_done && (idsts & idsts_done) == idsts_done);
    }
    return finished;
}

/* ---- The controller's lifecycle (the first slot up starts it, the last one down stops it) ---- */

static void *dma_alloc(size_t alignment, size_t size)
{
    dmheap_context_t *heap = dmheap_get_context_by_name(DMA_HEAP_NAME);
    void *memory = (heap != NULL) ? dmheap_aligned_alloc(heap, alignment, size, "dmsdio_port") : NULL;
    if (memory != NULL && !dma_region(memory, size))
    {
        dmheap_free(heap, memory, true);
        memory = NULL;
    }
    return memory;
}

static void dma_free(void *memory)
{
    dmheap_context_t *heap = dmheap_get_context_by_name(DMA_HEAP_NAME);
    if (memory != NULL && heap != NULL)
        dmheap_free(heap, memory, true);
}

static int controller_start(void)
{
    host.lock = dmosi_mutex_create(false);
    host.done = dmosi_semaphore_create(0, 8);
    host.desc = dma_alloc(DESC_ALIGNMENT, DESC_COUNT * SDMMC_DESC_BYTES);
    if (host.lock == NULL || host.done == NULL || host.desc == NULL)
    {
        if (host.desc == NULL)
            DMOD_LOG_ERROR("dmsdio_port: no memory in the \"%s\" heap (the uncached internal RAM) for the DMA descriptors\n", DMA_HEAP_NAME);
        if (host.lock != NULL)
            dmosi_mutex_destroy(host.lock);
        if (host.done != NULL)
            dmosi_semaphore_destroy(host.done);
        dma_free(host.desc);
        host.lock = NULL;
        host.done = NULL;
        host.desc = NULL;
        return -ENOMEM;
    }

    Dmod_EnterCritical();
    *reg(ESP32P4_SOC_CLK_CTRL1_REG) |= ESP32P4_SDMMC_SYS_CLK_EN;
    *reg(ESP32P4_HP_SDMMC_EMAC_RST_REG) |= ESP32P4_RST_EN_SDMMC;
    *reg(ESP32P4_HP_SDMMC_EMAC_RST_REG) &= ~ESP32P4_RST_EN_SDMMC;
    Dmod_ExitCritical();
    host_clock_start();                                                     /* the clock of the controller first: the reset needs it */

    if (!controller_reset(SDMMC_CTRL_CONTROLLER_RESET | SDMMC_CTRL_FIFO_RESET | SDMMC_CTRL_DMA_RESET))
    {
        DMOD_LOG_ERROR("dmsdio_port: the SD/MMC host does not leave the reset\n");
        host_clock_stop();
        dmosi_mutex_destroy(host.lock);
        dmosi_semaphore_destroy(host.done);
        dma_free(host.desc);
        host.lock = NULL;
        host.done = NULL;
        host.desc = NULL;
        return -EIO;
    }

    /* The card detects are "present" and the write protects "not protected": none is wired to the host */
    for (uint32_t slot = 0; slot < SLOT_COUNT; slot++)
    {
        *reg(ESP32P4_GPIO_FUNC_IN_SEL_REG(ESP32P4_SD_CARD_DETECT_N(slot))) = ESP32P4_GPIO_IN_SEL_ROUTED | ESP32P4_GPIO_CONST_ZERO_INPUT;
        *reg(ESP32P4_GPIO_FUNC_IN_SEL_REG(ESP32P4_SD_CARD_WRITE_PRT(slot))) = ESP32P4_GPIO_IN_SEL_ROUTED | ESP32P4_GPIO_CONST_ZERO_INPUT;
    }

    SDMMC_REG(SDMMC_CLK_EDGE_SEL) = 0;
    SDMMC_REG(SDMMC_RINTSTS) = 0xFFFFFFFFUL;
    SDMMC_REG(SDMMC_IDSTS) = 0xFFFFFFFFUL;
    SDMMC_REG(SDMMC_INTMASK) = SDMMC_INT_RESP_ERR | SDMMC_INT_CMD_DONE | SDMMC_INT_DATA_OVER | SDMMC_INT_RCRC | SDMMC_INT_DCRC |
                               SDMMC_INT_RTO | SDMMC_INT_DRTO | SDMMC_INT_HTO | SDMMC_INT_FRUN | SDMMC_INT_HLE | SDMMC_INT_SBE | SDMMC_INT_EBE;
    SDMMC_REG(SDMMC_BMOD) = SDMMC_BMOD_SW_RESET;
    SDMMC_REG(SDMMC_IDINTEN) = SDMMC_IDINT_TI | SDMMC_IDINT_RI | SDMMC_IDINT_FBE | SDMMC_IDINT_DU | SDMMC_IDINT_NIS | SDMMC_IDINT_AIS;
    SDMMC_REG(SDMMC_CTRL) |= SDMMC_CTRL_INT_ENABLE | SDMMC_CTRL_DMA_ENABLE;
    SDMMC_REG(SDMMC_PWREN) = 0;
    SDMMC_REG(SDMMC_CLKENA) = 0;
    SDMMC_REG(SDMMC_CLKSRC) = (1UL << 2);                                   /* card 0: divider 0, card 1: divider 1 */
    SDMMC_REG(SDMMC_CTYPE) = 0;
    host.rint = 0;
    host.idsts = 0;
    irq_route(true);
    return 0;
}

static void controller_stop(void)
{
    irq_route(false);
    SDMMC_REG(SDMMC_INTMASK) = 0;
    SDMMC_REG(SDMMC_CLKENA) = 0;
    SDMMC_REG(SDMMC_PWREN) = 0;
    (void)controller_reset(SDMMC_CTRL_CONTROLLER_RESET | SDMMC_CTRL_FIFO_RESET | SDMMC_CTRL_DMA_RESET);
    host_clock_stop();
    dmosi_mutex_destroy(host.lock);
    dmosi_semaphore_destroy(host.done);
    dma_free(host.desc);
    host.lock = NULL;
    host.done = NULL;
    host.desc = NULL;
}

/* ---- Lifecycle ---- */

dmod_dmsdio_port_api_declaration(1.0, int, _host_init, ( dmsdio_instance_t instance ))
{
    if (!instance_valid(instance))
    {
        DMOD_LOG_ERROR("dmsdio_port: no SD/MMC slot %u on this chip (1: slot 0, 2: slot 1)\n", (unsigned)instance);
        return -ENODEV;
    }
    slot_t *s = slot_of(instance);
    if (s->initialised)
        return -EBUSY;

    s->io_irq = dmosi_semaphore_create(0, 1);
    if (s->io_irq == NULL)
        return -ENOMEM;
    if (host.users == 0U)
    {
        int ret = controller_start();
        if (ret != 0)
        {
            dmosi_semaphore_destroy(s->io_irq);
            s->io_irq = NULL;
            return ret;
        }
    }
    host.users++;
    s->initialised = true;
    s->clock_khz = 0;
    s->clk = s->cmd = s->d0 = s->d1 = s->d2 = s->d3 = -1;
    return 0;
}

dmod_dmsdio_port_api_declaration(1.0, int, _host_deinit, ( dmsdio_instance_t instance ))
{
    if (!instance_valid(instance) || !slot_of(instance)->initialised)
        return -ENODEV;
    slot_t *s = slot_of(instance);
    uint32_t card = card_of(instance);

    dmosi_mutex_lock(host.lock);
    SDMMC_REG(SDMMC_INTMASK) &= ~SDMMC_INT_SDIO(card);
    card_clock_enable(card, false);
    SDMMC_REG(SDMMC_PWREN) &= ~(1UL << card);
    unroute_pads(instance);
    dmosi_mutex_unlock(host.lock);

    s->initialised = false;
    s->clock_khz = 0;
    host.users--;
    if (host.users == 0U)
        controller_stop();
    dmosi_semaphore_destroy(s->io_irq);
    s->io_irq = NULL;
    return 0;
}

dmod_dmsdio_port_api_declaration(1.0, int, _set_pins,
    ( dmsdio_instance_t instance, int clk_pin, int cmd_pin, int d0_pin, int d1_pin, int d2_pin, int d3_pin ))
{
    if (!instance_valid(instance) || !slot_of(instance)->initialised)
        return -ENODEV;
    slot_t *s = slot_of(instance);

    /* d1_pin and d2_pin make a 4-bit bus possible (with d3_pin); d3_pin alone is the line held high on a 1-bit bus */
    bool wide = d2_pin >= 0;
    if (!pad_valid(clk_pin) || !pad_valid(cmd_pin) || !pad_valid(d0_pin))
        return -EINVAL;
    if ((d1_pin >= 0 && !pad_valid(d1_pin)) || (d3_pin >= 0 && !pad_valid(d3_pin)))
        return -EINVAL;
    if (wide && (!pad_valid(d1_pin) || !pad_valid(d2_pin) || d3_pin < 0))
        return -EINVAL;
    if (instance == 1U &&
        (clk_pin != ESP32P4_SLOT0_CLK || cmd_pin != ESP32P4_SLOT0_CMD || d0_pin != ESP32P4_SLOT0_D0 ||
         (d1_pin >= 0 && d1_pin != ESP32P4_SLOT0_D1) || (d2_pin >= 0 && d2_pin != ESP32P4_SLOT0_D2) ||
         (d3_pin >= 0 && d3_pin != ESP32P4_SLOT0_D3)))
    {
        DMOD_LOG_ERROR("dmsdio_port: slot 0 has fixed pads: clk 43, cmd 44, d0..d3 39..42\n");
        return -EINVAL;
    }

    dmosi_mutex_lock(host.lock);
    unroute_pads(instance);
    s->clk = clk_pin;
    s->cmd = cmd_pin;
    s->d0 = d0_pin;
    s->d1 = d1_pin;
    s->d2 = d2_pin;
    s->d3 = d3_pin;
    if (instance == 1U)
    {
        pad_function(clk_pin, ESP32P4_IO_MUX_FUNC_SDMMC, false);
        pad_function(cmd_pin, ESP32P4_IO_MUX_FUNC_SDMMC, true);
        pad_function(d0_pin, ESP32P4_IO_MUX_FUNC_SDMMC, true);
    }
    else
    {
        route_clock(clk_pin);
        route_bidirectional(cmd_pin, ESP32P4_SD2_CCMD);
        route_bidirectional(d0_pin, ESP32P4_SD2_CDATA(0));
    }
    s->wide_pins = wide;
    s->routed = true;
    data_lines(instance, false);
    dmosi_mutex_unlock(host.lock);
    return 0;
}

/* ---- Bus configuration ---- */

dmod_dmsdio_port_api_declaration(1.0, int, _set_power, ( dmsdio_instance_t instance, bool on ))
{
    if (!instance_valid(instance) || !slot_of(instance)->initialised)
        return -ENODEV;
    slot_t *s = slot_of(instance);
    uint32_t card = card_of(instance);
    int ret = 0;

    if (on && s->clock_khz == 0U)
    {
        uint32_t actual = 0;
        ret = dmsdio_port_set_clock(instance, 400000UL, &actual);
    }
    if (ret != 0)
        return ret;

    dmosi_mutex_lock(host.lock);
    if (on)
    {
        SDMMC_REG(SDMMC_PWREN) |= 1UL << card;
        card_clock_enable(card, true);
    }
    else
    {
        SDMMC_REG(SDMMC_INTMASK) &= ~SDMMC_INT_SDIO(card);
        card_clock_enable(card, false);
        SDMMC_REG(SDMMC_PWREN) &= ~(1UL << card);
    }
    dmosi_mutex_unlock(host.lock);
    return 0;
}

dmod_dmsdio_port_api_declaration(1.0, int, _set_clock, ( dmsdio_instance_t instance, uint32_t max_hz, uint32_t *actual_hz ))
{
    uint32_t card_div, actual;

    if (!instance_valid(instance) || !slot_of(instance)->initialised)
        return -ENODEV;
    if (max_hz == 0U || !card_divider(max_hz, &card_div, &actual))
        return -EINVAL;
    slot_t *s = slot_of(instance);
    uint32_t card = card_of(instance);
    uint32_t shift = 8U * card;                                             /* CLKDIV: div0 [7:0], div1 [15:8] */
    int ret = 0;

    dmosi_mutex_lock(host.lock);
    bool enabled = (SDMMC_REG(SDMMC_CLKENA) & (1UL << card)) != 0U;
    card_clock_enable(card, false);
    SDMMC_REG(SDMMC_CLKDIV) = (SDMMC_REG(SDMMC_CLKDIV) & ~(0xFFUL << shift)) | (card_div << shift);
    if (!clock_update(card))
        ret = -EIO;
    if (ret == 0)
    {
        s->clock_khz = actual / 1000UL;
        data_timeout_set(s->clock_khz);
        if (enabled)
            card_clock_enable(card, true);
    }
    dmosi_mutex_unlock(host.lock);
    if (ret == 0 && actual_hz != NULL)
        *actual_hz = actual;
    return ret;
}

dmod_dmsdio_port_api_declaration(1.0, int, _set_bus_width, ( dmsdio_instance_t instance, dmsdio_bus_width_t width ))
{
    if (!instance_valid(instance) || !slot_of(instance)->initialised)
        return -ENODEV;
    if (width != dmsdio_bus_width_1bit && width != dmsdio_bus_width_4bit)
        return -EINVAL;
    slot_t *s = slot_of(instance);
    if (width == dmsdio_bus_width_4bit && !s->wide_pins)
        return -ENOTSUP;                                                    /* d1_pin..d3_pin are not given */
    uint32_t card = card_of(instance);

    dmosi_mutex_lock(host.lock);
    if (s->routed)
        data_lines(instance, width == dmsdio_bus_width_4bit);              /* the data lines 2..3 go to the host, or D3 is held high again */
    uint32_t ctype = SDMMC_REG(SDMMC_CTYPE) & ~((1UL << card) | (1UL << (16U + card)));
    SDMMC_REG(SDMMC_CTYPE) = ctype | ((width == dmsdio_bus_width_4bit) ? (1UL << card) : 0UL);
    dmosi_mutex_unlock(host.lock);
    return 0;
}

/* ---- Transport ---- */

static uint32_t command_word(const dmsdio_command_t *command, uint32_t card, bool data, dmsdio_direction_t direction)
{
    uint32_t word = (command->index & 0x3FUL) | SDMMC_CMD_CARD_NUM(card);

    if (command->index == 12U)
        word |= SDMMC_CMD_STOP_ABORT;                                       /* the stop of a transfer: does not wait for it */
    else
        word |= SDMMC_CMD_WAIT_COMPLETE;
    if (command->index == 0U)
        word |= SDMMC_CMD_SEND_INIT;                                        /* the 80 clocks of the start of a card */
    switch (command->response)
    {
        case dmsdio_response_none:
            break;
        case dmsdio_response_long:
            word |= SDMMC_CMD_RESPONSE_EXPECT | SDMMC_CMD_RESPONSE_LONG | SDMMC_CMD_CHECK_RESPONSE_CRC;
            break;
        case dmsdio_response_short_no_crc:
            word |= SDMMC_CMD_RESPONSE_EXPECT;
            break;
        default:
            word |= SDMMC_CMD_RESPONSE_EXPECT | SDMMC_CMD_CHECK_RESPONSE_CRC;
            break;
    }
    if (data)
    {
        word |= SDMMC_CMD_DATA_EXPECTED;
        if (direction == dmsdio_direction_write)
            word |= SDMMC_CMD_WRITE;
    }
    return word | SDMMC_CMD_USE_HOLD;
}

static dmsdio_status_t command_status(uint32_t rint)
{
    if ((rint & SDMMC_INT_RTO) != 0U)
        return dmsdio_status_cmd_timeout;
    if ((rint & (SDMMC_INT_RCRC | SDMMC_INT_RESP_ERR)) != 0U)
        return dmsdio_status_cmd_crc;
    if ((rint & SDMMC_INT_HLE) != 0U)
        return dmsdio_status_overrun;
    return dmsdio_status_ok;
}

static dmsdio_status_t data_status(uint32_t rint, uint32_t idsts)
{
    if ((rint & (SDMMC_INT_DCRC | SDMMC_INT_SBE | SDMMC_INT_EBE)) != 0U)
        return dmsdio_status_data_crc;
    if ((rint & (SDMMC_INT_DRTO | SDMMC_INT_HTO)) != 0U)
        return dmsdio_status_data_timeout;
    if ((rint & SDMMC_INT_FRUN) != 0U || (idsts & IDINT_ERRORS) != 0U)
        return dmsdio_status_overrun;
    return dmsdio_status_ok;
}

/*
 * The descriptors for a buffer, the IDMAC armed: it starts with the command. The byte count of the transfer is exact (a CMD53 in the byte
 * mode moves 1..512 bytes); the DMA moves whole words, so the buffer must have room up to the next word - the ones of _buffer_alloc and
 * of the core do.
 */
static dmsdio_status_t data_arm(const dmsdio_data_t *data)
{
    uint32_t total = data->block_size * data->block_count;
    uint32_t dma_total = (total + 3U) & ~3U;
    uint32_t count = (dma_total + SDMMC_DESC_MAX_CHUNK - 1U) / SDMMC_DESC_MAX_CHUNK;

    if (data->buffer == NULL || data->block_size == 0U || data->block_size > 2048U || data->block_count == 0U ||
        count > DESC_COUNT || ((uintptr_t)data->buffer & 3U) != 0U || !dma_region(data->buffer, dma_total))
        return dmsdio_status_invalid;

    uint8_t *ptr = (uint8_t *)data->buffer;
    uint32_t remaining = dma_total;
    for (uint32_t i = 0; i < count; i++)
    {
        uint32_t chunk = remaining < SDMMC_DESC_MAX_CHUNK ? remaining : SDMMC_DESC_MAX_CHUNK;
        bool last = chunk == remaining;
        uint32_t *d = host.desc + 4U * i;
        d[1] = chunk;
        d[2] = hw_address(ptr);
        d[3] = last ? 0UL : hw_address(host.desc + 4U * (i + 1U));
        d[0] = (i == 0U ? SDMMC_DESC_FIRST : 0UL) | (last ? SDMMC_DESC_LAST : 0UL) | SDMMC_DESC_CHAINED | SDMMC_DESC_OWNED;
        ptr += chunk;
        remaining -= chunk;
    }
    regs_settle();

    SDMMC_REG(SDMMC_BLKSIZ) = data->block_size;
    SDMMC_REG(SDMMC_BYTCNT) = total;
    SDMMC_REG(SDMMC_DBADDR) = hw_address(host.desc);
    SDMMC_REG(SDMMC_CTRL) |= SDMMC_CTRL_DMA_ENABLE | SDMMC_CTRL_USE_INTERNAL_DMA;
    SDMMC_REG(SDMMC_BMOD) |= SDMMC_BMOD_ENABLE | SDMMC_BMOD_FB;
    SDMMC_REG(SDMMC_PLDMND) = 1;
    return dmsdio_status_ok;
}

static void abort_locked(void)
{
    SDMMC_REG(SDMMC_CTRL) &= ~SDMMC_CTRL_USE_INTERNAL_DMA;
    SDMMC_REG(SDMMC_BMOD) &= ~(SDMMC_BMOD_ENABLE | SDMMC_BMOD_FB);
    (void)controller_reset(SDMMC_CTRL_DMA_RESET | SDMMC_CTRL_FIFO_RESET);
    SDMMC_REG(SDMMC_RINTSTS) = 0xFFFFFFFFUL & ~INT_SDIO_ALL;                /* the SDIO flags are the waiters' */
    SDMMC_REG(SDMMC_IDSTS) = 0xFFFFFFFFUL;
}

static dmsdio_status_t execute_locked(uint32_t card, const dmsdio_command_t *command, const dmsdio_data_t *data, dmsdio_response_t *response)
{
    /* The previous command has to be taken by the controller */
    if (!wait_bits_clear(SDMMC_CMD, SDMMC_CMD_START))
        return dmsdio_status_overrun;

    drain_semaphore(host.done);
    Dmod_EnterCritical();
    host.rint = 0;
    host.idsts = 0;
    Dmod_ExitCritical();
    SDMMC_REG(SDMMC_RINTSTS) = 0xFFFFFFFFUL & ~INT_SDIO_ALL;
    SDMMC_REG(SDMMC_IDSTS) = 0xFFFFFFFFUL;

    if (data != NULL)
    {
        dmsdio_status_t armed = data_arm(data);
        if (armed != dmsdio_status_ok)
            return armed;
    }

    SDMMC_REG(SDMMC_CMDARG) = command->argument;
    SDMMC_REG(SDMMC_CMD) = command_word(command, card, data != NULL, data != NULL ? data->direction : dmsdio_direction_read) | SDMMC_CMD_START;

    dmsdio_status_t status = dmsdio_status_ok;
    if (!wait_events(SDMMC_INT_CMD_DONE, 0, INT_CMD_ERRORS, CMD_TIMEOUT_MS))
        status = dmsdio_status_cmd_timeout;
    else
        status = command_status(host.rint);

    if (status == dmsdio_status_ok && response != NULL)
    {
        memset(response, 0, sizeof(*response));
        response->index = (uint8_t)SDMMC_STATUS_RESPONSE_INDEX(SDMMC_REG(SDMMC_STATUS));
        if (command->response == dmsdio_response_long)
        {
            for (unsigned i = 0; i < 4U; i++)
                response->words[i] = SDMMC_REG(SDMMC_RESP(3U - i));          /* the most significant word first */
        }
        else if (command->response != dmsdio_response_none)
        {
            response->words[0] = SDMMC_REG(SDMMC_RESP(0));
        }
    }

    if (status == dmsdio_status_ok && command->response == dmsdio_response_short_busy)
    {
        uint64_t start = Dmod_GetUptime();
        bool busy = (SDMMC_REG(SDMMC_STATUS) & SDMMC_STATUS_DATA_BUSY) != 0U;
        while (busy && status == dmsdio_status_ok)
        {
            if (Dmod_GetUptime() - start >= BUSY_TIMEOUT_MS)
                status = dmsdio_status_data_timeout;
            else
                dmosi_thread_sleep(1);
            busy = (SDMMC_REG(SDMMC_STATUS) & SDMMC_STATUS_DATA_BUSY) != 0U;
        }
    }

    if (status == dmsdio_status_ok && data != NULL)
    {
        bool read = data->direction == dmsdio_direction_read;
        uint32_t timeout = data->timeout_ms * data->block_count + CMD_TIMEOUT_MS;
        if (!wait_events(SDMMC_INT_DATA_OVER, read ? SDMMC_IDINT_RI : SDMMC_IDINT_TI, INT_DATA_ERRORS, timeout))
            status = dmsdio_status_data_timeout;
        else
            status = data_status(host.rint, host.idsts);
    }

    if (status != dmsdio_status_ok)
        abort_locked();
    return status;
}

dmod_dmsdio_port_api_declaration(1.0, dmsdio_status_t, _execute,
    ( dmsdio_instance_t instance, const dmsdio_command_t *command, const dmsdio_data_t *data, dmsdio_response_t *response ))
{
    if (!instance_valid(instance) || !slot_of(instance)->initialised || command == NULL || command->index > 63U)
        return dmsdio_status_invalid;
    dmosi_mutex_lock(host.lock);
    dmsdio_status_t status = execute_locked(card_of(instance), command, data, response);
    dmosi_mutex_unlock(host.lock);
    return status;
}

dmod_dmsdio_port_api_declaration(1.0, void, _abort, ( dmsdio_instance_t instance ))
{
    if (!instance_valid(instance) || !slot_of(instance)->initialised)
        return;
    dmosi_mutex_lock(host.lock);
    abort_locked();
    dmosi_mutex_unlock(host.lock);
}

/* ---- SDIO cards ---- */

dmod_dmsdio_port_api_declaration(1.0, int, _io_interrupt_wait, ( dmsdio_instance_t instance, uint32_t timeout_ms ))
{
    if (!instance_valid(instance) || !slot_of(instance)->initialised)
        return -ENODEV;
    slot_t *s = slot_of(instance);
    uint32_t bit = SDMMC_INT_SDIO(card_of(instance));

    /* Armed: a low DAT1 from before is seen at once (the flag is raw, the level keeps it set) */
    (void)dmosi_semaphore_wait(s->io_irq, 1, 0);
    Dmod_EnterCritical();
    SDMMC_REG(SDMMC_RINTSTS) = bit;
    SDMMC_REG(SDMMC_INTMASK) |= bit;
    Dmod_ExitCritical();

    int ret = (dmosi_semaphore_wait(s->io_irq, 1, (int32_t)timeout_ms) == 0) ? 0 : -ETIMEDOUT;

    Dmod_EnterCritical();
    SDMMC_REG(SDMMC_INTMASK) &= ~bit;
    SDMMC_REG(SDMMC_RINTSTS) = bit;
    Dmod_ExitCritical();
    return ret;
}

/* ---- Buffers ---- */

/* Bounce buffers come from dmod-boot's "dma" heap (the internal RAM through its uncached alias), rounded up to whole words */
dmod_dmsdio_port_api_declaration(1.0, void*, _buffer_alloc, ( dmsdio_instance_t instance, size_t size ))
{
    (void)instance;
    return dma_alloc(BUFFER_ALIGNMENT, (size + 3U) & ~(size_t)3U);
}

dmod_dmsdio_port_api_declaration(1.0, void, _buffer_free, ( dmsdio_instance_t instance, void *buffer ))
{
    (void)instance;
    dma_free(buffer);
}

/* The IDMAC reaches the internal RAM through its uncached alias only; a buffer has to be word aligned and whole words long */
dmod_dmsdio_port_api_declaration(1.0, bool, _buffer_is_direct,
    ( dmsdio_instance_t instance, const void *buffer, size_t length, dmsdio_direction_t direction ))
{
    (void)instance;
    (void)direction;
    return buffer != NULL && ((uintptr_t)buffer & 3U) == 0U && length % 4U == 0U && dma_region(buffer, length);
}

/* ---- DMOD lifecycle ---- */

int dmod_init(const Dmod_Config_t *Config)
{
    (void)Config;
    memset(&host, 0, sizeof(host));
    for (uint32_t i = 0; i < SLOT_COUNT; i++)
        host.slot[i].clk = host.slot[i].cmd = host.slot[i].d0 = host.slot[i].d1 = host.slot[i].d2 = host.slot[i].d3 = -1;
    return 0;
}

int dmod_deinit(void)
{
    for (dmsdio_instance_t instance = 1; instance <= SLOT_COUNT; instance++)
    {
        if (host.slot[instance - 1U].initialised)
            dmsdio_port_host_deinit(instance);
    }
    return 0;
}
