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

#ifndef __DRC_H__
#define __DRC_H__

#ifdef __cplusplus
extern "C" {
#endif

#define DRC_REF_LEVEL 20*4 /* -20 dB */


drc_info *drc_init(real_t cut, real_t boost);
void drc_decode(drc_info *drc, real_t *spec);

#ifdef SBR_DEC
/* With SBR the gain is applied to the QMF subbands instead of the spectrum:
 * SBR sets the level of the bands it generates from the stream, so a gain
 * applied before it would be lost there. */

/* Store the gains of a new frame for a channel.  To be called for each frame
 * once the stream has DRC data. */
void drc_sbr_new_frame(drc_info *drc, sbr_info *sbr, uint8_t ch, uint8_t excluded);
/* Is there any gain to apply to this channel in this frame? */
uint8_t drc_sbr_active(const sbr_info *sbr, uint8_t ch);
/* Apply channel ch's gain to the subbands X, just before the synthesis */
void drc_sbr_decode(const sbr_info *sbr, uint8_t ch, qmf_t X[MAX_NTSR][64]);
#endif


#ifdef __cplusplus
}
#endif
#endif
