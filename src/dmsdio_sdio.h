#ifndef DMSDIO_SDIO_H
#define DMSDIO_SDIO_H

/*
 * SDIO card protocol constants (SD Specifications Part E1, SDIO Simplified Specification 3.00: 3 "SDIO Card Initialization",
 * 5 "New I/O Read/Write Commands", 6.9 "Card Common Control Registers", 16 "CIS Formats"). Private to the core module.
 */

/* --- Commands --- */
#define SDIO_CMD_SEND_OP_COND       5       /* R4 */
#define SDIO_CMD_IO_RW_DIRECT       52      /* R5 */
#define SDIO_CMD_IO_RW_EXTENDED     53      /* R5 */

/* --- R4 (CMD5): the card's OCR --- */
#define SDIO_R4_READY               (1u << 31)
#define SDIO_R4_FUNCTIONS(r4)       (((r4) >> 28) & 0x7u)
#define SDIO_R4_MEMORY_PRESENT      (1u << 27)
#define SDIO_R4_OCR_MASK            0x00FFFFFFu
#define SDIO_OCR_VOLTAGE_WINDOW     0x00FF8000u     /* 2.7 - 3.6 V */

/* --- CMD52 argument --- */
#define SDIO_ARG_WRITE              (1u << 31)
#define SDIO_ARG_FUNCTION(f)        (((uint32_t)(f) & 0x7u) << 28)
#define SDIO_ARG_RAW                (1u << 27)      /* CMD52: read after write */
#define SDIO_ARG_BLOCK_MODE         (1u << 27)      /* CMD53 */
#define SDIO_ARG_INCREMENT          (1u << 26)      /* CMD53: OP code */
#define SDIO_ARG_ADDRESS(a)         (((uint32_t)(a) & 0x1FFFFu) << 9)
#define SDIO_ARG_COUNT(c)           ((uint32_t)(c) & 0x1FFu)    /* CMD53: bytes (0 = 512) or blocks */

/* --- R5: the response flags (bits 15:8) and the data (bits 7:0) --- */
#define SDIO_R5_COM_CRC_ERROR       (1u << 15)
#define SDIO_R5_ILLEGAL_COMMAND     (1u << 14)
#define SDIO_R5_ERROR               (1u << 11)
#define SDIO_R5_FUNCTION_NUMBER     (1u << 9)
#define SDIO_R5_OUT_OF_RANGE        (1u << 8)
#define SDIO_R5_ERRORS              (SDIO_R5_COM_CRC_ERROR | SDIO_R5_ILLEGAL_COMMAND | SDIO_R5_ERROR | SDIO_R5_FUNCTION_NUMBER | SDIO_R5_OUT_OF_RANGE)
#define SDIO_R5_DATA(r5)            ((uint8_t)((r5) & 0xFFu))

/* --- CCCR (function 0) --- */
#define SDIO_CCCR_REVISION          0x00u   /* [3:0] CCCR, [7:4] SDIO */
#define SDIO_CCCR_SD_REVISION       0x01u
#define SDIO_CCCR_IO_ENABLE         0x02u
#define SDIO_CCCR_IO_READY          0x03u
#define SDIO_CCCR_INT_ENABLE        0x04u   /* bit 0: IENM (master), bit n: function n */
#define SDIO_CCCR_INT_PENDING       0x05u
#define SDIO_CCCR_IO_ABORT          0x06u
#define SDIO_CCCR_BUS_INTERFACE     0x07u   /* [1:0] bus width: 0 = 1 bit, 2 = 4 bits; bit 7: CD disable */
#define SDIO_CCCR_CAPABILITY        0x08u
#define SDIO_CCCR_CIS_POINTER       0x09u   /* 3 bytes, little endian */
#define SDIO_CCCR_BLOCK_SIZE_F0     0x10u   /* 2 bytes, little endian */
#define SDIO_CCCR_HIGH_SPEED        0x13u   /* bit 0: SHS (supported), bit 1: EHS (enabled) */

#define SDIO_BUS_WIDTH_MASK         0x03u
#define SDIO_BUS_WIDTH_1BIT         0x00u
#define SDIO_BUS_WIDTH_4BIT         0x02u
#define SDIO_BUS_CD_DISABLE         0x80u   /* the pull-up of DAT3 of the card off */

#define SDIO_CAP_SMB                0x02u   /* supports multiple block (the block mode of CMD53) */
#define SDIO_CAP_LSC                0x40u   /* low speed card */
#define SDIO_CAP_4BLS               0x80u   /* ... that supports the 4-bit bus */

#define SDIO_HS_SUPPORTED           0x01u
#define SDIO_HS_ENABLE              0x02u

/* --- FBR (function n at 0x100 * n) --- */
#define SDIO_FBR_BASE(f)            (0x100u * (uint32_t)(f))
#define SDIO_FBR_CIS_POINTER        0x09u
#define SDIO_FBR_BLOCK_SIZE         0x10u   /* 2 bytes, little endian */

/* --- CIS tuples --- */
#define SDIO_CISTPL_NULL            0x00u
#define SDIO_CISTPL_MANFID          0x20u
#define SDIO_CISTPL_END             0xFFu
#define SDIO_CIS_MAX_TUPLES         32u     /* the walk of the common CIS is bounded */

/* --- Limits, timing --- */
#define SDIO_BLOCK_SIZE_MAX         2048u
#define SDIO_BYTE_MODE_MAX          512u    /* bytes of one CMD53 in the byte mode */
#define SDIO_BLOCK_COUNT_MAX        511u    /* blocks of one CMD53 in the block mode (0 would be an endless transfer) */
#define SDIO_CMD5_POLL_MS           10u
#define SDIO_IO_READY_POLL_MS       1u
#define SDIO_IRQ_POLL_MS            10u     /* the CCCR polled when the host does not see the card's interrupt */

#define SDIO_CLOCK_DEFAULT_HZ       25000000u
#define SDIO_CLOCK_HIGH_SPEED_HZ    50000000u

#endif /* DMSDIO_SDIO_H */
