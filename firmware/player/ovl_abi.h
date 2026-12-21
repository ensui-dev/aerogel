/*
 * ovl_abi.h -- Core B codec overlays (Aerogel, AP30).
 *
 * WHY: Core B's resident image is capped at 80 KiB and MP3/FLAC/WAV/DSD fill
 * it. The bigger decoders (ALAC/AAC via MP4, Ogg Vorbis, Opus) are built as
 * separate images ("overlays"), stored on the SD card as
 * /.rechord/codecs/<name>.bin, and loaded on demand into Core B's work buffer
 * -- the 152 KiB region the resident FLAC/MP3/DSD decoders use, which is free
 * whenever an overlay codec plays (one track decodes at a time).
 *
 * Load protocol (AP side, ipc_b_target.c):
 *   1. B is idle (CLOSE acknowledged: the resident codecs released the work
 *      buffer).
 *   2. The AP copies the file to OVL_BASE (shared RAM, it can write there).
 *   3. The AP sends OPEN with ARG = the overlay's codec id.
 * B (bb_main.c) then checks magic / ABI / id / bounds / CRC, zeroes the
 * overlay's .bss and calls entry(&services) for its codec_t.
 *
 * Any resident OPEN (FLAC/MP3/DSD use the work buffer) destroys a loaded
 * overlay; the AP tracks that and reloads before the next overlay OPEN.
 *
 * The overlay links at OVL_BASE (firmware/bb/ovl.ld), carries its own libc
 * pieces and heap (the rest of the region after its .bss), and reaches the
 * resident image ONLY through ovl_svc_t -- so overlays and the base can be
 * rebuilt independently as long as OVL_ABI matches.
 */
#ifndef RECHORD_OVL_ABI_H
#define RECHORD_OVL_ABI_H

#include <stdint.h>
#include "codec.h"
#include "codec_io.h"

#define OVL_BASE      0x01031000u      /* = Core B work buffer (bb.ld .workbuf) */
#define OVL_BYTES     155648u          /* = WORKBUF_BYTES (Core B)               */
#define OVL_MAGIC     0x4C564F42u      /* "BOVL"                                */
#define OVL_ABI       1u

/* Core B codec ids (IPC_C_ARG of OPEN/NEXT). 0..3 are resident. */
#define OVL_ID_ALAC   4u
#define OVL_ID_AAC    5u
#define OVL_ID_VORBIS 6u
#define OVL_ID_OPUS   7u
#define OVL_ID_MP3    8u               /* libmad; resident minimp3 = id 1 */
#define OVL_ID_FIRST  OVL_ID_ALAC
#define OVL_ID_LAST   OVL_ID_MP3

/* Not a codec: the Game Boy emulator (gb.bin). Its entry() runs the game
 * until the AP asks it to quit, then returns NULL. Started by IPC_C_GAME,
 * never by OPEN (outside OVL_ID_FIRST..LAST on purpose). */
#define OVL_ID_GB     16u

/* Not a codec either: the PNG cover decoder (png.bin). Started like the game
 * (IPC_C_GAME with ARG = OVL_ID_PNG) while no track plays; it decodes one PNG
 * from the file ring to a 112x112 RGB565 thumbnail, publishes it in its
 * control block (ovl_art_ctl_t, same place as the game's) and returns NULL. */
#define OVL_ID_PNG    17u

/* Services the resident Core B image lends an overlay. */
typedef struct
{
    uint32_t abi;                       /* OVL_ABI                          */
    codec_io_t *(*io_open)(void);       /* the current track's file ring    */
    void (*io_close)(codec_io_t *io);
    uint32_t (*now)(void);              /* cycle counter (telemetry only)   */
} ovl_svc_t;

/* First bytes of every overlay image, at OVL_BASE. */
typedef struct
{
    uint32_t magic;                     /* OVL_MAGIC                        */
    uint32_t abi;                       /* OVL_ABI                          */
    uint32_t id;                        /* OVL_ID_*                         */
    uint32_t image_bytes;               /* file size: header..end of .data  */
    uint32_t bss_start;                 /* absolute, zeroed by the loader   */
    uint32_t bss_end;
    uint32_t crc32;                     /* over image bytes after this hdr  */
    const codec_t *(*entry)(const ovl_svc_t *svc);
    char     name[8];                   /* "alac", "aac", ... (NUL padded)  */
} ovl_hdr_t;

#define OVL_HDR_BYTES ((uint32_t)sizeof(ovl_hdr_t))

/* File name on the SD card for an overlay id ("alac" -> alac.bin), or NULL. */
static inline const char *ovl_name(uint32_t id)
{
    switch (id) {
    case OVL_ID_ALAC:   return "alac";
    case OVL_ID_AAC:    return "aac";
    case OVL_ID_VORBIS: return "vorbis";
    case OVL_ID_OPUS:   return "opus";
    case OVL_ID_MP3:    return "mp3";
    case OVL_ID_GB:     return "gb";
    case OVL_ID_PNG:    return "png";
    default:            return 0;
    }
}

/* Game control block: the last 256 bytes of the overlay region, shared by
 * the AP (game_ap.c) and the gb overlay while a game runs. The AP zeroes it
 * before IPC_C_GAME. The overlay keeps its .bss below it. */
#define OVL_GAME_CTL  (OVL_BASE + OVL_BYTES - 256u)
#define OVL_GAME_W    160
#define OVL_GAME_H    144

/* ovl_game_ctl_t.state (B writes) */
#define GAME_ST_BOOT    0u     /* loading the ROM header                  */
#define GAME_ST_READY   1u     /* cart RAM published: AP loads the save,  */
                               /* then sets go                            */
#define GAME_ST_RUN     2u
#define GAME_ST_DONE    3u     /* quit honoured, B is back in its loop    */
#define GAME_ST_ERROR   4u
#define GAME_ST_PAUSED  5u     /* holding between frames (pause = 1)      */     /* `error` says why; B is back in its loop */

/* ovl_game_ctl_t.error */
/* Checkpoint block: GAME_ST_HDR uint32 words, the emulator's state, then
 * cart RAM (st_size covers all three). Word 0 = GAME_ST_MAGIC when valid
 * (0 = deleted), 1 = st_size, 2 = cram_size, 3 = sequence number (newest is
 * highest), 4 = seconds played. */
#define GAME_ST_HDR      8u
#define GAME_ST_MAGIC    0x47425333u   /* "GBS3" (Walnut-CGB) */

#define GAME_FB_2BIT     0u
#define GAME_FB_RGB565   1u

#define GAME_ERR_ROM     1u    /* ROM could not be read                   */
#define GAME_ERR_CART    2u    /* unsupported cartridge (mapper/checksum) */
#define GAME_ERR_RAM     3u    /* cart RAM bigger than the buffer         */
#define GAME_ERR_CPU     4u    /* emulator stopped (invalid opcode, ...)  */
#define GAME_ERR_MEM     5u    /* overlay does not fit under the block    */

typedef struct
{
    volatile uint32_t state;            /* B: GAME_ST_*                     */
    volatile uint32_t error;            /* B: GAME_ERR_* with ST_ERROR      */
    volatile uint32_t keys;             /* AP: pressed JOYPAD_* bits        */
    volatile uint32_t go;               /* AP: 1 = save loaded, start       */
    volatile uint32_t quit;             /* AP: 1 = stop the game            */
    volatile uint32_t pause;            /* AP: 1 = hold the emulation       */
    volatile uint32_t frame;            /* B: frames emulated               */
    volatile uint32_t shown;            /* B: frames actually drawn (skipped */
                                        /*    frames leave the picture)      */
    volatile uint32_t fb;               /* B: frame buffer (format in fb_fmt) */
    volatile uint32_t cram;             /* B: cart RAM address              */
    volatile uint32_t cram_size;        /* B: bytes (0 = no battery save)   */
    volatile uint32_t cram_gen;         /* B: bumps on every cart RAM write */
    volatile uint32_t frame_cyc;        /* B: cycles of the last frame      */
    volatile uint32_t misses;           /* B: ROM page loads (telemetry)    */
    char title[17];                     /* B: cartridge title               */
    char pad_[3];
    volatile uint32_t st;               /* B: checkpoint block (header,     */
    volatile uint32_t st_size;          /*    emulator state, cart RAM)     */
    volatile uint32_t restore;          /* AP: 1 = st was loaded, resume it */
    volatile uint32_t reset;            /* AP: 1 = restart the cartridge    */
    volatile uint32_t fb_fmt;           /* B: GAME_FB_* (0=2-bit, 1=RGB565) */
    volatile uint32_t pcm;              /* B: interleaved int16 stereo ring */
    volatile uint32_t pcm_frames;       /* B: ring capacity in frames (pow2)*/
    volatile uint32_t pcm_rate;         /* B: sample rate Hz (0 = silent)   */
    volatile uint32_t pcm_wr;           /* B: monotonic frames written      */
    volatile uint32_t pcm_rd;           /* AP: monotonic frames consumed    */
} ovl_game_ctl_t;

_Static_assert(sizeof(ovl_game_ctl_t) <= 256u,
               "ovl_game_ctl_t exceeds 256 bytes");

/* PNG cover control block (png.bin), at OVL_GAME_CTL. The AP zeroes it, sets
 * off/len and state = ART_ST_BUSY, then sends IPC_C_GAME with ARG =
 * OVL_ID_PNG; B serves the file ring offset `off` as the PNG's first byte. */
#define OVL_ART_SIDE    112u
#define ART_ST_BUSY     0xFFFFFFFFu
#define ART_ST_DONE     3u     /* out = OVL_ART_SIDE^2 RGB565 pixels       */
#define ART_ST_ERROR    4u     /* error = ART_ERR_*                        */

#define ART_ERR_MEM     1u     /* overlay does not fit under the block    */
#define ART_ERR_READ    2u     /* file ring short / seek failed           */
#define ART_ERR_FORMAT  3u     /* not a PNG, or a chunk is malformed      */
#define ART_ERR_SIZE    4u     /* wider / taller than the decoder takes   */
#define ART_ERR_DATA    5u     /* zlib / filter data corrupt              */

typedef struct
{
    volatile uint32_t state;            /* B: ART_ST_*                      */
    volatile uint32_t error;            /* B: ART_ERR_* with ART_ST_ERROR   */
    volatile uint32_t off;              /* AP: file offset of the PNG       */
    volatile uint32_t len;              /* AP: PNG bytes (informational)    */
    volatile uint32_t out;              /* B: address of the pixels         */
    volatile uint32_t w;                /* B: source width  (log)           */
    volatile uint32_t h;                /* B: source height (log)           */
} ovl_art_ctl_t;

/* CRC-32 (IEEE, reflected), bitwise: small, used once per load. */
static inline uint32_t ovl_crc32(const uint8_t *p, uint32_t n)
{
    uint32_t c = 0xFFFFFFFFu;

    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

#endif /* RECHORD_OVL_ABI_H */
