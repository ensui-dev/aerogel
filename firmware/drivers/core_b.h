/*
 * core_b.h — Core B (CAL_M3) start, BRNOMT-68 phase 1.
 *
 * Starts our tiny image on the second Cortex-M3 and polls its heartbeat in
 * the shared block (0x01020000). Failure is non-blocking: the caller keeps
 * running and logs/does nothing — the audio path is untouched.
 */
#ifndef RECHORD_CORE_B_H
#define RECHORD_CORE_B_H

#include <stdint.h>

/* 0 = Core B wrote BB_MAGIC ('BRDY'); -1 = timeout/too big; -2 = AP30:
 * /.rechord/bbcore.bin missing or not from this build. */
int ap_core_b_start(void);

/* Power and clock the high domain only (step 1 of the start). */
void ap_core_b_power(void);

#ifdef BOARD_AP30
/* CRC-32 (zlib.crc32) a nibble at a time: the Core B image check, and the
 * check of every file apx_image_load() reads (aerogel.apx at each boot). */
uint32_t bb_crc32(const uint8_t *p, uint32_t n);
#endif

/* Last value observed at shared[0] (diagnostics). */
uint32_t ap_core_b_magic(void);

/* Hold Core B in reset + gate its clock (SDK BcoreDev_ShutOff). The caller
 * must have stopped its stream first; a later ap_core_b_start() reloads it. */
void ap_core_b_stop(void);

/* 1 after a successful start, until ap_core_b_stop(). */
int ap_core_b_running(void);

#endif /* RECHORD_CORE_B_H */
