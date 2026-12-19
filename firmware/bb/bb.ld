/*
 * bb.ld — Core B (CAL_M3) image layout, BRNOMT-68.
 *
 * Memory map per the vendor B-core scatter file
 * (community/sdks/.../Scatter/B_Core.sct): Core 1 runs code from HIGHRAM0
 * (the AP copies the image to 0x01000000 and releases CAL_CORE_SRST), and its
 * DATA / STACK live in 0x01020000..0x01060000 (HRAM_DATA_BASE = 0x01020000,
 * size 0x40000 = 256 KiB, up to HIFIACC at 0x01060000). Core B proves it can
 * reach that region: it accesses the control block at 0x01020000 in phase 2.
 *
 *   0x01000000..0x01014000   BCODE   (80 KiB) vectors + code + rodata + .data LMA
 *   0x01014000..0x01020000   A->B file rings (shared, free HIGHRAM0 tail)
 *   0x01020000..0x01021000   control block (shared)
 *   0x01021000..0x01031000   PCM ring (phase 3c)
 *   0x01031000..0x01060000   BB_RAM  (188 KiB) .data + .bss (decode pool) + stack
 * (ipc_shared.h IPC_BB_CODE_END / IPC_BB_DATA_BASE must match.)
 */
ENTRY(bb_reset)

MEMORY
{
    BCODE  (rx) : ORIGIN = 0x01000000, LENGTH = 0x00014000   /* HIGHRAM0, < file rings */
    BB_RAM (rw) : ORIGIN = 0x01031000, LENGTH = 0x0002F000   /* < 0x01060000 */
}

SECTIONS
{
    .text ORIGIN(BCODE) :
    {
        KEEP(*(.vectors_bb))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > BCODE

    /* The decode work buffer first, at a fixed address: codec overlays
     * (player/ovl_abi.h OVL_BASE) are linked to run from it. */
    .workbuf (NOLOAD) : ALIGN(8)
    {
        _bb_workbuf = .;
        KEEP(*(.workbuf))
    } > BB_RAM
    ASSERT(_bb_workbuf == 0x01031000, "workbuf must start at OVL_BASE")

    .data : ALIGN(4)
    {
        _bb_data_start = .;
        *(.data*)
        . = ALIGN(4);
        _bb_data_end = .;
    } > BB_RAM AT> BCODE
    _bb_data_load = LOADADDR(.data);

    .bss (NOLOAD) : ALIGN(4)
    {
        . = ALIGN(4);
        _bb_bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(4);
        _bb_bss_end = .;
    } > BB_RAM
}

/* Stack grows down from the top of the B data region (HIFIACC is at
 * 0x01060000). */
__bb_stack_top = ORIGIN(BB_RAM) + LENGTH(BB_RAM);

/* The AP unpacks this image with its LZMA state in the top 6 KiB of the
 * stack while the core is held in reset (drivers/core_b.c LZ_STATE). */
ASSERT(_bb_bss_end <= __bb_stack_top - 0x1800, "B .bss reaches the AP's unpack state (core_b.c LZ_STATE)")
