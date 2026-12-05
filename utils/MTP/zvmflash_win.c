/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Gilad Schnurmacher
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

/* zvmflash_win: send a firmware image to a Creative Zen Vision:M from Windows,
 * through the Windows MTP driver (Windows Portable Devices), so no libusb
 * driver has to be installed. It does what sendfirm does for this player,
 * with raw MTP operations:
 *   1. GetStorageIDs, first storage.
 *   2. The Creative vendor handshake (sendfirm.c's creative_handshake[]).
 *      Failed 0x9805 queries are skipped; if the first call is refused (the
 *      player's rescue mode), the handshake is left out.
 *   3. What libmtp does for a firmware object (format 0xb802): ask which
 *      properties are settable, then SendObjectPropList with the file name
 *      "nk.bin".
 *   4. SendObject with the image.
 * The image's CIFF signature is checked first, so only an image signed for
 * the Zen Vision:M is ever sent.
 *
 * usage: zvmflash_win [--dry] <image>
 *        --dry stops before SendObjectPropList: nothing is written.
 */

#define COBJMACROS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <wchar.h>
#include <windows.h>
#include <bcrypt.h>
#include <initguid.h>     /* define the WPD GUIDs and keys here */
#include <portabledeviceapi.h>
#include <portabledevice.h>

/* from the Windows SDK's WpdMtpExtensions.h, which MinGW does not have */
#define MTP_EXT_GUID { 0x4d545058, 0x1a2e, 0x4106, \
                       { 0xa3, 0x57, 0x77, 0x1e, 0x08, 0x19, 0xfc, 0x56 } }
static const PROPERTYKEY mtp_cmd_read     = { MTP_EXT_GUID, 13 };
static const PROPERTYKEY mtp_cmd_write    = { MTP_EXT_GUID, 14 };
static const PROPERTYKEY mtp_cmd_read_data  = { MTP_EXT_GUID, 15 };
static const PROPERTYKEY mtp_cmd_write_data = { MTP_EXT_GUID, 16 };
static const PROPERTYKEY mtp_cmd_end      = { MTP_EXT_GUID, 17 };
static const PROPERTYKEY mtp_op_code      = { MTP_EXT_GUID, 1001 };
static const PROPERTYKEY mtp_op_params    = { MTP_EXT_GUID, 1002 };
static const PROPERTYKEY mtp_resp_code    = { MTP_EXT_GUID, 1003 };
static const PROPERTYKEY mtp_resp_params  = { MTP_EXT_GUID, 1004 };
static const PROPERTYKEY mtp_context      = { MTP_EXT_GUID, 1006 };
static const PROPERTYKEY mtp_total_size   = { MTP_EXT_GUID, 1007 };
static const PROPERTYKEY mtp_bytes_to_read  = { MTP_EXT_GUID, 1008 };
static const PROPERTYKEY mtp_bytes_to_write = { MTP_EXT_GUID, 1010 };
static const PROPERTYKEY mtp_data         = { MTP_EXT_GUID, 1012 };

#define MTP_OK              0x2001
#define FORMAT_FIRMWARE     0xb802
#define MAX_PARAMS          5

struct resp {
    DWORD code;
    DWORD params[MAX_PARAMS];
    unsigned int nparams;
    unsigned char *data;
    size_t len;
};

static IPortableDevice *dev;

static void die(const char *msg, HRESULT hr)
{
    if (hr != S_OK)
        fprintf(stderr, "ERROR: %s (0x%08lx)\n", msg, (unsigned long)hr);
    else
        fprintf(stderr, "ERROR: %s\n", msg);
    exit(1);
}

static unsigned long get32(const unsigned char *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned long)p[3] << 24);
}

/* CIFF: "FFIC", size, blocks, then a "LLUN" block holding the HMAC-SHA1 of
 * everything before it (see tools/creative.c). */
static bool check_ciff(const unsigned char *d, size_t len)
{
    static const char key[] = "CTL:N0MAD|PDE0.DPMP.";
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE h;
    unsigned char mac[20];
    size_t n;

    if (len < 36 || memcmp(d, "FFIC", 4))
    {
        fprintf(stderr, "not a CIFF image\n");
        return false;
    }
    n = get32(d + 4) + 8;
    if (n + 28 > len || memcmp(d + n, "LLUN", 4) || get32(d + n + 4) != 20)
    {
        fprintf(stderr, "no signature block where the CIFF size says\n");
        return false;
    }
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, NULL,
                                    BCRYPT_ALG_HANDLE_HMAC_FLAG)
        || BCryptCreateHash(alg, &h, NULL, 0, (PUCHAR)key, strlen(key), 0)
        || BCryptHashData(h, (PUCHAR)d, n, 0)
        || BCryptFinishHash(h, mac, sizeof(mac), 0))
        die("HMAC-SHA1", S_OK);
    BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (memcmp(mac, d + n + 8, 20))
    {
        fprintf(stderr, "signature does not verify "
                        "(not a Zen Vision:M image?)\n");
        return false;
    }
    return true;
}

static IPortableDeviceValues *new_values(void)
{
    IPortableDeviceValues *v;
    HRESULT hr = CoCreateInstance(&CLSID_PortableDeviceValues, NULL,
                                  CLSCTX_INPROC_SERVER,
                                  &IID_IPortableDeviceValues, (void **)&v);
    if (FAILED(hr))
        die("PortableDeviceValues", hr);
    return v;
}

static IPortableDeviceValues *cmd(const PROPERTYKEY *k)
{
    IPortableDeviceValues *v = new_values();
    IPortableDeviceValues_SetGuidValue(v,
        &WPD_PROPERTY_COMMON_COMMAND_CATEGORY, &k->fmtid);
    IPortableDeviceValues_SetUnsignedIntegerValue(v,
        &WPD_PROPERTY_COMMON_COMMAND_ID, k->pid);
    return v;
}

/* sends and releases 'in'; returns the results or NULL */
static IPortableDeviceValues *send_cmd(IPortableDeviceValues *in,
                                       const char *what)
{
    IPortableDeviceValues *out = NULL;
    HRESULT st = S_OK;
    HRESULT hr = IPortableDevice_SendCommand(dev, 0, in, &out);
    IPortableDeviceValues_Release(in);
    if (FAILED(hr))
        die(what, hr);
    IPortableDeviceValues_GetErrorValue(out, &WPD_PROPERTY_COMMON_HRESULT,
                                        &st);
    if (FAILED(st))
    {
        fprintf(stderr, "%s: driver error 0x%08lx\n", what,
                (unsigned long)st);
        IPortableDeviceValues_Release(out);
        return NULL;
    }
    return out;
}

static void set_op(IPortableDeviceValues *v, WORD op, const DWORD *p,
                   unsigned int n)
{
    IPortableDevicePropVariantCollection *c;
    unsigned int i;
    HRESULT hr = CoCreateInstance(&CLSID_PortableDevicePropVariantCollection,
                                  NULL, CLSCTX_INPROC_SERVER,
                                  &IID_IPortableDevicePropVariantCollection,
                                  (void **)&c);
    if (FAILED(hr))
        die("PortableDevicePropVariantCollection", hr);
    IPortableDeviceValues_SetUnsignedIntegerValue(v, &mtp_op_code, op);
    for (i = 0; i < n; i++)
    {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_UI4;
        pv.ulVal = p[i];
        IPortableDevicePropVariantCollection_Add(c, &pv);
    }
    IPortableDeviceValues_SetIPortableDevicePropVariantCollectionValue(v,
        &mtp_op_params, c);
    IPortableDevicePropVariantCollection_Release(c);
}

static void end_transfer(LPWSTR ctx, struct resp *r)
{
    IPortableDeviceValues *v = cmd(&mtp_cmd_end), *out;
    IPortableDevicePropVariantCollection *c;
    ULONG code = 0;
    HRESULT hr;

    IPortableDeviceValues_SetStringValue(v, &mtp_context, ctx);
    out = send_cmd(v, "end transfer");
    if (!out)
        return;
    IPortableDeviceValues_GetUnsignedIntegerValue(out, &mtp_resp_code, &code);
    r->code = code;
    hr = IPortableDeviceValues_GetIPortableDevicePropVariantCollectionValue(
             out, &mtp_resp_params, &c);
    if (SUCCEEDED(hr))
    {
        DWORD i, n = 0;
        IPortableDevicePropVariantCollection_GetCount(c, &n);
        for (i = 0; i < n && i < MAX_PARAMS; i++)
        {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            IPortableDevicePropVariantCollection_GetAt(c, i, &pv);
            r->params[i] = pv.ulVal;
            PropVariantClear(&pv);
        }
        r->nparams = i;
        IPortableDevicePropVariantCollection_Release(c);
    }
    IPortableDeviceValues_Release(out);
}

/* an operation with a data-in phase (or none); r->data is malloc'd */
static bool mtp_read(WORD op, const DWORD *p, unsigned int n, struct resp *r)
{
    IPortableDeviceValues *v = cmd(&mtp_cmd_read), *out;
    LPWSTR ctx = NULL;
    ULONGLONG total = 0;

    memset(r, 0, sizeof(*r));
    set_op(v, op, p, n);
    out = send_cmd(v, "execute (read)");
    if (!out)
        return false;
    IPortableDeviceValues_GetStringValue(out, &mtp_context, &ctx);
    IPortableDeviceValues_GetUnsignedLargeIntegerValue(out, &mtp_total_size,
                                                       &total);
    IPortableDeviceValues_Release(out);
    r->data = malloc(total + 1);
    if (!r->data)
        die("out of memory", S_OK);
    while (r->len < total)
    {
        DWORD want = total - r->len > 0x100000 ? 0x100000
                                               : (DWORD)(total - r->len);
        BYTE *b = NULL;
        DWORD got = 0;

        v = cmd(&mtp_cmd_read_data);
        IPortableDeviceValues_SetStringValue(v, &mtp_context, ctx);
        IPortableDeviceValues_SetUnsignedIntegerValue(v, &mtp_bytes_to_read,
                                                      want);
        IPortableDeviceValues_SetBufferValue(v, &mtp_data, r->data + r->len,
                                             want);
        out = send_cmd(v, "read data");
        if (!out)
            break;
        IPortableDeviceValues_GetBufferValue(out, &mtp_data, &b, &got);
        if (got > total - r->len)
            got = total - r->len;
        memcpy(r->data + r->len, b, got);
        r->len += got;
        CoTaskMemFree(b);
        IPortableDeviceValues_Release(out);
        if (got == 0)
            break;
    }
    end_transfer(ctx, r);
    CoTaskMemFree(ctx);
    return true;
}

/* an operation with a data-out phase; progress shown for big transfers */
static bool mtp_write(WORD op, const DWORD *p, unsigned int n,
                      const unsigned char *data, size_t len, struct resp *r)
{
    IPortableDeviceValues *v = cmd(&mtp_cmd_write), *out;
    LPWSTR ctx = NULL;
    size_t done = 0;
    int lastpct = -1;

    memset(r, 0, sizeof(*r));
    set_op(v, op, p, n);
    IPortableDeviceValues_SetUnsignedLargeIntegerValue(v, &mtp_total_size,
                                                       len);
    out = send_cmd(v, "execute (write)");
    if (!out)
        return false;
    IPortableDeviceValues_GetStringValue(out, &mtp_context, &ctx);
    IPortableDeviceValues_Release(out);
    while (done < len)
    {
        DWORD k = len - done > 0x40000 ? 0x40000 : (DWORD)(len - done);
        int pct;

        v = cmd(&mtp_cmd_write_data);
        IPortableDeviceValues_SetStringValue(v, &mtp_context, ctx);
        IPortableDeviceValues_SetUnsignedIntegerValue(v, &mtp_bytes_to_write,
                                                      k);
        IPortableDeviceValues_SetBufferValue(v, &mtp_data,
                                             (BYTE *)data + done, k);
        out = send_cmd(v, "write data");
        if (!out)
        {
            CoTaskMemFree(ctx);
            return false;
        }
        IPortableDeviceValues_Release(out);
        done += k;
        pct = done * 100 / len;
        if (len > 1000000 && pct != lastpct)
        {
            printf("\rProgress: %lu of %lu (%d%%)", (unsigned long)done,
                   (unsigned long)len, pct);
            fflush(stdout);
            lastpct = pct;
        }
    }
    if (len > 1000000)
        printf("\n");
    end_transfer(ctx, r);
    CoTaskMemFree(ctx);
    return true;
}

static bool open_player(void)
{
    IPortableDeviceManager *mgr;
    IPortableDeviceValues *ci;
    LPWSTR *ids;
    LPWSTR found = NULL;
    DWORD i, n = 0;
    HRESULT hr;

    hr = CoCreateInstance(&CLSID_PortableDeviceManager, NULL,
                          CLSCTX_INPROC_SERVER, &IID_IPortableDeviceManager,
                          (void **)&mgr);
    if (FAILED(hr))
        die("PortableDeviceManager", hr);
    IPortableDeviceManager_GetDevices(mgr, NULL, &n);
    ids = calloc(n + 1, sizeof(*ids));
    if (n)
        IPortableDeviceManager_GetDevices(mgr, ids, &n);
    for (i = 0; i < n; i++)
    {
        WCHAR low[512];
        wcsncpy(low, ids[i], 511);
        low[511] = 0;
        _wcslwr(low);
        if (!found && wcsstr(low, L"vid_041e&pid_413e"))
            found = ids[i];
        else
            CoTaskMemFree(ids[i]);
    }
    free(ids);
    IPortableDeviceManager_Release(mgr);
    if (!found)
        return false;

    ci = new_values();
    IPortableDeviceValues_SetStringValue(ci, &WPD_CLIENT_NAME,
        L"zvmflash_win");
    IPortableDeviceValues_SetUnsignedIntegerValue(ci,
        &WPD_CLIENT_MAJOR_VERSION, 1);
    IPortableDeviceValues_SetUnsignedIntegerValue(ci,
        &WPD_CLIENT_MINOR_VERSION, 0);
    IPortableDeviceValues_SetUnsignedIntegerValue(ci, &WPD_CLIENT_REVISION, 0);
    IPortableDeviceValues_SetUnsignedIntegerValue(ci,
        &WPD_CLIENT_DESIRED_ACCESS, GENERIC_READ | GENERIC_WRITE);
    hr = CoCreateInstance(&CLSID_PortableDeviceFTM, NULL,
                          CLSCTX_INPROC_SERVER, &IID_IPortableDevice,
                          (void **)&dev);
    if (FAILED(hr))
        die("PortableDevice", hr);
    hr = IPortableDevice_Open(dev, found, ci);
    if (FAILED(hr))
        die("could not open the player", hr);
    IPortableDeviceValues_Release(ci);
    wprintf(L"Player: %ls\n", found);
    CoTaskMemFree(found);
    return true;
}

/* the original updater's session, as in sendfirm.c creative_handshake[] */
static const struct {
    WORD code;
    unsigned int n;
    DWORD p[MAX_PARAMS];
} handshake[] = {
    { 0x9801, 1, { 0xb982 } }, { 0x9801, 1, { 0x3009 } },
    { 0x9801, 1, { 0xb901 } }, { 0x9801, 1, { 0x3008 } },
    { 0x9801, 1, { 0xb904 } }, { 0x9801, 1, { 0xba05 } },
    { 0x9801, 1, { 0xba01 } }, { 0x9801, 1, { 0xba03 } },
    { 0x9802, 2, { 0xdc86, 0xba03 } },
    { 0x9805, 5, { 0, 0, 0xdc01, 0, 1 } },
    { 0x9805, 5, { 0, 0, 0xdc07, 0, 1 } },
    { 0x9802, 2, { 0xdc02, 0x3009 } }, { 0x9802, 2, { 0xdc02, 0xb901 } },
    { 0x9802, 2, { 0xdc02, 0x3008 } }, { 0x9802, 2, { 0xdc02, 0xb904 } },
    { 0x9802, 2, { 0xdc02, 0xba05 } }, { 0x9802, 2, { 0xdc02, 0xba01 } },
    { 0x9802, 2, { 0xdc02, 0xba03 } }, { 0x9802, 2, { 0xdc02, 0x3801 } },
    { 0x9802, 2, { 0xdc02, 0x300a } }, { 0x9802, 2, { 0xdc02, 0x300c } },
    { 0x9802, 2, { 0xdc02, 0xb982 } }, { 0x9802, 2, { 0xdc02, 0x300b } },
    { 0x9802, 2, { 0xdc02, 0xb981 } }, { 0x9802, 2, { 0xdc02, 0xbb83 } },
    { 0x9802, 2, { 0xdc02, 0xbe03 } }, { 0x9802, 2, { 0xdc02, 0x3000 } },
    { 0x9802, 2, { 0xdc02, 0x3001 } }, { 0x9802, 2, { 0xdc02, 0xb802 } },
    { 0x9805, 5, { 0x64, 0, 0, 2, 0 } }, { 0x9801, 1, { 0x3001 } },
    { 0x9805, 5, { 0x70, 0, 0, 2, 0 } }, { 0x9805, 5, { 0x68, 0, 0, 2, 0 } },
    { 0x9805, 5, { 0x6c, 0, 0, 2, 0 } }, { 0x9805, 5, { 0x84, 0, 0, 2, 0 } },
    { 0x9805, 5, { 0x74, 0, 0, 2, 0 } }, { 0x9805, 5, { 0x7c, 0, 0, 2, 0 } },
    { 0x9805, 5, { 0x78, 0, 0, 2, 0 } }, { 0x9805, 5, { 0x80, 0, 0, 2, 0 } },
    { 0x9805, 5, { 0x60, 0, 0, 2, 0 } }, { 0x9801, 1, { 0x3000 } },
    { 0x9805, 5, { 0x57, 0, 0, 2, 0 } }, { 0x9805, 5, { 0x5c, 0, 0, 2, 0 } },
    { 0x9801, 1, { 0xb802 } }, { 0x9802, 2, { 0xdc07, 0xb802 } },
    { 0x9802, 2, { 0xdc44, 0xb802 } },
};

static bool do_handshake(void)
{
    unsigned int i, n = sizeof(handshake) / sizeof(handshake[0]);

    printf("Performing Creative vendor handshake (%u calls)...\n", n);
    for (i = 0; i < n; i++)
    {
        struct resp r;
        bool ok = mtp_read(handshake[i].code, handshake[i].p,
                           handshake[i].n, &r) && r.code == MTP_OK;
        free(r.data);
        if (ok)
            continue;
        if (i == 0)
        {
            printf("first handshake call refused (0x%04lx): rescue mode? "
                   "going on without it\n", r.code);
            return true;
        }
        if (handshake[i].code == 0x9805)
        {
            /* which objects these name depends on what the player holds */
            printf("handshake call %u (0x9805, 0x%lx) failed (0x%04lx), "
                   "skipped\n", i, handshake[i].p[0], r.code);
            continue;
        }
        fprintf(stderr, "handshake call %u (0x%04x) failed (0x%04lx)\n",
                i, handshake[i].code, r.code);
        return false;
    }
    printf("Handshake complete.\n");
    return true;
}

static void put16(unsigned char *b, size_t *n, unsigned int v)
{
    b[(*n)++] = v & 0xff;
    b[(*n)++] = (v >> 8) & 0xff;
}

static void put32(unsigned char *b, size_t *n, unsigned long v)
{
    put16(b, n, v & 0xffff);
    put16(b, n, v >> 16);
}

/* MTP string: length in characters including the NUL, then UTF-16 */
static void putstr(unsigned char *b, size_t *n, const char *s)
{
    size_t i, len = strlen(s) + 1;
    b[(*n)++] = len;
    for (i = 0; i < len; i++)
        put16(b, n, (unsigned char)s[i]);
}

/* ObjectPropList for "nk.bin": one entry per settable property */
static size_t prop_list(unsigned char *list, unsigned int *count)
{
    const DWORD fmt = FORMAT_FIRMWARE;
    struct resp ps;
    size_t n = 4;
    unsigned long i, np;

    *count = 0;
    if (!mtp_read(0x9801, &fmt, 1, &ps) || ps.code != MTP_OK || ps.len < 4)
        die("GetObjectPropsSupported failed", S_OK);
    np = get32(ps.data);
    for (i = 0; i < np && 4 + 2 * i + 2 <= ps.len; i++)
    {
        DWORD prop = ps.data[4 + 2 * i] | (ps.data[5 + 2 * i] << 8);
        DWORD q[2];
        struct resp pd;
        bool settable;

        q[0] = prop;
        q[1] = fmt;
        if (!mtp_read(0x9802, q, 2, &pd) || pd.code != MTP_OK || pd.len < 5)
        {
            free(pd.data);
            continue;
        }
        settable = pd.data[4] != 0;     /* code u16, type u16, GetSet u8 */
        free(pd.data);
        printf("  property 0x%04lx %s\n", prop,
               settable ? "settable" : "read-only");
        if (!settable)
            continue;
        if (prop == 0xdc07 || prop == 0xdc44)       /* file name, name */
        {
            put32(list, &n, 0);
            put16(list, &n, prop);
            put16(list, &n, 0xffff);
            putstr(list, &n, "nk.bin");
        }
        else if (prop == 0xdc03)                    /* protection status */
        {
            put32(list, &n, 0);
            put16(list, &n, prop);
            put16(list, &n, 0x0004);
            put16(list, &n, 0);
        }
        else if (prop == 0xdc4f)                    /* non-consumable */
        {
            put32(list, &n, 0);
            put16(list, &n, prop);
            put16(list, &n, 0x0002);
            list[n++] = 0;
        }
        else if (prop == 0xdc09)                    /* date modified */
        {
            char ts[32];
            time_t t = time(NULL);
            strftime(ts, sizeof(ts), "%Y%m%dT%H%M%S.0", localtime(&t));
            put32(list, &n, 0);
            put16(list, &n, prop);
            put16(list, &n, 0xffff);
            putstr(list, &n, ts);
        }
        else
            continue;
        (*count)++;
    }
    free(ps.data);
    {
        size_t z = 0;
        put32(list, &z, *count);
    }
    return n;
}

int main(int argc, char **argv)
{
    static unsigned char list[1024];
    const char *path = NULL;
    bool dry = false;
    unsigned char *img;
    size_t len, nlist;
    unsigned int nprops;
    struct resp r;
    DWORD store, p[5];
    FILE *f;
    long size;
    int i;

    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--dry"))
            dry = true;
        else
            path = argv[i];
    if (!path)
    {
        fprintf(stderr, "usage: zvmflash_win [--dry] <image>\n");
        return 2;
    }

    f = fopen(path, "rb");
    if (!f)
        die("cannot open the image", S_OK);
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    img = malloc(size > 0 ? size : 1);
    if (size <= 0 || !img || fread(img, 1, size, f) != (size_t)size)
        die("cannot read the image", S_OK);
    fclose(f);
    len = size;
    printf("Image: %lu bytes\n", (unsigned long)len);
    if (!check_ciff(img, len))
        return 1;
    printf("CIFF signature OK (Zen Vision:M)\n");

    if (FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED)))
        die("COM", S_OK);
    if (!open_player())
        die("no Zen Vision:M (041e:413e) found", S_OK);

    if (!mtp_read(0x1004, NULL, 0, &r) || r.code != MTP_OK || r.len < 8)
        die("GetStorageIDs failed", S_OK);
    store = get32(r.data + 4);
    free(r.data);
    printf("using storage 0x%08lx\n", store);

    if (!do_handshake())
        return 1;

    nlist = prop_list(list, &nprops);
    if (dry)
    {
        printf("--dry: stopping before SendObjectPropList; nothing was "
               "written (%u properties ready)\n", nprops);
        return 0;
    }

    p[0] = store;
    p[1] = 0xffffffff;              /* parent: root */
    p[2] = FORMAT_FIRMWARE;
    p[3] = 0;
    p[4] = len;
    if (!mtp_write(0x9808, p, 5, list, nlist, &r) || r.code != MTP_OK)
        die("SendObjectPropList refused", S_OK);
    printf("object 0x%08lx created, sending file...\n",
           r.nparams > 2 ? r.params[2] : 0);
    if (!mtp_write(0x100d, NULL, 0, img, len, &r) || r.code != MTP_OK)
    {
        printf("SendObject ended with 0x%04lx after the data "
               "(the player may already be restarting)\n", r.code);
        return 3;
    }
    printf("Done. The player now writes the firmware and restarts.\n");
    return 0;
}
