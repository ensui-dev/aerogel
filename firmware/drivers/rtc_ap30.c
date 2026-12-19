/*
 * rtc_ap30.c -- AP30 real-time clock over I2C0 (see rtc_ap30.h).
 *
 * The bus is set up for each transfer the way the stock firmware opens it:
 * PCLK_I2C0 on (gate 131), block soft reset (26), I2C0 on pin group A
 * (GRF_IOMUX_CON bits 1:0 = 0, GPIO2.10 / GPIO2.11 function 1), ~100 kHz.
 * The block reset also clears a controller left stuck by an earlier NAK.
 * Afterwards the clock is gated off again, as audio_output_power_off()
 * leaves it. Same controller layout as the DAC's I2C1 (cs43131.c), only the
 * base differs, so the bit names come from ao_regs.h.
 */
#include <string.h>

#include "rtc_ap30.h"
#include "ao_regs.h"
#include "cs43131.h"        /* DAC_PCLK_HZ */
#include "rknano_i2s.h"     /* cru_gate(), cru_rst(), grf_iomux() */

#define RTC_I2C(off)  REG32(0x40040000u + (off))   /* I2C0 */
#define RTC_ADDR_W    0xA2u
#define RTC_DIV       ((DAC_PCLK_HZ / 1000u + 799u) / 800u - 2u)  /* 100 kHz */
#define RTC_CTRL1     0x00u  /* Control_status_1: bit 5 STOP */
#define RTC_SECONDS   0x02u  /* 0x02-0x08: s, min, h, day, weekday, month, year */

/* ---- I2C0 ----------------------------------------------------------------- */

static int rtc_wait(uint32_t done)
{
    unsigned n = 400000u;

    while (n--) {
        uint32_t ipd = RTC_I2C(0x1Cu);
        if (ipd & I2C_NAK)
            return -1;
        if (ipd & done) {
            RTC_I2C(0x1Cu) = ipd;
            return 0;
        }
    }
    return -1;
}

/* Read (write = 0, n 1..8) or write (n 1..9) registers from `reg` on. The
 * FIFO words hold the bytes little-endian, so they go through a union. */
static int rtc_io(unsigned reg, uint8_t *buf, unsigned n, int write)
{
    union { uint32_t w[3]; uint8_t b[12]; } f;
    unsigned i;
    int rc;

    cru_gate(G_PCLK_I2C0, 1);
    cru_rst(R_I2C0_SRST, 1);
    cru_rst(R_I2C0_SRST, 0);
    GRF_IOMUX = 0x00030000u;                /* I2C0 select = group A     */
    grf_iomux(2, 10, 1);
    grf_iomux(2, 11, 1);
    RTC_I2C(0x04u) = (RTC_DIV >> 1) | (((RTC_DIV + 1u) >> 1) << 16);
    RTC_I2C(0x18u) = 0;                     /* polled                    */
    RTC_I2C(0x1Cu) = 0x7Fu;
    RTC_I2C(0x00u) = I2C_CON_EN | I2C_CON_START;
    rc = rtc_wait(I2C_START_DONE);
    if (rc == 0 && write) {
        /* [0xA2][reg][data...] from the TX FIFO */
        f.b[0] = RTC_ADDR_W;
        f.b[1] = (uint8_t)reg;
        memcpy(f.b + 2, buf, n);
        RTC_I2C(0x00u) = I2C_CON_EN | I2C_CON_MOD(I2C_MODE_TX);
        for (i = 0; i < 3u; i++)
            RTC_I2C(0x100u + 4u * i) = f.w[i];
        RTC_I2C(0x10u) = n + 2u;
        rc = rtc_wait(I2C_MTX_DONE);
    } else if (rc == 0) {
        /* The controller sends [0xA2][reg], a repeated START, [0xA3],
         * then reads n bytes and NAKs the last one. */
        RTC_I2C(0x08u) = 0x01000000u | (RTC_ADDR_W | 1u);
        RTC_I2C(0x0Cu) = 0x01000000u | reg;
        RTC_I2C(0x00u) = I2C_CON_EN | I2C_CON_MOD(I2C_MODE_TRX) |
                         I2C_CON_LASTACK;
        RTC_I2C(0x14u) = n;
        rc = rtc_wait(I2C_MRX_DONE);
        for (i = 0; i < 2u; i++)
            f.w[i] = RTC_I2C(0x200u + 4u * i);
        memcpy(buf, f.b, n);
    }
    RTC_I2C(0x1Cu) = 0x7Fu;
    RTC_I2C(0x00u) = I2C_CON_EN | I2C_CON_STOP;
    (void)rtc_wait(I2C_STOP_DONE);
    RTC_I2C(0x00u) = 0;
    cru_gate(G_PCLK_I2C0, 0);
    return rc;
}

/* ---- time <-> registers 0x02-0x08 --------------------------------------- */

/* f[] (year, month, day, hour, minute, second, weekday) index of each
 * register, and the bits and range of its BCD value. The month keeps the
 * century bit, so 2100+ fails the range check. */
static const uint8_t s_fld[7]  = { 5, 4, 3, 2, 6, 1, 0 };
static const uint8_t s_mask[7] = { 0x7F, 0x7F, 0x3F, 0x3F, 0x07, 0x9F, 0xFF };
static const uint8_t s_lo[7]   = { 0, 0, 0, 1, 0, 1, 0 };
static const uint8_t s_hi[7]   = { 59, 59, 23, 31, 7, 12, 99 };

int rtc_ap30_get(int *f)
{
    uint8_t r[7];
    unsigned i;

    if (rtc_io(RTC_SECONDS, r, 7, 0) != 0)
        return -1;
    if (r[0] & 0x80u)
        return 2;                           /* VL */
    for (i = 0; i < 7; i++) {
        unsigned b = r[i] & s_mask[i], v = (b >> 4) * 10u + (b & 15u);

        if ((b & 15u) > 9u || v < s_lo[i] || v > s_hi[i])
            return 1;
        f[s_fld[i]] = (int)v;
    }
    f[0] += 2000;
    return 0;
}

int rtc_ap30_set(const int *f)
{
    uint8_t r[7];
    unsigned i, v;

    if (f[0] > 2099)
        return -1;
    r[0] = 0;                               /* STOP = 0: the clock runs  */
    if (rtc_io(RTC_CTRL1, r, 1, 1) != 0)
        return -1;
    for (i = 0; i < 7; i++) {               /* VL = 0, century = 0       */
        v = (unsigned)f[s_fld[i]] % 100u;
        r[i] = (uint8_t)(v / 10u << 4 | v % 10u);
    }
    return rtc_io(RTC_SECONDS, r, 7, 1);
}

/* ---- calendar (proleptic Gregorian, days since 1970-01-01), for
 * apx/x_clock.c. Resident: aerogel.apx has no room left with PNG covers. */

uint32_t rtc_days_from_civil(int y, int m, int d)
{
    unsigned yoe, doy;

    y -= m <= 2;
    yoe = (unsigned)(y - 2000);         /* era 2000..2399 */
    doy = (153u * (unsigned)(m > 2 ? m - 3 : m + 9) + 2u) / 5u + (unsigned)d - 1u;
    return 11017u + yoe * 365u + yoe / 4u - yoe / 100u + doy;
}

/* f: year, month, day, hour, minute. */
void rtc_civil(uint32_t t, int *f)
{
    unsigned z = t / 86400u - 11017u;  /* days since 2000-03-01 */
    unsigned yoe = (z - z / 1460u + z / 36524u) / 365u;
    unsigned doy = z - (365u * yoe + yoe / 4u - yoe / 100u);
    unsigned mp = (5u * doy + 2u) / 153u;

    f[2] = (int)(doy - (153u * mp + 2u) / 5u + 1u);
    f[1] = (int)(mp < 10u ? mp + 3u : mp - 9u);
    f[0] = (int)(2000u + yoe) + (f[1] <= 2);
    f[3] = (int)(t % 86400u / 3600u);
    f[4] = (int)(t % 3600u / 60u);
}
