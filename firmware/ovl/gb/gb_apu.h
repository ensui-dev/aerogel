/*
 * gb_apu.h -- Compact pure-integer 4-channel Game Boy / GBC APU synthesizer.
 *
 * Pure C99, zero floats, zero dynamic allocation, zero division in the inner
 * render loop. Generates stereo interleaved int16_t PCM at 22,050 Hz
 * (upsampled 2x to 44,100 Hz on AP30's CS43198) with hardware-accurate NR52
 * channel-active flags.
 *
 * Kept outside ovl_gb.c's checkpoint struct (s_st) so existing save states
 * remain compatible; gb_apu_sync() rebuilds live state from hram_io[0x10..0x3F].
 */
#ifndef RECHORD_GB_APU_H
#define RECHORD_GB_APU_H

#include <stdint.h>
#include <string.h>

#define GB_APU_RATE      22050u
#define GB_APU_CLOCK     4194304u
#define GB_APU_STEP_INT  (GB_APU_CLOCK / GB_APU_RATE)   /* 190 T-cycles */
#define GB_APU_STEP_REM  (GB_APU_CLOCK % GB_APU_RATE)   /* 4804 / 22050 */
#define GB_APU_SEQ_CYC   8192u                          /* 512 Hz frame seq */

typedef struct {
    uint8_t  on;
    uint8_t  dac;
    uint8_t  step;          /* duty step 0..7 */
    uint8_t  vol;           /* 0..15 */
    uint8_t  env_cnt;
    uint8_t  env_per;
    uint8_t  env_dir;       /* 1 = inc, 0 = dec */
    uint8_t  len_en;
    uint16_t len;
    int32_t  timer;         /* T-cycles until next waveform step */
    uint16_t period;        /* T-cycles per step */
    /* Ch1 sweep */
    uint16_t sw_shadow;
    uint8_t  sw_en;
    uint8_t  sw_cnt;
} gb_apu_sq_t;

typedef struct {
    uint8_t  on;
    uint8_t  dac;
    uint8_t  pos;           /* wave nibble index 0..31 */
    uint8_t  len_en;
    uint16_t len;
    int32_t  timer;
    uint16_t period;
    uint8_t  sample;        /* last latched 4-bit sample */
} gb_apu_wav_t;

typedef struct {
    uint8_t  on;
    uint8_t  dac;
    uint8_t  vol;
    uint8_t  env_cnt;
    uint8_t  env_per;
    uint8_t  env_dir;
    uint8_t  len_en;
    uint8_t  width7;
    uint16_t len;
    uint16_t lfsr;
    int32_t  timer;
    uint32_t period;
} gb_apu_noi_t;

typedef struct {
    uint8_t      power;
    uint8_t      seq_step;
    uint32_t     seq_acc;
    uint32_t     frac;
    gb_apu_sq_t  ch1;
    gb_apu_sq_t  ch2;
    gb_apu_wav_t ch3;
    gb_apu_noi_t ch4;
    int32_t      hp_in_l, hp_out_l;
    int32_t      hp_in_r, hp_out_r;
} gb_apu_t;

static inline uint8_t gb_apu_ortab(uint32_t idx)
{
    static const uint8_t ortab[48] = {
        /* 0xFF10..0xFF14 (Ch1) */ 0x80, 0x3F, 0x00, 0xFF, 0xBF,
        /* 0xFF15..0xFF19 (Ch2) */ 0xFF, 0x3F, 0x00, 0xFF, 0xBF,
        /* 0xFF1A..0xFF1E (Ch3) */ 0x7F, 0xFF, 0x9F, 0xFF, 0xBF,
        /* 0xFF1F..0xFF23 (Ch4) */ 0xFF, 0xFF, 0x00, 0x00, 0xBF,
        /* 0xFF24..0xFF26 (Ctl) */ 0x00, 0x00, 0x70,
        /* 0xFF27..0xFF2F (---) */ 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
        /* 0xFF30..0xFF3F (Wav) */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    return ortab[idx];
}

static inline void gb_apu_init(gb_apu_t *a)
{
    memset(a, 0, sizeof *a);
    a->ch4.lfsr = 0x7FFFu;
    a->ch1.period = 8192u;
    a->ch2.period = 8192u;
    a->ch3.period = 4096u;
    a->ch4.period = 8u;
}

static inline uint16_t gb_apu_sq_period(const uint8_t *io, unsigned base)
{
    uint32_t f = (uint32_t)io[base + 3u] | (((uint32_t)io[base + 4u] & 7u) << 8);
    return (uint16_t)((2048u - f) * 4u);
}

static inline uint16_t gb_apu_wav_period(const uint8_t *io)
{
    uint32_t f = (uint32_t)io[0x1Du] | (((uint32_t)io[0x1Eu] & 7u) << 8);
    return (uint16_t)((2048u - f) * 2u);
}

static inline uint32_t gb_apu_noi_period(uint8_t nr43)
{
    static const uint8_t div_tbl[8] = { 8u, 16u, 32u, 48u, 64u, 80u, 96u, 112u };
    uint32_t shift = (uint32_t)(nr43 >> 4);
    if (shift > 13u)
        shift = 13u;
    return (uint32_t)div_tbl[nr43 & 7u] << shift;
}

static inline uint16_t gb_apu_sweep_calc(gb_apu_t *a, uint8_t nr10)
{
    uint32_t shift = nr10 & 7u;
    uint32_t delta = a->ch1.sw_shadow >> shift;
    uint32_t f = (nr10 & 8u) ? (a->ch1.sw_shadow - delta) : (a->ch1.sw_shadow + delta);
    if (f > 2047u)
        a->ch1.on = 0u;
    return (uint16_t)f;
}

static inline void gb_apu_sync(gb_apu_t *a, uint8_t *io)
{
    gb_apu_init(a);
    a->power = (uint8_t)((io[0x26] & 0x80u) != 0u);
    a->ch1.dac = (uint8_t)((io[0x12] & 0xF8u) != 0u);
    a->ch2.dac = (uint8_t)((io[0x17] & 0xF8u) != 0u);
    a->ch3.dac = (uint8_t)((io[0x1A] & 0x80u) != 0u);
    a->ch4.dac = (uint8_t)((io[0x21] & 0xF8u) != 0u);
    a->ch1.period = gb_apu_sq_period(io, 0x10u);
    a->ch2.period = gb_apu_sq_period(io, 0x15u);
    a->ch3.period = gb_apu_wav_period(io);
    a->ch4.period = gb_apu_noi_period(io[0x22]);
    a->ch4.width7 = (uint8_t)((io[0x22] & 8u) != 0u);
    a->ch1.vol = (uint8_t)(io[0x12] >> 4);
    a->ch2.vol = (uint8_t)(io[0x17] >> 4);
    a->ch4.vol = (uint8_t)(io[0x21] >> 4);
}

#if defined(__GNUC__) && !defined(__clang__)
#define GB_APU_COLD __attribute__((optimize("Os")))
#else
#define GB_APU_COLD
#endif

static GB_APU_COLD uint8_t gb_apu_read(const gb_apu_t *a, const uint8_t *io, uint16_t addr)
{
    if (addr < 0xFF10u || addr > 0xFF3Fu)
        return 0xFF;
    if (addr == 0xFF26u) {
        uint8_t st = a->power ? 0x80u : 0x00u;
        st |= 0x70u;
        if (a->ch1.on) st |= 0x01u;
        if (a->ch2.on) st |= 0x02u;
        if (a->ch3.on) st |= 0x04u;
        if (a->ch4.on) st |= 0x08u;
        return st;
    }
    return (uint8_t)(io[addr - 0xFF00u] | gb_apu_ortab(addr - 0xFF10u));
}

static GB_APU_COLD void gb_apu_trigger_sq(gb_apu_sq_t *c, const uint8_t *io, unsigned base)
{
    c->on = c->dac;
    if (c->len == 0u)
        c->len = 64u;
    c->period = gb_apu_sq_period(io, base);
    c->timer = (int32_t)c->period;
    c->vol = (uint8_t)(io[base + 2u] >> 4);
    c->env_dir = (uint8_t)((io[base + 2u] & 8u) != 0u);
    c->env_per = (uint8_t)(io[base + 2u] & 7u);
    c->env_cnt = c->env_per;
}

static GB_APU_COLD void gb_apu_write(gb_apu_t *a, uint8_t *io, uint16_t addr, uint8_t val)
{
    uint32_t off;

    if (addr < 0xFF10u || addr > 0xFF3Fu)
        return;
    off = addr - 0xFF00u;
    if (addr >= 0xFF30u) {
        io[off] = val;
        return;
    }
    if (addr == 0xFF26u) {
        if ((val & 0x80u) == 0u) {
            memset(&io[0x10], 0, 0x16u);
            io[0x26] = 0x00u;
            a->power = 0u;
            a->ch1.on = a->ch2.on = a->ch3.on = a->ch4.on = 0u;
            a->ch1.dac = a->ch2.dac = a->ch3.dac = a->ch4.dac = 0u;
        } else if (!a->power) {
            a->power = 1u;
            a->seq_step = 0u;
            a->seq_acc = 0u;
            io[0x26] = 0x80u;
        }
        return;
    }
    if (!a->power)
        return;
    io[off] = val;

    switch (off) {
    /* Ch1 */
    case 0x11u:
        a->ch1.len = (uint16_t)(64u - (val & 0x3Fu));
        break;
    case 0x12u:
        a->ch1.dac = (uint8_t)((val & 0xF8u) != 0u);
        if (!a->ch1.dac)
            a->ch1.on = 0u;
        break;
    case 0x13u:
        a->ch1.period = gb_apu_sq_period(io, 0x10u);
        break;
    case 0x14u:
        a->ch1.len_en = (uint8_t)((val & 0x40u) != 0u);
        a->ch1.period = gb_apu_sq_period(io, 0x10u);
        if (val & 0x80u) {
            uint8_t nr10 = io[0x10];
            uint8_t p = (uint8_t)((nr10 >> 4) & 7u);
            uint8_t s = (uint8_t)(nr10 & 7u);
            gb_apu_trigger_sq(&a->ch1, io, 0x10u);
            a->ch1.sw_shadow = (uint16_t)((uint32_t)io[0x13] | (((uint32_t)io[0x14] & 7u) << 8));
            a->ch1.sw_cnt = p ? p : 8u;
            a->ch1.sw_en = (uint8_t)(p != 0u || s != 0u);
            if (s != 0u)
                (void)gb_apu_sweep_calc(a, nr10);
        }
        break;
    /* Ch2 */
    case 0x16u:
        a->ch2.len = (uint16_t)(64u - (val & 0x3Fu));
        break;
    case 0x17u:
        a->ch2.dac = (uint8_t)((val & 0xF8u) != 0u);
        if (!a->ch2.dac)
            a->ch2.on = 0u;
        break;
    case 0x18u:
        a->ch2.period = gb_apu_sq_period(io, 0x15u);
        break;
    case 0x19u:
        a->ch2.len_en = (uint8_t)((val & 0x40u) != 0u);
        a->ch2.period = gb_apu_sq_period(io, 0x15u);
        if (val & 0x80u)
            gb_apu_trigger_sq(&a->ch2, io, 0x15u);
        break;
    /* Ch3 */
    case 0x1Au:
        a->ch3.dac = (uint8_t)((val & 0x80u) != 0u);
        if (!a->ch3.dac)
            a->ch3.on = 0u;
        break;
    case 0x1Bu:
        a->ch3.len = (uint16_t)(256u - val);
        break;
    case 0x1Du:
        a->ch3.period = gb_apu_wav_period(io);
        break;
    case 0x1Eu:
        a->ch3.len_en = (uint8_t)((val & 0x40u) != 0u);
        a->ch3.period = gb_apu_wav_period(io);
        if (val & 0x80u) {
            a->ch3.on = a->ch3.dac;
            if (a->ch3.len == 0u)
                a->ch3.len = 256u;
            a->ch3.pos = 0u;
            a->ch3.timer = (int32_t)a->ch3.period + 6;
        }
        break;
    /* Ch4 */
    case 0x20u:
        a->ch4.len = (uint16_t)(64u - (val & 0x3Fu));
        break;
    case 0x21u:
        a->ch4.dac = (uint8_t)((val & 0xF8u) != 0u);
        if (!a->ch4.dac)
            a->ch4.on = 0u;
        break;
    case 0x22u:
        a->ch4.period = gb_apu_noi_period(val);
        a->ch4.width7 = (uint8_t)((val & 8u) != 0u);
        break;
    case 0x23u:
        a->ch4.len_en = (uint8_t)((val & 0x40u) != 0u);
        if (val & 0x80u) {
            a->ch4.on = a->ch4.dac;
            if (a->ch4.len == 0u)
                a->ch4.len = 64u;
            a->ch4.lfsr = 0x7FFFu;
            a->ch4.period = gb_apu_noi_period(io[0x22]);
            a->ch4.timer = (int32_t)a->ch4.period;
            a->ch4.vol = (uint8_t)(io[0x21] >> 4);
            a->ch4.env_dir = (uint8_t)((io[0x21] & 8u) != 0u);
            a->ch4.env_per = (uint8_t)(io[0x21] & 7u);
            a->ch4.env_cnt = a->ch4.env_per;
        }
        break;
    default:
        break;
    }
}

static inline void gb_apu_step_env(uint8_t *vol, uint8_t *cnt, uint8_t per, uint8_t dir)
{
    if (per == 0u)
        return;
    if (*cnt > 0u)
        (*cnt)--;
    if (*cnt == 0u) {
        *cnt = per;
        if (dir) {
            if (*vol < 15u) (*vol)++;
        } else {
            if (*vol > 0u) (*vol)--;
        }
    }
}

static GB_APU_COLD void gb_apu_clock_seq(gb_apu_t *a, uint8_t *io)
{
    uint8_t st = a->seq_step;

    /* Length counters on steps 0, 2, 4, 6 (256 Hz) */
    if ((st & 1u) == 0u) {
        if (a->ch1.len_en && a->ch1.len && --a->ch1.len == 0u) a->ch1.on = 0u;
        if (a->ch2.len_en && a->ch2.len && --a->ch2.len == 0u) a->ch2.on = 0u;
        if (a->ch3.len_en && a->ch3.len && --a->ch3.len == 0u) a->ch3.on = 0u;
        if (a->ch4.len_en && a->ch4.len && --a->ch4.len == 0u) a->ch4.on = 0u;
    }
    /* Sweep on steps 2, 6 (128 Hz) */
    if ((st == 2u || st == 6u) && a->ch1.sw_en && a->ch1.on) {
        if (--a->ch1.sw_cnt == 0u) {
            uint8_t nr10 = io[0x10];
            uint8_t p = (uint8_t)((nr10 >> 4) & 7u);
            a->ch1.sw_cnt = p ? p : 8u;
            if (p != 0u) {
                uint16_t nf = gb_apu_sweep_calc(a, nr10);
                if (nf <= 2047u && (nr10 & 7u) != 0u) {
                    a->ch1.sw_shadow = nf;
                    io[0x13] = (uint8_t)(nf & 0xFFu);
                    io[0x14] = (uint8_t)((io[0x14] & 0xF8u) | (nf >> 8));
                    a->ch1.period = (uint16_t)((2048u - nf) * 4u);
                    (void)gb_apu_sweep_calc(a, nr10);
                }
            }
        }
    }
    /* Envelopes on step 7 (64 Hz) */
    if (st == 7u) {
        gb_apu_step_env(&a->ch1.vol, &a->ch1.env_cnt, a->ch1.env_per, a->ch1.env_dir);
        gb_apu_step_env(&a->ch2.vol, &a->ch2.env_cnt, a->ch2.env_per, a->ch2.env_dir);
        gb_apu_step_env(&a->ch4.vol, &a->ch4.env_cnt, a->ch4.env_per, a->ch4.env_dir);
    }
    a->seq_step = (uint8_t)((st + 1u) & 7u);
}

static GB_APU_COLD void gb_apu_render(gb_apu_t *a, uint8_t *io, int16_t *out, uint32_t frames)
{
    static const uint8_t duty_tbl[4] = { 0x01u, 0x81u, 0x87u, 0x7Eu };
    static const uint8_t wav_shift[4] = { 4u, 0u, 1u, 2u };
    uint32_t i;

    if (!a->power) {
        a->hp_in_l = 0;
        a->hp_in_r = 0;
        for (i = 0u; i < frames; i++) {
            a->hp_out_l = (a->hp_out_l * 253) >> 8;
            a->hp_out_r = (a->hp_out_r * 253) >> 8;
            out[i * 2u]      = (int16_t)a->hp_out_l;
            out[i * 2u + 1u] = (int16_t)a->hp_out_r;
        }
        return;
    }

    uint8_t nr50 = io[0x24];
    uint8_t nr51 = io[0x25];
    int32_t vol_l = (int32_t)(((nr50 >> 4) & 7u) + 1u);
    int32_t vol_r = (int32_t)((nr50 & 7u) + 1u);
    uint8_t d1 = duty_tbl[io[0x11] >> 6];
    uint8_t d2 = duty_tbl[io[0x16] >> 6];
    uint8_t wsh = wav_shift[(io[0x1C] >> 5) & 3u];

    for (i = 0u; i < frames; i++) {
        uint32_t step = GB_APU_STEP_INT;
        int32_t s1 = 0, s2 = 0, s3 = 0, s4 = 0;
        int32_t mix_l = 0, mix_r = 0, out_l, out_r;

        a->frac += GB_APU_STEP_REM;
        if (a->frac >= GB_APU_RATE) {
            a->frac -= GB_APU_RATE;
            step++;
        }
        a->seq_acc += step;
        if (a->seq_acc >= GB_APU_SEQ_CYC) {
            a->seq_acc -= GB_APU_SEQ_CYC;
            gb_apu_clock_seq(a, io);
        }

        if (a->ch1.on) {
            int32_t p = a->ch1.period ? (int32_t)a->ch1.period : 8;
            a->ch1.timer -= (int32_t)step;
            while (a->ch1.timer <= 0) {
                a->ch1.timer += p;
                a->ch1.step = (uint8_t)((a->ch1.step + 1u) & 7u);
            }
            s1 = ((d1 >> a->ch1.step) & 1u) ? (int32_t)a->ch1.vol : -(int32_t)a->ch1.vol;
        }
        if (a->ch2.on) {
            int32_t p = a->ch2.period ? (int32_t)a->ch2.period : 8;
            a->ch2.timer -= (int32_t)step;
            while (a->ch2.timer <= 0) {
                a->ch2.timer += p;
                a->ch2.step = (uint8_t)((a->ch2.step + 1u) & 7u);
            }
            s2 = ((d2 >> a->ch2.step) & 1u) ? (int32_t)a->ch2.vol : -(int32_t)a->ch2.vol;
        }
        if (a->ch3.on) {
            int32_t p = a->ch3.period ? (int32_t)a->ch3.period : 4;
            a->ch3.timer -= (int32_t)step;
            while (a->ch3.timer <= 0) {
                uint8_t wb;
                a->ch3.timer += p;
                a->ch3.pos = (uint8_t)((a->ch3.pos + 1u) & 31u);
                wb = io[0x30u + (a->ch3.pos >> 1)];
                a->ch3.sample = (a->ch3.pos & 1u) ? (uint8_t)(wb & 0x0Fu) : (uint8_t)(wb >> 4);
            }
            s3 = (wsh == 4u) ? 0 : (((int32_t)a->ch3.sample * 2 - 15) >> wsh);
        }
        if (a->ch4.on) {
            int32_t p = a->ch4.period ? (int32_t)a->ch4.period : 8;
            a->ch4.timer -= (int32_t)step;
            while (a->ch4.timer <= 0) {
                uint16_t xb = (uint16_t)((a->ch4.lfsr ^ (a->ch4.lfsr >> 1)) & 1u);
                a->ch4.timer += p;
                a->ch4.lfsr = (uint16_t)((a->ch4.lfsr >> 1) | (xb << 14));
                if (a->ch4.width7)
                    a->ch4.lfsr = (uint16_t)((a->ch4.lfsr & ~0x0040u) | (xb << 6));
            }
            s4 = (a->ch4.lfsr & 1u) ? -(int32_t)a->ch4.vol : (int32_t)a->ch4.vol;
        }

        if (nr51 & 0x10u) mix_l += s1;
        if (nr51 & 0x20u) mix_l += s2;
        if (nr51 & 0x40u) mix_l += s3;
        if (nr51 & 0x80u) mix_l += s4;
        if (nr51 & 0x01u) mix_r += s1;
        if (nr51 & 0x02u) mix_r += s2;
        if (nr51 & 0x04u) mix_r += s3;
        if (nr51 & 0x08u) mix_r += s4;

        /* Max |mix| <= 60 * 8 = 480; << 5 = 15,360 (plenty of headroom). */
        mix_l = (mix_l * vol_l) << 5;
        mix_r = (mix_r * vol_r) << 5;

        /* 1-pole integer DC blocker (alpha = 253/256). */
        out_l = mix_l - a->hp_in_l + ((a->hp_out_l * 253) >> 8);
        a->hp_in_l = mix_l;
        a->hp_out_l = out_l;
        out_r = mix_r - a->hp_in_r + ((a->hp_out_r * 253) >> 8);
        a->hp_in_r = mix_r;
        a->hp_out_r = out_r;

        if (out_l > 32767) out_l = 32767;
        else if (out_l < -32768) out_l = -32768;
        if (out_r > 32767) out_r = 32767;
        else if (out_r < -32768) out_r = -32768;

        out[i * 2u]      = (int16_t)out_l;
        out[i * 2u + 1u] = (int16_t)out_r;
    }
}

#endif /* RECHORD_GB_APU_H */
