/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Based on sendfile.c from libmtp: http://libmtp.sourceforge.net
 * Modified by Maurus Cuelenaere and Nicolas Pennequin.
 *
 * Copyright (C) 2005-2007 Linus Walleij
 * Copyright (C) 2006 Chris A. Debenham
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

#define _LARGEFILE_SOURCE
#define _LARGEFILE64_SOURCE

#include <stdlib.h>
#include <string.h>
#include <libgen.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <inttypes.h>
#include "libmtp.h"

LIBMTP_mtpdevice_t *device;
/* set in main(): the connected device is a Zen Vision:M (041e:413e) */
static int is_zen_vision_m;

/*
 * Creative-vendor PTP handshake, captured verbatim from a USBPcap trace of the
 * official Creative firmware updater successfully flashing this exact device
 * (Zen Vision:M, firmware 1.41.01). Our own SendObject push of a full firmware
 * image was otherwise byte-for-byte identical to the official tool's (same
 * zero-parameter SendObject, same 0x9808 object-announce call) yet always got
 * PTP_RC_AccessDenied (0x200f) -- the official tool performs this ~40-call
 * sequence of undocumented vendor operations 0x9801 and 0x9805 first, which we
 * never did. Opcode/parameter semantics are unknown; this is a faithful
 * replay, not a reverse-engineered reimplementation. If the device rejects a
 * step here, that pins down which step actually matters -- do not skip ahead.
 */
#define CREATIVE_OP_9801 0x9801
#define CREATIVE_OP_9802 0x9802
#define CREATIVE_OP_9805 0x9805

struct creative_call {
    uint16_t code;
    int nparam;
    uint32_t param[5];
};

static const struct creative_call creative_handshake[] = {
    { CREATIVE_OP_9801, 1, { 0xb982 } },
    { CREATIVE_OP_9801, 1, { 0x3009 } },
    { CREATIVE_OP_9801, 1, { 0xb901 } },
    { CREATIVE_OP_9801, 1, { 0x3008 } },
    { CREATIVE_OP_9801, 1, { 0xb904 } },
    { CREATIVE_OP_9801, 1, { 0xba05 } },
    { CREATIVE_OP_9801, 1, { 0xba01 } },
    { CREATIVE_OP_9801, 1, { 0xba03 } },
    { CREATIVE_OP_9802, 2, { 0xdc86, 0xba03 } },
    { CREATIVE_OP_9805, 5, { 0x0, 0x0, 0xdc01, 0x0, 0x1 } },
    { CREATIVE_OP_9805, 5, { 0x0, 0x0, 0xdc07, 0x0, 0x1 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0x3009 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xb901 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0x3008 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xb904 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xba05 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xba01 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xba03 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0x3801 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0x300a } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0x300c } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xb982 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0x300b } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xb981 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xbb83 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xbe03 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0x3000 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0x3001 } },
    { CREATIVE_OP_9802, 2, { 0xdc02, 0xb802 } },
    { CREATIVE_OP_9805, 5, { 0x64, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9801, 1, { 0x3001 } },
    { CREATIVE_OP_9805, 5, { 0x70, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x68, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x6c, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x84, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x74, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x7c, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x78, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x80, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x60, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9801, 1, { 0x3000 } },
    { CREATIVE_OP_9805, 5, { 0x57, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9805, 5, { 0x5c, 0x0, 0x0, 0x2, 0x0 } },
    { CREATIVE_OP_9801, 1, { 0xb802 } },
    { CREATIVE_OP_9802, 2, { 0xdc07, 0xb802 } },
    { CREATIVE_OP_9802, 2, { 0xdc44, 0xb802 } },
};

static int do_creative_handshake(void)
{
    size_t i;
    size_t n = sizeof(creative_handshake) / sizeof(creative_handshake[0]);

    printf("Performing Creative vendor handshake (%zu calls)...\n", n);
    for (i = 0; i < n; i++)
    {
        const struct creative_call *c = &creative_handshake[i];
        int ret;

        switch (c->nparam)
        {
        case 1:
            ret = LIBMTP_Custom_Operation(device, c->code, 1, c->param[0]);
            break;
        case 2:
            ret = LIBMTP_Custom_Operation(device, c->code, 2,
                                           c->param[0], c->param[1]);
            break;
        case 5:
            ret = LIBMTP_Custom_Operation(device, c->code, 5,
                                           c->param[0], c->param[1],
                                           c->param[2], c->param[3],
                                           c->param[4]);
            break;
        default:
            fprintf(stderr, "internal error: unhandled nparam %d\n",
                    c->nparam);
            return -1;
        }

        if (ret != 0 && c->code == CREATIVE_OP_9805)
        {
            /* A property query on one of the fixed object handles of the
             * recorded session. Which objects exist depends on what is
             * stored on the player, so this can fail on a different player;
             * it only reads, so skip it and go on. */
            fprintf(stderr, "handshake call %zu (code 0x%04x, 0x%x) failed, "
                    "skipped\n", i, c->code, (unsigned)c->param[0]);
            LIBMTP_Clear_Errorstack(device);
            continue;
        }
        if (ret != 0)
        {
            fprintf(stderr, "handshake call %zu (code 0x%04x) failed\n",
                    i, c->code);
            LIBMTP_Dump_Errorstack(device);
            LIBMTP_Clear_Errorstack(device);
            return -1;
        }
    }
    printf("Handshake complete.\n");
    return 0;
}

static int progress(uint64_t const sent, uint64_t const total,
                    void const *const data)
{
    int percent = (sent * 100) / total;
#ifdef __WIN32__
    printf("Progress: %I64u of %I64u (%d%%)\r", sent, total, percent);
#else
    printf("Progress: %"PRIu64" of %"PRIu64" (%d%%)\r", sent, total, percent);
#endif
    fflush(stdout);
    return 0;
}

void usage(void)
{
    fprintf(stderr, "usage: sendfirm <local filename>\n");
}

int sendfile_function(char *from_path)
{
    printf("Sending %s\n", from_path);
    uint64_t filesize;
#ifdef __USE_LARGEFILE64
    struct stat64 sb;
#else
    struct stat sb;
#endif
    LIBMTP_file_t *genfile;
    int ret;

#ifdef __USE_LARGEFILE64
    if (stat64(from_path, &sb) == -1)
    {
#else
    if (stat(from_path, &sb) == -1)
    {
#endif
        fprintf(stderr, "%s: ", from_path);
        perror("stat");
        exit(1);
    }

#ifdef __USE_LARGEFILE64
    filesize = sb.st_size;
#else
    filesize = (uint64_t) sb.st_size;
#endif

    genfile = LIBMTP_new_file_t();
    genfile->filesize = filesize;
    genfile->filename = strdup("nk.bin");
    genfile->filetype = LIBMTP_FILETYPE_FIRMWARE;

    /*
     * Name a storage explicitly.
     *
     * LIBMTP_new_file_t() leaves storage_id and parent_id at 0. The 0.2-era
     * libmtp this tool was written against passed those zeros straight to the
     * device. libmtp 1.1.x instead treats storage_id == 0 as "pick one for me"
     * and calls get_suggested_storage_id(), which on the Zen Vision:M fails:
     *
     *   PTP Layer error 2002: get_suggested_storage_id(): could not get
     *   storage id from parent id.
     *
     * The nasty part is the timing -- that happens during the object commit,
     * *after* all 22MB have already been transferred, so it looks like a
     * transfer failure when it is really a placement failure.
     */
    if (LIBMTP_Get_Storage(device, LIBMTP_STORAGE_SORTBY_NOTSORTED) == 0 &&
        device->storage != NULL)
    {
        LIBMTP_devicestorage_t *s;
        for (s = device->storage; s != NULL; s = s->next)
            printf("storage: id=0x%08x desc=%s\n", s->id,
                   s->StorageDescription ? s->StorageDescription : "(none)");

        genfile->storage_id = device->storage->id;
        genfile->parent_id  = 0xFFFFFFFF;   /* MTP root */
        printf("using storage 0x%08x, parent = root\n", genfile->storage_id);
    }
    else
    {
        printf("warning: could not enumerate storage; "
               "sending with defaults\n");
    }

    /* The handshake is a replay of the official updater talking to a Zen
     * Vision:M; it is not known to be valid for anything else. */
    if (is_zen_vision_m && do_creative_handshake() != 0)
    {
        LIBMTP_destroy_file_t(genfile);
        return -1;
    }

    printf("Sending file...\n");

#ifdef OLDMTP
    ret = LIBMTP_Send_File_From_File(device, from_path, genfile, progress,
                                     NULL, 0);
#else
    ret = LIBMTP_Send_File_From_File(device, from_path, genfile, progress,
                                     NULL);
#endif

    printf("\n");
    if (ret != 0)
    {
        printf("Error sending file.\n");
        LIBMTP_Dump_Errorstack(device);
        LIBMTP_Clear_Errorstack(device);
    }
    else
    {
        printf("New file ID: %d\n", genfile->item_id);
    }

    LIBMTP_destroy_file_t(genfile);

    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        usage();
        return 1;
    }

    LIBMTP_Init();

    fprintf(stdout, "libmtp version: " LIBMTP_VERSION_STRING "\n\n");

    {
        LIBMTP_raw_device_t *raw = NULL;
        int nraw = 0;
        if (LIBMTP_Detect_Raw_Devices(&raw, &nraw) == LIBMTP_ERROR_NONE &&
            nraw > 0)
            is_zen_vision_m = raw[0].device_entry.vendor_id == 0x041e &&
                              raw[0].device_entry.product_id == 0x413e;
        free(raw);
    }

    device = LIBMTP_Get_First_Device();
    if (device == NULL)
    {
        printf("No devices.\n");
        return 0;
    }

    sendfile_function(argv[1]);

    LIBMTP_Release_Device(device);

    exit(0);
}
