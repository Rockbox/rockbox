/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2026 Viktor Krapivin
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

/*
 * How the block works
 *
 * Software parses the VOL header once and the VOP header of every
 * picture. The block is then given the physical address of the first
 * byte of macroblock data and skips the remaining header bits itself:
 * after the fetch is started, every read of MP4D_SKIP_BYTE drops one
 * byte (up to the word alignment of the start address) and every read
 * of MP4D_SKIP_BIT one bit. Starting MP4D_VLD_START decodes the whole
 * VOP into the current frame store, predicting P-VOPs from the reference
 * store, and raises IRQ_MPEG4 when it is done.
 *
 * Only what Apple's firmware accepts is accepted: rectangular, progressive
 * Simple Profile video with H.263 quantisation, no sprites, no OBMC, no
 * complexity estimation, newpred or scalability. B-VOPs are not decoded:
 * there are only two frame stores, which take turns as the current and
 * the reference picture. A VOP with vop_coded = 0 repeats the reference.
 *
 * Every frame store has a luma plane and an interleaved CbCr plane, each
 * 1 KiB aligned, with the macroblock-aligned width as stride.
 * get_native_frame() returns these planes as they are; get_frame() first
 * splits the chroma plane for callers that want planar 4:2:0.
 * open() turns the decoder clock on and, as in Apple's firmware, nothing
 * turns it off again; every register is programmed again for each VOP.
 */

#include "config.h"
#include "system.h"
#include "kernel.h"
#include "string.h"
#include "s5l87xx.h"
#include "clocking-s5l8702.h"
#include "hw_video_decoder.h"
#include "vpu-nano4g.h"
#include "vpu-staging.h"

#define MP4D_WR(reg, val)       ((reg) = (uint32_t)(val))
#define PHYS(p)                 ((uint32_t)S5L8702_PHYSICAL_ADDR(p))

#define VOP_TIMEOUT             (HZ / 4)
#define STAGING_SIZE            (256 * 1024)    /* Apple's limit per VOP */
#define BS_END_PAD              0x103           /* past the last byte */
#define BUF_ALIGN               1024
#define MAX_WIDTH               640
#define MAX_HEIGHT              480

/* Chroma byte order in the interleaved plane (Cb first as in NV12). */
#define CHROMA_CB_FIRST         1

#define VOP_START_CODE          0x1b6
#define VOP_I                   0
#define VOP_P                   1

#define MP4D_IRQ_BIT            (1 << (IRQ_MPEG4 - 32))

/* ISO/IEC 14496-2 default quantiser matrices (raster order) */
static const uint8_t default_intra[64] =
{
     8, 17, 18, 19, 21, 23, 25, 27, 17, 18, 19, 21, 23, 25, 27, 28,
    20, 21, 22, 23, 24, 26, 28, 30, 21, 22, 23, 24, 26, 28, 30, 32,
    22, 23, 24, 26, 28, 30, 32, 35, 23, 24, 26, 28, 30, 32, 35, 38,
    25, 26, 28, 30, 32, 35, 38, 41, 27, 28, 30, 32, 35, 38, 41, 45,
};
static const uint8_t default_inter[64] =
{
    16, 17, 18, 19, 20, 21, 22, 23, 17, 18, 19, 20, 21, 22, 23, 24,
    18, 19, 20, 21, 22, 23, 24, 25, 19, 20, 21, 22, 23, 24, 26, 27,
    20, 21, 22, 23, 25, 26, 27, 28, 21, 22, 23, 24, 26, 27, 28, 30,
    22, 23, 24, 26, 27, 28, 30, 31, 23, 24, 25, 27, 28, 30, 31, 33,
};

struct bits
{
    const uint8_t *p;
    int len;                                /* bytes */
    int pos;                                /* bits */
};

struct vop
{
    int type;
    int time_inc;
    bool coded;
    int rounding;
    int dc_thr;
    int quant;
    int fcode_f, fcode_b;
    int bitpos;                             /* of the macroblock data */
};

struct vpu_mpeg4
{
    int max_w, max_h;
    int w, h;                               /* VOL picture size */
    int mbw, mbh, mb_bits;
    int time_bits, quant_bits;
    bool qpel, reduced_res;
    bool configured;
    int y_size, c_size;
    uint8_t *staging, *cb, *cr;
    size_t staging_size;                    /* preceding packet, zero on open */
    uint8_t *y[2], *c[2];
    int cur;                                /* store the next VOP goes to */
    int last_out;
    bool have_ref;                          /* the other store is valid */
};

static struct semaphore vop_done;

/* ---- Interrupt ---- */

/* The VLD and block units raise their own interrupts while a VOP is
 * decoded, besides the DMA unit's completion. */
void INT_IRQ45(void)
{
    uint32_t status, dma;

    VIC1EDGECLEAR = MP4D_IRQ_BIT;
    status = MP4D_STATUS;
    if (status & MP4D_STATUS_VLD)
        MP4D_WR(MP4D_VLD_STATUS, 0xffffffff);
    if (status & MP4D_STATUS_BLK)
        MP4D_WR(MP4D_BLK_STATUS, 0xffffffff);
    /* The completion can arrive while this runs for a VLD or block
     * interrupt, after MP4D_STATUS was read. Clearing every DMA status bit
     * here would lose it: no further interrupt follows and the VOP times
     * out (-3). So MP4D_DMA_STATUS is read on every interrupt and only the
     * bits read are cleared; a completion set later stays visible to the
     * next interrupt or to run_vop(). */
    dma = MP4D_DMA_STATUS;
    if (dma)
        MP4D_WR(MP4D_DMA_STATUS, dma);
    if (dma & MP4D_DMA_DONE)
    {
        VIC1INTENCLEAR = MP4D_IRQ_BIT;
        semaphore_release(&vop_done);
    }
    MP4D_WR(MP4D_STATUS, 0xffffffff);
}

/* ---- Bitstream headers ---- */

static uint32_t get_bits(struct bits *b, int n)
{
    uint32_t v = 0;

    while (n--)
    {
        int byte = b->pos >> 3;
        int bit = byte < b->len ? (b->p[byte] >> (7 - (b->pos & 7))) & 1 : 0;

        v = v << 1 | bit;
        b->pos++;
    }
    return v;
}

static int bit_length(uint32_t v)
{
    int n = 0;

    for (; v; v >>= 1)
        n++;
    return n;
}

/* Offset of the start code 00 00 01 <code> (code & mask), or -1 */
static int find_start_code(const uint8_t *p, int len, int code, int mask)
{
    for (int i = 0; i + 3 < len; i++)
        if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1 &&
            (p[i + 3] & mask) == code)
            return i;
    return -1;
}

static int parse_vol(struct vpu_mpeg4 *v, const uint8_t *cfg, int len)
{
    int off = find_start_code(cfg, len, 0x20, 0xf0);
    struct bits b;
    int verid = 1, res;

    if (off < 0)
        return -1;
    b.p = cfg + off + 4;
    b.len = len - off - 4;
    b.pos = 0;

    get_bits(&b, 9);                        /* random access, object type */
    if (get_bits(&b, 1))                    /* is_object_layer_identifier */
    {
        verid = get_bits(&b, 4);
        get_bits(&b, 3);
    }
    if (get_bits(&b, 4) == 15)              /* aspect_ratio_info */
        get_bits(&b, 16);
    if (get_bits(&b, 1))                    /* vol_control_parameters */
    {
        get_bits(&b, 3);
        if (get_bits(&b, 1))                /* vbv_parameters */
            b.pos += 79;
    }
    if (get_bits(&b, 2) != 0)               /* shape: rectangular only */
        return -2;
    get_bits(&b, 1);
    res = get_bits(&b, 16);
    if (res == 0)
        return -1;
    v->time_bits = res < 2 ? 1 : bit_length(res - 1);
    get_bits(&b, 1);
    if (get_bits(&b, 1))                    /* fixed_vop_rate */
        get_bits(&b, v->time_bits);
    get_bits(&b, 1);
    v->w = get_bits(&b, 13);
    get_bits(&b, 1);
    v->h = get_bits(&b, 13);
    get_bits(&b, 1);
    if (get_bits(&b, 1))                    /* interlaced */
        return -2;
    if (!get_bits(&b, 1))                   /* obmc_disable */
        return -2;
    if (get_bits(&b, verid == 1 ? 1 : 2))   /* sprite_enable */
        return -2;
    v->quant_bits = 5;
    if (get_bits(&b, 1))                    /* not_8_bit */
    {
        v->quant_bits = get_bits(&b, 4);
        get_bits(&b, 4);
    }
    if (get_bits(&b, 1))                    /* quant_type */
        return -2;
    v->qpel = verid != 1 && get_bits(&b, 1);
    if (!get_bits(&b, 1))                   /* complexity_estimation_disable */
        return -2;
    get_bits(&b, 1);                        /* resync_marker_disable */
    if (get_bits(&b, 1))                    /* data_partitioned */
        get_bits(&b, 1);
    v->reduced_res = false;
    if (verid != 1)
    {
        if (get_bits(&b, 1))                /* newpred_enable */
            return -2;
        v->reduced_res = get_bits(&b, 1);
    }
    if (get_bits(&b, 1))                    /* scalability */
        return -2;
    if (b.pos > b.len * 8)
        return -1;
    return 0;
}

/* Parses the VOP header at the start code; bit positions count from it. */
static int parse_vop(const struct vpu_mpeg4 *v, const uint8_t *p, int len,
                     struct vop *vop)
{
    struct bits b = { p, len, 32 };

    memset(vop, 0, sizeof(*vop));
    vop->type = get_bits(&b, 2);
    while (get_bits(&b, 1))                 /* modulo_time_base */
        if (b.pos > len * 8)
            return -1;
    b.pos++;
    vop->time_inc = get_bits(&b, v->time_bits);
    b.pos++;
    vop->coded = get_bits(&b, 1);
    vop->fcode_f = 1;
    if (vop->coded)
    {
        if (vop->type == VOP_P)
            vop->rounding = get_bits(&b, 1);
        if (v->reduced_res && vop->type <= VOP_P)
            get_bits(&b, 1);                /* vop_reduced_resolution */
        vop->dc_thr = get_bits(&b, 3);
        vop->quant = get_bits(&b, v->quant_bits);
        if (vop->type != VOP_I)
            vop->fcode_f = get_bits(&b, 3);
    }
    vop->bitpos = b.pos;
    return b.pos > len * 8 ? -1 : 0;
}

/* ---- Hardware ---- */

static void program_vop(struct vpu_mpeg4 *v, const uint8_t *data, int len,
                        const struct vop *vop)
{
    const uint8_t *ref_y = v->have_ref ? v->y[!v->cur] : NULL;
    const uint8_t *ref_c = v->have_ref ? v->c[!v->cur] : NULL;
    uint32_t start = PHYS(data) + vop->bitpos / 8;

    /* clear the previous VOP's state */
    MP4D_WR(MP4D_CTRL_2C, 2);
    MP4D_WR(MP4D_CTRL_1C, 0xffffffff);
    MP4D_WR(MP4D_CTRL, 0);
    MP4D_WR(MP4D_VLD_STATUS, 0xffffffff);
    MP4D_WR(MP4D_VLD_STATUS, 0xffffffff);
    MP4D_WR(MP4D_MC_STATUS, 0xffffffff);
    MP4D_WR(MP4D_BLK_STATUS, 0xffffffff);
    MP4D_WR(MP4D_DMA_STATUS, 0xffffffff);
    MP4D_WR(MP4D_DMA_STATUS, 0xffffffff);

    /* bitstream, interrupt masks, quantiser matrices */
    MP4D_WR(MP4D_BS_START, PHYS(data));
    MP4D_WR(MP4D_BS_BUF_START, 0);
    MP4D_WR(MP4D_BS_BUF_END, 0);
    MP4D_WR(MP4D_DMA_78, 0);
    MP4D_WR(MP4D_DMA_7C, 0);
    MP4D_WR(MP4D_DMA_80, 0);
    MP4D_WR(MP4D_CONFIG, MP4D_CONFIG_ENABLE);
    MP4D_WR(MP4D_VLD_1C, 1);
    MP4D_WR(MP4D_IRQ_MASK, 0x142);
    MP4D_WR(MP4D_BLK_IRQ_MASK, 0x14);
    MP4D_WR(MP4D_VLD_IRQ_MASK, 0x3f);
    MP4D_WR(MP4D_DMA_IRQ_MASK, 0x12);
    for (int i = 0; i < 64; i++)
    {
        MP4D_WR(MP4D_INTRA_QMAT(i), default_intra[i]);
        MP4D_WR(MP4D_INTER_QMAT(i), default_inter[i]);
    }

    /* picture size and frame stores */
    MP4D_WR(MP4D_GEOMETRY, v->mbw << 16 | v->mbh);
    MP4D_WR(MP4D_CONFIG, MP4D_CONFIG | (v->mbw - 1) << 16 | (v->mbh - 1) << 8);
    MP4D_WR(MP4D_DMA_10, 0x200);
    MP4D_WR(MP4D_REF_Y, ref_y ? PHYS(ref_y) : 0);
    MP4D_WR(MP4D_REF_Y_HI, 0);
    MP4D_WR(MP4D_REF_C, ref_c ? PHYS(ref_c) : 0);
    MP4D_WR(MP4D_REF_C_HI, 0);
    MP4D_WR(MP4D_CUR_Y, PHYS(v->y[v->cur]));
    MP4D_WR(MP4D_CUR_Y_HI, 0);
    MP4D_WR(MP4D_CUR_C, PHYS(v->c[v->cur]));
    MP4D_WR(MP4D_CUR_C_HI, 0);

    /* VOP header fields */
    MP4D_WR(MP4D_QUANT_MODE, 0x20);
    MP4D_WR(MP4D_MC_ROUNDING, 0xc02 | vop->rounding << 2);
    MP4D_WR(MP4D_VOP_PARAMS, v->qpel << MP4D_VOP_QPEL |
                             vop->dc_thr << MP4D_VOP_DC_THR |
                             vop->fcode_b << MP4D_VOP_FCODE_B |
                             vop->fcode_f << MP4D_VOP_FCODE_F | vop->type);
    MP4D_WR(MP4D_VOP_QUANT, vop->quant);
    MP4D_WR(MP4D_VLD_34, 3);
    MP4D_WR(MP4D_VOP_TIME, (vop->time_inc & 0xffff) << MP4D_TIME_INC |
                           v->mb_bits << MP4D_TIME_MB_BITS | v->time_bits);
    MP4D_WR(MP4D_VLD_A0, 0);
    MP4D_WR(MP4D_VLD_A4, 0);
    MP4D_WR(MP4D_VLD_A8, 0);
    MP4D_WR(MP4D_BLK_STATUS, 0x20);
    MP4D_WR(MP4D_VLD_STATUS, 4);
    MP4D_WR(MP4D_DMA_STATUS, 0xffffffff);

    /* fetch from the first byte of macroblock data, skip to its bit */
    MP4D_WR(MP4D_BS_START, start);
    MP4D_WR(MP4D_BS_END, PHYS(data) + len + BS_END_PAD);
    MP4D_WR(MP4D_BLK_110, 2);
    MP4D_WR(MP4D_DMA_START, 3);
    for (uint32_t i = 0; i < (start & 3); i++)
        (void)MP4D_SKIP_BYTE;
    for (int i = 0; i < vop->bitpos % 8; i++)
        (void)MP4D_SKIP_BIT;
}

static int run_vop(void)
{
    long end = current_tick + VOP_TIMEOUT;

    semaphore_wait(&vop_done, TIMEOUT_NOBLOCK);
    VIC1INTENABLE = MP4D_IRQ_BIT;
    MP4D_WR(MP4D_VLD_START, MP4D_VLD_GO);
    do
    {
        if (semaphore_wait(&vop_done, 1) == OBJ_WAIT_SUCCEEDED)
            return 0;
        /* A completion whose interrupt edge was not latched by VIC1
         * leaves MP4D_DMA_DONE set without releasing vop_done; it is
         * found here once per tick instead of ending in the timeout. */
        if (MP4D_DMA_STATUS & MP4D_DMA_DONE)
        {
            VIC1INTENCLEAR = MP4D_IRQ_BIT;
            return 0;
        }
    } while (TIME_BEFORE(current_tick, end));
    VIC1INTENCLEAR = MP4D_IRQ_BIT;
    return -1;
}

/* Splits the interleaved chroma plane of the picture for the player. */
static void split_chroma(const struct vpu_mpeg4 *v)
{
    const uint32_t *src = (const uint32_t *)v->c[v->last_out];
    uint16_t *u = (uint16_t *)v->cb;
    uint16_t *w = (uint16_t *)v->cr;
    int n = v->mbw * v->mbh * 32;           /* two pixel pairs per word */


    while (n--)
    {
        uint32_t p = *src++;
        uint32_t even = (p & 0xff) | ((p >> 8) & 0xff00);
        uint32_t odd = ((p >> 8) & 0xff) | ((p >> 16) & 0xff00);
#if CHROMA_CB_FIRST
        *u++ = even;
        *w++ = odd;
#else
        *u++ = odd;
        *w++ = even;
#endif
    }
}

/* ---- Public API ----
 *
 * target_get_hw_decoder() returns these for VIDEO_MPEG4. */

static struct vpu_mpeg4 *dec(struct hw_video_decoder *h)
{
    return (struct vpu_mpeg4 *)h;
}

static bool size_ok(int w, int h)
{
    return w >= 16 && h >= 16 && w <= MAX_WIDTH && h <= MAX_HEIGHT &&
           !(w & 15) && !(h & 15);
}

static size_t mpeg4_buf_size(int max_w, int max_h)
{
    if (!size_ok(max_w, max_h))
        return 0;
    return ALIGN_UP(sizeof(struct vpu_mpeg4), BUF_ALIGN) +
           STAGING_SIZE + BUF_ALIGN +
           2 * ALIGN_UP(max_w * max_h / 4, BUF_ALIGN) +
           2 * (size_t)(max_w * max_h * 3 / 2) + 2 * BUF_ALIGN;
}

static struct hw_video_decoder *mpeg4_open(void *buf, size_t size,
                                           int max_w, int max_h)
{
    uint8_t *p = (uint8_t *)ALIGN_UP((uintptr_t)buf, BUF_ALIGN);
    struct vpu_mpeg4 *v = (struct vpu_mpeg4 *)p;
    size_t chroma = ALIGN_UP(max_w * max_h / 4, BUF_ALIGN);

    if (!buf || !size_ok(max_w, max_h) ||
        size < mpeg4_buf_size(max_w, max_h))
        return NULL;

    memset(v, 0, sizeof(*v));
    p += ALIGN_UP(sizeof(*v), BUF_ALIGN);
    v->max_w = max_w;
    v->max_h = max_h;
    v->y_size = max_w * max_h;
    v->c_size = ALIGN_UP(max_w * max_h / 2, BUF_ALIGN);
    v->staging = p; p += STAGING_SIZE + BUF_ALIGN;
    v->cb = p;      p += chroma;
    v->cr = p;      p += chroma;
    for (int i = 0; i < 2; i++)
    {
        v->y[i] = p;    p += v->y_size;
        v->c[i] = p;    p += v->c_size;
    }
    v->last_out = -1;

    /* the hardware owns the frame stores from now on: no dirty line of
     * them may stay in the cache */
    commit_discard_dcache();

    semaphore_init(&vop_done, 1, 0);
    VIC1INTENCLEAR = MP4D_IRQ_BIT;
    VIC1EDGEENABLE |= MP4D_IRQ_BIT;
    /* The decoder clock stays on, as in Apple's firmware, including for
     * its trailing bus activity after a completion IRQ and the next VOP's
     * setup. */
    clockgate_enable(CLOCKGATE_MPEG4, true);
    VDEC_SELECT &= ~1;
    return (struct hw_video_decoder *)v;
}

/* cfg: the decoder-specific info of the esds (VOS, VO and VOL headers) */
static int mpeg4_configure(struct hw_video_decoder *h,
                           const uint8_t *cfg, int cfg_len)
{
    struct vpu_mpeg4 *v = dec(h);

    if (!v || !cfg || cfg_len <= 0 || parse_vol(v, cfg, cfg_len) < 0)
        return -1;
    v->mbw = (v->w + 15) / 16;
    v->mbh = (v->h + 15) / 16;
    if (v->mbw * 16 > v->max_w || v->mbh * 16 > v->max_h)
        return -1;
    v->mb_bits = bit_length(v->mbw * v->mbh);
    v->cur = 0;
    v->have_ref = false;
    v->configured = true;
    return 0;
}

/* Decodes the VOP in one sample: 1 picture, 0 VOP skipped (B-VOP, or no
 * reference yet), -1 invalid input, -2 invalid VOP, -3 hardware timeout. */
static int mpeg4_decode_sample(struct hw_video_decoder *h,
                               const uint8_t *sample, int len,
                               int nalu_len_size)
{
    struct vpu_mpeg4 *v = dec(h);
    struct vop vop;
    int off, ret;

    (void)nalu_len_size;
    if (!v || !v->configured || !sample || len <= 0 || len > STAGING_SIZE)
        return -1;
    off = find_start_code(sample, len, VOP_START_CODE & 0xff, 0xff);
    if (off < 0 || parse_vop(v, sample + off, len - off, &vop) < 0)
        return -2;
    if (vop.type > VOP_P || (vop.type == VOP_P && !v->have_ref) ||
        (!vop.coded && !v->have_ref))
        return 0;

    if (!vop.coded)
    {
        /* repeat the reference picture */
        discard_dcache_range(v->y[!v->cur], v->y_size);
        discard_dcache_range(v->c[!v->cur], v->c_size);
        memcpy(v->y[v->cur], v->y[!v->cur], v->y_size);
        memcpy(v->c[v->cur], v->c[!v->cur], v->c_size);
        commit_dcache_range(v->y[v->cur], v->y_size);
        commit_dcache_range(v->c[v->cur], v->c_size);
    }
    else
    {
        /* the hardware fetches the VOP from the staging copy */
        /* BS_END includes BS_END_PAD bytes beyond the VOP. They must be
         * initialized and committed too, especially after a large I-VOP. */
        vpu_stage_packet(v->staging, sample + off, len - off, BUF_ALIGN,
                         &v->staging_size);
        commit_dcache_range(v->staging, len - off + BUF_ALIGN);

        program_vop(v, v->staging, len - off, &vop);
        ret = run_vop();
        if (ret < 0)
        {
            /* resume at the next I-VOP */
            v->have_ref = false;
            return -3;
        }
    }

    discard_dcache_range(v->y[v->cur], v->y_size);
    discard_dcache_range(v->c[v->cur], v->c_size);
    v->last_out = v->cur;
    v->have_ref = true;
    v->cur = !v->cur;
    return 1;
}

static void mpeg4_get_frame(const struct hw_video_decoder *h,
                            const uint8_t **y, const uint8_t **cb,
                            const uint8_t **cr, int *w, int *ht,
                            int *stride)
{
    const struct vpu_mpeg4 *v = (const struct vpu_mpeg4 *)h;
    int out = v->last_out < 0 ? 0 : v->last_out;

    split_chroma(v);

    if (y)
        *y = v->y[out];
    if (cb)
        *cb = v->cb;
    if (cr)
        *cr = v->cr;
    if (w)
        *w = v->configured ? v->w : 0;
    if (ht)
        *ht = v->configured ? v->h : 0;
    if (stride)
        *stride = v->mbw * 16;
}

static int mpeg4_native(const struct hw_video_decoder *h,
                           struct hw_video_frame *frame)
{
    const struct vpu_mpeg4 *v = (const struct vpu_mpeg4 *)h;
    if (v->last_out < 0 || !v->configured)
        return -1;
    frame->plane[0] = v->y[v->last_out];
    frame->plane[1] = v->c[v->last_out];
    frame->stride[0] = frame->stride[1] = v->mbw * 16;
    frame->width = v->w;
    frame->height = v->h;
    frame->plane[2] = NULL;
    frame->stride[2] = 0;
    frame->format = CHROMA_CB_FIRST ? HW_VIDEO_NV12 : HW_VIDEO_NV21;
    return 0;
}

static void mpeg4_close(struct hw_video_decoder *h)
{
    if (!h)
        return;
    VIC1INTENCLEAR = MP4D_IRQ_BIT;
}

const struct hw_video_decoder_api vpu_mpeg4_api =
{
    .buf_size = mpeg4_buf_size,
    .open = mpeg4_open,
    .configure = mpeg4_configure,
    .decode_sample = mpeg4_decode_sample,
    .get_frame = mpeg4_get_frame,
    .close = mpeg4_close,
    .get_native_frame = mpeg4_native,
};
