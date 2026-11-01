#ifndef _FLAC_DECODER_H
#define _FLAC_DECODER_H

#include "bitstream.h"

#define MAX_CHANNELS   8      /* Maximum supported channels, only left/right will be played back */
#ifndef MAX_BLOCKSIZE
#define MAX_BLOCKSIZE  4608   /* Size in samples of the static buffers */
#endif
#define MAX_FRAMESIZE  65536  /* Maxsize in bytes of one compressed frame */
#define MIN_FRAME_SIZE 11     /* smallest valid FLAC frame possible */
/* how far beyond its buffer a corrupt frame can be read before the decoder
   notices; the buffer must be readable that far */
#define FLAC_MAX_OVERREAD 1024

#define FLAC_OUTPUT_DEPTH 29 /* Provide samples left-shifted to 28 bits+sign */

enum decorrelation_type {
    INDEPENDENT,
    LEFT_SIDE,
    RIGHT_SIDE,
    MID_SIDE,
};

typedef struct FLACContext {
    GetBitContext gb;

    int min_blocksize, max_blocksize;
    int min_framesize, max_framesize;
    int samplerate, channels;
    int blocksize/*, last_blocksize*/;
    int bps;
    int stream_bps; /* from STREAMINFO, for frames that leave it out */
    unsigned long samplenumber;
    unsigned long totalsamples;
    enum decorrelation_type ch_mode;

    int filesize;
    int length;
    int bitrate;
    int metadatalength;

    int bitstream_size;
    int bitstream_index;

    int sample_skip;
    int framesize;

    int32_t *decoded[MAX_CHANNELS];
    int64_t *side;  /* the 33-bit side channel of a 32-bit stream, or NULL */
} FLACContext;

int flac_decode_frame(FLACContext *s,
                      uint8_t *buf, int buf_size,
                      void (*yield)(void)) ICODE_ATTR_FLAC;

#endif
