#include "dmsdio_internal.h"
#include "dmsdio_sd.h"
#include "dmsdio_sdio.h"
#include <string.h>

/*
 * SDIO cards (card=io): the identification of an I/O card and its register access - IO_RW_DIRECT (CMD52) for one byte, IO_RW_EXTENDED
 * (CMD53) for many. Everything here runs with the context lock held, but dmsdio_sdio_wait_interrupt(), which must not hold it.
 *
 * The identification (SDIO Simplified Specification 3.1): CMD0, CMD5 with no voltage (the card tells its OCR and its number of
 * functions), CMD5 with the voltage window until the card is ready, CMD3 (its address), CMD7 (selected). Then the common registers
 * (CCCR): the 4-bit bus when the board wires it and the card has it, the High Speed mode when the card supports it, the block size of
 * every function (FBR) as the card reports it. The card's functions stay disabled: whoever uses the card enables the ones it needs
 * (dmsdio_ioctl_cmd_io_function).
 */

static int r5_errno(uint32_t r5)
{
    if ((r5 & SDIO_R5_ERRORS) == 0)
    {
        return 0;
    }
    if (r5 & SDIO_R5_COM_CRC_ERROR)
    {
        return -EBADMSG;
    }
    if (r5 & SDIO_R5_ILLEGAL_COMMAND)
    {
        return -EPROTO;
    }
    if (r5 & (SDIO_R5_FUNCTION_NUMBER | SDIO_R5_OUT_OF_RANGE))
    {
        return -EINVAL;
    }
    return -EIO;
}

/* One register: CMD52 */
static int rw_direct(struct dmdrvi_context* ctx, uint8_t function, uint32_t address, bool write, bool raw, uint8_t value, uint8_t* out)
{
    dmsdio_response_t resp;
    uint32_t arg = SDIO_ARG_FUNCTION(function) | SDIO_ARG_ADDRESS(address) | value;
    if (write)
    {
        arg |= SDIO_ARG_WRITE | (raw ? SDIO_ARG_RAW : 0u);
    }
    int ret = dmsdio_cmd_send(ctx, SDIO_CMD_IO_RW_DIRECT, arg, dmsdio_response_short, &resp);
    if (ret == 0)
    {
        ret = r5_errno(resp.words[0]);
    }
    if (ret == 0 && out != NULL)
    {
        *out = SDIO_R5_DATA(resp.words[0]);
    }
    return ret;
}

static int read_byte(struct dmdrvi_context* ctx, uint8_t function, uint32_t address, uint8_t* value)
{
    return rw_direct(ctx, function, address, false, false, 0, value);
}

static int write_byte(struct dmdrvi_context* ctx, uint8_t function, uint32_t address, uint8_t value)
{
    return rw_direct(ctx, function, address, true, false, value, NULL);
}

/* A little endian field of 2 or 3 bytes in function 0 */
static int read_le(struct dmdrvi_context* ctx, uint32_t address, unsigned bytes, uint32_t* value)
{
    *value = 0;
    int ret = 0;
    for (unsigned i = 0; ret == 0 && i < bytes; i++)
    {
        uint8_t byte = 0;
        ret = read_byte(ctx, 0, address + i, &byte);
        *value |= (uint32_t)byte << (8u * i);
    }
    return ret;
}

/* ---- Identification ---- */

/* Why no SDIO card was found is told once for each reason (the card is looked for again at every poll) */
static void note_absent(int reason, const char* what, int detail)
{
    static int last_reason = 0;
    if (reason != last_reason && reason != 0)
    {
        DMOD_LOG_WARN("dmsdio: no SDIO card: %s (%d)\n", what, detail);
    }
    last_reason = reason;
}

static int send_op_cond(struct dmdrvi_context* ctx, uint32_t arg, uint32_t* r4)
{
    dmsdio_response_t resp;
    int ret = dmsdio_cmd_send(ctx, SDIO_CMD_SEND_OP_COND, arg, dmsdio_response_short_no_crc, &resp);
    if (ret == 0)
    {
        *r4 = resp.words[0];
    }
    return ret;
}

/* CMD5 with the voltage window until the card says it is ready */
static int wait_ready(struct dmdrvi_context* ctx, uint32_t ocr, uint32_t* r4)
{
    uint32_t waited = 0;
    int ret = send_op_cond(ctx, ocr & SDIO_OCR_VOLTAGE_WINDOW, r4);
    while (ret == 0 && (*r4 & SDIO_R4_READY) == 0 && waited < ctx->config.init_timeout_ms)
    {
        dmosi_thread_sleep(SDIO_CMD5_POLL_MS);
        waited += SDIO_CMD5_POLL_MS;
        ret = send_op_cond(ctx, ocr & SDIO_OCR_VOLTAGE_WINDOW, r4);
    }
    if (ret == 0 && (*r4 & SDIO_R4_READY) == 0)
    {
        DMOD_LOG_ERROR("dmsdio: SDIO card did not finish power-up in %u ms\n", (unsigned)ctx->config.init_timeout_ms);
        ret = -ETIMEDOUT;
    }
    return ret;
}

static int address_and_select(struct dmdrvi_context* ctx, dmsdio_card_info_t* card)
{
    dmsdio_response_t resp;
    int ret = dmsdio_cmd_send(ctx, SD_CMD_SEND_RELATIVE_ADDR, 0, dmsdio_response_short, &resp);
    if (ret != 0)
    {
        return ret;
    }
    card->rca = (uint16_t)(resp.words[0] >> 16);
    if ((resp.words[0] & SD_R6_ERRORS) != 0 || card->rca == 0)
    {
        DMOD_LOG_ERROR("dmsdio: invalid CMD3 response 0x%08x\n", (unsigned)resp.words[0]);
        return -EPROTO;
    }
    ctx->card.rca = card->rca;
    return dmsdio_cmd_send(ctx, SD_CMD_SELECT_CARD, (uint32_t)card->rca << 16, dmsdio_response_short_busy, NULL);
}

/* The manufacturer and the card id from the MANFID tuple of the common CIS; a card without it is fine (both stay 0) */
static int read_manfid(struct dmdrvi_context* ctx, dmsdio_card_info_t* card)
{
    uint32_t cis = 0;
    int ret = read_le(ctx, SDIO_CCCR_CIS_POINTER, 3, &cis);
    bool done = (ret != 0) || cis == 0;
    for (unsigned i = 0; !done && i < SDIO_CIS_MAX_TUPLES && cis <= DMSDIO_IO_ADDRESS_MAX; i++)
    {
        uint8_t code = 0, link = 0;
        ret = read_byte(ctx, 0, cis, &code);
        if (ret == 0 && code != SDIO_CISTPL_NULL && code != SDIO_CISTPL_END)
        {
            ret = read_byte(ctx, 0, cis + 1u, &link);
        }
        if (ret != 0 || code == SDIO_CISTPL_END || link == 0xFFu)
        {
            done = true;
        }
        else if (code == SDIO_CISTPL_NULL)
        {
            cis += 1u;
        }
        else
        {
            if (code == SDIO_CISTPL_MANFID && link >= 4u)
            {
                uint32_t manf = 0, id = 0;
                ret = read_le(ctx, cis + 2u, 2, &manf);
                if (ret == 0)
                {
                    ret = read_le(ctx, cis + 4u, 2, &id);
                }
                card->io_manufacturer = (uint16_t)manf;
                card->io_card_id      = (uint16_t)id;
                done = true;
            }
            cis += 2u + link;
        }
    }
    return ret;
}

static int read_common(struct dmdrvi_context* ctx, dmsdio_card_info_t* card)
{
    uint8_t revision = 0;
    int ret = read_byte(ctx, 0, SDIO_CCCR_REVISION, &revision);
    if (ret == 0)
    {
        card->io_cccr_revision = revision & 0x0Fu;
        card->io_sdio_revision = revision >> 4;
        ret = read_byte(ctx, 0, SDIO_CCCR_CAPABILITY, &card->io_capability);
    }
    if (ret == 0)
    {
        ret = read_manfid(ctx, card);
    }
    /* The block sizes the card starts with: function 0 in the CCCR, the others in their FBR */
    for (uint8_t f = 0; ret == 0 && f <= card->io_functions; f++)
    {
        uint32_t size = 0;
        ret = read_le(ctx, (f == 0) ? SDIO_CCCR_BLOCK_SIZE_F0 : SDIO_FBR_BASE(f) + SDIO_FBR_BLOCK_SIZE, 2, &size);
        ctx->io_block_size[f] = (uint16_t)size;
    }
    return ret;
}

static int negotiate_bus_width(struct dmdrvi_context* ctx, dmsdio_card_info_t* card)
{
    bool low_speed = (card->io_capability & SDIO_CAP_LSC) != 0;
    bool wide = ctx->config.max_bus_width == dmsdio_bus_width_4bit &&
                (!low_speed || (card->io_capability & SDIO_CAP_4BLS) != 0);
    card->bus_width = dmsdio_bus_width_1bit;
    if (!wide)
    {
        return 0;
    }
    uint8_t bus = 0;
    int ret = read_byte(ctx, 0, SDIO_CCCR_BUS_INTERFACE, &bus);
    if (ret == 0)
    {
        /* DAT3's pull-up in the card off: the host's lines have their own */
        bus = (uint8_t)((bus & ~SDIO_BUS_WIDTH_MASK) | SDIO_BUS_WIDTH_4BIT | SDIO_BUS_CD_DISABLE);
        ret = write_byte(ctx, 0, SDIO_CCCR_BUS_INTERFACE, bus);
    }
    if (ret == 0)
    {
        ret = dmsdio_host_set_bus_width(ctx, dmsdio_bus_width_4bit);
    }
    if (ret == 0)
    {
        card->bus_width = dmsdio_bus_width_4bit;
    }
    return ret;
}

static int set_clock(struct dmdrvi_context* ctx, dmsdio_card_info_t* card, uint32_t hz)
{
    return dmsdio_host_set_clock(ctx, dmsdio_min_u32(hz, ctx->config.max_clock_hz), &card->clock_hz);
}

static int switch_high_speed(struct dmdrvi_context* ctx, dmsdio_card_info_t* card)
{
    uint8_t hs = 0;
    int ret = ctx->config.high_speed ? read_byte(ctx, 0, SDIO_CCCR_HIGH_SPEED, &hs) : 0;
    if (ret == 0 && (hs & SDIO_HS_SUPPORTED) != 0 && ctx->config.max_clock_hz > SDIO_CLOCK_DEFAULT_HZ)
    {
        ret = write_byte(ctx, 0, SDIO_CCCR_HIGH_SPEED, (uint8_t)(hs | SDIO_HS_ENABLE));
        if (ret == 0)
        {
            card->high_speed = true;
            return set_clock(ctx, card, SDIO_CLOCK_HIGH_SPEED_HZ);
        }
    }
    return (ret == 0) ? set_clock(ctx, card, SDIO_CLOCK_DEFAULT_HZ) : ret;
}

int dmsdio_sdio_identify(struct dmdrvi_context* ctx, dmsdio_card_info_t* card)
{
    uint32_t r4 = 0;
    memset(ctx->io_block_size, 0, sizeof(ctx->io_block_size));

    int ret = dmsdio_ident_power_up(ctx);
    if (ret != 0)
    {
        note_absent(1, "the bus did not power up", ret);
    }
    if (ret == 0)
    {
        /* CMD0 resets the memory part of a combo card; an I/O card ignores it */
        ret = dmsdio_cmd_send(ctx, SD_CMD_GO_IDLE_STATE, 0, dmsdio_response_none, NULL);
        if (ret != 0)
        {
            note_absent(2, "CMD0 failed", ret);
        }
    }
    if (ret == 0)
    {
        ret = send_op_cond(ctx, 0, &r4);
        if (ret == -ETIMEDOUT)
        {
            note_absent(3, "nothing answers CMD5", ret);
            return -ENODEV;             /* nothing answers CMD5: no SDIO card */
        }
        note_absent(ret == 0 ? 0 : 4, "CMD5 failed", ret);
    }
    if (ret == 0 && SDIO_R4_FUNCTIONS(r4) == 0)
    {
        DMOD_LOG_ERROR("dmsdio: the card answers CMD5 without I/O functions (a memory card: leave card=io out)\n");
        ret = -ENOTSUP;
    }
    if (ret == 0 && (r4 & SDIO_OCR_VOLTAGE_WINDOW) == 0)
    {
        DMOD_LOG_ERROR("dmsdio: the SDIO card does not take 2.7-3.6 V (OCR 0x%06x)\n", (unsigned)(r4 & SDIO_R4_OCR_MASK));
        ret = -ENOTSUP;
    }
    if (ret == 0)
    {
        card->io_functions = (uint8_t)SDIO_R4_FUNCTIONS(r4);
        ret = wait_ready(ctx, r4, &r4);
    }
    if (ret == 0)
    {
        card->ocr = r4 & SDIO_R4_OCR_MASK;
        ret = address_and_select(ctx, card);
    }
    if (ret == 0)
    {
        ret = set_clock(ctx, card, SDIO_CLOCK_DEFAULT_HZ);
    }
    if (ret == 0)
    {
        ret = read_common(ctx, card);
    }
    if (ret == 0)
    {
        ret = negotiate_bus_width(ctx, card);
    }
    if (ret == 0)
    {
        ret = switch_high_speed(ctx, card);
    }
    if (ret == 0)
    {
        card->type = dmsdio_card_type_sdio;
    }
    return ret;
}

/* The card still answers with our address: CCCR 0 reads */
int dmsdio_sdio_verify(struct dmdrvi_context* ctx)
{
    uint8_t revision = 0;
    int ret = read_byte(ctx, 0, SDIO_CCCR_REVISION, &revision);
    if (ret != 0)
    {
        ret = read_byte(ctx, 0, SDIO_CCCR_REVISION, &revision);
    }
    return ret;
}

/* ---- The ioctls ---- */

static bool function_valid(const struct dmdrvi_context* ctx, uint8_t function)
{
    return function <= ctx->card.io_functions;
}

int dmsdio_sdio_direct(struct dmdrvi_context* ctx, dmsdio_io_direct_t* io)
{
    if (!function_valid(ctx, io->function) || io->address > DMSDIO_IO_ADDRESS_MAX)
    {
        return -EINVAL;
    }
    uint8_t value = 0;
    int ret = rw_direct(ctx, io->function, io->address, io->write, io->read_after_write, io->value, &value);
    if (ret == 0 && (!io->write || io->read_after_write))
    {
        io->value = value;
    }
    return ret;
}

/* One CMD53: `count` blocks of `block_size` (block mode) or `bytes` bytes, between the card and `buffer` (memory the host moves) */
static int rw_extended(struct dmdrvi_context* ctx, const dmsdio_io_extended_t* io, uint32_t address, bool block_mode,
                       uint32_t block_size, uint32_t count, uint8_t* buffer)
{
    dmsdio_data_t data = {
        .buffer      = buffer,
        .block_size  = block_mode ? block_size : count,
        .block_count = block_mode ? count : 1u,
        .direction   = io->write ? dmsdio_direction_write : dmsdio_direction_read,
        .timeout_ms  = io->write ? ctx->config.write_timeout_ms : ctx->config.read_timeout_ms,
    };
    uint32_t arg = SDIO_ARG_FUNCTION(io->function) | SDIO_ARG_ADDRESS(address) |
                   (io->write ? SDIO_ARG_WRITE : 0u) | (io->increment ? SDIO_ARG_INCREMENT : 0u) |
                   (block_mode ? SDIO_ARG_BLOCK_MODE : 0u) | SDIO_ARG_COUNT(count);      /* 512 bytes: count 0 */
    dmsdio_response_t resp;
    int ret = dmsdio_cmd_transfer(ctx, SDIO_CMD_IO_RW_EXTENDED, arg, &data, &resp);
    return (ret == 0) ? r5_errno(resp.words[0]) : ret;
}

/*
 * The request in pieces: whole blocks of the function in the block mode (when the card has it and the function has a block size), the
 * rest in the byte mode (at most min(512, block size) bytes each). A piece the host cannot move from the caller's buffer goes through the
 * context's bounce buffer (bounce_blocks * 512 bytes).
 */
int dmsdio_sdio_extended(struct dmdrvi_context* ctx, dmsdio_io_extended_t* io)
{
    if (!function_valid(ctx, io->function) || io->address > DMSDIO_IO_ADDRESS_MAX || io->buffer == NULL || io->length == 0)
    {
        return -EINVAL;
    }
    const uint32_t bounce_size = ctx->config.bounce_blocks * DMSDIO_BLOCK_SIZE;
    const uint32_t block_size = ctx->io_block_size[io->function];
    const bool block_mode = (ctx->card.io_capability & SDIO_CAP_SMB) != 0 && block_size != 0 && block_size <= bounce_size;
    const uint32_t byte_max = dmsdio_min_u32(SDIO_BYTE_MODE_MAX, (block_size != 0) ? block_size : SDIO_BYTE_MODE_MAX);
    const dmsdio_direction_t direction = io->write ? dmsdio_direction_write : dmsdio_direction_read;

    uint8_t* user = (uint8_t*)io->buffer;
    uint32_t done = 0;
    int ret = 0;
    while (ret == 0 && done < io->length)
    {
        uint32_t remaining = io->length - done;
        bool blocks = block_mode && remaining >= block_size;
        uint32_t count = blocks ? dmsdio_min_u32(remaining / block_size, SDIO_BLOCK_COUNT_MAX) : dmsdio_min_u32(remaining, byte_max);
        bool direct = false;
        if (blocks)
        {
            direct = dmsdio_host_buffer_is_direct(ctx, user + done, count * block_size, direction);
            if (!direct)
            {
                count = dmsdio_min_u32(count, bounce_size / block_size);
            }
        }
        else
        {
            direct = dmsdio_host_buffer_is_direct(ctx, user + done, count, direction);
        }
        uint32_t bytes = blocks ? count * block_size : count;
        uint8_t* buffer = direct ? user + done : ctx->bounce;
        uint32_t address = io->increment ? io->address + done : io->address;

        if (address > DMSDIO_IO_ADDRESS_MAX)
        {
            ret = -EINVAL;
        }
        else
        {
            if (!direct && io->write)
            {
                memcpy(buffer, user + done, bytes);
            }
            ret = rw_extended(ctx, io, address, blocks, block_size, count, buffer);
            if (ret == 0 && !direct && !io->write)
            {
                memcpy(user + done, buffer, bytes);
            }
            done += bytes;
        }
    }
    return ret;
}

/* The function's bit in a CCCR register of bits */
static int update_bits(struct dmdrvi_context* ctx, uint32_t address, uint8_t set, uint8_t clear, uint8_t* result)
{
    uint8_t value = 0;
    int ret = read_byte(ctx, 0, address, &value);
    if (ret == 0)
    {
        value = (uint8_t)((value | set) & ~clear);
        ret = write_byte(ctx, 0, address, value);
    }
    if (ret == 0 && result != NULL)
    {
        *result = value;
    }
    return ret;
}

static int set_block_size(struct dmdrvi_context* ctx, uint8_t function, uint16_t size)
{
    uint32_t base = SDIO_FBR_BASE(function) + SDIO_FBR_BLOCK_SIZE;
    int ret = write_byte(ctx, 0, base, (uint8_t)(size & 0xFFu));
    if (ret == 0)
    {
        ret = write_byte(ctx, 0, base + 1u, (uint8_t)(size >> 8));
    }
    uint32_t check = 0;
    if (ret == 0)
    {
        ret = read_le(ctx, base, 2, &check);
    }
    if (ret == 0 && check != size)
    {
        DMOD_LOG_ERROR("dmsdio: function %u keeps block size %u, not %u\n", (unsigned)function, (unsigned)check, (unsigned)size);
        ret = -EIO;
    }
    if (ret == 0)
    {
        ctx->io_block_size[function] = size;
    }
    return ret;
}

static int enable_function(struct dmdrvi_context* ctx, uint8_t function)
{
    uint8_t bit = (uint8_t)(1u << function);
    int ret = update_bits(ctx, SDIO_CCCR_IO_ENABLE, bit, 0, NULL);
    uint8_t ready = 0;
    uint32_t waited = 0;
    if (ret == 0)
    {
        ret = read_byte(ctx, 0, SDIO_CCCR_IO_READY, &ready);
    }
    while (ret == 0 && (ready & bit) == 0 && waited < ctx->config.init_timeout_ms)
    {
        dmosi_thread_sleep(SDIO_IO_READY_POLL_MS);
        waited += SDIO_IO_READY_POLL_MS;
        ret = read_byte(ctx, 0, SDIO_CCCR_IO_READY, &ready);
    }
    if (ret == 0 && (ready & bit) == 0)
    {
        DMOD_LOG_ERROR("dmsdio: function %u not ready in %u ms\n", (unsigned)function, (unsigned)ctx->config.init_timeout_ms);
        ret = -ETIMEDOUT;
    }
    if (ret == 0)
    {
        ret = update_bits(ctx, SDIO_CCCR_INT_ENABLE, (uint8_t)(bit | 0x01u), 0, NULL);   /* its interrupt and the master enable */
    }
    return ret;
}

static int disable_function(struct dmdrvi_context* ctx, uint8_t function)
{
    uint8_t bit = (uint8_t)(1u << function);
    uint8_t enabled = 0;
    int ret = update_bits(ctx, SDIO_CCCR_INT_ENABLE, 0, bit, &enabled);
    if (ret == 0 && (enabled & 0xFEu) == 0 && (enabled & 0x01u) != 0)
    {
        ret = write_byte(ctx, 0, SDIO_CCCR_INT_ENABLE, 0);                  /* no function interrupts any more: the master enable off */
    }
    if (ret == 0)
    {
        ret = update_bits(ctx, SDIO_CCCR_IO_ENABLE, 0, bit, NULL);
    }
    return ret;
}

int dmsdio_sdio_function(struct dmdrvi_context* ctx, const dmsdio_io_function_t* io)
{
    if (io->function == 0 || !function_valid(ctx, io->function) || io->block_size > SDIO_BLOCK_SIZE_MAX)
    {
        return -EINVAL;
    }
    int ret = (io->block_size != 0) ? set_block_size(ctx, io->function, io->block_size) : 0;
    if (ret == 0)
    {
        ret = io->enable ? enable_function(ctx, io->function) : disable_function(ctx, io->function);
    }
    return ret;
}

/*
 * Without the lock: the host's detection of the card's interrupt, or - when the host has none - the CCCR's pending bits polled, each
 * poll a CMD52 under the lock.
 */
int dmsdio_sdio_wait_interrupt(struct dmdrvi_context* ctx, uint32_t timeout_ms)
{
    int ret = ctx->config.spi_mode ? -ENOTSUP : dmsdio_port_io_interrupt_wait(ctx->config.instance, timeout_ms);
    if (ret != -ENOTSUP)
    {
        return ret;
    }
    Dmod_Timestamp_t start = Dmod_GetUptime();
    uint32_t waited = 0;
    bool pending = false;
    ret = 0;
    while (ret == 0 && !pending && waited <= timeout_ms)
    {
        uint8_t bits = 0;
        dmsdio_lock(ctx);
        ret = dmsdio_card_attached(ctx) ? read_byte(ctx, 0, SDIO_CCCR_INT_PENDING, &bits) : -ENODEV;
        dmsdio_unlock(ctx);
        pending = (bits & 0xFEu) != 0;
        if (ret == 0 && !pending)
        {
            dmosi_thread_sleep(SDIO_IRQ_POLL_MS);
            waited = (uint32_t)(Dmod_GetUptime() - start);
        }
    }
    return (ret == 0 && !pending) ? -ETIMEDOUT : ret;
}
