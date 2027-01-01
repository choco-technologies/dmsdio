#include "dmsdio_internal.h"

/*
 * The card power pin: an optional dmgpio output (friend_role=card_power in the same friends_group) that powers the card, or holds it in
 * its reset - e.g. the enable (CHIP_PU) of an SDIO Wi-Fi module, whose SDIO part starts only after a reset with the host's bus already
 * up. High = on. Every identification begins with a power cycle through it (dmsdio_ident_power_up(): off for power_off_ms, on, then
 * power_up_ms before the first command); a detached card is left off.
 */

void dmsdio_power_set_path(struct dmdrvi_context* ctx, const char* path)
{
    char* copy = (path != NULL) ? Dmod_StrDup(path) : NULL;
    if (path != NULL && copy == NULL)
    {
        DMOD_LOG_ERROR("dmsdio%u: cannot retain the card power path\n", (unsigned)ctx->config.major);
        return;
    }
    dmosi_mutex_lock(ctx->cd_lock);
    Dmod_Free(ctx->power_path);
    ctx->power_path = copy;
    dmosi_mutex_unlock(ctx->cd_lock);
}

int dmsdio_power_card(struct dmdrvi_context* ctx, bool on)
{
    dmosi_mutex_lock(ctx->cd_lock);
    bool configured = (ctx->power_path != NULL);
    void* file = configured ? Dmod_FileOpen(ctx->power_path, "r+") : NULL;
    dmosi_mutex_unlock(ctx->cd_lock);
    if (file == NULL)
    {
        return configured ? -EIO : -ENOENT;
    }
    dmgpio_pins_state_t state = on ? dmgpio_pins_state_all_high : dmgpio_pins_state_all_low;
    int ret = Dmod_Ioctl(file, dmgpio_ioctl_cmd_set_pins_state, &state);
    Dmod_FileClose(file);
    return (ret == 0) ? 0 : -EIO;
}

void dmsdio_power_release(struct dmdrvi_context* ctx)
{
    if (ctx->cd_lock != NULL)
    {
        dmosi_mutex_lock(ctx->cd_lock);
        Dmod_Free(ctx->power_path);
        ctx->power_path = NULL;
        dmosi_mutex_unlock(ctx->cd_lock);
    }
}
