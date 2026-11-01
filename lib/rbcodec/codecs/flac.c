/***************************************************************************
 *             __________               __   ___.
 *   Open      \______   \ ____   ____ |  | _\_ |__   _______  ___
 *   Source     |       _//  _ \_/ ___\|  |/ /| __ \ /  _ \  \/  /
 *   Jukebox    |    |   (  <_> )  \___|    < | \_\ (  <_> > <  <
 *   Firmware   |____|_  /\____/ \___  >__|_ \|___  /\____/__/\_ \
 *                     \/            \/     \/    \/            \/
 *
 * Copyright (C) 2005 Dave Chapman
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

#include "codeclib.h"
#include <codecs/libffmpegFLAC/decoder.h>

CODEC_HEADER

static FLACContext fc IBSS_ATTR_FLAC;

/* The output buffers containing the decoded samples (channels 0 and 1) of
   blocks of up to MAX_BLOCKSIZE samples. Other channels, and all of them
   for larger blocks, get buffers from the free part of the codec buffer,
   as far as it goes. */
static int32_t decoded0[MAX_BLOCKSIZE] IBSS_ATTR_FLAC;
static int32_t decoded1[MAX_BLOCKSIZE] IBSS_ATTR_FLAC;
#ifdef FLAC_DECODED2_IRAM
static int32_t decoded2[MAX_BLOCKSIZE] IBSS_ATTR_FLAC;
#endif

#define MAX_SUPPORTED_SEEKTABLE_SIZE 5000

/* Notes about seeking:

   The full seek table consists of:
      uint64_t sample (only 36 bits are used)
      uint64_t offset
      uint32_t blocksize

   We also limit the sample and offset values to 32-bits - Rockbox doesn't
   support files bigger than 2GB on FAT32 filesystems.

   The reference FLAC encoder produces a seek table with points every
   10 seconds, but this can be overridden by the user when encoding a file.

   With the default settings, a typical 4 minute track will contain
   24 seek points.

   Taking the extreme case of a Rockbox supported file to be a 2GB (compressed)
   16-bit/44.1KHz mono stream with a likely uncompressed size of 4GB:
      Total duration is: 48694 seconds (about 810 minutes - 13.5 hours)
      Total number of seek points: 4869

   Therefore we limit the number of seek points to 5000.  This is a
   very extreme case, and requires 5000*8=40000 bytes of storage.

   If we come across a FLAC file with more than this number of seekpoints, we
   just use the first 5000.

*/

struct FLACseekpoints {
    uint32_t sample;
    uint32_t offset;
    uint16_t blocksize;
};

static struct FLACseekpoints seekpoints[MAX_SUPPORTED_SEEKTABLE_SIZE];
static int nseekpoints;

static int8_t *bit_buffer;
/* Frame copy buffer for flac_request_frame(). Targets with 2MB of RAM or
   less (e.g. the Clip v1) cannot spare it and rely on the overrun check in
   codec_run() alone. */
#if MEMORYSIZE > 2
#define FLAC_FRAME_COPY
/* Largest frame the current stream can contain */
static size_t frame_bound;
static uint8_t *frame_copy;
#endif
static size_t buff_size;

static bool flac_init(FLACContext* fc, int first_frame_offset)
{
    unsigned char buf[255];
    bool found_streaminfo=false;
    uint32_t seekpoint_hi,seekpoint_lo;
    uint32_t offset_hi,offset_lo;
    uint16_t blocksize;
    int endofmetadata=0;
    uint32_t blocklength;

    ci->memset(fc,0,sizeof(FLACContext));
    nseekpoints=0;

    fc->sample_skip = 0;

    /* Skip any foreign tags at start of file */
    ci->seek_buffer(first_frame_offset);

    fc->metadatalength = first_frame_offset;

    if (ci->read_filebuf(buf, 4) < 4)
    {
        return false;
    }

    if (ci->memcmp(buf,"fLaC",4) != 0)
    {
        return false;
    }
    fc->metadatalength += 4;

    while (!endofmetadata) {
        if (ci->read_filebuf(buf, 4) < 4)
        {
            return false;
        }

        endofmetadata=(buf[0]&0x80);
        blocklength = (buf[1] << 16) | (buf[2] << 8) | buf[3];
        fc->metadatalength+=blocklength+4;

        if ((buf[0] & 0x7f) == 0)       /* 0 is the STREAMINFO block */
        {
            /* only one, and it must fit in buf */
            if (found_streaminfo || blocklength < 18 ||
                blocklength > sizeof(buf) ||
                ci->read_filebuf(buf, blocklength) < blocklength)
                return false;

            fc->filesize = ci->filesize;
            fc->min_blocksize = (buf[0] << 8) | buf[1];
            int max_blocksize = (buf[2] << 8) | buf[3];
#ifndef FLAC_FRAME_COPY
            /* Without the frame copy a frame must fit in the 32KiB that
               request_buffer() guarantees in one piece, which frames of
               larger blocks can exceed */
            if (max_blocksize > MAX_BLOCKSIZE)
            {
                LOGF("FLAC: Maximum blocksize is too large (%d > %d)\n",
                     max_blocksize, MAX_BLOCKSIZE);
                return false;
            }
#endif
            fc->max_blocksize = max_blocksize;
            fc->min_framesize = (buf[4] << 16) | (buf[5] << 8) | buf[6];
            fc->max_framesize = (buf[7] << 16) | (buf[8] << 8) | buf[9];
#ifndef FLAC_FRAME_COPY
            /* Many channels can make frames larger than that too */
            if (fc->max_framesize > 32*1024) {
                LOGF("FLAC: Maximum framesize is too large (%d > %d)\n",
                     fc->max_framesize, 32*1024);
                return false;
            }
#endif
            fc->samplerate = (buf[10] << 12) | (buf[11] << 4)
                             | ((buf[12] & 0xf0) >> 4);
            if (fc->samplerate == 0)
                return false;
            fc->channels = ((buf[12]&0x0e)>>1) + 1;
            fc->bps = (((buf[12]&0x01) << 4) | ((buf[13]&0xf0)>>4) ) + 1;
            fc->stream_bps = fc->bps;

            if (fc->channels > MAX_CHANNELS) {
                    LOGF("FLAC: Too many channels (%d > %d)\n",
                         fc->channels, MAX_CHANNELS);
                    return false;
            }

            /* totalsamples is a 36-bit field, but we assume <= 32 bits are
               used */
            fc->totalsamples = (buf[14] << 24) | (buf[15] << 16)
                               | (buf[16] << 8) | buf[17];

            /* Calculate track length (in ms) and estimate the bitrate
               (in kbit/s) */
            fc->length = ((int64_t) fc->totalsamples * 1000) / fc->samplerate;

            found_streaminfo=true;
        } else if ((buf[0] & 0x7f) == 3) { /* 3 is the SEEKTABLE block */
            while ((nseekpoints < MAX_SUPPORTED_SEEKTABLE_SIZE) &&
                   (blocklength >= 18)) {
                if (ci->read_filebuf(buf,18) < 18) return false;
                blocklength-=18;

                seekpoint_hi=(buf[0] << 24) | (buf[1] << 16) |
                             (buf[2] << 8) | buf[3];
                seekpoint_lo=(buf[4] << 24) | (buf[5] << 16) |
                             (buf[6] << 8) | buf[7];
                offset_hi=(buf[8] << 24) | (buf[9] << 16) |
                             (buf[10] << 8) | buf[11];
                offset_lo=(buf[12] << 24) | (buf[13] << 16) |
                             (buf[14] << 8) | buf[15];

                blocksize=(buf[16] << 8) | buf[17];

                /* Only store seekpoints where the high 32 bits are zero */
                if ((seekpoint_hi == 0) && (seekpoint_lo != 0xffffffff) &&
                    (offset_hi == 0)) {
                        seekpoints[nseekpoints].sample=seekpoint_lo;
                        seekpoints[nseekpoints].offset=offset_lo;
                        seekpoints[nseekpoints].blocksize=blocksize;
                        nseekpoints++;
                }
            }
            /* Skip any unread seekpoints */
            if (blocklength > 0)
                ci->advance_buffer(blocklength);
        } else {
          /* Skip to next metadata block */
          ci->advance_buffer(blocklength);
        }
    }

   if (found_streaminfo) {
       /* Mono needs a second channel buffer too, for the decorrelation */
       int ch = 0, nch = MAX(fc->channels, 2);

       if (fc->max_blocksize <= MAX_BLOCKSIZE) {
           ci->memset(decoded0, 0, sizeof(decoded0));
           ci->memset(decoded1, 0, sizeof(decoded1));
           fc->decoded[ch++] = decoded0;
           fc->decoded[ch++] = decoded1;
#ifdef FLAC_DECODED2_IRAM
           if (nch > 2) {
               ci->memset(decoded2, 0, sizeof(decoded2));
               fc->decoded[ch++] = decoded2;
           }
#endif
       }
       for (; ch < nch; ch++) {
           /* Pad each buffer: at a power of two block size they would
              lie a multiple of the cache way apart, and the downmix,
              which reads them all at the same index, would thrash. */
           fc->decoded[ch] = codec_malloc(fc->max_blocksize * sizeof(int32_t)
                                          + 64);
           if (!fc->decoded[ch])
               break;
           ci->memset(fc->decoded[ch], 0, fc->max_blocksize * sizeof(int32_t));
       }
       /* the side channel of a 32-bit stereo stream has 33 bits */
       if (ch == nch && fc->bps == 32 && fc->channels == 2 &&
           !(fc->side = codec_malloc(fc->max_blocksize * sizeof(int64_t))))
           ch = 0;
#ifdef FLAC_FRAME_COPY
       frame_bound = fc->max_framesize;
       if (frame_bound == 0) {
           /* stream did not encode max frame size, assume worst case of
              verbatim subframes, one a side channel, plus headers */
           frame_bound = ((size_t)fc->max_blocksize *
                          (fc->channels * fc->bps + 1) + 7) / 8 + 64;
       }
       frame_copy = ch < nch ? NULL :
                    codec_malloc(frame_bound + FLAC_MAX_OVERREAD);
       if (!frame_copy)
           ch = 0;
#endif
       if (ch < nch) {
           LOGF("FLAC: Not enough memory for %d channels of %d samples\n",
                fc->channels, fc->max_blocksize);
           return false;
       }
       /* length is 0 when STREAMINFO has no total sample count */
       fc->bitrate = fc->length ? ((int64_t) (fc->filesize-fc->metadatalength) * 8)
                     / fc->length : 0;
       return true;
   } else {
       return false;
   }
}

/* request_buffer() only guarantees 32KiB of contiguous data, but a FLAC frame
   can be larger, and the frame decoder cannot refill its buffer mid-frame.
   When a request returns less than frame_bound before the end of the file,
   the frame is copied into frame_copy and decoded from there. Frames
   normally fit, so the usual cost is one comparison per frame. */
#ifdef FLAC_FRAME_COPY
static void *flac_request_frame(size_t *len, size_t reqsize)
{
    void *buf = ci->request_buffer(len, MAX(reqsize, frame_bound));

    if (*len >= frame_bound || *len >= (size_t)(ci->filesize - ci->curpos))
        return buf;

    off_t pos = ci->curpos;
    size_t got = ci->read_filebuf(frame_copy, frame_bound);
    ci->seek_buffer(pos);
    *len = got;
    return frame_copy;
}
#else
#define flac_request_frame(len, reqsize) ci->request_buffer(len, reqsize)
#endif

/* Synchronize to next frame in stream - adapted from libFLAC 1.1.3b2 */
static bool frame_sync(FLACContext* fc) {
    unsigned int x = 0;
    bool cached = false;

    /* Make sure we're byte aligned. */
    align_get_bits(&fc->gb);

    while(1) {
        if(fc->gb.size_in_bits - get_bits_count(&fc->gb) < 8) {
            /* Error, end of bitstream, a valid stream should never reach here
             * since the buffer should contain at least one frame header.
             */
            return false;
        }

        if(cached)
            cached = false;
        else
            x = get_bits(&fc->gb, 8);

        if(x == 0xff) { /* MAGIC NUMBER for first 8 frame sync bits. */
            x = get_bits(&fc->gb, 8);
            /* We have to check if we just read two 0xff's in a row; the second
             * may actually be the beginning of the sync code.
             */
            if(x == 0xff) { /* MAGIC NUMBER for first 8 frame sync bits. */
                cached = true;
            }
            else if(x >> 2 == 0x3e) { /* MAGIC NUMBER for last 6 sync bits. */
                /* Succesfully synced. */
                break;
            }
        }
    }

    /* Advance and init bit buffer to the new frame. */
    ci->advance_buffer((get_bits_count(&fc->gb)-16)>>3); /* consumed bytes */
    bit_buffer = flac_request_frame(&buff_size, MAX_FRAMESIZE+16);
    init_get_bits(&fc->gb, bit_buffer, buff_size*8);

    /* Decode the frame to verify the frame crc and
     * fill fc with its metadata.
     */
    if(flac_decode_frame(fc,
       bit_buffer, buff_size, ci->yield) != 0) {
        return false;
    }

    return true;
}

/* How far to look past a bad frame for a good one before giving up on the
   stream */
#define MAX_RESYNC_BYTES (1024*1024)

/* Find the next frame that decodes after one that did not, starting a byte
   on so as not to find the same one again. Returns false at the end of the
   file, or with ci->curpos less than that far on when there is none. */
static bool flac_resync(FLACContext* fc)
{
    off_t start = ci->curpos;

    while (ci->curpos - start < MAX_RESYNC_BYTES) {
        off_t pos = ci->curpos;

        bit_buffer = flac_request_frame(&buff_size, MAX_FRAMESIZE+16);
        if (buff_size < MIN_FRAME_SIZE)
            return false;

        init_get_bits(&fc->gb, bit_buffer, buff_size*8);
        skip_bits(&fc->gb, 8);
        if (frame_sync(fc))
            return true;

        /* frame_sync() stopped at a sync code that did not decode, which
           the next pass skips, or found none in this buffer */
        if (ci->curpos == pos)
            ci->advance_buffer(buff_size - 1);
    }

    return false;
}

/* Seek to sample - adapted from libFLAC 1.1.3b2+ */
static bool flac_seek(FLACContext* fc, uint32_t target_sample) {
    off_t orig_pos = ci->curpos;
    off_t pos = -1;
    unsigned long lower_bound, upper_bound;
    unsigned long lower_bound_sample, upper_bound_sample;
    int i;
    unsigned approx_bytes_per_frame;
    uint32_t this_frame_sample = fc->samplenumber;
    unsigned this_block_size = fc->blocksize;
    bool needs_seek = true, first_seek = true;

    /* A seek to the end asks for the sample after the last one, which no
       frame holds: go to the last sample, so the track plays out */
    if(fc->totalsamples > 0 && target_sample >= fc->totalsamples)
        target_sample = fc->totalsamples - 1;

    /* We are just guessing here. */
    if(fc->max_framesize > 0)
        approx_bytes_per_frame = (fc->max_framesize + fc->min_framesize)/2 + 1;
    /* Check if it's a known fixed-blocksize stream. */
    else if(fc->min_blocksize == fc->max_blocksize && fc->min_blocksize > 0)
        approx_bytes_per_frame = fc->min_blocksize*fc->channels*fc->bps/8 + 64;
    else
        approx_bytes_per_frame = 4608 * fc->channels * fc->bps/8 + 64;

    /* Set an upper and lower bound on where in the stream we will search. */
    lower_bound = fc->metadatalength;
    lower_bound_sample = 0;
    upper_bound = fc->filesize;
    upper_bound_sample = fc->totalsamples>0 ? fc->totalsamples : target_sample;

    /* Refine the bounds if we have a seektable with suitable points. */
    if(nseekpoints > 0) {
        /* Find the closest seek point <= target_sample, if it exists. */
        for(i = nseekpoints-1; i >= 0; i--) {
            if(seekpoints[i].sample <= target_sample)
                break;
        }
        if(i >= 0) { /* i.e. we found a suitable seek point... */
            lower_bound = fc->metadatalength + seekpoints[i].offset;
            lower_bound_sample = seekpoints[i].sample;
        }

        /* Find the closest seek point > target_sample, if it exists. */
        for(i = 0; i < nseekpoints; i++) {
            if(seekpoints[i].sample > target_sample)
                break;
        }
        if(i < nseekpoints) { /* i.e. we found a suitable seek point... */
            upper_bound = fc->metadatalength + seekpoints[i].offset;
            upper_bound_sample = seekpoints[i].sample;
        }
    }

    while(1) {
        /* Check if bounds are still ok. */
        if(lower_bound_sample >= upper_bound_sample ||
           lower_bound > upper_bound) {
            ci->seek_buffer(orig_pos);
            return false;
        }

        /* Calculate new seek position */
        if(needs_seek) {
            pos = (off_t)(lower_bound +
              (((target_sample - lower_bound_sample) *
              (int64_t)(upper_bound - lower_bound)) /
              (upper_bound_sample - lower_bound_sample)) -
              approx_bytes_per_frame);

            if(pos >= (off_t)upper_bound)
                pos = (off_t)upper_bound-1;
            if(pos < (off_t)lower_bound)
                pos = (off_t)lower_bound;
        }

        if(!ci->seek_buffer(pos)) {
            ci->seek_buffer(orig_pos);
            return false;
        }

        bit_buffer = flac_request_frame(&buff_size, MAX_FRAMESIZE+16);
        init_get_bits(&fc->gb, bit_buffer, buff_size*8);

        /* Now we need to get a frame.  It is possible for our seek
         * to land in the middle of audio data that looks exactly like
         * a frame header from a future version of an encoder.  When
         * that happens, frame_sync() will return false.
         * But there is a remote possibility that it is properly
         * synced at such a "future-codec frame", so to make sure,
         * we wait to see several "unparseable" errors in a row before
         * bailing out.
         */
        {
            unsigned unparseable_count;
            bool got_a_frame = false;
            for(unparseable_count = 0; !got_a_frame
                && unparseable_count < 30; unparseable_count++) {
                if(frame_sync(fc))
                    got_a_frame = true;
            }
            if(!got_a_frame) {
                ci->seek_buffer(orig_pos);
                return false;
            }
        }

        this_frame_sample = fc->samplenumber;
        this_block_size = fc->blocksize;

        if(target_sample >= this_frame_sample
           && target_sample < this_frame_sample+this_block_size) {
            /* Found the frame containing the target sample. */
            fc->sample_skip = target_sample - this_frame_sample;
            break;
        }

        if(this_frame_sample + this_block_size >= upper_bound_sample &&
           !first_seek) {
            if(pos == (off_t)lower_bound || !needs_seek) {
                ci->seek_buffer(orig_pos);
                return false;
            }
            /* Our last move backwards wasn't big enough, try again. */
            approx_bytes_per_frame *= 2;
            continue;
        }
        /* Allow one seek over upper bound,
         * required for streams with unknown total samples.
         */
        first_seek = false;

        /* Make sure we are not seeking in a corrupted stream */
        if(this_frame_sample < lower_bound_sample) {
            ci->seek_buffer(orig_pos);
            return false;
        }

        approx_bytes_per_frame = this_block_size*fc->channels*fc->bps/8 + 64;

        /* We need to narrow the search. */
        if(target_sample < this_frame_sample) {
            upper_bound_sample = this_frame_sample;
            upper_bound = ci->curpos;
        }
        else { /* Target is beyond this frame. */
            /* We are close, continue in decoding next frames. */
            if(target_sample < this_frame_sample + 4*this_block_size) {
                pos = ci->curpos + fc->framesize;
                needs_seek = false;
            }

            lower_bound_sample = this_frame_sample + this_block_size;
            lower_bound = ci->curpos + fc->framesize;
        }
    }

    return true;
}

/* Seek to file offset */
static bool flac_seek_offset(FLACContext* fc, uint32_t offset) {
    unsigned unparseable_count;
    bool got_a_frame = false;

    if(!ci->seek_buffer(offset))
        return false;

    bit_buffer = flac_request_frame(&buff_size, MAX_FRAMESIZE);
    init_get_bits(&fc->gb, bit_buffer, buff_size*8);

    for(unparseable_count = 0; !got_a_frame
        && unparseable_count < 10; unparseable_count++) {
        if(frame_sync(fc))
            got_a_frame = true;
    }

    if(!got_a_frame) {
        ci->seek_buffer(fc->metadatalength);
        return false;
    }

    return true;
}

/* this is the codec entry point */
enum codec_status codec_main(enum codec_entry_call_reason reason)
{
    if (reason == CODEC_LOAD) {
        /* Generic codec initialisation */
        ci->configure(DSP_SET_SAMPLE_DEPTH, FLAC_OUTPUT_DEPTH-1);
    }

    return CODEC_OK;
}

/* this is called for each file to process */
enum codec_status codec_run(void)
{
    int8_t *buf;
    uint32_t samplesdone;
    uint32_t elapsedtime;
    size_t bytesleft;
    int consumed;
    int res;
#if defined(LOGF_ENABLE)
    int frame = 0;
#endif
    intptr_t param;

    if (codec_init()) {
        LOGF("FLAC: Error initialising codec\n");
        return CODEC_ERROR;
    }

    /* Need to save resume for later use (cleared indirectly by flac_init) */
    elapsedtime = ci->id3->elapsed;
    samplesdone = ci->id3->offset;

    if (!flac_init(&fc,ci->id3->first_frame_offset)) {
        LOGF("FLAC: Error initialising codec\n");
        return CODEC_ERROR;
    }

    ci->configure(DSP_SET_FREQUENCY, ci->id3->frequency);
    ci->configure(DSP_SET_STEREO_MODE, fc.channels == 1 ?
                  STEREO_MONO : STEREO_NONINTERLEAVED);
    codec_set_replaygain(ci->id3);
    if (samplesdone && flac_seek_offset(&fc, samplesdone)) {
        samplesdone=fc.samplenumber+fc.blocksize;
        elapsedtime=((uint64_t)samplesdone*1000)/(ci->id3->frequency);
    }
    else if (!flac_seek(&fc,(uint32_t)((uint64_t)elapsedtime
                            *ci->id3->frequency/1000))) {
        elapsedtime = 0;
    }

    ci->set_elapsed(elapsedtime);

    /* The main decoding loop */
    buf = flac_request_frame(&bytesleft, MAX_FRAMESIZE);
    while (bytesleft) {
        long action = ci->get_command(&param);

        if (action == CODEC_ACTION_HALT)
            break;

        /* Deal with any pending seek requests */
        if (action == CODEC_ACTION_SEEK_TIME) {
            flac_seek(&fc,(uint32_t)(((uint64_t)param
                *ci->id3->frequency)/1000));
            /* Refill the input buffer, which the search reused even if it
               failed and went back to where it was */
            buf = flac_request_frame(&bytesleft, MAX_FRAMESIZE);

            ci->set_elapsed(param);
            ci->seek_complete();
        }

        res = flac_decode_frame(&fc, buf, bytesleft, ci->yield);
        if (res < 0) {
            /* skip the bad data to the next good frame, which the elapsed
               time follows from its sample number */
            LOGF("FLAC: Frame %d, error %d\n",frame,res);
            if (!flac_resync(&fc)) {
                if (ci->curpos + MIN_FRAME_SIZE > ci->filesize)
                    break;
                return CODEC_ERROR;
            }
            buf = bit_buffer;
            bytesleft = buff_size;
            fc.sample_skip = 0; /* a seek's skip was into the bad frame */
            res = 0;
        } else if (res > 0) {
            break; /* too little data left for a frame */
        }
        consumed=fc.gb.index/8;
        if (res == 0 && consumed > (int)bytesleft) {
            LOGF("FLAC: Frame overran its %d bytes of data\n", (int)bytesleft);
            return CODEC_ERROR;
        }
#if defined(LOGF_ENABLE)
        frame++;
#endif

        ci->yield();
        ci->pcmbuf_insert(&fc.decoded[0][fc.sample_skip], &fc.decoded[1][fc.sample_skip],
                          fc.blocksize - fc.sample_skip);

        fc.sample_skip = 0;

        /* Update the elapsed-time indicator */
        samplesdone=fc.samplenumber+fc.blocksize;
        elapsedtime=((uint64_t)samplesdone*1000)/(ci->id3->frequency);
        ci->set_elapsed(elapsedtime);

        ci->advance_buffer(consumed);

        buf = flac_request_frame(&bytesleft, MAX_FRAMESIZE);
    }

    LOGF("FLAC: Decoded %lu samples\n",(unsigned long)samplesdone);
    return CODEC_OK;
}
