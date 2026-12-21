/*
 * audio_output.c — centralized audio output controller (audio HAL facade).
 *
 * The bring-up sequence in ao_configure_rate() is the VERBATIM dac_init()
 * body from dac_cs43131.c (commit c5d571f), including its step ordering
 * (plan hard constraint 2): power/reset GPIOs -> CRU gates -> I2C0 reset ->
 * mux scan -> rate lookup -> ACODEC PLL mux -> I2S1 -> CS43131 register
 * blocks -> HP check -> mono table -> unmute. Register writes live in the
 * extracted drivers (cs43131.c / rknano_i2s.c) with names kept 1:1.
 *
 * Feeder: playback streams from a caller-owned SPSC ring through the
 * ao_feeder_ring_irq backend (TX-empty IRQ; rknano_i2s.c). A DMA
 * ping-pong backend can replace the binding (audio_hal.h) without
 * touching player/codecs/ipc_b.
 */
#include "vol_range.h"
#include <stdint.h>

#include "audio_output.h"
#include "audio_hal.h"
#include "ao_rate_table.h"
#include "ao_regs.h"
#include "cs43131.h"
#include "dac_filter.h"
#include "rknano_i2s.h"
void log_printf(const char *fmt, ...);

/* BRNOMT-98: set the volume while the hardware mute is still asserted instead
 * of ramping 0xFF -> user (~86 ms at 0 dB). Build with
 * -DAO_UNMUTE_DIRECT=0 to restore the stock ramp if a click ever appears. */
#ifndef AO_UNMUTE_DIRECT
#define AO_UNMUTE_DIRECT 1
#endif

/* ---- feeder binding (seam: swap for DMA later) --------------------------- */

const ao_feeder_ops ao_feeder_ring_irq = {
    rknano_i2s_attach,
    rknano_i2s_detach,
    rknano_i2s_kick,
    rknano_i2s_hold,
};

static const ao_feeder_ops *s_feeder = &ao_feeder_ring_irq;

/* Frames drained to the I2S FIFO (progress accounting; incremented once
 * per stereo frame pulled from the ring). */
static volatile long s_frames_played;

/* Current user-volume attenuation code (0x090001/2; 0.5 dB/step, 0x00 =
 * 0 dB). Kept across configure() so a track relock lands on the same
 * level (the stock ramps 0xFF -> its user level for the same reason). */
#ifdef BOARD_AP30
/* AP30: until the player sets a level, play nothing rather than 0 dB. */
static uint8_t s_volume_atten = 0xFF;
#else
static uint8_t s_volume_atten;
#endif

/* Current user volume in dB*1 (for fade_in() and the pre-DAC cache). */
#ifdef BOARD_AP30
static int s_volume_db = -60;
#else
static int s_volume_db;
#endif

/* BRNOMT-67: play/pause fade duration. 0 = immediate; seeded from the
 * `fade` setting by the app (150/300/500 ms). */
static int s_fade_ms;

/* Set once configure() completed the verified bring-up. Before that the
 * CS43131 is unpowered and the I2C0 bus is uninitialised: a volume write
 * would spin in i2c_wait timeouts for seconds (the UI can set volume
 * before any track exists). The cached level is applied by the first
 * configure()'s unmute ramp instead. */
static int s_dac_ready;

/* PDN_DONE tries of the last rate set, for the LOG (audio_output.h). */
int g_ao_pdn_tries;

/* Last configured format — the stock FUN_03056550 early-exit: a re-open
 * at the SAME format keeps the DAC/I2S state instead of re-running the
 * bring-up (no I2S reset, no ~200 ms of init delays, no click). */
static audio_format_t s_fmt;
static int s_fmt_valid;

/* DAC reconstruction filter = CS43131 / CS43198 PCM filter MAP 0x090000.
 * The values, names and glyphs live in dac_filter.c; index 0 (0x02) is the value the
 * bring-up has always written, so the default is byte-for-byte the previous
 * behaviour. The filter selects the DAC's interpolation/decimation response
 * only — the PCM stream is not processed. */
static int s_filter;

/* AP30 headphone gain = CS43198 Analog Output Control 1 (MAP 0x080000,
 * datasheet DS1156 §7.5.1): OUT_FS[5:4] full scale + bit 0 +1dB_EN. The stock
 * firmware writes 0x10 or 0x31 from one settings byte: Low / High gain.
 * 0x31 = OUT_FS 11 + +1dB_EN = 2 V. 0x10 = OUT_FS 01, which the CS43198
 * datasheet marks reserved (its documented values are 10 = 1.41 V and
 * 11 = 1.73 V; the 1 V figure is from the CS43131 table, DS1155), so the
 * real Low level is unmeasured. We write the stock value. OUT_FS may only
 * change while PDN_HP is set. */
static int s_hp_gain_high;

static uint8_t ao_hp_ctl1(void)
{
    return s_hp_gain_high ? 0x31u : 0x10u;
}

/* Bluetooth level (EchoPod "Standard" vs "Louder"). The module takes the
 * DAC's analogue output, so this is only a volume-table difference: Standard
 * sits 13 codes = 6.5 dB below the wired level, Louder is the wired level.
 * ReChord has always sent the module the wired level (Louder), and that is
 * the default; the cut applies only while the route is active. */
#define AO_BT_STANDARD_EXTRA_CODES 13
static int s_bt_louder = 1;
static int s_bt_routed;

/* Effective user attenuation code for the CURRENT route. Everything that
 * writes the user level (set/fade-in/unmute) goes through this so a Standard
 * Bluetooth route is attenuated consistently and survives track relocks. */
static uint8_t ao_user_atten(void)
{
    int code = (int)ao_volume_atten_code(s_volume_db);

    if (s_volume_db <= VOL_OFF_DB)
        return 0xFE;              /* -inf step: deepest code that is not the
                                     0xFF "faded out" marker               */
#ifdef BOARD_AP30
    /* AP30: the module's analogue input wants line level (device tests
     * v59-v61: -29 dB and below inaudible, -10 dB barely loud enough).
     * Standard divides the attenuation by 3 (wheel -30 dB plays at -10 dB);
     * Louder by 4 (wheel -40 dB plays at -10 dB). Louder used to be a fixed
     * 0 dB, which left the wheel dead (user report, v1.2.0). */
    if (s_bt_routed)
        code = s_bt_louder ? code / 4 : code / 3;
#else
    if (!s_bt_louder && s_bt_routed)
        code += AO_BT_STANDARD_EXTRA_CODES;
#endif
    if (code > 0xFE)
        code = 0xFE;
    return (uint8_t)code;
}

/* Re-apply the user level after a route or Bluetooth-level change. Silent
 * when the DAC is down (the next configure/fade_in picks the new level) or
 * faded out (the next fade_in does). */
static void ao_reapply_user_level(void)
{
    uint8_t target;

    if (!s_dac_ready || s_volume_atten == 0xFF)
        return;
    target = ao_user_atten();
    if (target == s_volume_atten)
        return;
    dac_volume_ramp(s_volume_atten, target);
    s_volume_atten = target;
}

/* Ring pull for the IRQ feeder: one int32 stereo frame (8 bytes) per call,
 * split into the two 32-bit left-justified slot words the wire wants. */
static int ao_ring_pull(uint32_t *left, uint32_t *right, void *user)
{
    ringbuf_t *rb = (ringbuf_t *)user;
    int32_t frame[2];

    if (rb_read(rb, frame, sizeof frame) != sizeof frame)
        return 0;
    *left = (uint32_t)frame[0];
    *right = (uint32_t)frame[1];
    s_frames_played++;
    return 1;
}

/* ---- controller API ------------------------------------------------------ */

int audio_output_init(void)
{
    /* State-only today: hardware comes up in configure() with the verified
     * full bring-up sequence (see ao_configure_rate). */
    s_frames_played = 0;
    return 0;
}

/* ---- bring-up (VERBATIM dac_init body, commit c5d571f) ------------------- */

static int ao_configure_rate(uint32_t rate_hz)
{
    const dac_rate_t *rt = 0;
    int i, cand;

#ifdef BOARD_AP30
    /* AP30: ONE CS43198 (stereo) on I2C1 + an RT6863 amp, from the stock
     * codec open (m033 0x0308DDD0) and DAC init (0x03051F8E/0x03051CB2),
     * ap30/docs/HARDWARE.md "Audio". The I2S side is the Echo's: stock
     * 0x03056960(1, 2, ...) muxes GPIO1.0..1.3 to I2S1A and gates the same
     * clocks. Differences from the Echo path: no mono table (one stereo
     * chip, not a mono pair), no GPIO2.0 hardware mute (it is the volume
     * wheel), and the volume starts MUTED (stock writes 0 dB here) and only
     * reaches the user level through the ramp below. */
    (void)cand;
    s_step = DAC_STEP_POWER;
    cru_gate(G_PCLK_GPIO1, 1);
    ap30_gpio_out(2, 1, 1);                 /* hardware mute on            */
    ap30_gpio_out(0, 12, 0);
    ap30_gpio_out(1, 4, 1);                 /* RT6863 amp enable           */
    ap30_gpio_out(2, 14, 1);
    ap30_gpio_out(2, 14, 1);
    ap30_gpio_out(2, 2, 1);                 /* CS43198 out of reset        */
    if (!s_dac_ready) {                     /* a rate change: already up   */
        dac_delay_ms(2);
        dac_delay_ms(1);
        dac_delay_ms(8);
    }

    s_step = DAC_STEP_GATES;
    cru_gate(G_CLK_ACODEC, 1);
    cru_gate(G_CLK_I2S1_SRC, 1);
    cru_gate(G_CLK_I2S1_FRAC, 1);
    cru_gate(G_CLK_I2S1_OUT, 1);
    cru_gate(G_CLK_I2S1, 1);
    cru_gate(G_PCLK_I2S1, 1);
    cru_gate(G_PCLK_I2C1, 1);
    cru_gate(G_PCLK_ACODEC, 1);
    cru_rst(R_I2C1_SRST, 1);
    dac_delay_ms(1);
    cru_rst(R_I2C1_SRST, 0);

    s_step = DAC_STEP_I2C_SCAN;
    I2C_CON = 0;
    if (i2c0_scan() < 0)
        return DAC_ERR_NOCHIP;

    /* A new rate while the DAC is up (the previous configure() powered the
     * amplifier and the serial port): DS1156 4.1.7 / 5.5.1 want PDN_HP
     * first, PDN_DONE, then PDN_ASP, before the port's clocks or its rate
     * change (else "the CS43198 enters an unresponsive state"). The 0xF6
     * below used to drop both at once, after SCLK/LRCK had moved. */
    i = 0;
    if (s_dac_ready) {
        uint8_t st = 0;

        /* The stop turned TX off. PDN_DONE follows the end of the stop's
         * mute ramp, which the DAC steps by the serial clocks: without them
         * it never came, and the device LOG shows the whole 100-try wait at
         * every rate change. Run TX at the old rate for the wait (an empty
         * FIFO, the volume muted; i2s1_setup() below resets the block). */
        I2S_XFER = 1;
        dac_map_write(0x00020000, 0xB6);    /* PDN_HP; ASP, XTAL still up  */
        for (; i < 100 && !(st & 0x01u); i++) {
            dac_delay_ms(1);
            dac_map_read(0, 0x0F0000, &st); /* PDN_DONE_INT (set if masked) */
        }
        dac_map_write(0x00020000, 0xF6);    /* then PDN_ASP                */
        I2S_XFER = 0;
    }
    g_ao_pdn_tries = i;

    s_step = DAC_STEP_RATE;
    for (i = 0; i < 13; i++) {
        if (dac_rates[i].rate == rate_hz) {
            rt = &dac_rates[i];
            break;
        }
    }
    if (!rt)
        return DAC_ERR_ARG;
    acodec_mux(rt->mux[0], rt->mux[1], rt->mux[2], rt->mux[3]);

    s_step = DAC_STEP_I2S;
    i2s1_setup(rt->rate, rt->mclk);

    s_step = DAC_STEP_DAC_REGS;
    dac_map_write(0x000B0000, 0x1E);        /* stock 0x03051F8E            */
    dac_map_write(0x00020052, 0x02);

    s_step = DAC_STEP_HP_CHECK;
    {
        uint8_t st = 0;

        dac_map_read(0, 0x0F0000, &st);
        s_hp_status[0] = s_hp_status[1] = st;
    }

    s_step = DAC_STEP_DAC_REGS2;
    dac_map_write(0x000F0010, 0xE7);
    dac_map_write(0x00020000, 0xF6);        /* parked powered down         */
    dac_map_write(0x0001000C, 0x04);        /* ASP 32-bit slots            */
    dac_map_write(0x00040010, 0x01);
    dac_map_write(0x00040011, 0x00);
    dac_map_write(0x00040012, 0x08);
    dac_map_write(0x00040013, 0x00);
    dac_map_write(0x00040014, 0x1F);
    dac_map_write(0x00040015, 0x00);
    dac_map_write(0x00040016, 0x3F);
    dac_map_write(0x00040017, 0x00);
    dac_map_write(0x00040018, 0x0C);
    dac_map_write(0x00040019, 0x0A);
    dac_map_write(0x00050000, 0x00);
    dac_map_write(0x00050001, 0x00);
    dac_map_write(0x0005000A, 0x07);        /* ch A: 32-bit, slot phase 0  */
    dac_map_write(0x0005000B, 0x0F);        /* ch B: 32-bit, slot phase 1  */
    dac_map_write(0x00090000, dac_filter_get(s_filter)->reg);
    dac_volume_set(0xFF);                   /* MUTED (stock: 0 dB)         */
    dac_map_write(0x00090003, 0xEC);
    dac_map_write(0x00090004, 0x00);
    /* ASP_SPRATE while the port is down: DS1156 4.8.1 wants it set before
     * the port is enabled (it was written after the power-up below). */
    dac_map_write(0x0001000B, rt->dac);

    s_step = DAC_STEP_DAC_REGS3;
    dac_map_write(0x000B0000, 0x1E);
    /* The Class H supply settles after power-up; at a rate change the
     * setting is the one written at power-up, so there is nothing to wait
     * for (the DS asks for 12 ms after PDN_HP is cleared, kept below). */
    if (!s_dac_ready)
        dac_delay_ms(80);
    dac_map_write(0x00080000, ao_hp_ctl1());   /* gain: written while PDN_HP */
    dac_map_write(0x000D0000, 0x04);
    dac_map_write(0x000D0001, 0x00);
    dac_map_write(0x000F0010, 0x87);
    dac_map_write(0x000F0011, 0x07);
    dac_map_write(0x00010006, 0x04);
    dac_map_write(0x0001000D, 0x02);
    dac_map_write(0x00010010, 0x99);
    dac_map_write(0x00180000, 0x45);
    dac_map_write(0x00010010, 0x00);
    dac_pdn_up(0x40);                       /* PDN_ASP off                 */
    dac_map_write(0x00010010, 0x99);
    dac_map_write(0x00080032, 0x20);
    dac_pdn_up(0x10);                       /* PDN_HP off                  */
    dac_delay_ms(10);
    dac_map_write(0x00080032, 0x00);
    dac_map_write(0x00010010, 0x00);

    s_step = DAC_STEP_VOLUME;
    dac_delay_ms(10);

    s_step = DAC_STEP_UNMUTE;
    /* Hardware mute release (stock output enable, m033 0x308E1B6): GPIO0.12
     * low, 10 ms, GPIO2.1 LOW (GPIO2.1 high = muted; the stock raises it
     * before every stop, 0x308D8C2). Stock then drives GPIO2.14 LOW: its
     * GPIO2.14-high branch (0x0308E200) depends on a flag at 0x03022878
     * that nothing sets, so the low branch (0x0308E23E) always runs. We
     * keep GPIO2.14 high on purpose: low feeds the DAC output to the
     * Bluetooth module (device tests v59-v62), which only the BT route
     * wants. The DAC volume is still 0xFF here, so the release itself is
     * silent. */
    ap30_gpio_out(0, 12, 0);
    dac_delay_ms(10);
    ap30_gpio_out(2, 1, 0);
    ap30_gpio_out(2, 14, 1);
    if (s_fade_ms > 0) {
        s_volume_atten = 0xFF;              /* fade_in() ramps it up       */
    } else {
        uint8_t target = s_volume_atten;

        s_volume_atten = 0xFF;
        dac_volume_ramp(0xFF, target);      /* soft, from mute             */
        s_volume_atten = target;
    }
    s_step = DAC_STEP_DONE;
    return DAC_OK;
#endif

    /* Ref order (FUN_03056550): power/reset GPIOs FIRST, then gates,
     * then the I2C0 soft reset, and only then touch I2C0. */
    s_step = DAC_STEP_POWER;
    /* Clock the GPIO/PCLK domain BEFORE the power writes (ref gates 0x95 =
     * PCLK_GPIO1, dac.md §6): if the GPIO bus clock is off the power/reset
     * writes are dropped and the CS43131s stay in power-down, ACKing nothing. */
    cru_gate(G_PCLK_GPIO1, 1);
    dac_power_sequence();

    s_step = DAC_STEP_GATES;
    cru_gate(G_CLK_ACODEC, 1);
    cru_gate(G_CLK_I2S1_SRC, 1);
    cru_gate(G_CLK_I2S1_FRAC, 1);
    cru_gate(G_CLK_I2S1_OUT, 1);
    cru_gate(G_CLK_I2S1, 1);
    cru_gate(G_PCLK_I2S1, 1);
    cru_gate(G_PCLK_I2C0, 1);
    cru_gate(G_PCLK_ACODEC, 1);

    cru_rst(R_I2C0_SRST, 1);               /* ref: rst assert, ~100 us,  */
    dac_delay_ms(1);                        /* release (FUN_03051430)     */
    cru_rst(R_I2C0_SRST, 0);

    s_step = DAC_STEP_I2C_SCAN;
    I2C_CON = 0;                            /* ref: idle before CLKDIV    */
    cand = i2c0_scan();
    if (cand < 0)
        return DAC_ERR_NOCHIP;

    s_step = DAC_STEP_RATE;
    for (i = 0; i < 13; i++) {
        if (dac_rates[i].rate == rate_hz) {
            rt = &dac_rates[i];
            break;
        }
    }
    if (!rt)
        return DAC_ERR_ARG;

    /* ACODEC mux for this rate (verbatim from ref). */
    acodec_mux(rt->mux[0], rt->mux[1], rt->mux[2], rt->mux[3]);

    s_step = DAC_STEP_I2S;
    i2s1_setup(rt->rate, rt->mclk);

    s_step = DAC_STEP_DAC_REGS;
    dac_map_write(0x000B0000, 0x1F);
    dac_delay_ms(80);
    dac_gpio_out(1, 4, 1);            /* amp/HP enable (ref FUN_03051478)  */
    dac_map_write(0x00020052, 0x02);

    s_step = DAC_STEP_HP_CHECK;
    {
        uint8_t st0 = 0, st1 = 0;

        dac_map_read(0, 0x0F0000, &st0);
        dac_map_read(1, 0x0F0000, &st1);
        s_hp_status[0] = st0;
        s_hp_status[1] = st1;
        /* Ref aborts only if BOTH chips fail the check. */
        if ((st0 & 0x03u) == 0x03u && (st1 & 0x03u) == 0x03u)
            return DAC_ERR_HP;
    }

    s_step = DAC_STEP_DAC_REGS2;
    dac_map_write(0x000F0010, 0xE7);
    dac_map_write(0x00020000, 0xF6);
    /* MAP 0x01000C (Serial Port Sample Bit Size, datasheet §7.1.8):
     * ASP_SPSIZE = 00 = 32 bits (XSP_SPSIZE stays 01 = 24; DSD path unused).
     * This is the "tell the DAC" register. The AP carries every source
     * LEFT-JUSTIFIED in a 32-bit word (a 16-bit sample is `s16 << 16`, a
     * 24-bit one `s24 << 8`), so a 32-bit ASP word reads 16/24/32-bit content
     * at full scale with no truncation. The value already matches the
     * hardware-verified reference; increment 4.1 made the decode path honour
     * it (was truncated to 16 bits by `drflac_read_pcm_frames_s16`). */
    dac_map_write(0x0001000C, 0x04);
    dac_map_write(0x00040010, 0x01);
    dac_map_write(0x00040011, 0x00);
    dac_map_write(0x00040012, 0x08);
    dac_map_write(0x00040013, 0x00);
    dac_map_write(0x00040014, 0x1F);
    dac_map_write(0x00040015, 0x00);
    dac_map_write(0x00040016, 0x3F);
    dac_map_write(0x00040017, 0x00);
    dac_map_write(0x00040018, 0x0C);
    dac_map_write(0x00040019, 0x0A);
    dac_map_write(0x00050000, 0x00);
    dac_map_write(0x00050001, 0x00);
    /* Per-chip ASP channel size + enable (MAP 0x05000A/B, datasheet
     * §7.3.23/24 — NOT an output gain): ASP_RX_CHn_RES = 11 = 32 bits per
     * channel, CHn_EN = 1 (data propagated to the internal path). The
     * per-chip active-phase bit separates the two chips: L chip 0x07 (AP=0),
     * R chip 0x0F (AP=1). Ref FUN_03055ecc. Word length is 32 bits here too —
     * together with 0x01000C this is the whole "communicate the depth" story. */
    dac_map_write_chan(0, 0x0005000A, 0x07);
    dac_map_write_chan(0, 0x0005000B, 0x07);
    dac_map_write_chan(1, 0x0005000A, 0x0F);
    dac_map_write_chan(1, 0x0005000B, 0x0F);
    dac_map_write(0x00090000, dac_filter_get(s_filter)->reg);
    dac_volume_set(0xFF);            /* ref FUN_03055f28(255): volume mute   */
    dac_map_write(0x00090003, 0xEC);
    dac_map_write(0x00090004, 0x00);

    s_step = DAC_STEP_MONO;
    for (i = 0; i < 24; i++)
        dac_map_write(dac_mono_seq[i].map, dac_mono_seq[i].val);

    s_step = DAC_STEP_DAC_REGS3;
    dac_map_write(0x000B0000, 0x1F);
    dac_delay_ms(80);
    dac_map_write(0x00080000, 0x10);
    dac_map_write(0x000D0000, 0x04);
    dac_map_write(0x000D0001, 0x00);
    dac_map_write(0x000F0010, 0x87);
    dac_map_write(0x000F0011, 0x07);
    dac_map_write(0x00010006, 0x04);
    dac_map_write(0x0001000D, 0x02);
    dac_map_write(0x00010010, 0x99);
    dac_map_write(0x00180000, 0x45);
    dac_map_write(0x00010010, 0x00);
    dac_pdn_up(0x40);                    /* PDN_ASP up — ref FUN_03056c68(0x40) */
    dac_map_write(0x00010010, 0x99);
    dac_map_write(0x00080032, 0x20);
    dac_pdn_up(0x10);                    /* PDN_HP up — ref FUN_03056c68(0x10)  */
    dac_delay_ms(10);
    dac_map_write(0x00080032, 0x00);
    dac_map_write(0x00010010, 0x00);

    s_step = DAC_STEP_VOLUME;
    /* Per-rate DAC control byte (ref: MAP 0x01000B). */
    dac_map_write(0x0001000B, rt->dac);
    dac_delay_ms(10);

    s_step = DAC_STEP_UNMUTE;
    /* Stock FUN_030563b0 output-enable (jack-plugged branch), REA/Ghidra
     * decompiled from ref fw1: GPIO2.14 = 1 then GPIO2.0 = 0 — GPIO2.0 HIGH
     * is a HARDWARE MUTE (the power-on trio drives it high on purpose), so
     * leaving it asserted silences a perfectly configured DAC. Then the
     * volume regs PCM_VOLUME_B/A (0x090001/0x090002, FUN_03055f28) fade
     * 0xFF -> the user level via FUN_03055f48. The stock's level variable
     * is 0 at boot (= 0 dB), and dac_volume_ramp is that fade — do NOT
     * replace it with a bare write to 0x010009: that MAP is RESERVED and
     * the real volume regs then sit at their -60 dB reset default
     * (the "extremely quiet" bug). */
    dac_gpio_out(2, 14, 1);
#if AO_UNMUTE_DIRECT
    /* GPIO2.0 (hardware mute) is still high here, so the level is heard only
     * when the mute is released. With a fade configured, start silent and let
     * audio_output_fade_in() ramp to the user level (BRNOMT-67); otherwise
     * write the target directly (the fast first-Play path). */
    if (s_fade_ms > 0) {
        dac_volume_set(0xFF);
        s_volume_atten = 0xFF;
    } else {
        dac_volume_set(s_volume_atten);
    }
    dac_gpio_out(2, 0, 0);
    dac_gpio_out(1, 4, 1);            /* amp enable again (ref)           */
#else
    dac_gpio_out(2, 0, 0);
    dac_gpio_out(1, 4, 1);            /* amp enable again (ref)           */
    dac_volume_ramp(0xFF, s_volume_atten); /* FUN_03055f48(0xff, user level) */
#endif
    /* Ref FUN_03055ecc again right before the feed. */
    dac_map_write_chan(0, 0x0005000A, 0x07);
    dac_map_write_chan(0, 0x0005000B, 0x07);
    dac_map_write_chan(1, 0x0005000A, 0x0F);
    dac_map_write_chan(1, 0x0005000B, 0x0F);
    dac_delay_ms(10);

    s_step = DAC_STEP_DONE;
    return DAC_OK;
}

int audio_output_configure(const audio_format_t *fmt)
{
    int rc;

    if (fmt == 0 || fmt->sample_rate == 0)
        return DAC_ERR_ARG;
    if (!ao_format_bits_ok(fmt->bits))   /* 16 / 24 / 32 (see audio_hal.h)  */
        return DAC_ERR_ARG;
    if (fmt->channels < 1 || fmt->channels > 2)
        return DAC_ERR_ARG;

    /* Stock FUN_03056550 early-exit: same-format re-open keeps the
     * DAC/I2S state (registers untouched; format changes take the full
     * verified sequence). This is what makes track changes click-free
     * and fast.
     *
     * `bits` is deliberately NOT part of the compare: the bring-up fixes
     * the ASP word length at 32 bits for every source (ASP_SPSIZE = 00, see
     * ao_configure_rate), so the source depth does not change the DAC state
     * — a 16 <-> 24/32 depth change must not force a relock (and its
     * ~200 ms gap/click) on a mixed-depth playlist. */
    if (s_dac_ready && s_fmt_valid &&
        s_fmt.sample_rate == fmt->sample_rate &&
        s_fmt.channels == fmt->channels)
        return DAC_OK;

    rc = ao_configure_rate(fmt->sample_rate);
    if (rc == DAC_OK) {
        s_dac_ready = 1;
        s_fmt = *fmt;
        s_fmt_valid = 1;
    }
    return rc;
}

int audio_output_start(ringbuf_t *pcm_ring)
{
    rknano_i2s_start();
    if (pcm_ring != 0)
        s_feeder->attach(ao_ring_pull, pcm_ring);
    return 0;
}

void audio_output_stop(void)
{
    rknano_i2s_stop();
}

void audio_output_detach(void)
{
    s_feeder->detach();
}

void audio_output_hold(int held)
{
    s_feeder->hold(held);
}

void audio_output_kick(void)
{
    s_feeder->kick();
}

long audio_output_frames_played(void)
{
    return s_frames_played;
}

void audio_output_clear_played(void)
{
    s_frames_played = 0;
}

void audio_output_power_off(void)
{
#ifdef BOARD_AP30
    if (!s_dac_ready) {
        s_fmt_valid = 0;
        return;                     /* never brought up: nothing to stop */
    }
#endif
    dac_output_off();
    s_dac_ready = 0;
    s_fmt_valid = 0;
    /* Audio clocks off while idle. configure() enables every one of these
     * again before it touches I2C0/I2S1; PCLK_GPIO1 stays on because the
     * panel and the GPIO writes need it. */
    cru_gate(G_CLK_ACODEC, 0);
    cru_gate(G_CLK_I2S1_SRC, 0);
    cru_gate(G_CLK_I2S1_FRAC, 0);
    cru_gate(G_CLK_I2S1_OUT, 0);
    cru_gate(G_CLK_I2S1, 0);
    cru_gate(G_PCLK_I2S1, 0);
    cru_gate(G_PCLK_I2C0, 0);
    cru_gate(G_PCLK_ACODEC, 0);
}

int audio_output_is_ready(void)
{
    return s_dac_ready;
}

void audio_output_set_fade_ms(int ms)
{
    if (ms < 0)
        ms = 0;
    if (ms > 2000)
        ms = 2000;
    s_fade_ms = ms;
}

void audio_output_fade_out(void)
{
    if (!s_dac_ready)
        return;
    if (s_fade_ms > 0)
        dac_volume_ramp_ms(s_volume_atten, 0xFF, (unsigned)s_fade_ms);
    else
        dac_volume_set(0xFF);
    s_volume_atten = 0xFF;
}

void audio_output_fade_in(void)
{
    uint8_t target;

    if (!s_dac_ready)
        return;
    target = ao_user_atten();
    if (s_fade_ms > 0)
        dac_volume_ramp_ms(s_volume_atten, target, (unsigned)s_fade_ms);
    else
        dac_volume_set(target);
    s_volume_atten = target;
}

/* Fade-in that does not block: the start returns at once and the main loop
 * moves the level toward the user's, paced by the clock (the DAC's PCM_SZC
 * soft ramp smooths each write). Any other volume write (wheel, pause, stop)
 * ends it: the poll sees a level it did not write. */
static uint8_t s_fadein_on, s_fadein_last;
static unsigned long s_fadein_t0;

void audio_output_fade_in_begin(unsigned long now_ms)
{
    if (!s_dac_ready)
        return;
    if (s_fade_ms <= 0) {
        audio_output_unmute();
        return;
    }
    s_fadein_t0 = now_ms;
    s_fadein_last = s_volume_atten;
    s_fadein_on = 1;
}

int audio_output_fade_in_poll(unsigned long now_ms)
{
    unsigned long el;
    int to, v;

    if (!s_fadein_on)
        return 0;
    if (!s_dac_ready || s_volume_atten != s_fadein_last) {
        s_fadein_on = 0;
        return 0;
    }
    to = ao_user_atten();
    el = now_ms - s_fadein_t0;
    v = (el >= (unsigned long)s_fade_ms) ? to :
        0xFF - (int)((unsigned long)(0xFF - to) * el / (unsigned long)s_fade_ms);
    if (v < to)
        v = to;
    if (v != s_volume_atten) {
        dac_volume_set((uint8_t)v);
        s_volume_atten = (uint8_t)v;
        s_fadein_last = (uint8_t)v;
    }
    if (v == to)
        s_fadein_on = 0;
    return s_fadein_on;
}

/* Unmute without the user fade (track changes): write the target level
 * directly. PCM_SZC (0x090003 = 0xEC) soft-ramps the register step, the same
 * way the stock's fade-off path unmuted. */
void audio_output_unmute(void)
{
    uint8_t target;

    if (!s_dac_ready)
        return;
    target = ao_user_atten();
    dac_volume_set(target);
    s_volume_atten = target;
}

/* Stop/track-change mute: the stock's fixed 2 ms/step ramp (no user fade),
 * so skipping a track does not wait for the play/pause fade duration. */
void audio_output_quick_mute(void)
{
    if (!s_dac_ready)
        return;
    dac_volume_ramp(s_volume_atten, 0xFF);
    s_volume_atten = 0xFF;
}

void audio_output_set_volume_db(int db)
{
    uint8_t code;

    /* dB -> PCM_VOLUME codes via the pure integer mapping
     * (audio_hal.h ao_volume_atten_code: 2 codes per dB, 0x00 = 0 dB,
     * 0xFF = -127.5 dB — datasheet volume decode; positive dB clamps at
     * 0). Ramp, don't jump: PCM_SZC soft ramp is enabled (0x09 0003 =
     * 0xEC) and the stock volume path (FUN_03055f48) is a soft ramp to
     * the user level — this is that setter. */
    s_volume_db = db;
    code = ao_user_atten();
    if (!s_dac_ready) {
        s_volume_atten = code;   /* cached -> first configure() unmute ramp */
        return;
    }
    /* Faded out (pause/stop): keep the hardware silent and only cache the
     * new level; the next fade_in() ramps to it. Without this, moving the
     * volume while paused would unmute the DAC. */
    if (s_volume_atten == 0xFF)
        return;
    dac_volume_ramp(s_volume_atten, code);
    s_volume_atten = code;
}

/* Same level change in ONE register write (the DAC's PCM_SZC soft ramp still
 * smooths the step). For the polled USB DAC loop: the 2 ms/step ramp above
 * blocks it long enough to miss isochronous packets (field report: stutter
 * on every wheel step or PC volume change). */
void audio_output_set_volume_db_now(int db)
{
    uint8_t code;

    s_volume_db = db;
    code = ao_user_atten();
    if (!s_dac_ready || s_volume_atten == 0xFF) {
        if (!s_dac_ready)
            s_volume_atten = code;
        return;
    }
    dac_volume_set(code);
    s_volume_atten = code;
}

/* One step of a non-blocking ramp toward `db`: moves the register at most
 * `max_codes` (0.5 dB each) and returns nonzero while not there yet. The
 * USB DAC calls it once per bus frame, so a big jump (wheel spun, PC slider
 * dragged) glides over tens of ms instead of landing as one click. */
int audio_output_volume_step(int db, int max_codes)
{
    int code, v;

    s_volume_db = db;
    code = ao_user_atten();
    if (!s_dac_ready || s_volume_atten == 0xFF) {
        if (!s_dac_ready)
            s_volume_atten = (uint8_t)code;
        return 0;
    }
    v = s_volume_atten;
    if (v == code)
        return 0;
#ifdef BOARD_AP30
    if (dac_volume_async_poll())
        return 1;                       /* previous step still on the bus */
#endif
    if (code > v)
        v = (v + max_codes > code) ? code : v + max_codes;
    else
        v = (v - max_codes < code) ? code : v - max_codes;
#ifdef BOARD_AP30
    dac_volume_async((uint8_t)v);
#else
    dac_volume_set((uint8_t)v);
#endif
    s_volume_atten = (uint8_t)v;
    return v != code;
}

void audio_output_set_filter(int filter)
{
    s_filter = dac_filter_clamp(filter);
    /* Before the first configure() the value is only cached: the bring-up
     * writes it in the BEFORE_MONO block. Live changes rewrite MAP 0x090000
     * on both chips in one dac_map_write() (the verified broadcast), exactly
     * as EchoPod's filter picker does. */
    if (s_dac_ready)
        dac_map_write(0x00090000, dac_filter_get(s_filter)->reg);
}

void audio_output_set_gain(int high)
{
    high = high ? 1 : 0;
    if (high == s_hp_gain_high)
        return;
    s_hp_gain_high = high;
#ifdef BOARD_AP30
    /* Before the first configure() only cache it: the bring-up writes it.
     * Live: silence (volume + hardware mute), power the HP stage down, change
     * OUT_FS, power it back up, restore the level. */
    if (s_dac_ready) {
        uint8_t level = s_volume_atten;
        uint8_t v = 0xFF;

        if (level != 0xFF)
            dac_volume_ramp(level, 0xFF);
        ap30_gpio_out(2, 1, 1);                 /* hardware mute           */
        if (dac_map_read(0, 0x00020000, &v) == DAC_OK)
            dac_map_write(0x00020000, (uint8_t)(v | 0x10u));   /* PDN_HP  */
        dac_delay_ms(2);
        dac_map_write(0x00080000, ao_hp_ctl1());
        dac_map_write(0x00010010, 0x99);
        dac_map_write(0x00080032, 0x20);
        dac_pdn_up(0x10);
        dac_delay_ms(10);
        dac_map_write(0x00080032, 0x00);
        dac_map_write(0x00010010, 0x00);
        ap30_gpio_out(2, 1, 0);
        if (level != 0xFF)
            dac_volume_ramp(0xFF, level);
        s_volume_atten = level;
    }
#endif
}

void audio_output_set_bluetooth_level(int louder)
{
    s_bt_louder = louder ? 1 : 0;
    ao_reapply_user_level();
}

void audio_output_bluetooth_route(int routed)
{
    routed = routed ? 1 : 0;
    if (routed == s_bt_routed)
        return;
    s_bt_routed = routed;
    ao_reapply_user_level();
    log_printf("audio: bt route %d, vol %d dB, atten code %u", routed,
               (int)s_volume_db, (unsigned)ao_user_atten());
}

int audio_output_feed_blocking(const int16_t *pcm, int frames)
{
    return rknano_i2s_feed(pcm, frames);
}
