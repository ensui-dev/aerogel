/*
 * usb_msc.h -- polled USB mass storage (DWC2 OTG device at 0x60080000)
 * exposing up to USB_MAX_LUNS block windows as LUNs.
 */
#ifndef RECHORD_USB_MSC_H
#define RECHORD_USB_MSC_H

#include <stdint.h>

enum {
    USB_EXIT_EJECT = 1,      /* host START STOP UNIT with LoEj */
    USB_EXIT_UNPLUG = 2,     /* VBUS gone */
    USB_EXIT_SUSPEND = 3,    /* host suspended after configuration */
    USB_EXIT_NO_HOST = 4,    /* no bus reset within ~3 s (charger) */
    USB_EXIT_IO = 5,         /* USB transfer failed (USB DAC; MSC rides it out) */
    USB_EXIT_USER = 6,       /* user_exit() returned nonzero */
    USB_EXIT_BUSY = 7,       /* the scratch region is taken */
};

int usb_cable(void);         /* 1 = VBUS present */

/* Shared DWC2 bring-up (PHY + core + FIFOs + EP0) used by MSC and CDC. */
void usb_dwc2_init(void);

/* 1 = a host has reset the bus since usb_dwc2_init() (after the bus went
 * idle, or a completed reset): a PC, not a charger. Only valid between
 * usb_dwc2_init() and usb_dwc2_stop() (clocks on). */
int usb_host_seen(void);

/* Shared teardown between USB modes: soft-disconnect (host-visible, held
 * past the hub debounce) + FIFO flush + PHY/clock power-down. */
void usb_dwc2_stop(void);

/* Last session: [7:0] last SCSI opcode, [15:8] last START STOP byte 4,
 * [19:16] GINTSTS bits 10..13 ever seen (early suspend, suspend, reset, enum),
 * [23:20] what a READ(10) data phase survived: 20 bus reset (command dropped,
 * the host re-sends it), 21 VBUS dip under 20 ms (ignored), 22 host stopped
 * reading (bulk-in stalled, CSW status 1), 23 host reset the bulk-in pipe or
 * the BOT. Bit 24: the link enumerated at high speed. */
extern uint32_t usb_msc_diag;

#define USB_MAX_LUNS 2

/* [base, base+count) of a block device; count 0 = no medium (fixed for the
 * session), write NULL = write protected. */
typedef struct {
    int (*read)(uint32_t lba, uint32_t count, void *buf);
    int (*write)(uint32_t lba, uint32_t count, const void *buf);
    uint32_t base, count;
} usb_lun_t;

/* Runs the session until one of USB_EXIT_*; user_exit (may be NULL) is
 * polled continuously. nluns: 1..USB_MAX_LUNS. */
int usb_msc_run(const usb_lun_t *luns, unsigned nluns, int (*user_exit)(void),
                uint32_t *rd_sectors, uint32_t *wr_sectors);

#endif
