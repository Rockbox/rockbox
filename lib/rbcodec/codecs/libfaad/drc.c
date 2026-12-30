/*
** FAAD2 - Freeware Advanced Audio (AAC) Decoder including SBR decoding
** Copyright (C) 2003-2004 M. Bakker, Ahead Software AG, http://www.nero.com
**  
** This program is free software; you can redistribute it and/or modify
** it under the terms of the GNU General Public License as published by
** the Free Software Foundation; either version 2 of the License, or
** (at your option) any later version.
** 
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
** 
** You should have received a copy of the GNU General Public License
** along with this program; if not, write to the Free Software 
** Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
**
** Any non-GPL usage of this software or parts of this software is strictly
** forbidden.
**
** Commercial non-GPL licensing of this software is possible.
** For more info contact Ahead Software through Mpeg4AAClicense@nero.com.
**
**/

#include "common.h"
#include "structs.h"

#include <stdlib.h>
#include <string.h>
#include "syntax.h"
#include "drc.h"

/* static variables */
static drc_info s_drc_info;

drc_info *drc_init(real_t cut, real_t boost)
{
    drc_info *drc = &s_drc_info;
    memset(drc, 0, sizeof(drc_info));

    drc->ctrl1 = cut;
    drc->ctrl2 = boost;

    drc->num_bands = 1;
    drc->band_top[0] = 1024/4 - 1;
    drc->dyn_rng_sgn[0] = 1;
    drc->dyn_rng_ctl[0] = 0;

    /* No level adjustment until the stream sends a program reference level */
    drc->prog_ref_level = DRC_REF_LEVEL;

    return drc;
}

#ifdef FIXED_POINT
static real_t drc_pow2_table[] =
{
    COEF_CONST(0.5146511183),
    COEF_CONST(0.5297315472),
    COEF_CONST(0.5452538663),
    COEF_CONST(0.5612310242),
    COEF_CONST(0.5776763484),
    COEF_CONST(0.5946035575),
    COEF_CONST(0.6120267717),
    COEF_CONST(0.6299605249),
    COEF_CONST(0.6484197773),
    COEF_CONST(0.6674199271),
    COEF_CONST(0.6869768237),
    COEF_CONST(0.7071067812),
    COEF_CONST(0.7278265914),
    COEF_CONST(0.7491535384),
    COEF_CONST(0.7711054127),
    COEF_CONST(0.7937005260),
    COEF_CONST(0.8169577266),
    COEF_CONST(0.8408964153),
    COEF_CONST(0.8655365610),
    COEF_CONST(0.8908987181),
    COEF_CONST(0.9170040432),
    COEF_CONST(0.9438743127),
    COEF_CONST(0.9715319412),
    COEF_CONST(1.0000000000),
    COEF_CONST(1.0293022366),
    COEF_CONST(1.0594630944),
    COEF_CONST(1.0905077327),
    COEF_CONST(1.1224620483),
    COEF_CONST(1.1553526969),
    COEF_CONST(1.1892071150),
    COEF_CONST(1.2240535433),
    COEF_CONST(1.2599210499),
    COEF_CONST(1.2968395547),
    COEF_CONST(1.3348398542),
    COEF_CONST(1.3739536475),
    COEF_CONST(1.4142135624),
    COEF_CONST(1.4556531828),
    COEF_CONST(1.4983070769),
    COEF_CONST(1.5422108254),
    COEF_CONST(1.5874010520),
    COEF_CONST(1.6339154532),
    COEF_CONST(1.6817928305),
    COEF_CONST(1.7310731220),
    COEF_CONST(1.7817974363),
    COEF_CONST(1.8340080864),
    COEF_CONST(1.8877486254),
    COEF_CONST(1.9430638823)
};
#endif

/* DRC gain factor in steps of 1/24 octave (0.25 dB).  The sign applies to the
 * dynamic range control only, not to the level. */
static int32_t drc_band_gain(const drc_info *drc, uint16_t bd)
{
    int32_t gain = drc->dyn_rng_sgn[bd] ? -drc->dyn_rng_ctl[bd] : drc->dyn_rng_ctl[bd];

    return gain - (DRC_REF_LEVEL - drc->prog_ref_level);
}

void drc_decode(drc_info *drc, real_t *spec)
{
    uint16_t i, bd, top;
#ifdef FIXED_POINT
    int32_t gain, exp, frac;
#else
    real_t factor, exp;
#endif
    uint16_t bottom = 0;

    if (drc->num_bands == 1)
        drc->band_top[0] = 1024/4 - 1;

    for (bd = 0; bd < drc->num_bands; bd++)
    {
        top = 4 * (drc->band_top[bd] + 1);

#ifndef FIXED_POINT
        /* Decode DRC gain factor */
        if (drc->dyn_rng_sgn[bd])  /* compress */
            exp = ((-drc->ctrl1 * drc->dyn_rng_ctl[bd]) - (DRC_REF_LEVEL - drc->prog_ref_level))/REAL_CONST(24.0);
        else /* boost */
            exp = ((drc->ctrl2 * drc->dyn_rng_ctl[bd]) - (DRC_REF_LEVEL - drc->prog_ref_level))/REAL_CONST(24.0);
        factor = (real_t)pow(2.0, exp);

        /* Apply gain factor */
        for (i = bottom; i < top; i++)
            spec[i] *= factor;
#else
        /* Decode DRC gain factor */
        gain = drc_band_gain(drc, bd);
        exp = gain / 24;
        frac = gain % 24;

        /* Apply gain factor */
        if (exp < 0)
        {
            for (i = bottom; i < top; i++)
            {
                spec[i] >>= -exp;
                if (frac)
                    spec[i] = MUL_C(spec[i],drc_pow2_table[frac+23]);
            }
        } else {
            for (i = bottom; i < top; i++)
            {
                spec[i] <<= exp;
                if (frac)
                    spec[i] = MUL_C(spec[i],drc_pow2_table[frac+23]);
            }
        }
#endif

        bottom = top;
    }
}

#ifdef SBR_DEC
/* The new frame's gain fades in over one frame, like the overlap of the
 * core's windows, starting at this slot of the synthesis: 6 slots of buffered
 * subbands and 4 of delay in the analysis filter. */
#define DRC_SBR_DELAY 10

void drc_sbr_new_frame(drc_info *drc, sbr_info *sbr, uint8_t ch, uint8_t excluded)
{
    int16_t (*gain)[32] = sbr->drc_gain[ch];
    uint16_t lines = sbr->frame_len / 32; /* spectral lines per QMF band */
    uint16_t bd, top, k = 0;

    memmove(gain[1], gain[0], 2*sizeof(gain[0]));

    if (excluded)
    {
        memset(gain[0], 0, sizeof(gain[0]));
        return;
    }

    for (bd = 0; bd < drc->num_bands; bd++)
    {
        /* The last band also covers everything above it */
        if (bd == drc->num_bands - 1)
            top = 32;
        else
            top = min(4 * (drc->band_top[bd] + 1) / lines, 32);

        for (; k < top; k++)
            gain[0][k] = drc_band_gain(drc, bd);
    }
}

uint8_t drc_sbr_active(const sbr_info *sbr, uint8_t ch)
{
    uint8_t i, k;

    for (i = 0; i < 3; i++)
    {
        for (k = 0; k < 32; k++)
        {
            if (sbr->drc_gain[ch][i][k])
                return 1;
        }
    }

    return 0;
}

/* Gain in 1/24 octave to a factor for MUL_Q2 */
static real_t drc_factor(int32_t gain)
{
#ifndef FIXED_POINT
    return (real_t)pow(2.0, gain/REAL_CONST(24.0));
#else
    int32_t shift = COEF_BITS - Q2_BITS - gain / 24;
    real_t factor = drc_pow2_table[gain % 24 + 23];

    return (shift >= 0) ? factor >> shift : factor << -shift;
#endif
}

void drc_sbr_decode(const sbr_info *sbr, uint8_t ch, qmf_t X[MAX_NTSR][64])
{
    const int16_t (*gain)[32] = sbr->drc_gain[ch];
    uint8_t slots = sbr->numTimeSlotsRate;
    uint8_t k, l;

    for (k = 0; k < 64; k++)
    {
        /* The bands above the core's range follow its highest one */
        uint8_t b = min(k, 31);
        real_t prev, factor, step;

        if (!gain[0][b] && !gain[1][b] && !gain[2][b])
            continue;

        /* End of the fade to the previous frame's gain */
        prev = drc_factor(gain[1][b]);
        factor = drc_factor(gain[2][b]);
        step = (prev - factor) / slots;
        factor += step * (slots - DRC_SBR_DELAY);

        for (l = 0; l < slots; l++)
        {
            if (l == DRC_SBR_DELAY)
            {
                /* Start of the fade to this frame's gain */
                factor = prev;
                step = (drc_factor(gain[0][b]) - prev) / slots;
            }

            QMF_RE(X[l][k]) = MUL_Q2(QMF_RE(X[l][k]), factor);
#ifndef SBR_LOW_POWER
            QMF_IM(X[l][k]) = MUL_Q2(QMF_IM(X[l][k]), factor);
#endif
            factor += step;
        }
    }
}
#endif
