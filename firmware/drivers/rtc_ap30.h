/*
 * rtc_ap30.h -- the AP30's real-time clock.
 *
 * An AnalogTek AT85163S (PCF8563 / PCF85163 register map) with its own
 * 32.768 kHz crystal, on I2C0 pin group A (SCL GPIO2.10, SDA GPIO2.11),
 * 8-bit address 0xA2. Time registers 0x02-0x08, BCD: seconds (bit 7 = VL,
 * the time is not trustworthy), minutes, hours, day, weekday, month (bit 7 =
 * century), year. The stock firmware reads them at boot and writes them from
 * its date/time screen. The chip holds local wall-clock time (no time zone).
 */
#ifndef RECHORD_DRIVERS_RTC_AP30_H
#define RECHORD_DRIVERS_RTC_AP30_H

#include <stdint.h>

/* f: year (2000-2099), month, day, hour, minute, second, weekday (0 = Sunday)
 * of the local wall clock. */

/* 0 = f[0..6] set; -1 no answer (NAK or timeout: bounded, never hangs);
 * 1 not a valid time; 2 VL set (the chip lost its supply). */
int rtc_ap30_get(int *f);

/* Write f to the chip, VL and STOP cleared. 0 = done. */
int rtc_ap30_set(const int *f);

/* Calendar for apx/x_clock.c (proleptic Gregorian, years 2000-2399):
 * days since 1970-01-01, and t (Unix seconds) to f[0..4] = year, month, day,
 * hour, minute. */
uint32_t rtc_days_from_civil(int y, int m, int d);
void rtc_civil(uint32_t t, int *f);

#endif
