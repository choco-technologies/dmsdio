#ifndef DMSDIO_INTERNAL_H
#define DMSDIO_INTERNAL_H

#include "dmod.h"
#include "dmsdio.h"
#include "dmsdio_port.h"
#include "dmdrvi.h"
#include "dmini.h"
#include "dmosi.h"
#include "dmgpio_types.h"
#include "dmspi_types.h"
#include <errno.h>

/*
 * Only dmsdio.c defines DMOD_ENABLE_REGISTRATION before including this
 * header: it owns the API registration records for every header listed
 * above, and therefore also every dmdrvi DIF implementation.
 */

/* Magic numbers - 'SDIO' for driver contexts, 'SDFH' for open handles. */
#define DMSDIO_CONTEXT_MAGIC        0x5344494Fu
#define DMSDIO_HANDLE_MAGIC         0x53444648u

/* Card node minor number below the host node (/dev/dmsdioN/0). */
#define DMSDIO_CARD_MINOR           0u

/**
 * @brief Configuration read from the dmdrvi ini section.
 */
typedef struct
{
    dmsdio_instance_t   instance;               /**< Controller instance (1-based) */
    uint8_t             major;                  /**< Device major number */
    dmsdio_bus_width_t  max_bus_width;          /**< Widest bus the board wires up */
    uint32_t            max_clock_hz;           /**< Upper clock limit */
    bool                high_speed;             /**< Allow CMD6 High Speed switch */
    uint32_t            retries;                /**< Extra attempts for transient errors */
    uint32_t            init_timeout_ms;        /**< ACMD41 power-up limit */
    uint32_t            read_timeout_ms;        /**< Read data phase limit */
    uint32_t            write_timeout_ms;       /**< Write data phase / busy limit */
    uint32_t            erase_timeout_ms;       /**< Minimum erase busy limit */
    uint32_t            max_blocks_per_transfer;/**< Split larger requests */
    uint32_t            bounce_blocks;          /**< Size of the bounce buffer in blocks */
    int                 clk_pin;                /**< Pads for the chips that route the signals freely (-1: not given) */
    int                 cmd_pin;
    int                 d0_pin;
    int                 d1_pin;
    int                 d2_pin;
    int                 d3_pin;
    bool                spi_mode;               /**< The card is on an SPI bus (bus=spi): the transport is dmsdio_spi.c, not the port */
    bool                io_card;                /**< An SDIO card (card=io): identified by CMD5, used through the io ioctls, no blocks */
    bool                cd_active_high;         /**< Card detect polarity */
    uint32_t            power_off_ms;           /**< A power cycle keeps the card_power friend low so long */
    uint32_t            power_up_ms;            /**< The card is left alone so long after its power came (card_power friend) */
    /* Presence monitoring policy - not used by the driver itself, handed to
     * the monitor service through DMDRVI_IOCTL_MONITOR_GET_POLICY. */
    dmdrvi_monitor_policy_t monitor;
} dmsdio_config_t;

/**
 * @brief Driver context, one per configured host controller.
 */
struct dmdrvi_context
{
    uint32_t            magic;          /**< DMSDIO_CONTEXT_MAGIC */
    dmsdio_config_t     config;         /**< Parsed configuration */
    dmosi_mutex_t       lock;           /**< Serializes all bus operations */
    uint8_t*            bounce;         /**< config.bounce_blocks blocks for RMW/bounce, see dmsdio_io.c */
    bool                bounce_from_port;/**< bounce came from dmsdio_port_buffer_alloc() */
    dmsdio_card_info_t  card;           /**< Attached card, type none if absent */
    uint32_t            generation;     /**< Bumped on every attach/detach */
    uint32_t            scan_count;     /**< Completed presence scans */
    int                 last_error;     /**< Last transport error */
    uint32_t            retry_count;    /**< Operations recovered by retry */
    volatile bool       removal_pending;/**< Card detect says removed; set without the lock */
    bool                host_ready;     /**< dmdevfs knows the host node (path_ready) */
    bool                card_announced; /**< Card node announced to dmdevfs */
    uint32_t            announced_generation; /**< Card generation the announcement is for */
    dmosi_mutex_t       cd_lock;        /**< Guards cd_path (never held across bus work) */
    char*               cd_path;        /**< Card detect GPIO node, NULL = none */
    char*               power_path;     /**< Card power GPIO node (friend_role card_power), NULL = none; under cd_lock */
    /* The SPI mode (config.spi_mode): the friends of dmdevfs and the state of the transport, see dmsdio_spi.c */
    char*               spi_path;       /**< dmspi node of the bus (friend_role spi) */
    char*               spi_cs_path;    /**< dmgpio output of the chip select of the card (friend_role sd_cs) */
    void*               spi_file;       /**< spi_path opened, kept */
    uint32_t            spi_hz;         /**< Clock of the card's transfers */
    uint8_t*            spi_scratch;    /**< One block and its framing, internal RAM (dmsdio_spi.c) */
    bool                spi_multi_write;/**< A CMD25 is open: the stop is a token, not a CMD12 */
    /* An SDIO card (config.io_card), see dmsdio_sdio.c */
    uint16_t            io_block_size[DMSDIO_IO_FUNCTION_MAX + 1u]; /**< CMD53 block size of each function, as set in the card */
};

/** Open file handle - pins the card generation it was opened for. */
typedef struct
{
    uint32_t    magic;          /**< DMSDIO_HANDLE_MAGIC */
    bool        is_card;        /**< Card node (true) or host node */
    uint32_t    generation;     /**< Card generation at open time */
    int         flags;          /**< DMDRVI_O_* */
} dmsdio_handle_t;

/* --- dmsdio_config.c --- */
int  dmsdio_config_read(dmini_context_t ini, dmsdio_config_t* config);

/* --- dmsdio_cmd.c: single commands and card status --- */
int  dmsdio_cmd_errno(dmsdio_status_t status);
int  dmsdio_cmd_send(struct dmdrvi_context* ctx, uint8_t index, uint32_t arg,
                     dmsdio_response_type_t type, dmsdio_response_t* resp);
int  dmsdio_cmd_app(struct dmdrvi_context* ctx, uint8_t index, uint32_t arg,
                    dmsdio_response_type_t type, dmsdio_response_t* resp);
int  dmsdio_cmd_data(struct dmdrvi_context* ctx, bool app, uint8_t index, uint32_t arg,
                     const dmsdio_data_t* data, dmsdio_response_t* resp);
/* A command with a data phase and a short response that is not an R1 (the caller checks it, e.g. the R5 of CMD53) */
int  dmsdio_cmd_transfer(struct dmdrvi_context* ctx, uint8_t index, uint32_t arg,
                         const dmsdio_data_t* data, dmsdio_response_t* resp);
int  dmsdio_cmd_status(struct dmdrvi_context* ctx, uint32_t* status);
int  dmsdio_cmd_wait_ready(struct dmdrvi_context* ctx, uint32_t timeout_ms);
int  dmsdio_cmd_stop(struct dmdrvi_context* ctx);

/* --- dmsdio_host.c: the transport of the commands - the port (SDIO) or dmsdio_spi.c (bus=spi) --- */
int  dmsdio_host_set_power(struct dmdrvi_context* ctx, bool on);
int  dmsdio_host_set_bus_width(struct dmdrvi_context* ctx, dmsdio_bus_width_t width);
int  dmsdio_host_set_clock(struct dmdrvi_context* ctx, uint32_t max_hz, uint32_t* actual_hz);
dmsdio_status_t dmsdio_host_execute(struct dmdrvi_context* ctx, const dmsdio_command_t* cmd,
                                    const dmsdio_data_t* data, dmsdio_response_t* resp);
void dmsdio_host_abort(struct dmdrvi_context* ctx);
void* dmsdio_host_buffer_alloc(struct dmdrvi_context* ctx, size_t size);
void dmsdio_host_buffer_free(struct dmdrvi_context* ctx, void* buffer);
bool dmsdio_host_buffer_is_direct(const struct dmdrvi_context* ctx, const void* buffer, size_t length, dmsdio_direction_t direction);

/* --- dmsdio_spi.c: an SD card on an SPI bus (bus=spi) --- */
int  dmsdio_spi_set_power(struct dmdrvi_context* ctx, bool on);
int  dmsdio_spi_set_clock(struct dmdrvi_context* ctx, uint32_t max_hz, uint32_t* actual_hz);
dmsdio_status_t dmsdio_spi_execute(struct dmdrvi_context* ctx, const dmsdio_command_t* cmd,
                                   const dmsdio_data_t* data, dmsdio_response_t* resp);
void dmsdio_spi_friend(struct dmdrvi_context* ctx, const char* role, const char* path);
void dmsdio_spi_release(struct dmdrvi_context* ctx);
bool dmsdio_spi_friends_there(const struct dmdrvi_context* ctx);

/* --- dmsdio_ident.c: identification and bus negotiation --- */
int  dmsdio_ident_run(struct dmdrvi_context* ctx, dmsdio_card_info_t* card);
/* Power cycle, 1-bit bus, identification clock, the power-up delay */
int  dmsdio_ident_power_up(struct dmdrvi_context* ctx);

/* --- dmsdio_sdio.c: SDIO cards (card=io) --- */
int  dmsdio_sdio_identify(struct dmdrvi_context* ctx, dmsdio_card_info_t* card);
int  dmsdio_sdio_verify(struct dmdrvi_context* ctx);
int  dmsdio_sdio_direct(struct dmdrvi_context* ctx, dmsdio_io_direct_t* io);
int  dmsdio_sdio_extended(struct dmdrvi_context* ctx, dmsdio_io_extended_t* io);
int  dmsdio_sdio_function(struct dmdrvi_context* ctx, const dmsdio_io_function_t* io);
/* Without the lock held */
int  dmsdio_sdio_wait_interrupt(struct dmdrvi_context* ctx, uint32_t timeout_ms);

/* --- dmsdio_xfer.c: block transfers, erase and recovery --- */
int  dmsdio_xfer_read(struct dmdrvi_context* ctx, uint64_t lba, void* buf, uint32_t count);
int  dmsdio_xfer_write(struct dmdrvi_context* ctx, uint64_t lba, const void* buf, uint32_t count);
int  dmsdio_xfer_erase(struct dmdrvi_context* ctx, uint64_t lba, uint64_t count, bool discard);

/* --- dmsdio_io.c: byte-offset I/O --- */
dmdrvi_ssize_t dmsdio_io_read(struct dmdrvi_context* ctx, uint8_t* buf, size_t size, uint64_t offset);
dmdrvi_ssize_t dmsdio_io_write(struct dmdrvi_context* ctx, const uint8_t* buf, size_t size, uint64_t offset);
int  dmsdio_io_erase_range(struct dmdrvi_context* ctx, const dmdrvi_block_range_t* range, bool discard);

/* --- dmsdio_card.c: attach/detach bookkeeping --- */
int  dmsdio_card_scan(struct dmdrvi_context* ctx);
/* The card identified again from its power cycle (dmsdio_ioctl_cmd_card_reset) */
int  dmsdio_card_reset(struct dmdrvi_context* ctx);
void dmsdio_card_detach(struct dmdrvi_context* ctx);
int  dmsdio_card_lost(struct dmdrvi_context* ctx, int error);
bool dmsdio_card_attached(const struct dmdrvi_context* ctx);

/* --- dmsdio_power.c: the card power pin (friend_role card_power) --- */
void dmsdio_power_set_path(struct dmdrvi_context* ctx, const char* path);
/* The card's power on or off: -ENOENT without the friend */
int  dmsdio_power_card(struct dmdrvi_context* ctx, bool on);
void dmsdio_power_release(struct dmdrvi_context* ctx);

/* --- dmsdio_detect.c: card detect pin --- */
void dmsdio_detect_set_cd_path(struct dmdrvi_context* ctx, const char* path);
int  dmsdio_detect_read_cd(struct dmdrvi_context* ctx, bool* present);
int  dmsdio_detect_event(struct dmdrvi_context* ctx);
void dmsdio_detect_release(struct dmdrvi_context* ctx);

/* --- helpers --- */
static inline void dmsdio_lock(struct dmdrvi_context* ctx)   { dmosi_mutex_lock(ctx->lock); }
static inline void dmsdio_unlock(struct dmdrvi_context* ctx) { dmosi_mutex_unlock(ctx->lock); }

static inline uint32_t dmsdio_min_u32(uint32_t a, uint32_t b) { return a < b ? a : b; }

#endif /* DMSDIO_INTERNAL_H */
