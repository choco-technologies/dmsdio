/*
 * The mock SDIO card (card type dmsdio_card_type_sdio): an I/O-only card with two functions, at the command level (SDIO Simplified
 * Specification 3.00) - CMD5 (the OCR, ready after MOCK_SDIO_CMD5_BUSY_POLLS polls), CMD3, CMD7, CMD52 and CMD53 on:
 *   function 0: the CCCR (0x00..0xFF), the FBR of function 1 (0x100..0x1FF), the common CIS at MOCK_SDIO_CIS (a MANFID tuple);
 *   functions 1, 2: MOCK_SDIO_FN_MEMORY bytes each, the address modulo its size.
 * A memory command (CMD2, CMD8, CMD13, ACMD41...) gets no answer. A wrong block size, a byte count over the block size, a data phase on
 * a bus width the card was not switched to - all fail, as with a real card.
 */
#include "mock_card.h"
#include <string.h>

#define R4_READY                (1u << 31)
#define R4_FUNCTIONS(n)         ((uint32_t)(n) << 28)
#define OCR_WINDOW              0x00FF8000u
#define R5_STATE_CMD            (1u << 12)
#define R5_STATE_TRN            (2u << 12)
#define R5_ILLEGAL_COMMAND      (1u << 14)
#define R5_FUNCTION_NUMBER      (1u << 9)
#define R5_OUT_OF_RANGE         (1u << 8)

enum { IO_IDLE, IO_STBY, IO_CMD };

static uint8_t* fn_memory(mock_host_t* host, uint8_t function)
{
    return host->io_memory[function - 1u];
}

void mock_sdio_reset(mock_host_t* host)
{
    host->io_state       = IO_IDLE;
    host->io_cmd5_polls  = 0;
    host->io_enable      = 0;
    host->io_int_enable  = 0;
    host->io_bus         = 0;
    host->io_high_speed  = 0;
    host->io_block_size[0] = 0;
    host->io_block_size[1] = 64;
    host->io_block_size[2] = 64;
    host->card_4bit      = false;
    host->high_speed     = false;
}

/* A register of function 0 */
static uint8_t read_f0(const mock_host_t* host, uint32_t address)
{
    static const uint8_t cis[] = { 0x21, 0x02, 0x0C, 0x00,                          /* FUNCID: a network card */
                                   0x20, 0x04, 0x92, 0x02, 0x11, 0x20,              /* MANFID: 0x0292, card 0x2011 */
                                   0xFF };
    if (address >= MOCK_SDIO_CIS && address < MOCK_SDIO_CIS + sizeof(cis))
        return cis[address - MOCK_SDIO_CIS];
    switch (address)
    {
        case 0x00: return 0x32;                                                     /* CCCR 3.0, SDIO 3.0 */
        case 0x02: return host->io_enable;
        case 0x03: return host->io_enable;                                          /* ready at once */
        case 0x04: return host->io_int_enable;
        case 0x07: return host->io_bus;
        case 0x08: return 0x17;                                                     /* SMB, no low speed */
        case 0x09: return (uint8_t)(MOCK_SDIO_CIS & 0xFFu);
        case 0x0A: return (uint8_t)((MOCK_SDIO_CIS >> 8) & 0xFFu);
        case 0x0B: return (uint8_t)((MOCK_SDIO_CIS >> 16) & 0xFFu);
        case 0x10: return (uint8_t)(host->io_block_size[0] & 0xFFu);
        case 0x11: return (uint8_t)(host->io_block_size[0] >> 8);
        case 0x13: return (uint8_t)(0x01u | host->io_high_speed);                   /* SHS, EHS */
        case 0x110: return (uint8_t)(host->io_block_size[1] & 0xFFu);
        case 0x111: return (uint8_t)(host->io_block_size[1] >> 8);
        case 0x210: return (uint8_t)(host->io_block_size[2] & 0xFFu);
        case 0x211: return (uint8_t)(host->io_block_size[2] >> 8);
        default:   return 0;
    }
}

static void write_f0(mock_host_t* host, uint32_t address, uint8_t value)
{
    switch (address)
    {
        case 0x02: host->io_enable = (uint8_t)(value & 0x06u); break;
        case 0x04: host->io_int_enable = (uint8_t)(value & 0x07u); break;
        case 0x07: host->io_bus = value; host->card_4bit = (value & 0x03u) == 0x02u; host->stats.card_bus_4bit = host->card_4bit; break;
        case 0x10: host->io_block_size[0] = (uint16_t)((host->io_block_size[0] & 0xFF00u) | value); break;
        case 0x11: host->io_block_size[0] = (uint16_t)((host->io_block_size[0] & 0x00FFu) | ((uint16_t)value << 8)); break;
        case 0x13: host->io_high_speed = (uint8_t)(value & 0x02u); host->high_speed = host->io_high_speed != 0;
                   host->stats.card_high_speed = host->high_speed; break;
        case 0x110: host->io_block_size[1] = (uint16_t)((host->io_block_size[1] & 0xFF00u) | value); break;
        case 0x111: host->io_block_size[1] = (uint16_t)((host->io_block_size[1] & 0x00FFu) | ((uint16_t)value << 8)); break;
        case 0x210: host->io_block_size[2] = (uint16_t)((host->io_block_size[2] & 0xFF00u) | value); break;
        case 0x211: host->io_block_size[2] = (uint16_t)((host->io_block_size[2] & 0x00FFu) | ((uint16_t)value << 8)); break;
        default: break;
    }
}

static dmsdio_status_t cmd5(mock_host_t* host, uint32_t arg, dmsdio_response_t* resp)
{
    if (host->io_state != IO_IDLE)
        return dmsdio_status_cmd_timeout;
    uint32_t ocr = OCR_WINDOW;
    bool ready = false;
    if ((arg & OCR_WINDOW) != 0)
    {
        ready = ++host->io_cmd5_polls > MOCK_SDIO_CMD5_BUSY_POLLS;
        if (ready)
            host->io_state = IO_STBY;
    }
    resp->index = 0x3F;
    resp->words[0] = (ready ? R4_READY : 0u) | R4_FUNCTIONS(2) | ocr;
    return dmsdio_status_ok;
}

static dmsdio_status_t cmd52(mock_host_t* host, uint32_t arg, dmsdio_response_t* resp)
{
    if (host->io_state != IO_CMD)
        return dmsdio_status_cmd_timeout;
    bool write = (arg >> 31) != 0;
    uint8_t function = (uint8_t)((arg >> 28) & 7u);
    bool raw = ((arg >> 27) & 1u) != 0;
    uint32_t address = (arg >> 9) & 0x1FFFFu;
    uint8_t value = (uint8_t)(arg & 0xFFu);
    if (function > 2u)
    {
        resp->words[0] = R5_STATE_CMD | R5_FUNCTION_NUMBER;
        return dmsdio_status_ok;
    }
    uint8_t out = 0;
    if (function == 0u)
    {
        if (write)
            write_f0(host, address, value);
        out = (!write || raw) ? read_f0(host, address) : 0u;
    }
    else
    {
        uint8_t* mem = fn_memory(host, function);
        if (write)
            mem[address % MOCK_SDIO_FN_MEMORY] = value;
        out = (!write || raw) ? mem[address % MOCK_SDIO_FN_MEMORY] : 0u;
    }
    resp->words[0] = R5_STATE_CMD | out;
    return dmsdio_status_ok;
}

static dmsdio_status_t cmd53(mock_host_t* host, uint32_t arg, const dmsdio_data_t* data, dmsdio_response_t* resp)
{
    if (host->io_state != IO_CMD || data == NULL || data->buffer == NULL)
        return dmsdio_status_cmd_timeout;
    bool write = (arg >> 31) != 0;
    uint8_t function = (uint8_t)((arg >> 28) & 7u);
    bool block = ((arg >> 27) & 1u) != 0;
    bool increment = ((arg >> 26) & 1u) != 0;
    uint32_t address = (arg >> 9) & 0x1FFFFu;
    uint32_t count = arg & 0x1FFu;
    if (function > 2u || (function != 0u && (host->io_enable & (1u << function)) == 0u))
    {
        resp->words[0] = R5_STATE_CMD | R5_FUNCTION_NUMBER;
        return dmsdio_status_ok;
    }
    uint32_t block_size = host->io_block_size[function];
    uint32_t total;
    if (block)
    {
        if (count == 0u || block_size == 0u || data->block_size != block_size || data->block_count != count)
            return dmsdio_status_data_crc;
        total = count * block_size;
    }
    else
    {
        uint32_t bytes = (count == 0u) ? 512u : count;
        if ((block_size != 0u && bytes > block_size) || data->block_size != bytes || data->block_count != 1u)
            return dmsdio_status_data_crc;
        total = bytes;
    }
    if (host->card_4bit != (host->host_width == dmsdio_bus_width_4bit))
        return dmsdio_status_data_crc;
    uint8_t* buffer = data->buffer;
    for (uint32_t i = 0; i < total; i++)
    {
        uint32_t at = increment ? address + i : address;
        if (function == 0u)
        {
            if (write)
                write_f0(host, at, buffer[i]);
            else
                buffer[i] = read_f0(host, at);
        }
        else if (write)
        {
            fn_memory(host, function)[at % MOCK_SDIO_FN_MEMORY] = buffer[i];
        }
        else
        {
            buffer[i] = fn_memory(host, function)[at % MOCK_SDIO_FN_MEMORY];
        }
    }
    resp->words[0] = R5_STATE_TRN;
    return dmsdio_status_ok;
}

dmsdio_status_t mock_sdio_command(mock_host_t* host, const dmsdio_command_t* cmd, const dmsdio_data_t* data, dmsdio_response_t* resp)
{
    switch (cmd->index)
    {
        case 0:  return dmsdio_status_ok;                                           /* an I/O card ignores it */
        case 5:  return cmd5(host, cmd->argument, resp);
        case 3:
            if (host->io_state != IO_STBY && host->io_state != IO_CMD)
                return dmsdio_status_cmd_timeout;
            host->rca = 0x0001u;
            resp->words[0] = ((uint32_t)host->rca << 16);
            return dmsdio_status_ok;
        case 7:
            if (host->io_state != IO_STBY || (cmd->argument >> 16) != host->rca)
                return dmsdio_status_cmd_timeout;
            host->io_state = IO_CMD;
            resp->words[0] = 0;
            return dmsdio_status_ok;
        case 52: return cmd52(host, cmd->argument, resp);
        case 53: return cmd53(host, cmd->argument, data, resp);
        default: return dmsdio_status_cmd_timeout;                                 /* the memory commands: no memory here */
    }
}
