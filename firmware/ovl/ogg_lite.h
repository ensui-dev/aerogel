/*
 * ogg_lite.h -- minimal Ogg demuxer for the Opus overlay: one logical
 * stream, packets reassembled across pages, granule bisection for seeks.
 */
#ifndef RECHORD_OGG_LITE_H
#define RECHORD_OGG_LITE_H

#include <stdint.h>
#include "codec_io.h"

#define OGG_RB_BYTES 4096
/* Skips up to this far past the buffer are read, longer ones seek. */
#define OGG_SKIP_READ 8192

typedef struct
{
    codec_io_t *io;
    long        file_size;
    uint32_t    serial;
    int         have_serial;

    /* current page */
    long        page_off;          /* file offset of its "OggS"           */
    int64_t     gran;              /* granule position (-1 = none)        */
    uint8_t     flags;             /* header_type                         */
    uint8_t     nseg, seg;         /* lacing values / next one            */
    uint8_t     lace[255];
    int         mid;               /* a packet is half-read               */

    /* buffered reader */
    long        rb_off;            /* file offset of rb[0]                */
    int         rb_len, rb_pos;
    uint8_t     rb[OGG_RB_BYTES];
} ogg_t;

void ogg_init(ogg_t *o, codec_io_t *io);

/* Next packet of the stream into buf (cap bytes). A packet longer than cap
 * is dropped (skipped whole). 0 = packet, *len set; 1 = end of stream;
 * < 0 = I/O error. On the first page read the stream's serial is taken. */
int ogg_packet(ogg_t *o, uint8_t *buf, uint32_t cap, uint32_t *len);

/* Offset of the next byte to be read (page boundary after ogg_seek_page). */
long ogg_tell(const ogg_t *o);

/* Position the reader so the next packet starts at the returned granule:
 * finds the last page at or after data_off whose granule is < target,
 * consumes the packets that end on it and returns its granule. Returns
 * -1 if no page lies before target (the caller restarts at data_off). */
int64_t ogg_seek_granule(ogg_t *o, long data_off, int64_t target);

/* Restart reading at a page boundary. */
void ogg_seek_raw(ogg_t *o, long off);

/* Granule of the last page of the stream (-1 = none found). */
int64_t ogg_last_granule(ogg_t *o);

/* Offset of the first page of our stream after `from` with a granule above 0
 * (the first audio page after the header packets), found by bisection
 * without reading the pages in between; o->flags is that page's header type.
 * -1 if none, or if the packet at `from` ends on its first page (granule
 * not -1 there: reading it is as quick). */
long ogg_first_audio_page(ogg_t *o, long from);

#endif /* RECHORD_OGG_LITE_H */
