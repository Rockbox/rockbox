/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * H.264 decoding on the S5L8720 slice decoder (iPod Nano 4G)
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
 * The decoder fetches one NAL unit at a time by DMA, finds its header
 * byte and then serves the RBSP (emulation prevention removed) through
 * bit reader registers: reading H264_BITS(n) returns the next n bits, and
 * H264_EG_MODE/H264_EG_RESULT decode one Exp-Golomb code. Everything up
 * to slice_data() is parsed by software through these registers, which
 * leaves the bit reader at the first macroblock. Writing H264_START then
 * decodes the slice data (entropy decoding, prediction, transform and
 * deblocking) into the frame store named by the slot registers and
 * raises IRQ_H264 at the end of the slice; H264_STATUS reports the
 * result.
 *
 * The header parsing therefore cannot be done in software: the hardware
 * has to consume the header bits itself. The parameter sets go through
 * the same path, so there is one parser.
 *
 * Software keeps the decoded picture buffer: short-term references with
 * the sliding window and memory management operations 1, 2, 4 and 5,
 * picture order counts, the initialisation and modification of both
 * reference lists, and the tables the block needs on top of the slice
 * header: temporal direct scale factors, explicit and implicit
 * prediction weights and the scaling lists. Baseline, Main and High
 * profile streams of progressive 8-bit 4:2:0 frames are accepted;
 * long-term references, slice groups and fields are not. Pictures are
 * returned in output order: a decoded picture waits until more pictures
 * than the stream's reordering depth follow it.
 *
 * Every frame store has a luma plane, an interleaved CbCr plane (NV12)
 * and a motion vector plane, each 1 KiB aligned; the picture stride is
 * the coded width. get_native_frame() returns these planes as they are;
 * get_frame() first splits the CbCr plane into separate Cb and Cr planes
 * for callers that want planar 4:2:0. The decoder buffers are only
 * written by the hardware; the CPU reads them through the cache after
 * discarding the lines.
 *
 * The decoder clock runs only inside open(), configure() and
 * decode_sample(). Register contents survive while the clock is gated.
 */

#include "vpu-staging.h"
#include "config.h"
#include "system.h"
#include "kernel.h"
#include "string.h"
#include "s5l87xx.h"
#include "clocking-s5l8702.h"
#include "hw_video_decoder.h"
#include "vpu-nano4g.h"

/* All decoder register accesses go through these two macros. */
#define H264_RD(reg)            (reg)
#define H264_WR(reg, val)       ((reg) = (uint32_t)(val))

/* Address slots of the alternate (post-filtered) output, not used */
#define SLOT_ALT_Y(i)           (63 + (i))
#define SLOT_ALT_C(i)           (83 + (i))

#define PHYS(p)                 ((uint32_t)S5L8702_PHYSICAL_ADDR(p))

#define POLL_LIMIT              10000       /* register reads */
#define SLICE_TIMEOUT           (HZ / 4)

#define WORK0_SIZE              (64 * 1024)
#define WORK1_SIZE              (128 * 1024)
#define STAGING_SIZE            (512 * 1024)
#define BUF_ALIGN               1024

#define MAX_WIDTH               1920
#define MAX_HEIGHT              1088
#define MAX_FRAME_MBS           8160        /* 1920x1088 */
#define MAX_DPB_MBS             18000       /* level 3.1 MaxDpbMbs */
#define MAX_REF_FRAMES          16
#define MAX_STORES              (MAX_REF_FRAMES + 3)
#define MAX_POC_CYCLE           255
#define MAX_SPS                 32
#define MAX_PPS                 256
#define MAX_SLICE_REFS          32

/* Chroma byte order in the interleaved plane (Cb first as in NV12). */
#define CHROMA_CB_FIRST         1

#define NAL_SLICE               1
#define NAL_IDR                 5
#define NAL_SPS                 7
#define NAL_PPS                 8

#define SLICE_P                 0
#define SLICE_B                 1
#define SLICE_I                 2

#define PROFILE_BASELINE        66
#define PROFILE_MAIN            77
#define PROFILE_HIGH            100

/* Scaling list sources in a parameter set */
#define SL_ABSENT               0
#define SL_LIST                 1
#define SL_DEFAULT              2

/* Packet storage is byte-addressed; may_alias permits aligned word reads
 * without changing its effective type. ARM1176 requires aligned loads. */
typedef uint32_t h264_scan_word __attribute__((may_alias));

struct scaling
{
    bool present;                           /* *_scaling_matrix_present */
    uint8_t src[8];                         /* SL_* of lists 0..7 */
    uint8_t list4[6][16];                   /* zigzag order */
    uint8_t list8[2][64];
};

struct h264_sps
{
    bool valid;
    int profile;
    int wmb, hmb;
    int log2_max_frame_num;
    int poc_type;
    int log2_max_poc_lsb;
    bool delta_pic_order_always_zero;
    int offset_for_non_ref_pic;
    int offset_for_top_to_bottom;
    int poc_cycle_len;
    int32_t offset_for_ref_frame[MAX_POC_CYCLE];
    int num_ref_frames;
    bool direct_8x8_inference;
    int reorder;                            /* -1: not signalled */
    int crop_left, crop_right, crop_top, crop_bottom;   /* pixels */
    struct scaling scaling;
};

struct h264_pps
{
    bool valid;
    uint8_t sps_id;
    bool cabac;
    bool bottom_field_pic_order;
    bool deblocking_control;
    bool constrained_intra;
    bool redundant_pic_cnt;
    bool weighted_pred;
    int weighted_bipred;
    bool transform_8x8;
    int num_ref_idx_default[2];
    int pic_init_qp;
    int chroma_qp_offset;
    int chroma_qp_offset2;
    struct scaling scaling;
};

struct h264_slice
{
    int nal_type;
    int nal_ref_idc;
    int first_mb;
    int slice_type;
    int pps_id;
    int frame_num;
    int poc_lsb;
    int delta_poc_bottom;
    int delta_poc[2];
    int num_ref_idx[2];
    bool list_modification;
    int list[2][MAX_SLICE_REFS];            /* frame store indices */
    int list_size[2];
    int cabac_init_idc;
    bool weights;                           /* pred_weight_table() */
    int16_t weight[2][MAX_SLICE_REFS][3];   /* Y, Cb, Cr */
    int16_t offset[2][MAX_SLICE_REFS][3];
    bool long_term_reference;
    bool no_output_of_prior_pics;
    bool mmco5;
    bool adaptive_marking;
    int mmco_count;
    uint8_t mmco_op[MAX_STORES * 2];
    uint16_t mmco_arg[MAX_STORES * 2];
    int qp;
    int dbf_idc;
    int dbf_alpha;
    int dbf_beta;
};

struct frame_store
{
    uint8_t *y, *c, *mv;
    bool ref;
    bool waiting;                           /* not yet output */
    int frame_num;
    int poc;
    uint32_t epoch;                         /* output order before POC */
};

struct vpu_h264
{
    int max_w, max_h;
    int num_stores;
    int y_size, c_size, mv_size;
    uint8_t *work0, *work1, *staging, *cb, *cr;
    size_t staging_size;                    /* preceding packet, zero on open */
    struct frame_store store[MAX_STORES];
    struct h264_sps sps[MAX_SPS];
    struct h264_pps pps[MAX_PPS];

    const struct h264_sps *act_sps;         /* of the current picture */
    const struct h264_pps *act_pps;
    int pic_w, pic_h;
    int cur;                                /* store being decoded, -1 */
    int last_out;                           /* store of get_frame() */
    int prev_ref_frame_num;
    int prev_slice_type;
    /* picture order count state */
    int prev_poc_msb, prev_poc_lsb;
    int prev_frame_num_offset, prev_frame_num;
    int frame_num_offset;
    int poc_msb;
    int cur_poc;
    uint32_t epoch;
    bool have_output;                       /* a picture was output */
    uint32_t last_out_epoch;                /* order of the last output */
    int last_out_poc;
    int reorder;                            /* pictures held for output */
    int reorder_min;                        /* raised by late pictures */
    /* kept between slices as the block's registers are */
    bool direct_spatial;
    int luma_log2wd, chroma_log2wd;
    int pic_sps_id;
    bool need_idr;
    bool error;                             /* bit reader failure */
    struct h264_slice slice;                /* being decoded */
    struct h264_slice pic;                  /* first slice of the picture */
};

/* ---- Power, reset ---- */

static void vpu_power(bool on)
{
    clockgate_enable(CLOCKGATE_H264, on);
    clockgate_enable(CLOCKGATE_H264_2, on);
}

static bool wait_reset_idle(void)
{
    for (int i = 0; i <= POLL_LIMIT; i++)
        if (!(H264_RD(H264_RESET) & H264_RESET_BUSY))
            return true;
    return false;
}

static bool reset_all(void)
{
    H264_WR(H264_RESET, H264_RD(H264_RESET) | H264_RESET_ALL);
    return wait_reset_idle();
}

/* Recovery after a failed slice: resets the decoding core only. */
static bool reset_core(void)
{
    H264_WR(H264_RESET, H264_RESET_CORE);
    for (int i = 0; i <= POLL_LIMIT; i++)
        if (H264_RD(H264_RESET) == 0)
            return true;
    return false;
}

/* Given at setup and after every slice. */
static void pulse_alt_ctrl(void)
{
    H264_WR(H264_ALT_CTRL, (H264_RD(H264_ALT_CTRL) & ~3) | 3);
    H264_WR(H264_ALT_CTRL, (H264_RD(H264_ALT_CTRL) & ~3) | 1);
}

static void init_registers(const struct vpu_h264 *v)
{
    H264_WR(H264_SLOT(H264_SLOT_WORK0), PHYS(v->work0) >> 10);
    H264_WR(H264_SLOT(H264_SLOT_WORK1), PHYS(v->work1) >> 10);
    H264_WR(H264_IRQ_EN, 1);
    H264_WR(H264_DMA_SLOT, H264_SLOT_BITSTREAM);
    H264_WR(H264_ERR_MASK, 0xff);
    pulse_alt_ctrl();
}

/* After a failed slice or a stuck parser: the core reset keeps the
 * configuration, the full reset needs it written again. */
static void recover(const struct vpu_h264 *v)
{
    if (!reset_core() && reset_all())
        init_registers(v);
}

/* ---- Bit reader ---- */

static uint32_t read_bits(int n)
{
    return H264_RD(H264_BITS(n));
}

static bool read_flag(void)
{
    return read_bits(1);
}

/* Decodes the next Exp-Golomb code without consuming it, then skips the
 * bits the result reports: the whole code (short form) or its leading
 * zeros (long form, the caller reads the rest). */
static uint32_t read_eg(struct vpu_h264 *v, int mode)
{
    H264_WR(H264_EG_MODE, mode);
    for (int i = 0; i <= POLL_LIMIT; i++)
    {
        uint32_t r = H264_RD(H264_EG_RESULT);
        if (r & H264_EG_READY)
        {
            if (r & 0x3f)
                read_bits(r & 0x3f);
            return r;
        }
    }
    v->error = true;
    return 0;
}

static uint32_t read_ue(struct vpu_h264 *v)
{
    uint32_t r = read_eg(v, H264_EG_UE);
    int zeros;

    if (!(r & H264_EG_LONG))
        return r >> 8;
    zeros = r & 0x3f;
    if (zeros > 31)
    {
        v->error = true;
        return 0;
    }
    /* marker bit and suffix */
    return read_bits(zeros + 1) - 1;
}

static int read_se(struct vpu_h264 *v)
{
    uint32_t r = read_eg(v, H264_EG_SE);
    uint32_t k;
    int zeros;

    if (!(r & H264_EG_LONG))
        return (int32_t)r >> 8;
    zeros = r & 0x3f;
    if (zeros > 31)
    {
        v->error = true;
        return 0;
    }
    k = read_bits(zeros + 1) - 1;
    return (k & 1) ? (int)(k >> 1) + 1 : -(int)(k >> 1);
}

/* Iterate one complete Annex B access unit without copying it. Start codes
 * may have three or four bytes, with leading/trailing zero bytes. Emulation
 * prevention bytes stay in each NAL for the decoder's hardware bit reader.
 * Return 1 for a nonempty NAL, 0 at end, -1 for malformed framing. */
static int h264_annexb_next(const uint8_t *data, int size, int *position,
                           int *start, int *bytes)
{
    int i = *position, zeros = 0;
    if (i < 0 || i > size) return -1;
    if (i == size) return 0;
    while (i < size && data[i] == 0) { zeros++; i++; }
    if (zeros < 2 || i == size || data[i] != 1) return -1;
    *start = ++i;
    zeros = 0;
    while (i < size)
    {
        int end = size;
        if (size - i >= 64)
        {
            if (!((uintptr_t)(data + i) & 3))
            {
                /* Whole zero words extend padding; words without zeros
                 * cannot contain a start code. Inspect boundaries bytewise.
                 * Only read complete, aligned words inside this packet. */
                while (size - i >= 4)
                {
                    uint32_t word = *(const h264_scan_word *)(const void *)(data + i);
                    if (!word) zeros += 4;
                    else if (zeros || ((word - 0x01010101u) & ~word & 0x80808080u)) break;
                    i += 4;
                }
                if (i == size) break;
            }
            /* Zero-heavy escaped payloads gain little from word tests. Scan
             * a byte window before retrying, retaining cross-window zeros.
             * Unaligned input first advances to the next word boundary. */
            int misaligned = (uintptr_t)(data + i) & 3;
            int window = misaligned ? 4 - misaligned : 32;
            if (size - i > window) end = i + window;
        }
        for (; i < end; i++)
        {
            if (data[i] == 1 && zeros >= 2)
            {
                *position = i - zeros;
                *bytes = *position - *start;
                return *bytes > 0 ? 1 : -1;
            }
            zeros = data[i] == 0 ? zeros + 1 : 0;
        }
    }
    *position = size;
    *bytes = size - zeros - *start;
    return *bytes > 0 ? 1 : -1;
}

/* Hands one NAL unit (starting at its header byte) to the decoder and
 * returns the header byte, or -1. */
static int load_nal(const uint8_t *nal, int len)
{
    uint32_t addr = PHYS(nal);
    uint32_t r;
    int i;

    H264_WR(H264_RESET, (H264_RD(H264_RESET) & ~0xf) | H264_RESET_NAL);
    if (!wait_reset_idle())
        return -1;
    H264_WR(H264_SLOT(H264_SLOT_BITSTREAM),
            (H264_RD(H264_SLOT(H264_SLOT_BITSTREAM)) & 0xffc00000)
            | (addr >> 10));
    H264_WR(H264_DMA_START, (H264_RD(H264_DMA_START) & 0xff800000)
            | (addr & 0x3ff));
    H264_WR(H264_DMA_END, (H264_RD(H264_DMA_END) & 0xff800000)
            | ((addr & 0x3ff) + len));
    H264_WR(H264_NAL_HDR, H264_RD(H264_NAL_HDR) & ~0x1ff);
    H264_WR(H264_DMA_CFG0, (H264_RD(H264_DMA_CFG0) & 0xc0000000) | 0x20);
    H264_WR(H264_DMA_CFG1, (H264_RD(H264_DMA_CFG1) & 0xc0000000) | 8);
    H264_WR(H264_DMA_CTRL, H264_RD(H264_DMA_CTRL) | 1);
    H264_WR(H264_NAL_START, (H264_RD(H264_NAL_START) & ~0xfff)
            | H264_NAL_SEARCH);
    for (i = 0; i <= POLL_LIMIT; i++)
    {
        r = H264_RD(H264_NAL_HDR);
        if (r & H264_NAL_FOUND)
            return r & 0xff;
    }
    return -1;
}

/* ---- Parameter sets ---- */

static bool sps_fits(const struct vpu_h264 *v, const struct h264_sps *sps)
{
    return sps->wmb * 16 <= v->max_w && sps->hmb * 16 <= v->max_h &&
           sps->num_ref_frames <= v->num_stores - 2;
}

static void skip_hrd(struct vpu_h264 *v)
{
    int n = read_ue(v) + 1;                 /* cpb_cnt_minus1 */

    read_bits(8);                           /* bit_rate, cpb_size scale */
    for (int i = 0; i < n && i < 32 && !v->error; i++)
    {
        read_ue(v);
        read_ue(v);
        read_flag();
    }
    read_bits(20);                          /* delays and lengths */
}

/* Read past the VUI parameters; only max_num_reorder_frames is used.
 * Returns it, or -1 when the stream does not signal it. */
static int skip_vui(struct vpu_h264 *v)
{
    bool hrd;
    int reorder = -1;

    if (read_flag() && read_bits(8) == 255) /* aspect_ratio_idc */
        read_bits(32);                      /* sar_width, sar_height */
    if (read_flag())
        read_flag();                        /* overscan_appropriate */
    if (read_flag())                        /* video_signal_type */
    {
        read_bits(4);
        if (read_flag())
            read_bits(24);                  /* colour description */
    }
    if (read_flag())                        /* chroma_loc_info */
    {
        read_ue(v);
        read_ue(v);
    }
    if (read_flag())                        /* timing_info */
    {
        read_bits(32);
        read_bits(32);
        read_flag();
    }
    hrd = read_flag();
    if (hrd)
        skip_hrd(v);
    if (read_flag())
    {
        skip_hrd(v);
        hrd = true;
    }
    if (hrd)
        read_flag();                        /* low_delay_hrd */
    read_flag();                            /* pic_struct_present */
    if (read_flag())                        /* bitstream_restriction */
    {
        read_flag();
        for (int i = 0; i < 4; i++)
            read_ue(v);
        reorder = read_ue(v);               /* max_num_reorder_frames */
        read_ue(v);                         /* max_dec_frame_buffering */
    }
    return reorder;
}

/* scaling_list(): delta coded, in zigzag order. Returns the source. */
static int read_scaling_list(struct vpu_h264 *v, uint8_t *list, int n)
{
    int last = 8, next = 8;

    for (int j = 0; j < n; j++)
    {
        if (next != 0)
        {
            next = (last + read_se(v) + 256) & 0xff;
            if (j == 0 && next == 0)
                return SL_DEFAULT;
        }
        list[j] = next == 0 ? last : next;
        last = list[j];
    }
    return SL_LIST;
}

/* The scaling list part of a parameter set: n lists (6 4x4, then 8x8) */
static void read_scaling(struct vpu_h264 *v, struct scaling *sc, int n)
{
    sc->present = true;
    for (int i = 0; i < n && !v->error; i++)
    {
        if (!read_flag())
            sc->src[i] = SL_ABSENT;
        else if (i < 6)
            sc->src[i] = read_scaling_list(v, sc->list4[i], 16);
        else
            sc->src[i] = read_scaling_list(v, sc->list8[i - 6], 64);
    }
}

static int parse_sps(struct vpu_h264 *v)
{
    struct h264_sps sps;
    int profile, id, i, n;

    memset(&sps, 0, sizeof(sps));
    profile = read_bits(8);
    read_bits(16);                          /* constraint flags, level */
    id = read_ue(v);
    if ((profile != PROFILE_BASELINE && profile != PROFILE_MAIN &&
         profile != PROFILE_HIGH) || id >= MAX_SPS)
        return -1;
    sps.profile = profile;
    if (profile == PROFILE_HIGH)
    {
        if (read_ue(v) != 1 ||              /* chroma_format_idc: 4:2:0 */
            read_ue(v) != 0 || read_ue(v) != 0 || /* 8-bit luma, chroma */
            read_flag())                    /* lossless */
            return -1;
        if (read_flag())                    /* seq_scaling_matrix */
            read_scaling(v, &sps.scaling, 8);
    }
    sps.log2_max_frame_num = read_ue(v) + 4;
    sps.poc_type = read_ue(v);
    if (sps.poc_type == 0)
        sps.log2_max_poc_lsb = read_ue(v) + 4;
    else if (sps.poc_type == 1)
    {
        sps.delta_pic_order_always_zero = read_flag();
        sps.offset_for_non_ref_pic = read_se(v);
        sps.offset_for_top_to_bottom = read_se(v);
        n = read_ue(v);
        if (n > MAX_POC_CYCLE)
            return -1;
        sps.poc_cycle_len = n;
        for (i = 0; i < n && !v->error; i++)
            sps.offset_for_ref_frame[i] = read_se(v);
    }
    else if (sps.poc_type != 2)
        return -1;
    sps.num_ref_frames = read_ue(v);
    if (read_flag())                        /* gaps_in_frame_num_allowed */
        return -1;
    sps.wmb = read_ue(v) + 1;
    sps.hmb = read_ue(v) + 1;
    if (!read_flag())                       /* frame_mbs_only */
        return -1;
    sps.direct_8x8_inference = read_flag();
    if (read_flag())                        /* frame_cropping */
    {
        sps.crop_left = read_ue(v) * 2;
        sps.crop_right = read_ue(v) * 2;
        sps.crop_top = read_ue(v) * 2;
        sps.crop_bottom = read_ue(v) * 2;
    }
    sps.reorder = read_flag() ? skip_vui(v) : -1;

    if (v->error || sps.log2_max_frame_num > 16 ||
        sps.log2_max_poc_lsb > 16 || sps.num_ref_frames > MAX_REF_FRAMES ||
        sps.wmb > MAX_WIDTH / 16 || sps.hmb > MAX_HEIGHT / 16 ||
        sps.wmb * sps.hmb > MAX_FRAME_MBS ||
        sps.crop_left + sps.crop_right >= sps.wmb * 16 ||
        sps.crop_top + sps.crop_bottom >= sps.hmb * 16 ||
        !sps_fits(v, &sps))
        return -1;

    sps.valid = true;
    v->sps[id] = sps;
    return 0;
}

static int parse_pps(struct vpu_h264 *v)
{
    struct h264_pps pps;
    int id, sps_id;

    memset(&pps, 0, sizeof(pps));
    id = read_ue(v);
    sps_id = read_ue(v);
    if (id >= MAX_PPS || sps_id >= MAX_SPS || v->error)
        return -1;
    pps.sps_id = sps_id;
    pps.cabac = read_flag();
    pps.bottom_field_pic_order = read_flag();
    if (read_ue(v) != 0)                    /* num_slice_groups_minus1 */
        return -1;
    pps.num_ref_idx_default[0] = read_ue(v) + 1;
    pps.num_ref_idx_default[1] = read_ue(v) + 1;
    pps.weighted_pred = read_flag();
    pps.weighted_bipred = read_bits(2);
    pps.pic_init_qp = 26 + read_se(v);
    read_se(v);                             /* pic_init_qs_minus26 */
    pps.chroma_qp_offset = read_se(v);
    pps.deblocking_control = read_flag();
    pps.constrained_intra = read_flag();
    pps.redundant_pic_cnt = read_flag();
    pps.chroma_qp_offset2 = pps.chroma_qp_offset;
    /* the High profile extension, if more data follows */
    if ((H264_RD(H264_BITS_STATE) & H264_BITS_MORE) ||
        H264_RD(H264_BITS_PEEK) != 0x80000000)
    {
        pps.transform_8x8 = read_flag();
        if (read_flag())                    /* pic_scaling_matrix */
            read_scaling(v, &pps.scaling, pps.transform_8x8 ? 8 : 6);
        pps.chroma_qp_offset2 = read_se(v);
    }

    if (v->error || pps.num_ref_idx_default[0] > MAX_SLICE_REFS ||
        pps.num_ref_idx_default[1] > MAX_SLICE_REFS ||
        pps.weighted_bipred > 2 ||
        pps.pic_init_qp < 0 || pps.pic_init_qp > 51 ||
        pps.chroma_qp_offset < -12 || pps.chroma_qp_offset > 12 ||
        pps.chroma_qp_offset2 < -12 || pps.chroma_qp_offset2 > 12)
        return -1;

    pps.valid = true;
    v->pps[id] = pps;
    return 0;
}

/* ---- Reference lists and marking ---- */

static int max_frame_num(const struct vpu_h264 *v)
{
    return 1 << v->act_sps->log2_max_frame_num;
}

static int pic_num(const struct vpu_h264 *v, int s, int frame_num)
{
    int n = v->store[s].frame_num;
    return n > frame_num ? n - max_frame_num(v) : n;
}

static int num_refs(const struct vpu_h264 *v)
{
    int n = 0;
    for (int i = 0; i < v->num_stores; i++)
        n += v->store[i].ref;
    return n;
}

/* List 0 of a P slice: short-term references by descending PicNum. */
static void init_list_p(struct vpu_h264 *v, struct h264_slice *sl)
{
    int *list = sl->list[0];
    int n = 0;

    for (int i = 0; i < v->num_stores; i++)
    {
        int j;

        if (!v->store[i].ref)
            continue;
        for (j = n; j > 0 && pic_num(v, list[j - 1], sl->frame_num) <
                             pic_num(v, i, sl->frame_num); j--)
            list[j] = list[j - 1];
        list[j] = i;
        n++;
    }
    sl->list_size[0] = MIN(n, sl->num_ref_idx[0]);
}

/* The lists of a B slice: references before the current picture by
 * descending POC, then those after it by ascending POC (list 0), or
 * the other way round (list 1). */
static void init_lists_b(struct vpu_h264 *v, struct h264_slice *sl)
{
    int sorted[MAX_STORES];
    int n = 0, before = 0;

    for (int i = 0; i < v->num_stores; i++)
    {
        int j;

        if (!v->store[i].ref)
            continue;
        for (j = n; j > 0 && v->store[sorted[j - 1]].poc > v->store[i].poc;
             j--)
            sorted[j] = sorted[j - 1];
        sorted[j] = i;
        n++;
    }
    while (before < n && v->store[sorted[before]].poc < v->cur_poc)
        before++;

    for (int i = 0; i < n; i++)
    {
        sl->list[0][i] = i < before ? sorted[before - 1 - i] : sorted[i];
        sl->list[1][i] = i < n - before ? sorted[before + i]
                                        : sorted[n - 1 - i];
    }
    /* list 1 must differ from list 0 when it has two or more entries */
    if (n > 1)
    {
        int i;

        for (i = 0; i < n && sl->list[0][i] == sl->list[1][i]; i++)
            ;
        if (i == n)
        {
            int t = sl->list[1][0];
            sl->list[1][0] = sl->list[1][1];
            sl->list[1][1] = t;
        }
    }
    sl->list_size[0] = MIN(n, sl->num_ref_idx[0]);
    sl->list_size[1] = MIN(n, sl->num_ref_idx[1]);
}

/* ref_pic_list_modification() of list l, read while the header is
 * parsed */
static int modify_list(struct vpu_h264 *v, struct h264_slice *sl, int l)
{
    int max_pic = max_frame_num(v);
    int pred = sl->frame_num;
    int idx = 0;
    int list[MAX_SLICE_REFS + 1];
    int num_ref_idx = sl->num_ref_idx[l];

    for (int i = 0; i <= MAX_SLICE_REFS; i++)
        list[i] = i < sl->list_size[l] ? sl->list[l][i] : -1;

    for (;;)
    {
        int op = read_ue(v);
        int diff, num, s, i, j;

        if (v->error || op > 3)
            return -1;
        if (op == 3)
            break;
        if (op == 2 || idx >= num_ref_idx)
            return -1;                      /* long-term pictures */
        diff = read_ue(v) + 1;
        if (diff > max_pic)
            return -1;
        if (op == 0)
            pred = pred - diff < 0 ? pred - diff + max_pic : pred - diff;
        else
            pred = pred + diff >= max_pic ? pred + diff - max_pic
                                          : pred + diff;
        num = pred > sl->frame_num ? pred - max_pic : pred;

        for (s = 0; s < v->num_stores; s++)
            if (v->store[s].ref && pic_num(v, s, sl->frame_num) == num)
                break;
        if (s == v->num_stores)
            return -1;
        for (i = num_ref_idx; i > idx; i--)
            list[i] = list[i - 1];
        list[idx++] = s;
        for (i = j = idx; i <= num_ref_idx; i++)
            if (list[i] != s)
                list[j++] = list[i];
    }

    for (int i = 0; i < num_ref_idx; i++)
    {
        if (list[i] < 0)
            return -1;
        sl->list[l][i] = list[i];
    }
    sl->list_size[l] = num_ref_idx;
    return 0;
}

/* Picture order count of a frame (8.2.1) */
static int decode_poc(struct vpu_h264 *v, const struct h264_slice *sl)
{
    const struct h264_sps *sps = v->act_sps;
    bool idr = sl->nal_type == NAL_IDR;
    int top, bottom;

    if (sps->poc_type == 0)
    {
        int max_lsb = 1 << sps->log2_max_poc_lsb;
        int msb;

        if (idr)
            v->prev_poc_msb = v->prev_poc_lsb = 0;
        if (sl->poc_lsb < v->prev_poc_lsb &&
            v->prev_poc_lsb - sl->poc_lsb >= max_lsb / 2)
            msb = v->prev_poc_msb + max_lsb;
        else if (sl->poc_lsb > v->prev_poc_lsb &&
                 sl->poc_lsb - v->prev_poc_lsb > max_lsb / 2)
            msb = v->prev_poc_msb - max_lsb;
        else
            msb = v->prev_poc_msb;
        top = msb + sl->poc_lsb;
        bottom = top + sl->delta_poc_bottom;
        v->poc_msb = msb;
    }
    else
    {
        int offset;

        if (idr)
            offset = 0;
        else if (v->prev_frame_num > sl->frame_num)
            offset = v->prev_frame_num_offset + max_frame_num(v);
        else
            offset = v->prev_frame_num_offset;
        v->frame_num_offset = offset;

        if (sps->poc_type == 2)
        {
            top = idr ? 0 : 2 * (offset + sl->frame_num) -
                            (sl->nal_ref_idc == 0);
            bottom = top;
        }
        else
        {
            int abs_num = sps->poc_cycle_len ? offset + sl->frame_num : 0;
            int expected = 0;

            if (sl->nal_ref_idc == 0 && abs_num > 0)
                abs_num--;
            if (abs_num > 0)
            {
                int cycle = (abs_num - 1) / sps->poc_cycle_len;
                int in_cycle = (abs_num - 1) % sps->poc_cycle_len;
                int delta = 0;

                for (int i = 0; i < sps->poc_cycle_len; i++)
                    delta += sps->offset_for_ref_frame[i];
                expected = cycle * delta;
                for (int i = 0; i <= in_cycle; i++)
                    expected += sps->offset_for_ref_frame[i];
            }
            if (sl->nal_ref_idc == 0)
                expected += sps->offset_for_non_ref_pic;
            top = expected + sl->delta_poc[0];
            bottom = top + sps->offset_for_top_to_bottom + sl->delta_poc[1];
        }
    }
    return MIN(top, bottom);
}

/* After a picture: the state the next picture's POC is derived from */
static void update_poc_state(struct vpu_h264 *v, const struct h264_slice *sl)
{
    if (v->act_sps->poc_type == 0)
    {
        if (sl->nal_ref_idc == 0)
            return;
        /* after operation 5 the frame counts as POC 0 */
        v->prev_poc_msb = sl->mmco5 ? 0 : v->poc_msb;
        v->prev_poc_lsb = sl->mmco5 ? 0 : sl->poc_lsb;
    }
    else
    {
        v->prev_frame_num_offset = sl->mmco5 ? 0 : v->frame_num_offset;
        v->prev_frame_num = sl->mmco5 ? 0 : sl->frame_num;
    }
}

/* dec_ref_pic_marking() of a reference picture, applied after decoding. */
static void mark_picture(struct vpu_h264 *v, const struct h264_slice *sl)
{
    struct frame_store *cur = &v->store[v->cur];
    int frame_num = sl->frame_num;
    int max_refs = MAX(v->act_sps->num_ref_frames, 1);
    int i, k;

    if (sl->nal_type == NAL_IDR)
    {
        for (i = 0; i < v->num_stores; i++)
            v->store[i].ref = false;
    }
    else if (sl->adaptive_marking)
    {
        for (k = 0; k < sl->mmco_count; k++)
        {
            if (sl->mmco_op[k] == 1)
            {
                int num = frame_num - sl->mmco_arg[k];
                for (i = 0; i < v->num_stores; i++)
                    if (v->store[i].ref &&
                        pic_num(v, i, sl->frame_num) == num)
                        v->store[i].ref = false;
            }
            else if (sl->mmco_op[k] == 5)
            {
                for (i = 0; i < v->num_stores; i++)
                    v->store[i].ref = false;
                frame_num = 0;
            }
            /* 2 and 4 concern long-term pictures, of which there are
             * none */
        }
    }

    /* sliding window; also bounds the DPB of a stream that marks too
     * many pictures adaptively */
    while (num_refs(v) >= max_refs)
    {
        int oldest = -1;
        for (i = 0; i < v->num_stores; i++)
            if (v->store[i].ref && (oldest < 0 ||
                pic_num(v, i, sl->frame_num) <
                pic_num(v, oldest, sl->frame_num)))
                oldest = i;
        v->store[oldest].ref = false;
    }

    cur->ref = true;
    cur->frame_num = frame_num;
    v->prev_ref_frame_num = frame_num;
}

/* ---- Slice header ---- */

/* pred_weight_table(): explicit weights, 1 << denominator and offset 0
 * where a reference has none */
static void read_weights(struct vpu_h264 *v, struct h264_slice *sl)
{
    int lists = sl->slice_type == SLICE_B ? 2 : 1;

    v->luma_log2wd = read_ue(v);
    v->chroma_log2wd = read_ue(v);
    for (int l = 0; l < lists; l++)
        for (int i = 0; i < sl->num_ref_idx[l] && !v->error; i++)
        {
            for (int c = 0; c < 3; c++)
            {
                sl->weight[l][i][c] = 1 << (c ? v->chroma_log2wd
                                              : v->luma_log2wd);
                sl->offset[l][i][c] = 0;
            }
            if (read_flag())
            {
                sl->weight[l][i][0] = read_se(v);
                sl->offset[l][i][0] = read_se(v);
            }
            if (read_flag())
                for (int c = 1; c < 3; c++)
                {
                    sl->weight[l][i][c] = read_se(v);
                    sl->offset[l][i][c] = read_se(v);
                }
        }
}

static int parse_slice_header(struct vpu_h264 *v, int hdr)
{
    struct h264_slice *sl = &v->slice;
    const struct h264_sps *sps;
    const struct h264_pps *pps;
    bool inter;

    sl->nal_type = hdr & 0x1f;
    sl->nal_ref_idc = (hdr >> 5) & 3;
    sl->first_mb = read_ue(v);
    sl->slice_type = read_ue(v);
    if (sl->slice_type > 4)
        sl->slice_type -= 5;
    sl->pps_id = read_ue(v);
    if (v->error || sl->pps_id >= MAX_PPS || !v->pps[sl->pps_id].valid ||
        sl->slice_type > SLICE_I ||
        (sl->nal_type == NAL_IDR && sl->slice_type != SLICE_I) ||
        (sl->nal_type == NAL_IDR && sl->nal_ref_idc == 0))
        return -1;
    pps = &v->pps[sl->pps_id];
    sps = &v->sps[pps->sps_id];
    if (!sps->valid)
        return -1;
    v->act_sps = sps;
    v->act_pps = pps;
    inter = sl->slice_type != SLICE_I;

    sl->frame_num = read_bits(sps->log2_max_frame_num);
    if (sl->nal_type == NAL_IDR)
        read_ue(v);                         /* idr_pic_id */
    sl->poc_lsb = 0;
    sl->delta_poc_bottom = 0;
    sl->delta_poc[0] = sl->delta_poc[1] = 0;
    if (sps->poc_type == 0)
    {
        sl->poc_lsb = read_bits(sps->log2_max_poc_lsb);
        if (pps->bottom_field_pic_order)
            sl->delta_poc_bottom = read_se(v);
    }
    else if (sps->poc_type == 1 && !sps->delta_pic_order_always_zero)
    {
        sl->delta_poc[0] = read_se(v);
        if (pps->bottom_field_pic_order)
            sl->delta_poc[1] = read_se(v);
    }
    if (pps->redundant_pic_cnt && read_ue(v) != 0)
        return 0;                           /* redundant slice: skip */
    if (v->cur < 0)                         /* first slice of a picture */
        v->cur_poc = decode_poc(v, sl);
    if (sl->slice_type == SLICE_B)
        v->direct_spatial = read_flag();

    sl->num_ref_idx[0] = pps->num_ref_idx_default[0];
    sl->num_ref_idx[1] = sl->slice_type == SLICE_B
                         ? pps->num_ref_idx_default[1] : 0;
    sl->list_size[0] = sl->list_size[1] = 0;
    sl->list_modification = false;
    if (inter)
    {
        if (read_flag())                    /* num_ref_idx_override */
        {
            sl->num_ref_idx[0] = read_ue(v) + 1;
            if (sl->slice_type == SLICE_B)
                sl->num_ref_idx[1] = read_ue(v) + 1;
        }
        if (v->error || sl->num_ref_idx[0] > MAX_SLICE_REFS ||
            sl->num_ref_idx[1] > MAX_SLICE_REFS)
            return -1;
        if (sl->slice_type == SLICE_B)
            init_lists_b(v, sl);
        else
            init_list_p(v, sl);
        for (int l = 0; l < (sl->slice_type == SLICE_B ? 2 : 1); l++)
        {
            if (read_flag())
            {
                sl->list_modification = true;
                if (modify_list(v, sl, l) < 0)
                    return -1;
            }
            if (sl->list_size[l] == 0)
                return -1;                  /* no reference picture */
        }
    }
    sl->weights = (pps->weighted_pred && sl->slice_type == SLICE_P) ||
                  (pps->weighted_bipred == 1 && sl->slice_type == SLICE_B);
    if (sl->weights)
        read_weights(v, sl);

    sl->long_term_reference = false;
    sl->no_output_of_prior_pics = false;
    sl->adaptive_marking = false;
    sl->mmco5 = false;
    sl->mmco_count = 0;
    if (sl->nal_ref_idc != 0)
    {
        if (sl->nal_type == NAL_IDR)
        {
            sl->no_output_of_prior_pics = read_flag();
            sl->long_term_reference = read_flag();
            if (sl->long_term_reference)
                return -1;
        }
        else if ((sl->adaptive_marking = read_flag()))
        {
            for (;;)
            {
                int op = read_ue(v);
                int arg = 0;

                if (v->error || op == 3 || op == 6 || op > 6)
                    return -1;              /* long-term marking */
                if (op == 0)
                    break;
                if (op == 1 || op == 2 || op == 4)
                    arg = read_ue(v) + (op == 1);
                if (sl->mmco_count >= (int)sizeof(sl->mmco_op) ||
                    arg > 0xffff)
                    return -1;
                sl->mmco5 |= op == 5;
                sl->mmco_op[sl->mmco_count] = op;
                sl->mmco_arg[sl->mmco_count++] = arg;
            }
        }
    }

    sl->cabac_init_idc = pps->cabac && inter ? read_ue(v) : 0;
    sl->qp = pps->pic_init_qp + read_se(v);
    sl->dbf_idc = 0;
    sl->dbf_alpha = 0;
    sl->dbf_beta = 0;
    if (pps->deblocking_control)
    {
        sl->dbf_idc = read_ue(v);
        if (sl->dbf_idc != 1)
        {
            sl->dbf_alpha = read_se(v) * 2;
            sl->dbf_beta = read_se(v) * 2;
        }
    }

    if (v->error || sl->qp < 0 || sl->qp > 51 || sl->dbf_idc > 2 ||
        sl->cabac_init_idc > 2 ||
        sl->dbf_alpha < -12 || sl->dbf_alpha > 12 ||
        sl->dbf_beta < -12 || sl->dbf_beta > 12 ||
        sl->first_mb >= sps->wmb * sps->hmb)
        return -1;
    return 1;
}

/* ---- Slice decoding ---- */

static int clip(int lo, int hi, int x)
{
    return x < lo ? lo : x > hi ? hi : x;
}

/* DistScaleFactor of a picture between the list 0 and list 1 ones
 * (8.4.1.2.3), or 1024 where they have the same POC */
static int dist_scale(int poc, int poc0, int poc1)
{
    int tb = clip(-128, 127, poc - poc0);
    int td = clip(-128, 127, poc1 - poc0);
    int tx;

    if (td == 0)
        return 1024;
    tx = (16384 + (td < 0 ? -td : td) / 2) / td;
    return clip(-1024, 1023, (tb * tx + 32) >> 6);
}

static void program_lists(const struct vpu_h264 *v,
                          const struct h264_slice *sl)
{
    /* the inverse map is indexed by the low luma slot bits */
    unsigned mask = v->num_stores <= 16 ? 0xf : 0x1f;
    int coloc = 0;

    for (int l = 0; l < 2; l++)
        for (int i = MAX_SLICE_REFS - 1; i >= 0; i--)
        {
            int s;

            if (i >= sl->list_size[l])
                continue;
            s = sl->list[l][i];
            H264_WR(H264_REFLIST(l, i), H264_SLOT_C(s) << 8 | H264_SLOT_Y(s));
            if (l == 0)
                H264_WR(H264_INVMAP(H264_SLOT_Y(s) & mask), i);
        }

    if (sl->list_size[1] > 0)
    {
        int poc1 = v->store[sl->list[1][0]].poc;

        for (int i = 0; i < sl->list_size[0]; i++)
            H264_WR(H264_DIST_SCALE(i),
                    dist_scale(v->cur_poc, v->store[sl->list[0][i]].poc,
                               poc1) & 0xfff);
        /* the colocated picture is a short-term frame */
        coloc = 0x0d | v->act_sps->direct_8x8_inference << 4 | 1 << 5;
    }
    H264_WR(H264_COLOC, (H264_RD(H264_COLOC) & ~0x3f) | coloc);
}

/* Implicit weight of the list 0 picture for a list 0 / list 1 pair
 * (8.4.2.3.1); the list 1 weight is 64 minus it */
static int implicit_weight(const struct vpu_h264 *v, int s0, int s1)
{
    int poc0 = v->store[s0].poc, poc1 = v->store[s1].poc;
    int w1;

    if (clip(-128, 127, poc1 - poc0) == 0)
        return 32;
    w1 = dist_scale(v->cur_poc, poc0, poc1) >> 2;
    return w1 < -64 || w1 > 128 ? 32 : 64 - w1;
}

/* Packed weight | offset << 8 for luma, two such pairs for chroma */
static uint32_t pack_weights(const struct h264_slice *sl, int l, int i,
                             int group)
{
    if (group == 0)
        return (sl->weight[l][i][0] & 0xff) |
               (sl->offset[l][i][0] & 0xff) << 8;
    return (sl->weight[l][i][1] & 0xff) | (sl->offset[l][i][1] & 0xff) << 8 |
           (sl->weight[l][i][2] & 0xff) << 16 |
           (uint32_t)(sl->offset[l][i][2] & 0xff) << 24;
}

/* The weight tables: explicit weights of a P slice (index group << 5 |
 * ref) or a B slice (list << 6 | group << 5 | ref), or the implicit list
 * 0 weights of a B slice, four per word (list 1 ref << 3 | list 0 ref /
 * 4). A flag bit marks each weight of 128, which needs nine bits. */
static void program_weights(struct vpu_h264 *v, const struct h264_slice *sl)
{
    int n0 = sl->num_ref_idx[0], n1 = sl->num_ref_idx[1];
    int n = MAX(n0, n1);

    if (sl->slice_type == SLICE_P)
    {
        for (int g = 0; g < 2; g++)
            for (int i = 0; i < n; i++)
                H264_WR(H264_WEIGHT(g << 5 | i), pack_weights(sl, 0, i, g));
    }
    else if (v->act_pps->weighted_bipred == 1)
    {
        for (int l = 0; l < 2; l++)
            for (int g = 0; g < 2; g++)
                for (int i = 0; i < n; i++)
                {
                    int k = l << 6 | g << 5 | i;
                    uint32_t f = g == 0 ? sl->weight[l][i][0] == 128
                                        : (sl->weight[l][i][1] == 128) |
                                          (sl->weight[l][i][2] == 128) << 1;

                    H264_WR(H264_WEIGHT(k), pack_weights(sl, l, i, g));
                    H264_WR(H264_WEIGHT_FLAGS(k), f);
                }
    }
    else if (v->act_pps->weighted_bipred == 2)
    {
        v->luma_log2wd = v->chroma_log2wd = 5;
        for (int j = 0; j < n1; j++)
            for (int i = 0; i < n0; i += 4)
            {
                uint32_t word = 0, flags = 0;

                for (int k = 0; k < 4 && i + k < n0; k++)
                {
                    int w = implicit_weight(v, sl->list[0][i + k],
                                            sl->list[1][j]);
                    word |= (uint32_t)(w & 0xff) << (8 * k);
                    flags |= (uint32_t)(w == 128) << k;
                }
                H264_WR(H264_WEIGHT(j << 3 | i / 4), word);
                H264_WR(H264_WEIGHT_FLAGS(j << 3 | i / 4), flags);
            }
    }
}

/* Default scaling lists (Table 7-3), zigzag order */
static const uint8_t default4[2][16] =
{
    { 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42 },
    { 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34 },
};
static const uint8_t default8[2][64] =
{
    { 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
      23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
      27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
      31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42 },
    { 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
      21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
      24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
      27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35 },
};
static const uint8_t raster_to_zigzag4[16] =
{
    0, 1, 5, 6, 2, 4, 7, 12, 3, 8, 11, 13, 9, 10, 14, 15,
};
static const uint8_t raster_to_zigzag8[64] =
{
    0, 1, 5, 6, 14, 15, 27, 28, 2, 4, 7, 13, 16, 26, 29, 42,
    3, 8, 12, 17, 25, 30, 41, 43, 9, 11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54, 20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61, 35, 36, 48, 49, 57, 58, 62, 63,
};

/* The list a parameter set gives for list i (zigzag order), applying
 * fall-back rule A, or rule B with the sequence-level lists 'seq' */
static const uint8_t *scaling_list(const struct scaling *sc, int i,
                                   const uint8_t *const *seq,
                                   const uint8_t *const *prev)
{
    bool intra = i < 3 || i == 6;

    if (sc->src[i] == SL_LIST)
        return i < 6 ? sc->list4[i] : sc->list8[i - 6];
    if (sc->src[i] == SL_ABSENT)
    {
        if (i != 0 && i != 3 && i < 6)
            return prev[i - 1];
        if (seq)
            return seq[i];
    }
    return i < 6 ? default4[!intra] : default8[!intra];
}

/* The scaling lists of the picture, in raster order (7.4.2.1.1) */
static void program_scaling(const struct vpu_h264 *v)
{
    const struct scaling *sps = &v->act_sps->scaling;
    const struct scaling *pps = &v->act_pps->scaling;
    const uint8_t *seq[8], *pic[8];
    static const uint8_t flat[64] =
    {
        16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
        16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
        16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
        16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
    };

    for (int i = 0; i < 8; i++)
        seq[i] = sps->present ? scaling_list(sps, i, NULL, seq) : flat;
    for (int i = 0; i < 8; i++)
        pic[i] = pps->present
                 ? scaling_list(pps, i, sps->present ? seq : NULL, pic)
                 : seq[i];

    for (int l = 0; l < 2; l++)
        for (int k = 0; k < 64; k++)
        {
            int j = raster_to_zigzag8[k];
            H264_WR(H264_SCALE8(l, k), pic[6 + l][j]);
        }
    for (int l = 0; l < 6; l++)
        for (int k = 0; k < 16; k++)
        {
            int j = raster_to_zigzag4[k];
            H264_WR(H264_SCALE4(l, k), pic[l][j]);
        }
}

static void program_slice(struct vpu_h264 *v, const struct h264_slice *sl,
                          bool new_picture)
{
    const struct h264_sps *sps = v->act_sps;
    const struct h264_pps *pps = v->act_pps;
    int cqp = pps->chroma_qp_offset & 0x1f;
    int cqp2 = pps->chroma_qp_offset2 & 0x1f;
    bool b = sl->slice_type == SLICE_B;
    int s = v->cur;

    if (new_picture)
    {
        if (sps->profile == PROFILE_HIGH)
            program_scaling(v);
        H264_WR(H264_FIRST_MB_Y, 0);
        H264_WR(H264_FIRST_MB_X, 0);
    }
    else
    {
        H264_WR(H264_FIRST_MB_Y, sl->first_mb / sps->wmb);
        H264_WR(H264_FIRST_MB_X, sl->first_mb % sps->wmb);
    }

    if ((b && pps->weighted_bipred == 1) ||
        (pps->weighted_pred && sl->slice_type != SLICE_I) ||
        (b && pps->weighted_bipred == 2 &&
         (new_picture || sl->list_modification)))
        program_weights(v, sl);
    H264_WR(H264_CABAC_IDC, sl->cabac_init_idc);
    /* the lists are reprogrammed when the slice type changes, and for
     * every slice that modifies them */
    if (new_picture || sl->slice_type != v->prev_slice_type ||
        sl->list_modification)
        program_lists(v, sl);

    H264_WR(H264_FIELD_PIC, 0);
    H264_WR(H264_TOP_FIELD, 1);
    H264_WR(H264_DIRECT_SPATIAL, v->direct_spatial);
    H264_WR(H264_MBAFF, 0);
    H264_WR(H264_CONSTR_INTRA, pps->constrained_intra);
    H264_WR(H264_NAL_REF, sl->nal_ref_idc != 0);
    H264_WR(H264_CABAC, pps->cabac);
    H264_WR(H264_CHROMA_QP, cqp | cqp2 << 5);
    H264_WR(H264_SLICE_QP, sl->qp);
    H264_WR(H264_SLICE_TYPE, sl->slice_type);
    H264_WR(H264_WIDTH_MBS, sps->wmb);
    H264_WR(H264_HEIGHT_MBS, sps->hmb);
    H264_WR(H264_NUM_REF_L0, sl->num_ref_idx[0] - 1);
    H264_WR(H264_NUM_REF_L1, sl->num_ref_idx[1] - 1);
    H264_WR(H264_WEIGHTED_PRED, pps->weighted_pred);
    H264_WR(H264_WEIGHTED_BIPRED, pps->weighted_bipred);
    H264_WR(H264_LUMA_LOG2WD, v->luma_log2wd);
    H264_WR(H264_CHROMA_LOG2WD, v->chroma_log2wd);
    H264_WR(H264_DBF_IDC, sl->dbf_idc);
    H264_WR(H264_DBF_ALPHA, sl->dbf_alpha);
    H264_WR(H264_DBF_BETA, sl->dbf_beta);
    H264_WR(H264_MV_SLOTS, H264_SLOT_MV(s)
                           | (b ? H264_SLOT_MV(sl->list[1][0]) << 8 : 0)
                           | H264_SLOT_WORK0 << 16 | H264_SLOT_WORK1 << 24);
    H264_WR(H264_OUT_SLOTS, H264_SLOT_C(s) << 8 | H264_SLOT_Y(s));
    H264_WR(H264_FORMAT, (sps->profile == PROFILE_HIGH) | 1 << 1
                         | pps->transform_8x8 << 3);
    /* alternate output slots of Baseline streams, unused (H264_POSTFILTER
     * stays 0) */
    if (sps->profile == PROFILE_BASELINE && (sl->dbf_idc & 1))
        H264_WR(H264_ALT_SLOTS, SLOT_ALT_C(s) << 8 | SLOT_ALT_Y(s));
}

static void program_frame_store(const struct vpu_h264 *v)
{
    const struct frame_store *fs = &v->store[v->cur];

    H264_WR(H264_POSTFILTER, 0);
    H264_WR(H264_SLOT(H264_SLOT_Y(v->cur)), PHYS(fs->y) >> 10);
    H264_WR(H264_SLOT(H264_SLOT_C(v->cur)), PHYS(fs->c) >> 10);
    H264_WR(H264_SLOT(H264_SLOT_MV(v->cur)), PHYS(fs->mv) >> 10);
}

/* Starts the slice data decode and waits for its interrupt. */
static int run_slice(void)
{
    uint32_t status;
    int ret;

    H264_WR(H264_EG_MODE, 0);
    vpu_irq_arm();
    H264_WR(H264_START, 1);
    ret = vpu_irq_wait(SLICE_TIMEOUT);

    status = H264_RD(H264_STATUS);
    H264_WR(H264_STATUS, status);
    H264_WR(H264_IRQ_ACK, 0);
    H264_WR(H264_BITS_STATE, 0);
    pulse_alt_ctrl();
    return ret == OBJ_WAIT_SUCCEEDED && !(status & H264_STATUS_ERRORS)
           ? 0 : -1;
}

/* A store neither referenced nor waiting for output; the last output
 * picture only if there is no other */
static int pick_store(const struct vpu_h264 *v)
{
    int fallback = -1;

    for (int i = 0; i < v->num_stores; i++)
    {
        if (v->store[i].ref || v->store[i].waiting)
            continue;
        if (i != v->last_out)
            return i;
        fallback = i;
    }
    return fallback;
}

static void drop_waiting(struct vpu_h264 *v)
{
    for (int i = 0; i < v->num_stores; i++)
        v->store[i].waiting = false;
}

/* The pictures a stream may decode before an earlier one is output.
 * One store is being decoded and one is on the display; a full set of
 * stores outputs early (output_picture), so references need no share. */
static int reorder_depth(const struct vpu_h264 *v, const struct h264_sps *sps)
{
    int limit = v->num_stores - 2, depth;

    if (sps->reorder >= 0)
        depth = sps->reorder;
    else if (sps->profile == PROFILE_BASELINE || sps->poc_type == 2)
        depth = 0;                          /* no B pictures */
    else
        depth = MIN(MAX_DPB_MBS / (sps->wmb * sps->hmb), MAX_REF_FRAMES);
    return MIN(MAX(depth, v->reorder_min), limit);
}

/* Queues the decoded picture for output and outputs the earliest one
 * once more than the reordering depth wait, or when no store would be
 * left for the next picture. A picture ordered before one already
 * output came too late: it is not shown, and the depth grows so the
 * rest of the stream keeps its order. Returns the store output, or -1. */
static int output_picture(struct vpu_h264 *v)
{
    int waiting = 0, free = 0, first = -1;

    if (v->cur >= 0)
    {
        struct frame_store *cur = &v->store[v->cur];

        if (v->have_output && cur->epoch == v->last_out_epoch &&
            cur->poc <= v->last_out_poc)
        {
            if (v->reorder < v->num_stores - 2)
                v->reorder_min = v->reorder = v->reorder + 1;
        }
        else
            cur->waiting = true;
    }
    for (int i = 0; i < v->num_stores; i++)
    {
        const struct frame_store *fs = &v->store[i];

        if (!fs->waiting)
        {
            free += !fs->ref && i != v->last_out;
            continue;
        }
        waiting++;
        if (first < 0 || fs->epoch < v->store[first].epoch ||
            (fs->epoch == v->store[first].epoch &&
             fs->poc < v->store[first].poc))
            first = i;
    }
    if (!waiting || (v->cur >= 0 && waiting <= v->reorder && free > 0))
        return -1;
    v->store[first].waiting = false;
    v->have_output = true;
    v->last_out_epoch = v->store[first].epoch;
    v->last_out_poc = v->store[first].poc;
    return first;
}

static int prepare_picture(struct vpu_h264 *v, const struct h264_slice *sl)
{
    const struct h264_sps *sps = v->act_sps;

    if (sl->first_mb != 0)
        return -1;
    if (sps->wmb * 16 != v->pic_w || sps->hmb * 16 != v->pic_h)
    {
        /* new picture size: only allowed at an IDR picture */
        if (sl->nal_type != NAL_IDR)
            return -1;
        v->pic_w = sps->wmb * 16;
        v->pic_h = sps->hmb * 16;
    }
    if (sl->nal_type != NAL_IDR &&
        sl->frame_num != v->prev_ref_frame_num &&
        sl->frame_num != (v->prev_ref_frame_num + 1) % max_frame_num(v))
        return -1;                          /* lost pictures */
    if (sl->nal_type == NAL_IDR)
    {
        for (int i = 0; i < v->num_stores; i++)
            v->store[i].ref = false;
        if (sl->no_output_of_prior_pics)
            drop_waiting(v);
    }
    /* pictures before an IDR picture or memory management operation 5
     * are output first */
    if (sl->nal_type == NAL_IDR || sl->mmco5)
        v->epoch++;
    v->reorder = reorder_depth(v, sps);
    v->pic_sps_id = v->act_pps->sps_id;
    return 0;
}

static int start_picture(struct vpu_h264 *v, const struct h264_slice *sl)
{
    if (prepare_picture(v, sl) < 0)
        return -1;
    v->cur = pick_store(v);
    if (v->cur < 0)
        return -1;
    v->store[v->cur].poc = sl->mmco5 ? 0 : v->cur_poc;
    v->store[v->cur].epoch = v->epoch;
    program_frame_store(v);
    return 0;
}

/* Splits the interleaved chroma plane of a picture for the player. */
static void split_chroma(const struct vpu_h264 *v, int out)
{
    const struct frame_store *fs = &v->store[out];
    const uint32_t *src = (const uint32_t *)fs->c;
    uint16_t *u = (uint16_t *)v->cb;
    uint16_t *w = (uint16_t *)v->cr;
    int n = v->pic_w * v->pic_h / 8;        /* two pixel pairs per word */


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

/* ---- Public API ---- */

static void plane_sizes(int w, int h, int *y, int *c, int *mv)
{
    *y = ((h + 63) & ~63) * w;
    *c = ((h / 2 + 63) & ~63) * w;
    *mv = ((h / 4 + 63) & ~63) * w;
}

static int stores_for(int max_w, int max_h)
{
    int mbs = (max_w / 16) * (max_h / 16);
    return MIN(MAX_DPB_MBS / mbs, MAX_REF_FRAMES) + 3;
}

static bool size_ok(int w, int h)
{
    return w >= 16 && h >= 16 && w <= MAX_WIDTH && h <= MAX_HEIGHT &&
           !(w & 15) && !(h & 15) && (w / 16) * (h / 16) <= MAX_FRAME_MBS;
}

static size_t buf_size_stores(int max_w, int max_h, int stores)
{
    int y, c, mv;

    plane_sizes(max_w, max_h, &y, &c, &mv);
    return ALIGN_UP(sizeof(struct vpu_h264), BUF_ALIGN) +
           WORK0_SIZE + WORK1_SIZE + STAGING_SIZE + BUF_ALIGN +
           2 * ALIGN_UP(max_w * max_h / 4, BUF_ALIGN) +
           (size_t)stores * (y + c + mv) + BUF_ALIGN;
}

static size_t h264_buf_size(int max_w, int max_h)
{
    if (!size_ok(max_w, max_h))
        return 0;
    return buf_size_stores(max_w, max_h, stores_for(max_w, max_h));
}

static struct hw_video_decoder *h264_open(void *buf, size_t size,
                                          int max_w, int max_h)
{
    /* Validate before multiplication and the macroblock-count division. */
    if (!buf || !size_ok(max_w, max_h))
        return NULL;
    uint8_t *p = (uint8_t *)ALIGN_UP((uintptr_t)buf, BUF_ALIGN);
    struct vpu_h264 *v = (struct vpu_h264 *)p;
    size_t chroma = ALIGN_UP(max_w * max_h / 4, BUF_ALIGN);
    bool ok;

    /* A smaller buffer than buf_size holds fewer stores (at least three). */
    int stores = stores_for(max_w, max_h);
    while (stores >= 3 && size < buf_size_stores(max_w, max_h, stores))
        stores--;
    if (stores < 3)
        return NULL;

    memset(v, 0, sizeof(*v));
    p += ALIGN_UP(sizeof(*v), BUF_ALIGN);
    v->max_w = max_w;
    v->max_h = max_h;
    v->num_stores = stores;
    plane_sizes(max_w, max_h, &v->y_size, &v->c_size, &v->mv_size);
    v->work0 = p;   p += WORK0_SIZE;
    v->work1 = p;   p += WORK1_SIZE;
    v->staging = p; p += STAGING_SIZE + BUF_ALIGN;
    v->cb = p;      p += chroma;
    v->cr = p;      p += chroma;
    for (int i = 0; i < v->num_stores; i++)
    {
        v->store[i].y = p;  p += v->y_size;
        v->store[i].c = p;  p += v->c_size;
        v->store[i].mv = p; p += v->mv_size;
    }
    v->last_out = -1;
    v->cur = -1;
    v->prev_slice_type = -1;
    v->need_idr = true;

    /* the hardware owns the work buffers and frame stores from now on:
     * no dirty line of them may stay in the cache */
    memset(v->work0, 0, WORK0_SIZE + WORK1_SIZE);
    commit_discard_dcache();

    vpu_irq_init();
    vpu_power(true);
    VDEC_SELECT |= 1;
    ok = reset_all();
    if (ok)
        init_registers(v);
    vpu_power(false);
    return ok ? (struct hw_video_decoder *)v : NULL;
}

/* Copies a NAL unit into the staging buffer and loads it. */
static int stage_nal(struct vpu_h264 *v, const uint8_t *nal, int len)
{
    if (len < 1 || len > STAGING_SIZE)
        return -1;
    /* The DMA fetcher reads whole bursts. Never expose bytes left by a
     * previous (longer) NAL in the lookahead area. */
    vpu_stage_packet(v->staging, nal, len, BUF_ALIGN, &v->staging_size);
    commit_dcache_range(v->staging, len + BUF_ALIGN);
    return load_nal(v->staging, len);
}

static int parameter_set(struct vpu_h264 *v, int hdr)
{
    v->error = false;
    switch (hdr & 0x1f)
    {
        case NAL_SPS:
            return parse_sps(v);
        case NAL_PPS:
            return parse_pps(v);
        default:
            return -1;
    }
}

static int h264_configure(struct hw_video_decoder *h, const uint8_t *avcc,
                          int len)
{
    struct vpu_h264 *v = (struct vpu_h264 *)h;
    int pos, count, hdr, ret = 0;

    if (!v || !avcc || len < 4 || (avcc[0] == 1 && len < 7))
        return -1;

    vpu_power(true);
    if (avcc[0] != 1)
    {
        pos = 0;
        while (pos < len)
        {
            int start, n;
            if (h264_annexb_next(avcc, len, &pos, &start, &n) <= 0 ||
                (avcc[start] & 0x80)) { ret = -1; break; }
            int type = avcc[start] & 0x1f;
            if (type != NAL_SPS && type != NAL_PPS) continue;
            hdr = stage_nal(v, avcc + start, n);
            if (hdr < 0 || parameter_set(v, hdr) < 0) { ret = -1; break; }
        }
    }
    else
    {
        pos = 5;
        for (int list = 0; list < 2 && ret == 0; list++)
        {
            count = list == 0 ? avcc[pos++] & 0x1f : avcc[pos++];
            for (int i = 0; i < count; i++)
            {
                int n;

                if (pos + 2 > len)
                {
                    ret = -1;
                    break;
                }
                n = avcc[pos] << 8 | avcc[pos + 1];
                pos += 2;
                if (n < 2 || pos + n > len ||
                    (avcc[pos] & 0x1f) != (list == 0 ? NAL_SPS : NAL_PPS))
                {
                    ret = -1;
                    break;
                }
                hdr = stage_nal(v, avcc + pos, n);
                if (hdr < 0 || parameter_set(v, hdr) < 0)
                {
                    ret = -1;
                    break;
                }
                pos += n;
            }
            if (ret == 0 && list == 0 && pos >= len)
                ret = -1;
        }
    }
    vpu_power(false);

    if (ret == 0)
    {
        /* the first picture must be an IDR picture of a known size */
        ret = -1;
        for (int i = 0; i < MAX_PPS; i++)
            if (v->pps[i].valid && v->sps[v->pps[i].sps_id].valid)
                ret = 0;
    }
    return ret;
}

/* One NAL unit of an access unit; returns 1 after a decoded slice.
 * Negative results identify the failing stage: -1 input, -2 NAL fetch or
 * reset, -3 slice header, -4 picture setup, -5 inconsistent access unit,
 * -6 slice completion, -7 parameter set. */
static int decode_nal(struct vpu_h264 *v, const uint8_t *nal, int len)
{
    struct h264_slice *sl = &v->slice;
    bool new_picture;
    int hdr, type, ret;

    hdr = nal[0];
    if (hdr & 0x80)
        return -1;
    type = hdr & 0x1f;
    if (v->need_idr && type == NAL_SLICE)
        return 0;                           /* skipped, not loaded */

    /* SEI, delimiters and other ignored NALs need no DMA/bit-reader
     * transaction. Each consumed NAL resets the reader in load_nal(). */
    if (type != NAL_SLICE && type != NAL_IDR &&
        type != NAL_SPS && type != NAL_PPS)
        return 0;

    if (load_nal(nal, len) != hdr)
        return -2;
    if (type == NAL_SPS || type == NAL_PPS)
        return parameter_set(v, hdr) < 0 ? -7 : 0;

    v->error = false;
    ret = parse_slice_header(v, hdr);
    if (ret <= 0)
        return ret < 0 ? -3 : 0;

    new_picture = v->cur < 0;
    if (new_picture)
    {
        if (start_picture(v, sl) < 0)
            return -4;
        v->pic = *sl;
    }
    else if (sl->nal_type != v->pic.nal_type ||
             sl->frame_num != v->pic.frame_num ||
             (sl->nal_ref_idc != 0) != (v->pic.nal_ref_idc != 0) ||
             v->act_pps->sps_id != v->pic_sps_id)
        return -5;          /* an access unit holds one picture */

    program_slice(v, sl, new_picture);
    v->prev_slice_type = sl->slice_type;
    return run_slice() < 0 ? -6 : 1;
}

static int h264_decode_sample(struct hw_video_decoder *h,
                              const uint8_t *sample, int len,
                              int nalu_len_size)
{
    struct vpu_h264 *v = (struct vpu_h264 *)h;
    int pos = 0, ret = 0, out;

    if (!v || !sample || len <= 0 || len > STAGING_SIZE ||
        nalu_len_size < 0 || nalu_len_size > 4)
        return -1;

    /* the hardware fetches the NAL units from the staging copy */
    vpu_stage_packet(v->staging, sample, len, BUF_ALIGN, &v->staging_size);
    commit_dcache_range(v->staging, len + BUF_ALIGN);

    v->cur = -1;
    vpu_power(true);
    while (pos < len)
    {
        int start, n;
        if (nalu_len_size == 0)
        {
            if (h264_annexb_next(v->staging, len, &pos, &start, &n) <= 0)
            { ret = -1; break; }
        }
        else
        {
            uint32_t length = 0;
            if (pos + nalu_len_size > len) { ret = -1; break; }
            for (int i = 0; i < nalu_len_size; i++)
                length = length << 8 | v->staging[pos + i];
            pos += nalu_len_size;
            if (length < 1 || length > (uint32_t)(len - pos))
            { ret = -1; break; }
            start = pos;
            n = length;
            pos += n;
        }
        ret = decode_nal(v, v->staging + start, n);
        if (ret < 0) break;
    }
    if (ret < 0)
        recover(v);
    vpu_power(false);

    if (ret < 0 || pos != len)
    {
        /* resume at the next IDR picture */
        v->need_idr = true;
        v->cur = -1;
        drop_waiting(v);
        return ret < 0 ? ret : -1;
    }
    if (v->cur < 0)
        return 0;

    v->need_idr = false;
    if (v->pic.nal_ref_idc != 0)
        mark_picture(v, &v->pic);
    update_poc_state(v, &v->pic);
    out = output_picture(v);
    v->cur = -1;
    if (out < 0)
        return 0;
    v->last_out = out;
    discard_dcache_range(v->store[out].y, v->y_size);
    discard_dcache_range(v->store[out].c, v->c_size);
    return 1;
}

static void h264_get_frame(const struct hw_video_decoder *d,
                           const uint8_t **y, const uint8_t **cb,
                           const uint8_t **cr, int *w, int *h, int *stride)
{
    const struct vpu_h264 *v = (const struct vpu_h264 *)d;
    const struct h264_sps *sps = v->act_sps;
    int luma = 0, chroma = 0;
    int out = v->last_out < 0 ? 0 : v->last_out;

    split_chroma(v, out);

    if (sps)
    {
        luma = sps->crop_top * v->pic_w + sps->crop_left;
        chroma = (sps->crop_top / 2) * (v->pic_w / 2) + sps->crop_left / 2;
    }
    if (y)
        *y = v->store[out].y + luma;
    if (cb)
        *cb = v->cb + chroma;
    if (cr)
        *cr = v->cr + chroma;
    if (w)
        *w = sps ? v->pic_w - sps->crop_left - sps->crop_right : 0;
    if (h)
        *h = sps ? v->pic_h - sps->crop_top - sps->crop_bottom : 0;
    if (stride)
        *stride = v->pic_w;
}

static int h264_native(const struct hw_video_decoder *h,
                           struct hw_video_frame *frame)
{
    const struct vpu_h264 *v = (const struct vpu_h264 *)h;
    const struct h264_sps *sps = v->act_sps;
    if (v->last_out < 0 || !sps)
        return -1;
    int crop = sps->crop_top * v->pic_w + sps->crop_left;
    frame->plane[0] = v->store[v->last_out].y + crop;
    frame->plane[1] = v->store[v->last_out].c +
        (sps->crop_top / 2) * v->pic_w + sps->crop_left;
    frame->stride[0] = frame->stride[1] = v->pic_w;
    frame->width = v->pic_w - sps->crop_left - sps->crop_right;
    frame->height = v->pic_h - sps->crop_top - sps->crop_bottom;
    frame->plane[2] = NULL;
    frame->stride[2] = 0;
    frame->format = CHROMA_CB_FIRST ? HW_VIDEO_NV12 : HW_VIDEO_NV21;
    return 0;
}

static int h264_drain(struct hw_video_decoder *h)
{
    struct vpu_h264 *v = (struct vpu_h264 *)h;
    int out = output_picture(v);
    if (out < 0)
        return 0;
    v->last_out = out;
    discard_dcache_range(v->store[out].y, v->y_size);
    discard_dcache_range(v->store[out].c, v->c_size);
    return 1;
}

static void h264_close(struct hw_video_decoder *h)
{
    if (!h)
        return;
    vpu_irq_disable();
    vpu_power(false);
}

const struct hw_video_decoder_api vpu_h264_api =
{
    .buf_size = h264_buf_size,
    .open = h264_open,
    .configure = h264_configure,
    .decode_sample = h264_decode_sample,
    .get_frame = h264_get_frame,
    .close = h264_close,
    .get_native_frame = h264_native,
    .drain = h264_drain,
};
