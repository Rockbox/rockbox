/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2025 Aidan MacDonald
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This software is distributed on an "AS IS" basis, WITHOUT WARRANTY OF ANY
 * KIND, either express or implied.
 *
 ****************************************************************************/
#include "sdmmc_host.h"
#include "sd.h"
#include "system.h"
#include "storage.h"
#include "disk_cache.h"
#include "led.h"
#include "debug.h"
#include "panic.h"
#include "logf.h"
#include <string.h>
#if CONFIG_STORAGE_HAS(MMC)
#include "mmc.h"
#endif

#ifdef SDMMC_HOST_CMD23
# define uses_cmd23(host)       ((host)->use_cmd23)
#else
# define uses_cmd23(host)       false
#endif

#ifdef SDMMC_HOST_SHARED_BUS
# define deselect_idle(host)    ((host)->config.deselect_idle)

static void sdmmc_host_claim_bus(struct sdmmc_host *host)
{
    if (host->ops->claim_bus)
        host->ops->claim_bus(host->controller);
}

static void sdmmc_host_release_bus(struct sdmmc_host *host)
{
    if (host->ops->release_bus)
        host->ops->release_bus(host->controller);
}
#else
# define deselect_idle(host)    false
# define sdmmc_host_claim_bus(host)     do { (void)(host); } while (0)
# define sdmmc_host_release_bus(host)   do { (void)(host); } while (0)
#endif

/*
 * SD/MMC host interface
 */

#ifdef CONFIG_STORAGE_MULTI
# define DECLARE_FIRST_DRIVE(decl) static decl
#else
/* only the hotswap events use it then */
# define DECLARE_FIRST_DRIVE(decl) static const decl UNUSED_ATTR = 0
#endif

#if CONFIG_STORAGE_HAS(SD)
static struct sdmmc_host *sdmmc_sd_hosts[SDMMC_HOST_NUM_SD_CONTROLLERS];
DECLARE_FIRST_DRIVE(int sdmmc_sd_first_drive);
static volatile long sdmmc_sd_last_activity;
#endif

#if CONFIG_STORAGE_HAS(MMC)
static struct sdmmc_host *sdmmc_mmc_hosts[SDMMC_HOST_NUM_MMC_CONTROLLERS];
DECLARE_FIRST_DRIVE(int sdmmc_mmc_first_drive);
static volatile long sdmmc_mmc_last_activity;
#endif

#if !defined(BOOTLOADER) || (CONFIG_LED == LED_REAL)
static bool sdmmc_host_any_active(void)
{
#if CONFIG_STORAGE_HAS(SD)
    for (size_t i = 0; i < ARRAYLEN(sdmmc_sd_hosts); ++i)
        if (sdmmc_sd_hosts[i] && sdmmc_sd_hosts[i]->led_active)
            return true;
#endif

#if CONFIG_STORAGE_HAS(MMC)
    for (size_t i = 0; i < ARRAYLEN(sdmmc_mmc_hosts); ++i)
        if (sdmmc_mmc_hosts[i] && sdmmc_mmc_hosts[i]->led_active)
            return true;
#endif

    return false;
}

static void sdmmc_host_set_led(struct sdmmc_host *host, bool on)
{
    host->led_active = on;
    led(sdmmc_host_any_active());
}
#else /*BOOTLOADER && LED_VIRTUAL */
static void sdmmc_host_set_led(struct sdmmc_host *host, bool on)
{ /* DUMMY */
    (void)host;
    (void)on;
} /* DUMMY */
#endif /*BOOTLOADER && VIRTUAL_LED */



#ifdef HAVE_HOTSWAP
static int sdmmc_host_get_logical_drive(struct sdmmc_host *host)
{
    switch (host->config.type)
    {
#if CONFIG_STORAGE_HAS(SD)
    case STORAGE_SD_BIT:
        return sdmmc_sd_first_drive + host->drive;
#endif

#if CONFIG_STORAGE_HAS(MMC)
    case STORAGE_MMC_BIT:
        return sdmmc_mmc_first_drive + host->drive;
#endif

    default:
        return 0;
    }
}
#endif

void sdmmc_host_init(struct sdmmc_host *host,
                     const struct sdmmc_host_config *config,
                     const struct sdmmc_controller_ops *ops,
                     void *controller)
{
    struct sdmmc_host **array = NULL;
    size_t array_size = 0;

    switch (config->type)
    {
#if CONFIG_STORAGE_HAS(SD)
    case STORAGE_SD_BIT:
        array = sdmmc_sd_hosts;
        array_size = ARRAYLEN(sdmmc_sd_hosts);
        break;
#endif

#if CONFIG_STORAGE_HAS(MMC)
    case STORAGE_MMC_BIT:
        array = sdmmc_mmc_hosts;
        array_size = ARRAYLEN(sdmmc_mmc_hosts);
        break;
#endif

    default:
        panicf("%s: bad type", __func__);
        return;
    }

    if (!ops->submit_command || !ops->set_bus_clock)
    {
        panicf("%s: missing ops", __func__);
        return;
    }

    for (size_t i = 0; i < array_size; ++i)
    {
        if (array[i] == NULL)
        {
            memset(host, 0, sizeof(*host));

            host->config = *config;
            host->drive = i;
            host->ops = ops;
            host->controller = controller;
#ifdef HAVE_HOTSWAP
            host->present = !config->is_removable;
#endif
            host->enabled = true;
#ifdef SDMMC_HOST_WINDOW
            host->window_count = SDMMC_HOST_WINDOW_END;
#endif
            mutex_init(&host->lock);

            array[i] = host;
            return;
        }
    }

    panicf("%s: too many controllers", __func__);
}

#ifdef HAVE_HOTSWAP
void sdmmc_host_init_medium_present(struct sdmmc_host *host, bool present)
{
    if (!host->config.is_removable)
        panicf("%s called for non-removable drive", __func__);

    host->present = present;
}

void sdmmc_host_set_medium_present(struct sdmmc_host *host, bool present)
{
    long event = present ? Q_STORAGE_MEDIUM_INSERTED : Q_STORAGE_MEDIUM_REMOVED;

    if (!host->config.is_removable)
        panicf("%s called for non-removable drive", __func__);

    storage_post_event(event, sdmmc_host_get_logical_drive(host));
}
#endif

#ifdef CONFIG_STORAGE_MULTI
static int sdmmc_host_count_drives(struct sdmmc_host **array,
                                   size_t array_size)
{
    size_t num_drives = 0;
    for (; num_drives < array_size; ++num_drives)
    {
        if (array[num_drives] == NULL)
            break;
    }

    return num_drives;
}
#endif

/*
 * Changes the bus power state if the target supports it.
 */
static void sdmmc_host_set_power_enabled(struct sdmmc_host *host, bool enabled)
{
    if (host->powered != enabled)
    {
        if (host->ops->set_power_enabled)
            host->ops->set_power_enabled(host->controller, enabled);

        host->powered = enabled;
    }
}

/*
 * Resets the bus by powering it down and clearing all device-related
 * state. The bus must be powered back on manually before trying to
 * reinitialize the SD/MMC device.
 */
static void sdmmc_host_bus_reset(struct sdmmc_host *host)
{
    sdmmc_host_set_power_enabled(host, false);

    host->need_reset = false;
    host->initialized = false;
    host->is_hcs_card = false;
    host->use_cmd23 = false;
    host->quirk_rdwrsingleblock_delay = false;
    memset(&host->cardinfo, 0, sizeof(host->cardinfo));
}

/*
 * Call to enable/disable the host controller. If disabled then the
 * controller and device are powered off and no access to the storage
 * device is allowed.
 */
static void sdmmc_host_set_enabled(struct sdmmc_host *host, bool enabled)
{
    mutex_lock(&host->lock);

    if (enabled != host->enabled)
    {
        if (host->enabled)
            sdmmc_host_bus_reset(host);

        host->enabled = enabled;
    }

    mutex_unlock(&host->lock);
}

#ifdef HAVE_HOTSWAP
static void sdmmc_host_hotswap_event(struct sdmmc_host *host, bool is_present)
{
    /* Ignore spurious events */
    if (host->present == is_present)
        return;

    /* Update medium presence flag so I/O threads see removals */
    host->present = is_present;

    /* Handle sudden medium removal */
    if (!is_present)
    {
        if (host->ops->abort_command)
            host->ops->abort_command(host->controller);

        mutex_lock(&host->lock);
        sdmmc_host_bus_reset(host);
        mutex_unlock(&host->lock);
    }

    /* Broadcast hotswap event to the system */
    queue_broadcast(is_present ? SYS_HOTSWAP_INSERTED : SYS_HOTSWAP_EXTRACTED,
                    sdmmc_host_get_logical_drive(host));
}
#endif

static bool sdmmc_host_medium_present(struct sdmmc_host *host)
{
#ifdef HAVE_HOTSWAP
    return host->present;
#else
    (void)host;
    return true;
#endif
}

#if defined(SDMMC_HOST_CMD23) || defined(SDMMC_HOST_HIGH_SPEED) || \
    CONFIG_STORAGE_HAS(MMC)
static void *sdmmc_host_get_dc_buffer(struct sdmmc_host *host)
{
    /*
     * The disk cache should have a free buffer before the disk
     * is mounted. We use the buffer during card initialization
     * and release it before doing I/O so the allocation should
     * always succeed.
     */
    if (!host->dc_buffer)
    {
        host->dc_buffer = dc_get_buffer();
        if (!host->dc_buffer)
            panicf("%s: OOM", __func__);
    }

    return host->dc_buffer;
}
#endif

static void sdmmc_host_release_dc_buffer(struct sdmmc_host *host)
{
    if (host->dc_buffer)
    {
        dc_release_buffer(host->dc_buffer);
        host->dc_buffer = NULL;
    }
}

/*
 * Submit one command to the host controller.
 */
static int sdmmc_host_submit_cmd(struct sdmmc_host *host,
                                 const struct sdmmc_host_command *cmd,
                                 struct sdmmc_host_response *resp)
{
    /*
     * TODO: generic SD/MMC error detection & recovery, examples:
     *
     * - timeout to abort the command if controller is hung
     * - automatic retrying of commands if CRC error occurs
     */

    return host->ops->submit_command(host->controller, cmd, resp);
}

/*
 * Submit one command and check the card status in its R1 response.
 *
 * A card reports a rejected command in R1 rather than by failing the
 * transfer: it answers normally, the controller sees nothing wrong, and
 * the data is silently not committed. Only use this for commands whose
 * response is R1 or R1b; R3, R6 and R7 carry unrelated bits in the same
 * positions.
 *
 * Error bits set in ignore_mask are not treated as failures.
 */
static int sdmmc_host_submit_cmd_r1(struct sdmmc_host *host,
                                    const struct sdmmc_host_command *cmd,
                                    uint32_t ignore_mask)
{
    struct sdmmc_host_response resp;

    int rc = sdmmc_host_submit_cmd(host, cmd, &resp);
    if (rc)
        return rc;

    if (resp.data[0] & SD_R1_CARD_ERROR & ~ignore_mask)
    {
        logf("%s: cmd%d card status %08lx", __func__, (int)cmd->command,
             (unsigned long)resp.data[0]);
        return SDMMC_STATUS_ERROR;
    }

    return SDMMC_STATUS_OK;
}

/*
 * Execute an SD APP_CMD
 */
static int sdmmc_host_submit_app_cmd(struct sdmmc_host *host,
                                     const struct sdmmc_host_command *cmd,
                                     struct sdmmc_host_response *resp)
{
    struct sdmmc_host_response aresp;
    struct sdmmc_host_command acmd = {
        .command  = SD_APP_CMD,
        .argument = host->cardinfo.rca,
        .flags    = SDMMC_RESP_SHORT,
    };

    int rc = sdmmc_host_submit_cmd(host, &acmd, &aresp);
    if (rc)
    {
        logf("%s: cmd55 err %d", __func__, rc);
        return rc;
    }

    /* Check that card accepted the APP_CMD */
    if ((aresp.data[0] & SD_R1_APP_CMD) == 0)
    {
        logf("%s: cmd55 not acked", __func__);
        return SDMMC_STATUS_ERROR;
    }

    return sdmmc_host_submit_cmd(host, cmd, resp);
}

static int sdmmc_host_cmd_go_idle_state(struct sdmmc_host *host)
{
    struct sdmmc_host_command cmd = {
        .command = SD_GO_IDLE_STATE,
        .flags   = SDMMC_RESP_NONE,
    };

    return sdmmc_host_submit_cmd(host, &cmd, NULL);
}

static int sdmmc_host_cmd_send_if_cond(struct sdmmc_host *host)
{
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd = {
        .command  = SD_SEND_IF_COND,
        .argument = 0x1aa,
        .flags    = SDMMC_RESP_SHORT,
    };

    int rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
    switch (rc)
    {
    case SDMMC_STATUS_OK:
        /* Valid response means it's an HCS card */
        if ((resp.data[0] & 0xff) == 0xaa)
        {
            host->is_hcs_card = true;
            break;
        }
        // fallthrough

    case SDMMC_STATUS_TIMEOUT:
        host->is_hcs_card = false;
        return SDMMC_STATUS_OK;

    default:
        return rc;
    }
    return 0;
}

static int sdmmc_host_cmd_send_app_op_cond(struct sdmmc_host *host)
{
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd = {
        .command = SD_APP_OP_COND,
        .flags   = SDMMC_RESP_SHORT | SDMMC_RESP_NOCRC,
    };

    /* Add operating voltages */
    cmd.argument |= host->config.bus_voltages;
    cmd.argument &= (0x1FFu << 15);

    /* Set HCS bit for SDHC/SDXC */
    if (host->is_hcs_card)
        cmd.argument |= SD_OCR_CARD_CAPACITY_STATUS;

    /*
     * Maximum wait time to initialize is 1 second according
     * to the SD specs; some hosts need longer.
     */
    int timeout = host->config.acmd41_timeout ? host->config.acmd41_timeout : HZ;
    for (; timeout > 0; timeout--)
    {
        int rc = sdmmc_host_submit_app_cmd(host, &cmd, &resp);
        if (rc)
            return rc;

        /* Exit when card says it's initialized */
        if (resp.data[0] & (1u << 31))
        {
            host->cardinfo.ocr = resp.data[0];
            break;
        }

        /* Card not initialized yet, wait & try again */
        sleep(1);
    }

    if (timeout == 0)
        return SDMMC_STATUS_TIMEOUT;

    return SDMMC_STATUS_OK;
}

static int sdmmc_host_cmd_all_send_cid(struct sdmmc_host *host)
{
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd = {
        .command = SD_ALL_SEND_CID,
        .flags   = SDMMC_RESP_LONG,
    };

    int rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
    if (rc)
        return rc;

    for (int i = 0; i < 4; ++i)
        host->cardinfo.cid[i] = resp.data[i];

    return rc;
}

static int sdmmc_host_cmd_send_rca(struct sdmmc_host *host)
{
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd = {
        .command = SD_SEND_RELATIVE_ADDR,
        .flags   = SDMMC_RESP_SHORT,
    };

    int rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
    if (rc)
        return rc;

    host->cardinfo.rca = resp.data[0] & (0xFFFFu << 16);
    return rc;
}

static int sdmmc_host_cmd_send_csd(struct sdmmc_host *host)
{
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd = {
        .command  = SD_SEND_CSD,
        .argument = host->cardinfo.rca,
        .flags    = SDMMC_RESP_LONG,
    };

    int rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
    if (rc)
        return rc;

    for (int i = 0; i < 4; ++i)
        host->cardinfo.csd[i] = resp.data[i];

    sd_parse_csd(&host->cardinfo);
    return rc;
}

#ifdef SDMMC_HOST_CMD23
static int sdmmc_host_cmd_send_scr(struct sdmmc_host *host)
{
    struct sdmmc_host_command cmd = {
        .command   = SD_SEND_SCR,
        .buffer    = sdmmc_host_get_dc_buffer(host),
        .flags     = SDMMC_RESP_SHORT | SDMMC_DATA_READ,
        .nr_blocks = 1,
        .block_len = 8,
    };

    int rc = sdmmc_host_submit_app_cmd(host, &cmd, NULL);
    if (rc)
        return rc;

    /*
     * Card sends the most significant byte first so
     * convert the data to native endian.
     */
    host->cardinfo.scr[0] = load_be32_aligned(cmd.buffer + 4);
    host->cardinfo.scr[1] = load_be32_aligned(cmd.buffer + 0);

    /* Use CMD23 (SET_BLOCK_COUNT) if card reports support */
    if (host->cardinfo.scr[1] & 0x2)
        host->use_cmd23 = true;

    return rc;
}
#endif

static int sdmmc_host_cmd_select_card(struct sdmmc_host *host)
{
    struct sdmmc_host_command cmd = {
        .command  = SD_SELECT_CARD,
        .argument = host->cardinfo.rca,
        .flags    = SDMMC_RESP_SHORT | SDMMC_RESP_BUSY,
    };

    return sdmmc_host_submit_cmd(host, &cmd, NULL);
}

static int sdmmc_host_cmd_deselect_card(struct sdmmc_host *host)
{
    struct sdmmc_host_command cmd = {
        .command  = SD_SELECT_CARD,
        .argument = 0,
        .flags    = SDMMC_RESP_NONE,
    };

    return sdmmc_host_submit_cmd(host, &cmd, NULL);
}

#if defined(SDMMC_HOST_SHARED_BUS) || defined(SDMMC_HOST_POLL_BUSY)
/*
 * Wait until the card is in the transfer state, for hosts which can not
 * see the card's busy signal (SDMMC_HOST_POLL_BUSY) and after selecting
 * a card again: a card goes on programming the blocks of a write after
 * the transfer, also when deselected, and rejects data commands until
 * it is done.
 */
static int sdmmc_host_wait_for_tran(struct sdmmc_host *host)
{
    long timeout = current_tick + HZ;
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd = {
        .command  = SD_SEND_STATUS,
        .argument = host->cardinfo.rca,
        .flags    = SDMMC_RESP_SHORT,
    };

    for (;;)
    {
        int rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
        if (rc)
            return rc;

        if (SD_R1_CURRENT_STATE(resp.data[0]) == SD_TRAN)
            return SDMMC_STATUS_OK;

        if (TIME_AFTER(current_tick, timeout))
            return SDMMC_STATUS_TIMEOUT;

        sleep(1);
    }
}
#endif

#ifdef SDMMC_HOST_SHARED_BUS
/*
 * Select the card again for a transfer. Some cards do not take the
 * first select after a deselect; the second one usually works.
 */
static int sdmmc_host_reselect_card(struct sdmmc_host *host)
{
    int rc = SDMMC_STATUS_ERROR;

    for (int tries = 0; tries < 5 && rc; tries++)
        rc = sdmmc_host_cmd_select_card(host);

    if (rc)
        return rc;

    return sdmmc_host_wait_for_tran(host);
}
#endif

static int sdmmc_host_cmd_clr_card_detect(struct sdmmc_host *host)
{
    struct sdmmc_host_command cmd = {
        .command  = SD_SET_CLR_CARD_DETECT,
        .argument = 0,
        .flags    = SDMMC_RESP_SHORT,
    };

    return sdmmc_host_submit_app_cmd(host, &cmd, NULL);
}

#ifdef SDMMC_HOST_WIDE_BUS
static int sdmmc_host_cmd_set_bus_width(struct sdmmc_host *host,
                                        uint32_t bus_width)
{
    struct sdmmc_host_command cmd = {
        .command = SD_SET_BUS_WIDTH,
        .flags   = SDMMC_RESP_SHORT,
    };

    if (bus_width == SDMMC_BUS_WIDTH_1BIT)
        cmd.argument = 0;
    else if (bus_width == SDMMC_BUS_WIDTH_4BIT)
        cmd.argument = 2;
    else
        return SDMMC_STATUS_ERROR;

    return sdmmc_host_submit_app_cmd(host, &cmd, NULL);
}
#endif

#ifdef SDMMC_HOST_HIGH_SPEED
/* sdmmc_host_cmd_switch_freq(): the card answered but did not switch */
#define SDMMC_SWITCH_REFUSED 1

static int sdmmc_host_cmd_switch_freq(struct sdmmc_host *host, bool hs)
{
    struct sdmmc_host_command cmd = {
        .command   = SD_SWITCH_FUNC,
        .buffer    = sdmmc_host_get_dc_buffer(host),
        .flags     = SDMMC_RESP_SHORT | SDMMC_DATA_READ,
        .nr_blocks = 1,
        .block_len = 64,
    };

    uint32_t function = hs ? 1 : 0;
    cmd.argument = 0x80fffff0 | function;

    int rc = sdmmc_host_submit_cmd(host, &cmd, NULL);
    if (rc)
        return rc;

    /*
     * The card answers with the function it switched group 1 (access
     * mode) to, in bits 379:376 of the status, or 0xF if it could not.
     * A card without high speed may otherwise answer the command
     * normally and stay at default speed.
     */
    const uint8_t *status = cmd.buffer;
    if ((status[16] & 0xf) != function)
    {
        logf("%s: card stayed at %d", __func__, status[16] & 0xf);
        return SDMMC_SWITCH_REFUSED;
    }

    return SDMMC_STATUS_OK;
}
#endif

static int sdmmc_host_cmd_set_block_len(struct sdmmc_host *host, int len)
{
    struct sdmmc_host_command cmd = {
        .command   = SD_SET_BLOCKLEN,
        .argument  = len,
        .flags     = SDMMC_RESP_SHORT,
    };

    return sdmmc_host_submit_cmd_r1(host, &cmd, 0);
}

#ifdef SDMMC_HOST_CMD23
static int sdmmc_host_cmd_set_block_count(struct sdmmc_host *host, int count)
{
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd = {
        .command   = SD_SET_BLOCK_COUNT,
        .argument  = count,
        .flags     = SDMMC_RESP_SHORT,
    };

    int rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
    if (rc)
        return rc;

    if (resp.data[0] & SD_R1_ILLEGAL_COMMAND)
    {
        logf("sdmmc: card claimed support for CMD23 but rejected it");
        host->use_cmd23 = false;
    }

    return rc;
}
#endif

static int sdmmc_host_cmd_send_status(struct sdmmc_host *host)
{
    struct sdmmc_host_command cmd = {
        .command   = SD_SEND_STATUS,
        .argument  = host->cardinfo.rca,
        .flags     = SDMMC_RESP_SHORT,
    };

    return sdmmc_host_submit_cmd_r1(host, &cmd, 0);
}

static void sdmmc_host_set_controller_bus_width(struct sdmmc_host *host, uint32_t width)
{
    if (host->ops->set_bus_width)
        host->ops->set_bus_width(host->controller, width);
}

static void sdmmc_host_set_controller_bus_clock(struct sdmmc_host *host, uint32_t freq)
{
    host->ops->set_bus_clock(host->controller, freq);
}

#if CONFIG_STORAGE_HAS(MMC)
/* EXT_CSD bytes */
#define EXT_CSD_BUS_WIDTH   183
#define EXT_CSD_HS_TIMING   185
#define EXT_CSD_SEC_COUNT   212

/* CMD6 SWITCH, write byte access */
#define MMC_SWITCH_ARG(index, value) \
    ((3u << 24) | ((uint32_t)(index) << 16) | ((uint32_t)(value) << 8))

/* the R1 SWITCH_ERROR bit */
#define MMC_R1_SWITCH_ERROR (1u << 7)

static int sdmmc_host_mmc_switch(struct sdmmc_host *host, int index, int value)
{
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd = {
        .command  = MMC_SWITCH,
        .argument = MMC_SWITCH_ARG(index, value),
        .flags    = SDMMC_RESP_SHORT | SDMMC_RESP_BUSY,
    };

    int rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
    if (rc)
        return rc;

    /* the result of the switch shows in the status after it */
    cmd.command  = MMC_SEND_STATUS;
    cmd.argument = host->cardinfo.rca;
    cmd.flags    = SDMMC_RESP_SHORT;
    rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
    if (rc)
        return rc;

    if (resp.data[0] & (MMC_R1_SWITCH_ERROR | SD_R1_CARD_ERROR))
        return SDMMC_STATUS_ERROR;

    return SDMMC_STATUS_OK;
}

/*
 * eMMC initialization, after CMD0: sector addressing (CMD1), the RCA
 * chosen by the host, the widest bus and high speed by CMD6 SWITCH, the
 * capacity from EXT_CSD. eMMC takes CMD23.
 */
static int sdmmc_host_mmc_device_init(struct sdmmc_host *host)
{
    struct sdmmc_host_response resp;
    struct sdmmc_host_command cmd;
    int rc;

    /* CMD1 until the card is powered up, asking for sector addressing */
    memset(&cmd, 0, sizeof(cmd));
    cmd.command  = MMC_SEND_OP_COND;
    cmd.argument = (host->config.bus_voltages & (0x1FFu << 15)) |
                   SD_OCR_CARD_CAPACITY_STATUS;
    cmd.flags    = SDMMC_RESP_SHORT | SDMMC_RESP_NOCRC;

    int timeout = host->config.acmd41_timeout ? host->config.acmd41_timeout : HZ;
    for (;;)
    {
        rc = sdmmc_host_submit_cmd(host, &cmd, &resp);
        if (!rc && (resp.data[0] & (1u << 31)))
            break;
        if (timeout-- <= 0)
            return rc ? rc : SDMMC_STATUS_TIMEOUT;
        sleep(1);
    }

    host->cardinfo.ocr = resp.data[0];
    /* sector or byte addressing, as SDHC and SDSC cards */
    host->is_hcs_card = (resp.data[0] & SD_OCR_CARD_CAPACITY_STATUS) != 0;

    rc = sdmmc_host_cmd_all_send_cid(host);
    if (rc)
        return rc;

    /* the host gives eMMC its address: the drive number, from 1 */
    host->cardinfo.rca = (host->drive + 1) << 16;
    memset(&cmd, 0, sizeof(cmd));
    cmd.command  = MMC_SET_RELATIVE_ADDR;
    cmd.argument = host->cardinfo.rca;
    cmd.flags    = SDMMC_RESP_SHORT;
    rc = sdmmc_host_submit_cmd(host, &cmd, NULL);
    if (rc)
        return rc;

    /* the CSD for the debug screen and the timings; the size comes from
     * EXT_CSD */
    rc = sdmmc_host_cmd_send_csd(host);
    if (rc)
        return rc;

    rc = sdmmc_host_cmd_select_card(host);
#ifdef SDMMC_HOST_POLL_BUSY
    if (!rc)
        rc = sdmmc_host_wait_for_tran(host);
#endif
    if (rc)
        return rc;

#ifdef SDMMC_HOST_WIDE_BUS
    if (host->config.bus_widths & SDMMC_BUS_WIDTH_8BIT)
    {
        rc = sdmmc_host_mmc_switch(host, EXT_CSD_BUS_WIDTH, 2);
        if (rc)
            return rc;
        sdmmc_host_set_controller_bus_width(host, SDMMC_BUS_WIDTH_8BIT);
    }
    else if (host->config.bus_widths & SDMMC_BUS_WIDTH_4BIT)
    {
        rc = sdmmc_host_mmc_switch(host, EXT_CSD_BUS_WIDTH, 1);
        if (rc)
            return rc;
        sdmmc_host_set_controller_bus_width(host, SDMMC_BUS_WIDTH_4BIT);
    }
#endif

    /* a device which refuses high speed stays at default speed */
    if (host->config.bus_clock_hs &&
        sdmmc_host_mmc_switch(host, EXT_CSD_HS_TIMING, 1) == SDMMC_STATUS_OK)
        sdmmc_host_set_controller_bus_clock(host, host->config.bus_clock_hs);
    else
        sdmmc_host_set_controller_bus_clock(host, host->config.bus_clock_max);

    /* EXT_CSD: the sector count of devices over 2GB */
    memset(&cmd, 0, sizeof(cmd));
    cmd.command   = MMC_SEND_EXT_CSD;
    cmd.buffer    = sdmmc_host_get_dc_buffer(host);
    cmd.flags     = SDMMC_RESP_SHORT | SDMMC_DATA_READ;
    cmd.nr_blocks = 1;
    cmd.block_len = SD_BLOCK_SIZE;
    rc = sdmmc_host_submit_cmd_r1(host, &cmd, 0);
    if (rc)
        return rc;

    const uint8_t *ext_csd = cmd.buffer;
    uint32_t sec_count = ext_csd[EXT_CSD_SEC_COUNT] |
                         (ext_csd[EXT_CSD_SEC_COUNT + 1] << 8) |
                         (ext_csd[EXT_CSD_SEC_COUNT + 2] << 16) |
                         ((uint32_t)ext_csd[EXT_CSD_SEC_COUNT + 3] << 24);
    if (host->is_hcs_card && sec_count)
        host->cardinfo.numblocks = sec_count;

    /* the transfers' addressing: sector addressing as SDHC */
    host->cardinfo.sd2plus = host->is_hcs_card;
    host->use_cmd23 = true;

    if (deselect_idle(host))
        return sdmmc_host_cmd_deselect_card(host);

    return SDMMC_STATUS_OK;
}
#endif /* CONFIG_STORAGE_HAS(MMC) */

#ifdef SDMMC_HOST_WINDOW
/* Clamp the window to the card */
static void sdmmc_host_clamp_window(struct sdmmc_host *host)
{
    sector_t numblocks = host->cardinfo.numblocks;

    host->window_start = MIN(host->window_start, numblocks);
    host->window_count = MIN(host->window_count,
                             numblocks - host->window_start);
}
#endif

/* Sectors in the drive: the window of the card, or all of it */
static sector_t sdmmc_host_num_sectors(struct sdmmc_host *host)
{
#ifdef SDMMC_HOST_WINDOW
    return host->window_count;
#else
    return host->cardinfo.numblocks;
#endif
}

/*
 * SD card initialization, after CMD0: identification, then the widest
 * bus and the fastest clock both card and controller support.
 */
static int sdmmc_host_sd_device_init(struct sdmmc_host *host)
{
    int rc;

    rc = sdmmc_host_cmd_send_if_cond(host);
    if (rc)
    {
        logf("sdmmc_host_cmd_send_if_cond: %d", rc);
        return rc;
    }

    rc = sdmmc_host_cmd_send_app_op_cond(host);
    if (rc)
    {
        logf("sdmmc_host_cmd_send_app_op_cond: %d", rc);
        return rc;
    }

    rc = sdmmc_host_cmd_all_send_cid(host);
    if (rc)
    {
        logf("sdmmc_host_cmd_all_send_cid: %d", rc);
        return rc;
    }

    rc = sdmmc_host_cmd_send_rca(host);
    if (rc)
    {
        logf("sdmmc_host_cmd_send_rca: %d", rc);
        return rc;
    }

    rc = sdmmc_host_cmd_send_csd(host);
    if (rc)
    {
        logf("sdmmc_host_cmd_send_csd: %d", rc);
        return rc;
    }

    rc = sdmmc_host_cmd_select_card(host);
#ifdef SDMMC_HOST_POLL_BUSY
    if (!rc)
        rc = sdmmc_host_wait_for_tran(host);
#endif
    if (rc)
    {
        logf("sdmmc_host_cmd_select_card: %d", rc);
        return rc;
    }

    rc = sdmmc_host_cmd_clr_card_detect(host);
    if (rc)
    {
        logf("sdmmc_host_cmd_select_card: %d", rc);
        return rc;
    }

    /*
     * All SD cards must support 1-bit and 4-bit bus widths,
     * so we only need to check the controller capabilities.
     */
#ifdef SDMMC_HOST_WIDE_BUS
    if (host->config.bus_widths & SDMMC_BUS_WIDTH_4BIT)
    {
        rc = sdmmc_host_cmd_set_bus_width(host, SDMMC_BUS_WIDTH_4BIT);
        if (rc)
        {
            logf("sdmmc_host_cmd_set_bus_width: %d", rc);
            return rc;
        }

        sdmmc_host_set_controller_bus_width(host, SDMMC_BUS_WIDTH_4BIT);
    }
#endif

    /*
     * Switch to the highest clock supported by both card and
     * controller. Default speed must always be supported.
     */
#ifdef SDMMC_HOST_HIGH_SPEED
    if (host->cardinfo.sd2plus && host->config.bus_clock_hs)
    {
        rc = sdmmc_host_cmd_switch_freq(host, true);
        if (rc == SDMMC_SWITCH_REFUSED)
        {
            /* no high speed: stay at default speed */
            rc = SDMMC_STATUS_OK;
            sdmmc_host_set_controller_bus_clock(host, host->config.bus_clock_max);
        }
        else if (rc)
        {
            logf("sdmmc_host_cmd_switch_freq: %d", rc);
            return rc;
        }
        else
        {
            sdmmc_host_set_controller_bus_clock(host, host->config.bus_clock_hs);
        }
    }
    else
#endif
    {
        sdmmc_host_set_controller_bus_clock(host, host->config.bus_clock_max);
    }

#ifdef SDMMC_HOST_CMD23
    /*
     * The SCR only tells whether the card takes CMD23. A host which can
     * not read an 8-byte block goes on without it, with CMD12.
     */
    rc = sdmmc_host_cmd_send_scr(host);
    if (rc)
    {
        logf("sdmmc_host_cmd_send_scr: %d", rc);
        host->use_cmd23 = false;
        rc = SDMMC_STATUS_OK;
    }
#endif

    if (deselect_idle(host))
    {
        rc = sdmmc_host_cmd_deselect_card(host);
        if (rc)
        {
            logf("sdmmc_host_cmd_deselect_card: %d", rc);
            return rc;
        }
    }

    return SDMMC_STATUS_OK;
}

/*
 * Initialize the SD/MMC device and make it ready to access.
 * On success, sets host->initialized to true and returns 0.
 * Returns nonzero on error. If an error occurs the bus must
 * be reset before retrying.
 *
 * Preconditions:
 * - host->initialized is false
 * - device related state is reset to default
 */
static int sdmmc_host_device_init(struct sdmmc_host *host)
{
    int rc;

    /* Initialize bus, common to SD and MMC */
    sdmmc_host_set_controller_bus_width(host, SDMMC_BUS_WIDTH_1BIT);
    sdmmc_host_set_controller_bus_clock(host, SDMMC_BUS_CLOCK_IDENT);
    sdmmc_host_set_power_enabled(host, true);

    rc = sdmmc_host_cmd_go_idle_state(host);
    if (rc)
    {
        logf("sdmmc_host_cmd_go_idle_state: %d", rc);
        goto out;
    }

    if (host->config.cmd0_delay)
        sleep(host->config.cmd0_delay);

#if CONFIG_STORAGE_HAS(MMC)
    if (host->config.type == STORAGE_MMC_BIT)
        rc = sdmmc_host_mmc_device_init(host);
    else
#endif
        rc = sdmmc_host_sd_device_init(host);

out:
    if (rc)
    {
        host->need_reset = true;
    }
    else
    {
#ifdef SDMMC_HOST_WINDOW
        sdmmc_host_clamp_window(host);
#endif
        host->initialized = true;
        host->cardinfo.initialized = true;
    }

    sdmmc_host_release_dc_buffer(host);
    return rc;
}

/*
 * Stop a multiple block transfer which failed part way: the card may
 * still be in the data or receive state, waiting to send or take blocks
 * that will not come. CMD12 is rejected by a card already back in the
 * transfer state, so its result does not matter.
 */
static void sdmmc_host_stop_transfer(struct sdmmc_host *host)
{
    struct sdmmc_host_command cmd = {
        .command = SD_STOP_TRANSMISSION,
        .flags   = SDMMC_RESP_SHORT | SDMMC_RESP_BUSY,
    };

    sdmmc_host_submit_cmd(host, &cmd, NULL);
}

#if SDMMC_HOST_RETRIES > 0
/*
 * Start the card over after a failed transfer, keeping what was learnt
 * about it. Returns nonzero if the card does not come back.
 */
static int sdmmc_host_reinit(struct sdmmc_host *host)
{
    bool quirk = host->quirk_rdwrsingleblock_delay;

    sdmmc_host_bus_reset(host);
    int rc = sdmmc_host_device_init(host);
    host->quirk_rdwrsingleblock_delay = quirk;
    return rc;
}
#endif

static int sdmmc_host_transfer(struct sdmmc_host *host,
                               sector_t start, int count, void *buf,
                               uint32_t data_dir)
{
    int rc = -1;

    mutex_lock(&host->lock);
    sdmmc_host_set_led(host, true);

    if (!host->enabled)
        goto out;

    if (!sdmmc_host_medium_present(host))
        goto out;

    if (host->need_reset)
    {
        /* Automatically clears need_reset flag */
        sdmmc_host_bus_reset(host);
    }

    if (!host->initialized)
    {
        sdmmc_host_claim_bus(host);
        rc = sdmmc_host_device_init(host);
        sdmmc_host_release_bus(host);
        if (rc)
            goto out;
    }

    if (count < 1)
        goto out;
    if (start + count > sdmmc_host_num_sectors(host))
        goto out;

#ifdef SDMMC_HOST_WINDOW
    start += host->window_start;
#endif

#if SDMMC_HOST_RETRIES > 0
    int retries = 0;
#endif
    int max_nr_blocks = MAX(host->config.max_nr_blocks, 1);
    while (count > 0)
    {
        int xfer_count = count;
        if (xfer_count > max_nr_blocks)
            xfer_count = max_nr_blocks;

        sdmmc_host_claim_bus(host);

#ifdef SDMMC_HOST_SHARED_BUS
        if (deselect_idle(host))
        {
            rc = sdmmc_host_reselect_card(host);
            if (rc)
                goto fail;
        }
#endif

        /* Set block length for non-HCS cards */
        if (!host->is_hcs_card)
        {
            rc = sdmmc_host_cmd_set_block_len(host, SD_BLOCK_SIZE);
            if (rc)
                goto fail;
        }

        struct sdmmc_host_command cmd = {
            .buffer = buf,
            .nr_blocks = xfer_count,
            .block_len = SD_BLOCK_SIZE,
            .flags = SDMMC_RESP_SHORT | data_dir,
        };

        if (xfer_count > 1)
        {
            if (data_dir == SDMMC_DATA_WRITE)
                cmd.command = SD_WRITE_MULTIPLE_BLOCK;
            else
                cmd.command = SD_READ_MULTIPLE_BLOCK;

            /*
             * Note: if the card rejects the command the return code
             * will be successful, but use_cmd23 is set to false, and
             * CMD12 will be used to terminate the read/write instead.
             */
#ifdef SDMMC_HOST_CMD23
            if (host->use_cmd23)
            {
                rc = sdmmc_host_cmd_set_block_count(host, xfer_count);
                if (rc)
                    goto fail;
            }
#endif
        }
        else
        {
            if (data_dir == SDMMC_DATA_WRITE)
                cmd.command = SD_WRITE_BLOCK;
            else
                cmd.command = SD_READ_SINGLE_BLOCK;

            if (host->quirk_rdwrsingleblock_delay)
                udelay(50);
        }

        if (host->cardinfo.sd2plus)
            cmd.argument = start;
        else
            cmd.argument = start * SD_BLOCK_SIZE;

        rc = sdmmc_host_submit_cmd_r1(host, &cmd, 0);

        if (rc == SDMMC_STATUS_TIMEOUT &&
            !host->quirk_rdwrsingleblock_delay &&
            (cmd.command == SD_WRITE_BLOCK ||
             cmd.command == SD_READ_SINGLE_BLOCK))
        {
            logf("sdmmc_host: enabling quirk_rdwrsingleblock_delay");

            sdmmc_host_bus_reset(host);
            rc = sdmmc_host_device_init(host);
            sdmmc_host_release_bus(host);
            if (rc)
                goto out;

            host->quirk_rdwrsingleblock_delay = true;
            continue;
        }

        if (rc)
        {
            /* the data phase may have stopped part way */
            if (xfer_count > 1)
                sdmmc_host_stop_transfer(host);
            goto fail;
        }

        /*
         * The R1 above was returned before the data moved, so it cannot
         * report anything which went wrong during the transfer. Whatever
         * ends the transfer has to be checked too, and a CMD23 transfer
         * ends without a command. A single block write ends without one
         * as well; its programming errors show in the next status.
         */
        if (xfer_count > 1 || data_dir == SDMMC_DATA_WRITE)
        {
            if (xfer_count == 1 || uses_cmd23(host))
            {
                rc = sdmmc_host_cmd_send_status(host);
            }
            else
            {
                /*
                 * NOTE: some controllers can send CMD12 automatically
                 *       after the end of a transfer, eg. X1000; it might
                 *       be worth supporting that via a feature flag.
                 */
                uint32_t ignore = 0;

                /*
                 * A CMD12-terminated read runs until it is stopped, so
                 * one ending on the last block of the card will have
                 * tried to read past the end and set OUT_OF_RANGE. The
                 * SD spec (4.3.3, "Block Read") requires it to be
                 * ignored.
                 */
                if (data_dir == SDMMC_DATA_READ &&
                    start + xfer_count == host->cardinfo.numblocks)
                    ignore = SD_R1_OUT_OF_RANGE;

                memset(&cmd, 0, sizeof(cmd));
                cmd.command = SD_STOP_TRANSMISSION;
                cmd.flags = SDMMC_RESP_SHORT | SDMMC_RESP_BUSY;

                rc = sdmmc_host_submit_cmd_r1(host, &cmd, ignore);
            }

            if (rc)
                goto fail;
        }

#ifdef SDMMC_HOST_POLL_BUSY
        /* the card may still be programming the blocks */
        if (data_dir == SDMMC_DATA_WRITE)
        {
            rc = sdmmc_host_wait_for_tran(host);
            if (rc)
                goto fail;
        }
#endif

        if (deselect_idle(host))
        {
            rc = sdmmc_host_cmd_deselect_card(host);
            if (rc)
                goto fail;
        }

        sdmmc_host_release_bus(host);

        buf += xfer_count * SD_BLOCK_SIZE;
        start += xfer_count;
        count -= xfer_count;
        continue;

    fail:
#if SDMMC_HOST_RETRIES > 0
        /* start the card over and try this chunk again */
        if (retries++ < SDMMC_HOST_RETRIES)
        {
            logf("sdmmc_host: transfer failed (%d), retrying", rc);
            int irc = sdmmc_host_reinit(host);
            sdmmc_host_release_bus(host);
            if (irc == 0)
                continue;
        }
        else
#endif
        {
            sdmmc_host_release_bus(host);
        }

        /* the card is in an unknown state: start it over on next access */
        host->need_reset = true;
        break;
    }

out:
    sdmmc_host_set_led(host, false);
    mutex_unlock(&host->lock);
    return rc;
}

#ifdef SDMMC_HOST_WINDOW
void sdmmc_host_set_window(struct sdmmc_host *host, sector_t start,
                           sector_t count)
{
    /* hiding the original firmware is for internal storage only: the
     * window is set once at boot and not worked out again for a new card */
    if (host->config.is_removable)
        panicf("%s: removable drive", __func__);

    mutex_lock(&host->lock);
    host->window_start = start;
    host->window_count = count;
    if (host->initialized)
        sdmmc_host_clamp_window(host);
    mutex_unlock(&host->lock);
}
#endif

/*
 * SD storage API
 */

#if CONFIG_STORAGE_HAS(SD)
int sd_init(void)
{
    return 0;
}

#ifdef CONFIG_STORAGE_MULTI
int sd_num_drives(int first_drive)
{
    sdmmc_sd_first_drive = first_drive;
    return sdmmc_host_count_drives(sdmmc_sd_hosts, ARRAYLEN(sdmmc_sd_hosts));
}
#endif

tCardInfo *card_get_info_target(int drive)
{
    /* FIXME: this API is racy, no way to fix without refactoring */
    return &sdmmc_sd_hosts[drive]->cardinfo;
}

#ifdef STORAGE_GET_INFO
void sd_get_info(IF_MD(int drive,) struct storage_info *info)
{
    struct sdmmc_host *host = sdmmc_sd_hosts[IF_MD_DRV(drive)];

    info->sector_size = SD_BLOCK_SIZE;
    info->num_sectors = sdmmc_host_num_sectors(host);
    info->vendor = "Rockbox";
#if CONFIG_STORAGE == STORAGE(0, SD)
    info->product = (IF_MD_DRV(drive) == 0) ? "Internal Storage"
                                            : "SD Card Slot";
#else   /* Internal storage is not SD */
    info->product = "SD Card Slot";
#endif
    info->revision = "0.00";
}
#endif

void sd_enable(bool enabled)
{
    for (size_t i = 0; i < ARRAYLEN(sdmmc_sd_hosts); ++i)
    {
        struct sdmmc_host *host = sdmmc_sd_hosts[i];

        if (host)
            sdmmc_host_set_enabled(host, enabled);
    }
}

long sd_last_disk_activity(void)
{
    return sdmmc_sd_last_activity;
}

int sd_event(long id, intptr_t data)
{
#ifdef HAVE_HOTSWAP
    if (id == Q_STORAGE_MEDIUM_INSERTED ||
        id == Q_STORAGE_MEDIUM_REMOVED)
    {
        bool present = (id == Q_STORAGE_MEDIUM_INSERTED);

        /* data is the drive number within this driver */
        sdmmc_host_hotswap_event(sdmmc_sd_hosts[IF_MD_DRV(data)], present);
        return 0;
    }
#endif

    return storage_event_default_handler(id, data,
                                         sdmmc_sd_last_activity, STORAGE_SD_BIT);
}

int sd_read_sectors(IF_MD(int drive,) sector_t start, int count, void* buf)
{
    struct sdmmc_host *host = sdmmc_sd_hosts[IF_MD_DRV(drive)];

    sdmmc_sd_last_activity = current_tick;

    return sdmmc_host_transfer(host, start, count, buf, SDMMC_DATA_READ);
}

int sd_write_sectors(IF_MD(int drive,) sector_t start, int count, const void* buf)
{
    struct sdmmc_host *host = sdmmc_sd_hosts[IF_MD_DRV(drive)];

    sdmmc_sd_last_activity = current_tick;

    return sdmmc_host_transfer(host, start, count, (void *)buf, SDMMC_DATA_WRITE);
}

#ifdef HAVE_HOTSWAP
bool sd_removable(IF_MD_NONVOID(int drive))
{
    struct sdmmc_host *host = sdmmc_sd_hosts[IF_MD_DRV(drive)];

    return host->config.is_removable;
}

bool sd_present(IF_MD_NONVOID(int drive))
{
    struct sdmmc_host *host = sdmmc_sd_hosts[IF_MD_DRV(drive)];

    return sdmmc_host_medium_present(host);
}
#endif /* HAVE_HOTSWAP */
#endif /* CONFIG_STORAGE_HAS(SD) */

/*
 * MMC storage API
 */

#if CONFIG_STORAGE_HAS(MMC)
int mmc_init(void)
{
    return 0;
}

#ifdef CONFIG_STORAGE_MULTI
int mmc_num_drives(int first_drive)
{
    sdmmc_mmc_first_drive = first_drive;
    return sdmmc_host_count_drives(sdmmc_mmc_hosts, ARRAYLEN(sdmmc_mmc_hosts));
}
#endif

tCardInfo *mmc_card_info(int drive)
{
    return &sdmmc_mmc_hosts[drive]->cardinfo;
}

void mmc_enable(bool enabled)
{
    for (size_t i = 0; i < ARRAYLEN(sdmmc_mmc_hosts); ++i)
    {
        struct sdmmc_host *host = sdmmc_mmc_hosts[i];

        if (host)
            sdmmc_host_set_enabled(host, enabled);
    }
}

long mmc_last_disk_activity(void)
{
    return sdmmc_mmc_last_activity;
}

int mmc_event(long id, intptr_t data)
{
#ifdef HAVE_HOTSWAP
    if (id == Q_STORAGE_MEDIUM_INSERTED ||
        id == Q_STORAGE_MEDIUM_REMOVED)
    {
        bool present = (id == Q_STORAGE_MEDIUM_INSERTED);

        /* data is the drive number within this driver */
        sdmmc_host_hotswap_event(sdmmc_mmc_hosts[IF_MD_DRV(data)], present);
        return 0;
    }
#endif

    return storage_event_default_handler(id, data,
                                         sdmmc_mmc_last_activity, STORAGE_MMC_BIT);
}

int mmc_read_sectors(IF_MD(int drive,) sector_t start, int count, void* buf)
{
    struct sdmmc_host *host = sdmmc_mmc_hosts[IF_MD_DRV(drive)];

    sdmmc_mmc_last_activity = current_tick;

    return sdmmc_host_transfer(host, start, count, buf, SDMMC_DATA_READ);
}

int mmc_write_sectors(IF_MD(int drive,) sector_t start, int count, const void* buf)
{
    struct sdmmc_host *host = sdmmc_mmc_hosts[IF_MD_DRV(drive)];

    sdmmc_mmc_last_activity = current_tick;

    return sdmmc_host_transfer(host, start, count, (void *)buf, SDMMC_DATA_WRITE);
}

/* nothing to spin or flush */
void mmc_spin(void) {}
void mmc_spindown(int seconds) { (void)seconds; }
void mmc_sleepnow(void) {}
bool mmc_disk_is_active(void) { return false; }
/* the USB screen's activity LED */
bool mmc_usb_active(int delayticks) { (void)delayticks; return false; }
int mmc_soft_reset(void) { return 0; }
int mmc_spinup_time(void) { return 0; }
#if (CONFIG_LED == LED_REAL)
void mmc_set_led_enabled(bool enabled) { (void)enabled; }
#endif

#ifdef STORAGE_GET_INFO
void mmc_get_info(IF_MD(int drive,) struct storage_info *info)
{
    struct sdmmc_host *host = sdmmc_mmc_hosts[IF_MD_DRV(drive)];

    info->sector_size = SD_BLOCK_SIZE;
    info->num_sectors = sdmmc_host_num_sectors(host);
    info->vendor = "Rockbox";
    info->product = "Internal Storage";
    info->revision = "0.00";
}
#endif

#ifdef HAVE_HOTSWAP
bool mmc_removable(IF_MD_NONVOID(int drive))
{
    struct sdmmc_host *host = sdmmc_mmc_hosts[IF_MD_DRV(drive)];

    return host->config.is_removable;
}

bool mmc_present(IF_MD_NONVOID(int drive))
{
    struct sdmmc_host *host = sdmmc_mmc_hosts[IF_MD_DRV(drive)];

    return sdmmc_host_medium_present(host);
}
#endif /* HAVE_HOTSWAP */
#endif /* CONFIG_STORAGE_HAS(MMC) */
