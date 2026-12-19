/*
 * bb_main.c — Core B audio DECODER (BRNOMT-68 phase 3c).
 *
 * Phase 2 had B render (the AP decoded). Phase 3c moves the DECODE here: the
 * AP owns the filesystem and streams the open track into the A->B file ring
 * (firmware/player/bfs.c), B's codec_io reads from it (firmware/bb/bcio.c),
 * B decodes with our normal codecs, applies the PCM post-processing the AP
 * used to do (gapless leading/trailing trim + ReplayGain) and becomes the
 * PCM-ring PRODUCER. The AP keeps the DAC/I2S bring-up and drains the ring in
 * its TX ISR (consumer), so B never touches the I2S and needs no IRQ of its
 * own.
 *
 * B memory (bb.ld): code in HIGHRAM0; .data/.bss (the codec decode pool from
 * services/workbuf + the codec state) and the stack in the B data region
 * 0x01040000..0x01060000.
 *
 * Commands come through the control block (ipc_shared.h): OPEN/NEXT/SEEK/CLOSE
 * via IPC_C_* (each carries a sequence number in IPC_C_SEQ; B echoes it in
 * IPC_C_ACK so a repeated command is not dropped), play/pause/stop via
 * IPC_SH_STATE. NEXT is a gapless track change (BRNOMT-73): it reopens the
 * codec exactly like OPEN but the PCM ring keeps flowing. ReplayGain (Q16) and
 * the gapless trim (delay/padding/total) come in IPC_C_RG / IPC_C_GAP_*.
 */
#include <stdint.h>
#include <string.h>

#include "ipc_shared.h"
#include "bb_telem.h"
#include "codec.h"
#include "rg_math.h"
#include "dsp/eq_bank.h"
#include "eq_ipc.h"
#include "ovl_abi.h"
#include "codec_io.h"
#include "workbuf.h"

#define CTRL ((volatile uint32_t *)IPC_SHARED_BASE)

/* I2S1 control (shared peripheral): bit0 = TX-empty IRQ enable. The AP's TX
 * ISR masks this when it finds the ring dry; B re-arms it after pushing data
 * (B is the producer, so the AP cannot know when to kick). */
#define REG32(a)   (*(volatile uint32_t *)(uintptr_t)(a))
#define I2S_INTCR  REG32(0x40030014u)
#define INTCR_TX_EMPTY 1u

/* Codec descriptors (the adapters own dr_flac/minimp3). */
extern const codec_t codec_wav;
extern const codec_t codec_mp3;
extern const codec_t codec_flac;
extern const codec_t codec_dsf;

extern uint32_t __bb_stack_top;
void bb_reset(void);

/* Data/BSS live in the B data region (bb.ld); the flat image only carries the
 * .data LMA, so the reset entry copies it down and zeroes .bss first. */
extern uint32_t _bb_data_start[], _bb_data_end[], _bb_data_load[];
extern uint32_t _bb_bss_start[], _bb_bss_end[];

/* SysTick: counts the 1 ms wraps for bt_now() and wakes the loop's WFI. */
volatile uint32_t g_bt_ticks;

static void bb_systick(void)
{
    g_bt_ticks++;
}

/* Faults: park (B was already dead in that case; the AP's ack timeouts
 * report it). */
static void bb_trap(void)
{
    for (;;)
        ;
}

/* Vector table: SP, Reset, the 13 system exceptions and SysTick (slot 15).
 * Must be the first bytes of the image (0x01000000, 128-byte aligned, so
 * VTOR can point at it). No peripheral IRQ is ever enabled on B. */
#define T ((void *)bb_trap)
__attribute__((section(".vectors_bb"), used))
static const void *const bb_vectors[16] = {
    (void *)&__bb_stack_top,
    (void *)bb_reset,
    T, T, T, T, T, T, T, T, T, T, T, T, T,
    (void *)bb_systick
};
#undef T

#define SCB_VTOR (*(volatile uint32_t *)0xE000ED08u)

#define CHUNK_FRAMES 1024u

static uint8_t       s_cstate[PLAYER_CODEC_STATE_MAX];
static int32_t       s_pcm[CHUNK_FRAMES * 2];
static const codec_t *s_codec;
static int           s_channels = 2;
static int           s_rate = 48000;

/* BRNOMT-76: EQ bank applied to the decoded block before it enters the ring.
 * The curve itself arrives over the shared block (eq_ipc.h seqlock). */
static eq_bank_state_t s_eq;
static uint32_t        s_eq_gen;

/* PCM post-processing state (mirrors player.c's gapless cursors). */
static long s_emitted;              /* frames emitted after leading trim */
static long s_lead_left;             /* encoder-delay frames still to drop */
static int  s_delay, s_pad;
static long s_total;                /* exact decoder frame count (0 unknown) */

static void dmb(void)
{
    __asm__ volatile("dmb" ::: "memory");
}

/* (Re)load the per-track gapless trim and reset its cursors. */
static void trim_reset(void)
{
    s_delay = (int)CTRL[IPC_C_GAP_DELAY];
    s_pad = (int)CTRL[IPC_C_GAP_PAD];
    s_total = (long)CTRL[IPC_C_GAP_TOTAL];
    s_emitted = 0;
    s_lead_left = s_delay;
}

/* Word copy: the only caller writes whole 8-byte frames from the int32 PCM
 * buffer at a frame-aligned offset, so `off`, `n` and the wrap point are all
 * multiples of 4 (the ring is 64 KiB). The byte loop it replaces did four
 * times the loads and stores for the same bytes. */
static void ring_write(uint32_t off, const void *src, uint32_t n)
{
    const uint32_t *s = (const uint32_t *)src;
    volatile uint32_t *base = (volatile uint32_t *)IPC_RING_BASE;
    uint32_t pos = (off & IPC_RING_MASK) >> 2;
    uint32_t first = (IPC_RING_BYTES >> 2) - pos;
    uint32_t i;

    n >>= 2;
    if (n <= first) {
        for (i = 0; i < n; i++)
            base[pos + i] = s[i];
    } else {
        for (i = 0; i < first; i++)
            base[pos + i] = s[i];
        for (i = 0; i < n - first; i++)
            base[i] = s[first + i];
    }
}

/* ---- codec overlays (player/ovl_abi.h) ----------------------------------- */

static codec_io_t *ovl_io_open(void) { return cio_open(""); }

static const ovl_svc_t k_ovl_svc = { OVL_ABI, ovl_io_open, cio_close, bt_now };

/* Validate the image the AP copied to OVL_BASE and start it. NULL when it is
 * missing, damaged, built for another ABI or for another codec id. */
static const codec_t *ovl_start(uint32_t id)
{
    const ovl_hdr_t *h = (const ovl_hdr_t *)OVL_BASE;
    const codec_t *c;
    uint32_t *p;

    if (workbuf_claim(WORKBUF_OWNER_OVL) != (void *)OVL_BASE)
        return 0;
    if (h->magic != OVL_MAGIC || h->abi != OVL_ABI || h->id != id ||
        h->image_bytes < OVL_HDR_BYTES || h->image_bytes > OVL_BYTES ||
        h->bss_start < OVL_BASE + OVL_HDR_BYTES || h->bss_end < h->bss_start ||
        h->bss_end > OVL_BASE + OVL_BYTES ||
        ovl_crc32((const uint8_t *)OVL_BASE + OVL_HDR_BYTES,
                  h->image_bytes - OVL_HDR_BYTES) != h->crc32)
        goto bad;
    for (p = (uint32_t *)h->bss_start; p < (uint32_t *)h->bss_end; )
        *p++ = 0u;
    __asm__ volatile("dsb\n\tisb" ::: "memory");
    c = h->entry(&k_ovl_svc);
    if (c != 0)
        return c;
bad:
    workbuf_release(WORKBUF_OWNER_OVL);
    return 0;
}

static const codec_t *codec_by_id(uint32_t id)
{
    if (id >= OVL_ID_FIRST && id <= OVL_ID_LAST)
        return ovl_start(id);
    if (id == 1u)
        return &codec_mp3;
    if (id == 2u)
        return &codec_flac;
    if (id == 3u)
        return &codec_dsf;     /* DSF and DFF: dsd.c sniffs the magic */
    return &codec_wav;
}

static int s_game;                  /* IPC_C_GAME acknowledged: overlay id */

static void handle_command(void)
{
    uint32_t seq = CTRL[IPC_C_SEQ];
    uint32_t cmd;

    /* Sequence-based handshake: a repeated command (two NEXTs, two SEEKs to
     * the same ms) still has a fresh sequence, so it is not dropped. */
    if (seq == CTRL[IPC_C_ACK])
        return;

    cmd = CTRL[IPC_C_CMD];

    switch (cmd) {
    case IPC_C_OPEN:
    case IPC_C_NEXT: {         /* NEXT = OPEN-style reopen on the live ring */
        unsigned i;
        codec_format_t f;

        if (s_codec != 0) {
            s_codec->close(s_cstate);
            s_codec = 0;
        }
        workbuf_release(WORKBUF_OWNER_OVL);
        for (i = 0; i < sizeof s_cstate; i++)
            ((uint8_t *)s_cstate)[i] = 0;
        s_codec = codec_by_id(CTRL[IPC_C_ARG]);
        if (s_codec != 0 && s_codec->open(s_cstate, "") == 0) {
            s_channels = 2;
            if (s_codec->format != 0) {
                (void)s_codec->format(s_cstate, &f);
                s_channels = (f.channels == 1) ? 1 : 2;
                if (f.sample_rate > 0)
                    s_rate = f.sample_rate;
            }
            trim_reset();
            (void)eq_bank_set_rate(&s_eq, s_rate);
            /* OPEN starts a new stream: stale history from another position
             * would click. NEXT is gapless, so it keeps the history (the rate
             * change, if any, already reset it inside set_rate). */
            if (cmd == IPC_C_OPEN) {
                eq_bank_reset(&s_eq);
                CTRL[IPC_T_PCM_MIN] = 0xFFFFFFFFu;
                CTRL[IPC_T_FILE_MIN] = 0xFFFFFFFFu;
                CTRL[IPC_T_DEC_MAX] = 0;
            }
            CTRL[IPC_C_BEOF] = 0;
            CTRL[IPC_C_BERR] = 0;
            CTRL[IPC_C_BSTATE] = IPC_BS_OPEN;
        } else {
            s_codec = 0;
            workbuf_release(WORKBUF_OWNER_OVL);
            CTRL[IPC_C_BERR] = 1;
            CTRL[IPC_C_BSTATE] = IPC_BS_ERROR;
        }
        break;
    }
    case IPC_C_SEEK:
        if (s_codec != 0) {
            (void)s_codec->seek(s_cstate, (long)CTRL[IPC_C_ARG]);
            trim_reset();               /* audible stream repositioned */
            s_lead_left = 0;            /* the delay is at the start only */
            eq_bank_reset(&s_eq);
            CTRL[IPC_C_BEOF] = 0;
        }
        break;
    case IPC_C_GAME:            /* B runs the game after the ack (main loop) */
        if (s_codec != 0) {
            s_codec->close(s_cstate);
            s_codec = 0;
        }
        workbuf_release(WORKBUF_OWNER_OVL);
        CTRL[IPC_C_BSTATE] = IPC_BS_IDLE;
        /* ARG picks the overlay: the PNG cover decoder, else the game. */
        s_game = CTRL[IPC_C_ARG] == OVL_ID_PNG ? (int)OVL_ID_PNG : (int)OVL_ID_GB;
        break;
    case IPC_C_CLOSE:
        if (s_codec != 0) {
            s_codec->close(s_cstate);
            s_codec = 0;
        }
        workbuf_release(WORKBUF_OWNER_OVL);
        CTRL[IPC_C_BSTATE] = IPC_BS_IDLE;
        break;
    default:
        break;
    }
    dmb();
    CTRL[IPC_C_ACK] = seq;        /* acknowledge the command sequence */
    dmb();
}

static int s_did_decode;            /* inner round reached the codec */

static void decode_round_inner(void)
{
    uint32_t rd, wr, freeb;
    int got, gain;

    if (s_codec == 0 || CTRL[IPC_C_BEOF])
        return;

    rd = CTRL[IPC_SH_RD];
    wr = CTRL[IPC_SH_WR];
    freeb = IPC_RING_BYTES - (wr - rd);
    if (freeb < CHUNK_FRAMES * 8u)
        return;                       /* ring full; the AP's ISR is draining */

    s_did_decode = 1;
    got = s_codec->decode(s_cstate, s_pcm, (int)CHUNK_FRAMES);
    if (got < 0) {
        CTRL[IPC_C_BERR] = (uint32_t)got;
        CTRL[IPC_C_BSTATE] = IPC_BS_ERROR;
        dmb();
        return;
    }
    if (got == 0) {
        CTRL[IPC_C_BEOF] = 1;         /* decoder drained */
        CTRL[IPC_C_BSTATE] = IPC_BS_EOF;
        dmb();
        return;
    }

    /* Gapless: drop the encoder-delay samples at the very start. */
    {
        long lead = s_lead_left;

        if (lead > 0) {
            /* The delay can span batches (LAME's 1105 > CHUNK_FRAMES):
             * count it down, or every batch is dropped as "delay". */
            if (lead >= got) {
                s_lead_left -= got;
                return;               /* whole batch was delay: drop it */
            }
            memmove(s_pcm, s_pcm + lead * s_channels,
                    (size_t)((long)(got - lead) * s_channels) *
                        sizeof(int32_t));
            got -= (int)lead;
            s_lead_left = 0;
        }
    }

    s_emitted += got;

    /* Gapless: stop at total - delay - padding (the last audible sample). */
    if (s_total > 0) {
        long tail = s_total - s_delay - s_pad;
        long emit;

        if (tail < 0)
            tail = 0;
        if (s_emitted >= tail) {
            emit = tail - (s_emitted - got);
            got = (emit > 0) ? (int)emit : 0;
            CTRL[IPC_C_BEOF] = 1;
            CTRL[IPC_C_BSTATE] = IPC_BS_EOF;
        }
    }
    if (got <= 0)
        return;                       /* nothing audible left in this batch */

    /* ReplayGain: fixed gain (Q16) on the trimmed PCM. */
    gain = (int)CTRL[IPC_C_RG];
    if (gain != 32768)
        rg_scale_pcm(s_pcm, (long)got * s_channels, gain);

    if (s_channels == 1) {            /* upmix mono -> stereo on the wire */
        int i;

        for (i = got - 1; i >= 0; i--) {
            s_pcm[2 * i] = s_pcm[i];
            s_pcm[2 * i + 1] = s_pcm[i];
        }
    }

    /* BRNOMT-76: install a newly published curve, then run the EQ on the
     * full block. The buffer is interleaved STEREO here (mono was upmixed
     * above), so the sample count is frames * 2. */
    {
        eq_curve_t curve;

        if (eq_ipc_read(CTRL, &s_eq_gen, &curve) == 1)
            (void)eq_bank_apply(&s_eq, &curve);
    }
    eq_bank_process(&s_eq, s_pcm, got * 2);

    {
        /* Telemetry: the PCM fill right before this write is the lowest it
         * gets in a round (the AP drained during the decode). */
        uint32_t fill = (wr - CTRL[IPC_SH_RD]) / 8u;

        if (fill < CTRL[IPC_T_PCM_MIN])
            CTRL[IPC_T_PCM_MIN] = fill;
        CTRL[IPC_T_FRAMES] += (uint32_t)got;
    }
    ring_write(wr, s_pcm, (uint32_t)got * 8u);
    wr += (uint32_t)got * 8u;
    dmb();
    CTRL[IPC_SH_WR] = wr;             /* publish after the data */
    dmb();
    I2S_INTCR |= INTCR_TX_EMPTY;      /* re-arm the AP's TX-empty feeder */
}

/* One decode round, with its cost accounted: cycles between the start and the
 * end of a round that actually decoded, minus what bcio spent waiting on the
 * file ring (IPC_T_WAIT grows inside the round). Idle spins are not counted. */
static void decode_round(void)
{
    uint32_t t0 = bt_now();
    uint32_t w0 = CTRL[IPC_T_WAIT];
    uint32_t cyc;

    s_did_decode = 0;
    decode_round_inner();
    if (!s_did_decode)
        return;
    cyc = bt_since(t0) - (CTRL[IPC_T_WAIT] - w0);
    if ((int32_t)cyc < 0)
        cyc = 0;
    CTRL[IPC_T_CYC] += cyc;
    if (cyc > CTRL[IPC_T_DEC_MAX])
        CTRL[IPC_T_DEC_MAX] = cyc;
}

/* Stream geometry the AP prescanned while pre-opening the file (BRNOMT-73):
 * lets the FLAC adapter skip its own header walk — that walk is a seek
 * round-trip per metadata block and sits inside the gapless boundary. */
static int b_prescan_read(unsigned *max_block, unsigned *channels,
                          unsigned long *seektable)
{
    if (CTRL[IPC_C_PRE_VALID] != 1u)
        return 0;
    *max_block = CTRL[IPC_C_PRE_MAXBLOCK];
    *channels = CTRL[IPC_C_PRE_CHANNELS];
    *seektable = (unsigned long)CTRL[IPC_C_PRE_SEEKTABLE];
    return 1;
}

void bb_reset(void)
{
    uint32_t *d, *s;

    for (d = _bb_data_start, s = _bb_data_load; d < _bb_data_end; )
        *d++ = *s++;
    for (d = _bb_bss_start; d < _bb_bss_end; )
        *d++ = 0u;
    dmb();

    /* Register AFTER the .data/.bss copy (the hook lives in the codec's
     * statics, which that copy just zeroed). */
    SCB_VTOR = (uint32_t)(uintptr_t)bb_vectors;
    __asm__ volatile("dsb\n\tisb" ::: "memory");
    bt_init();
    CTRL[IPC_T_PCM_MIN] = 0xFFFFFFFFu;
    CTRL[IPC_T_FILE_MIN] = 0xFFFFFFFFu;
    flac_set_prescan_source(b_prescan_read);
    eq_bank_init(&s_eq, s_rate);

    CTRL[IPC_SH_MAGIC] = IPC_SH_MAGIC_VAL;   /* phase-1 gate / AP poll */
    CTRL[IPC_C_BSTATE] = IPC_BS_IDLE;

    /* BRNOMT-97: sleep when a pass did nothing (ring full, paused, idle, no
     * command). The 1 ms SysTick wakes us; that bounds the added latency for
     * a command or a ring that just made room (the PCM ring covers >= 85 ms,
     * a chunk needs 1024 free frames). A command posted right after the check
     * waits at most that one tick. */
    for (;;) {
        handle_command();
        if (s_game) {
            /* The gb overlay's entry runs the game until the AP sets quit
             * in its control block, then returns NULL (ovl_start releases
             * the work buffer); png.bin decodes one cover and returns. */
            uint32_t id = (uint32_t)s_game;

            s_game = 0;
            (void)ovl_start(id);
            continue;
        }

        s_did_decode = 0;
        if (CTRL[IPC_SH_STATE] == IPC_SH_RUN)
            decode_round();
        if (!s_did_decode && CTRL[IPC_C_SEQ] == CTRL[IPC_C_ACK])
            __asm__ volatile("wfi" ::: "memory");
    }
}
