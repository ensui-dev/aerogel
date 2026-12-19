/*
 * ReChord AP linker script for the Hidizs AP30 (BOARD=ap30). Same layout as
 * firmware_ap.ld (Echo Mini) except the code ceiling: FW_CODE ends at
 * 0x03081000 and 0x03081000..0x03083000 is left as a hole.
 *
 * The AP30 boot loader (the IDB loader on the internal flash, not the chip
 * ROM) copies code + data and zeroes bss for entries 0, 1 AND 2 of the stock
 * module table, then enters through the two words at the start of entry 0's
 * data (ap_ram_vectors at 0x03004000). Entry 1 is the stock boot overlay:
 * v1.7.8 0x030815C4..0x03082C68, v1.8.3 0x03081A94..0x03083138. Installs made
 * before the installer zeroed entry 1 still get it copied over our image at
 * every boot; that is what the ap30/bigtest saw in 0x03081000..0x03083000.
 *
 * The loader does copy entry 0's data, but from the stock data offset, which
 * now lies inside our code window (run 0x03082300 on v1.7.8, 0x030827D0 on
 * v1.8.3): 0x03004000.. receives a slice of our own image, of which only the
 * two entry words the installer puts there are meaningful. So PowerOn_Reset
 * copies .data from its LMA on this board.
 *
 * Keep the hole for now: older installs still copy entry 1 into it, and the
 * two entry words above land in it too. Reclaiming it also needs entry 0's
 * data fields pointed at our real .data.
 *
 * Original Echo Mini notes follow.
 *
 * ReChord AP (fw1) linker script -- clean-room A_CORE image (milestone 1).
 *
 * VERIFIED BOOT MODEL (byte audit 2026-10-11, docs/HANDOVER.md "PHASE A
 * AUDIT RESULT"; supersedes the earlier XIP assumption):
 *
 *   The loader (Mask ROM/sec2) loads the fw1 IMG body CONTIGUOUSLY into RAM:
 *       RAM = 0x0304F298 + IMG offset
 *   (IMG 0x1F8 -> RAM 0x0304F490; for any image whose vector table sits at
 *   IMG 0xD68 the base is exactly 0x03050000 - 0xD68).  Scatter-row "src"
 *   fields are addresses in that loaded RAM image, NOT flash XIP addresses.
 *
 *   Entry contract: the vector table must land at IMG 0xD68 == RAM 0x03050000
 *   (the RKnanoFW header base).  The payload therefore starts with a 0x5B0
 *   byte prefix before the vector table (docs/fw1-packing.md).  The ROM reads
 *   word0 = initial MSP and word1 = reset from it.
 *
 * Memory roles (matched to the reference image's roles):
 *
 *   0x03000000..0x03004000  AP MAIN STACK only (SP = 0x03004000, grows down).
 *                           NEVER place data here (2026-08-25 brick cause B).
 *   0x03004000..            SYS_DATA: .data (VMA) then .bss (NOLOAD).
 *   0x03050000..            FW_CODE: .vectors + .text + .rodata + .data LMA
 *                           image (the whole blob is loaded in place and
 *                           executes in place - the reference does exactly
 *                           this; its startup even holds a pointer to itself).
 *
 * .data is loaded from an LMA inside the code image (AT> FW_CODE) and copied
 * to 0x03004000.. by PowerOn_Reset (bounded copy, the reference recipe).
 * The LMA image is contiguous with the end of .text so the payload stays one
 * flat blob.  _data_load_start = LOADADDR(.data).
 *
 * .bss is NOLOAD: the ARMCC zero_init attribute is ignored by GCC, so the
 * *_BSS_ named sections land in .bss (NOBITS) and must NOT be part of the
 * payload (docs/fw1-packing.md section 6).  PowerOn_Reset zeroes the bounded
 * .bss span itself (the reference does the same).
 *
 * Per R-a2d2b19d3577: the vector table is isolated in its own section and
 * --gc-sections is never used on this link (see firmware/ap.mk).
 */

ENTRY(PowerOn_Reset)

MEMORY
{
    /* FW_CODE: code + rodata + vector table + the .data load image.
       Executes in place from the loaded image at 0x03050000-based addresses.
       Upper bound 0x03088000 = the SDK's LOADER_CODE_BASE (docs/community.md
       §4.2). The stock loader code lives there; an AP image that crosses it
       overwrites the loader and BRICKS the boot (DFIU 51cc212d: AP5M
       0xEF0C1BFC row 0 ended at 0x03088EB0; the previous image ended at
       0x03087F8C and booted). Do NOT raise this to 0x0308C000 again. */
    FW_CODE (rx)  : ORIGIN = 0x03050000, LENGTH = 0x00031000   /* AP30: to 0x03081000 */

    /* AP30: second code window past the hole. The loader copies the whole
       module-0 length (the installer sets it to cover this). On v1.7.8 the
       bigtest showed 0x03083000..0x03088000 arrives intact; only
       0x03081000..0x03083000 was clobbered (stock entry 1, see the top of
       this file). On a v1.8.3 install made before the installer zeroed
       entry 1, it ends at 0x03083138 and overwrites the first 0x138 bytes
       of FW_CODE2. */
    FW_CODE2 (rx) : ORIGIN = 0x03083000, LENGTH = 0x00005000   /* to 0x03088000 */

    /* HI_RAM: RAM above the code windows, for buffers only (NOLOAD). The
       boot loader keeps its variables and stack in 0x03088000..0x03090000
       while it loads us, so nothing here may be loaded or zeroed by it; once
       PowerOn_Reset runs it is ordinary RAM (the stock firmware runs overlay
       code up to 0x0309F7CC). 0x03090000.. is the PMU SRAM. The top 16
       bytes are left alone: the stock reboot path writes a flag there. */
    HI_RAM  (rwx) : ORIGIN = 0x03088000, LENGTH = 0x00017FF0   /* to 0x0309FFF0 */

    /* FW_RAM: initialized data + bss.  Starts at the top of the main stack
       (SP = 0x03004000); the 16 KiB BELOW 0x03004000 is the stack zone
       0x03000000..0x03004000 and must never hold data.

       Upper bound 0x0304A000 — NOT 0x0304C000 (2026-10-17, DFIU 15e1c9f5 /
       fa3968cd): every AP build whose _bss_end crossed 0x0304A000 bricked
       on hardware (config/persistence 0x0304A8AC, tag-metadata 0x0304A694),
       while every build below it boots (verified-good a1c3a9f 0x03049F7C,
       size-neutral 021513b 0x03049F84). Whatever sits at 0x0304A000+ is not
       ours; the linker now refuses to lay .bss into it. */
    FW_RAM  (rwx) : ORIGIN = 0x03004000, LENGTH = 0x0003D400   /* to 0x03041400 */

    /* FW_EXT: the top 31 KiB of AP RAM runs aerogel.apx, code loaded from the
       SD card at mount (startup/apx.c). Not part of the flashed image.
       (16 KiB from 0x03046000 until the Bluetooth stack moved in; 31 KiB
       since the cover decoder state moved into the work region, v64;
       35 KiB since mkdir's zero table and the log text buffer left .bss, v83.) */
    FW_EXT  (rwx) : ORIGIN = 0x03041400, LENGTH = 0x00008C00   /* to 0x0304A000 */
}

/* ---- stacks ----------------------------------------------------------- */
/* Initial MSP = the vector table's word 0 (byte-verified 0x03004000 in the
 * reference image); the stack is the 16 KiB below it and nothing else may
 * live there.  0x03000000 is the floor of AP RAM. */
__stack_top   = 0x03004000;
__stack_limit = __stack_top - 0x4000;   /* 0x03000000: the stack zone */

/* Keil scatter-file symbols the SDK-style startup references */
Image$$AP_MAIN_STACK$$ZI$$Limit = __stack_top;

SECTIONS
{
    /* ---- vector table FIRST at the entry base -------------------------
       ap_vectors (ap_startup.c) must be the first bytes of the image:
       0x03050000 is where the loader lands IMG 0xD68 and where the ROM reads
       the vector table (VTOR requires 256-alignment).  The *ap_startup.o()
       spec pins it to the section head regardless of link order; vectors.c's
       legacy Route-B table ("vectors") is kept after it and is not wired. */
    .vectors ORIGIN(FW_CODE) : ALIGN(256)
    {
        KEEP(*ap_startup.o(.vectors))
        KEEP(*(.vectors))
    } > FW_CODE

    /* AP30: the skin engine runs from the second window. Listed before .text
       so these input sections match here first. Nothing here may be needed
       before the ROM hands over (it is ordinary code, called from the UI). */
    .text2 :
    {
        *theme_skin.o(.text* .rodata*)
        *theme_pkg.o(.text* .rodata*)
        *usb_dac_rknanoc.o(.text* .rodata*)   /* polled UAC2 DAC */
        *art_embed.o(.text* .rodata*)         /* cover art (embedded / folder) */
        *font12.o(.text* .rodata*)            /* 12 px font (v70: jpeg_small moved to the apx) */
        /* m4a.o / ogg.o (MP4 / Ogg probes) live in FW_CODE: room for game_ap */
        *mp4_lite.o(.text* .rodata*)
        *apx.o(.text* .rodata*)               /* aerogel.apx loader */
        *bt_proto.o(.text* .rodata*)          /* Bluetooth frames (core) */
        *bt_gate.o(.text* .rodata*)           /* Bluetooth gate to aerogel.apx */
        /* crash_record.o back in FW_CODE: room here for PNG covers in art_embed */
        *media_scan.o(.text* .rodata*)        /* index walk (cold; room for diagnostics) */
        *scratch.o(.text* .rodata*)           /* scratch owner (room for the sort loader) */
        . = ALIGN(4);
    } > FW_CODE2

    /* aerogel.apx (startup/apx.h): listed before .text/.data/.bss so these
       objects' sections land here. Header first; build.sh extracts .apx. */
    .apx :
    {
        _apx_start = .;
        KEEP(*(.apx_hdr))
        *game_ap.o(.text* .rodata* .data*)
        *library_screen.o(.text* .rodata* .data*)
        *x_*.o(.text* .rodata* .data*)
        *quick_screen.o(.text* .rodata* .data*) /* pushed only when apx_ok() */
        *bt_link.o(.text* .rodata* .data*)    /* Bluetooth policy  */
        *bt_store.o(.text* .rodata* .data*)
        *bt_hw.o(.text* .rodata* .data*)
        *bluetooth_screen.o(.text* .rodata* .data*)
        *jpeg_small.o(.text* .rodata* .data*) /* cover JPEGs; art_embed checks apx_ok() */
        *art_png.o(.text* .rodata* .data*)    /* PNG cover cache; callers check apx_ok() */
        *library_cat_screen.o(.text* .rodata* .data*) /* pushed by library_screen */
        . = ALIGN(4);
        _apx_load_end = .;
    } > FW_EXT
    .apx_bss (NOLOAD) :
    {
        *game_ap.o(.bss* COMMON)
        *quick_screen.o(.bss* COMMON)
        *library_screen.o(.bss* COMMON)
        *x_*.o(.bss* COMMON)
        *bt_link.o(.bss* COMMON)
        *bt_store.o(.bss* COMMON)
        *bt_hw.o(.bss* COMMON)
        *bluetooth_screen.o(.bss* COMMON)
        *library_cat_screen.o(.bss* COMMON)
        . = ALIGN(4);
        _apx_bss_end = .;
    } > FW_EXT
    ASSERT(_apx_start == 0x03041400, "aerogel.apx must start at APX_BASE")

    .text : ALIGN(4)   /* not ".text ALIGN(4) :": that would take '.' from .text2 */
    {
        /* folder_sort, browser_folder: not flashed, they run from sort.ovl;
           art_png_a: from png_a.ovl */
        *(EXCLUDE_FILE(*folder_sort.o *folder_sort_hdr.o *browser_folder.o *art_png_a.o) .text*)
        *(EXCLUDE_FILE(*folder_sort.o *folder_sort_hdr.o *browser_folder.o *art_png_a.o) .rodata*)
        /* unwind metadata emitted by the ARM EABI compiler */
        *(.ARM.extab*)
        *(.ARM.exidx*)
        . = ALIGN(4);
    } > FW_CODE

    /* ---- SYS_DATA: initialized data ---------------------------------- */
    /* VMA at the top of the stack zone (0x03004000, the reference's row-1
     * window start); LMA continues the FW_CODE blob right after .text so the
     * loaded image stays contiguous and PowerOn_Reset can copy it down. */
    .data ORIGIN(FW_RAM) : ALIGN(4)
    {
        . = ALIGN(4);
        _data_start = .;
        KEEP(*(.data.ram_vectors))
        *(.data*)
        . = ALIGN(4);
        _data_end = .;
    } > FW_RAM AT> FW_CODE
    ASSERT(ap_ram_vectors == 0x03004000, "ROM enters via the VT at the start of .data")

    /* ---- big buffers in HI_RAM (NOLOAD) ------------------------------- */
    /* Zeroed by PowerOn_Reset like .bss. Only objects that are first used
       after PowerOn_Reset may live here (see HI_RAM above). -fcommon makes
       ap_stack and workbuf_region COMMON symbols. The stack grows down
       towards FW_CODE2, whose code ends right below 0x03088000, and there
       is no MPU: 2 KiB that nothing uses sit in between, so an overflow
       lands there first. The whole stack stays in the system RAM. */
    .hiram (NOLOAD) : ALIGN(8)
    {
        _hiram_start = .;
        . += 0x800;                           /* stack overflow guard */
        *ap_startup.o(.bss.ap_stack COMMON)   /* main stack, 10 KiB */
        _ap_stack_top = .;
        *art_embed.o(.bss.s_img)              /* cover thumbnail     */
        *workbuf.o(.bss.workbuf_region COMMON)
        . = ALIGN(4);
        _hiram_end = .;
    } > HI_RAM
    ASSERT(_ap_stack_top <= 0x03090000, "ap_stack must end below the PMU SRAM (0x03090000)")

    /* ---- scratch region + sort.ovl (code loaded on demand) ------------ */
    /* The 32 KiB scratch region (services/scratch.c) and the Files sort
       (services/folder_sort.c) share one address: the sort is linked to run
       from the start of the region and folder_sort_res.c copies it there
       from /.rechord/sort.ovl while it holds the region, using the rest as
       working memory. Not part of the flashed image (build.sh extracts
       .ovl_sort); the LMA is a dummy outside the address map. The region is
       outside [_bss_start, _bss_end), so it is not zeroed at boot (no owner
       relies on that). Both live in HI_RAM, after .hiram. */
    OVERLAY ALIGN(8) : AT (0x70000000)
    {
        .scratch_ram
        {
            *scratch.o(.bss.scratch_region)
        }
        .ovl_sort
        {
            _ovl_sort_start = .;
            KEEP(*(.ovl_sort_hdr))
            *folder_sort.o(.text* .rodata*)
            *browser_folder.o(.text* .rodata*)  /* unindexed folder play list */
            . = ALIGN(4);
            _ovl_sort_end = .;
        }
    } > HI_RAM
    ASSERT(SIZEOF(.scratch_ram) == 32768, "the scratch region must be .scratch_ram")
    ASSERT(SIZEOF(.ovl_sort) <= 4096, "sort.ovl: at most 4 KiB (browser_play_folder needs the rest)")

    /* ---- SYS_DATA: zero-initialized data (bounded, NOLOAD) ----------- */
    /* PowerOn_Reset zeroes exactly [_bss_start, _bss_end); keep this span
       tight and 4-byte aligned at both ends (the clear loop is word-wise). */
    .bss (NOLOAD) : ALIGN(4)   /* not ".bss ALIGN(4) (NOLOAD) :": that would take '.' from HI_RAM */
    {
        . = ALIGN(4);
        _bss_start = .;
        *(EXCLUDE_FILE(*art_png_a.o) .bss*)   /* png_a.ovl's state: .ovl_png_bss */
        *(EXCLUDE_FILE(*art_png_a.o) COMMON)
        . = ALIGN(4);
        _bss_end = .;
    } > FW_RAM

    /* ---- png_a.ovl: PNG covers decoded on core A (loaded on demand) --- */
    /* services/art_png_a.c (firmware/ovl/png's decoder built for core A)
       runs from the RAM after .bss, with its state behind it: the 32 KiB
       inflate window, one 16 KiB scanline, the input buffer and a 16-row
       output band. art_png.c loads /.rechord/png_a.ovl here before the first
       cover it decodes; nothing else uses this RAM, so the code stays.
       Not part of the flashed image (build.sh extracts .ovl_png); the LMA
       is a dummy outside the address map. The state is NOLOAD: art_png.c
       zeroes it once the code is loaded. */
    .ovl_png : AT (0x71000000) ALIGN(8)
    {
        _ovl_png_start = .;
        KEEP(*(.ovl_png_hdr))
        *art_png_a.o(.text* .rodata*)
        . = ALIGN(4);
        _ovl_png_load_end = .;
    } > FW_RAM
    .ovl_png_bss (NOLOAD) :
    {
        *art_png_a.o(.bss* COMMON)
        . = ALIGN(4);
        _ovl_png_end = .;
    } > FW_RAM

    /* Remaining SRAM between .bss and the top of FW_RAM is the heap
       (symbolic only: no allocator is wired in milestone 1).  The stack zone
       below 0x03004000 is NOT heap. */
    __heap_start = _bss_end;
    __heap_end   = ORIGIN(FW_RAM) + LENGTH(FW_RAM);

    /* Flash/load-resident address of the .data init image (inside the blob). */
    _data_load_start = LOADADDR(.data);

    /* Keil ZI symbols for SDK-style startup code: MUST be the real .bss
       span (pointing these at the whole region wipes .data at boot). */
    Image$$AP_SYS_DATA$$ZI$$Base   = _bss_start;
    Image$$AP_SYS_DATA$$ZI$$Length = _bss_end - _bss_start;

    /DISCARD/ :
    {
        *(.comment)
        *(.note*)
    }
}

/* ---- layout contracts (fail the link loudly on violation) ------------- */
ASSERT(ap_vectors == 0x03050000,
       "ap_vectors must sit at the fw1 entry base 0x03050000 (IMG 0xD68)")
ASSERT((ap_vectors & 0xFF) == 0, "ap_vectors must be 256-byte aligned (VTOR)")
ASSERT(PowerOn_Reset != 0, "PowerOn_Reset must be linked")
ASSERT(_data_start == 0x03004000,
       ".data must start at the stack top 0x03004000 (reference row-1 window)")
ASSERT(_data_start >= __stack_top,
       "no data may sit in the stack zone 0x03000000..0x03004000")
ASSERT(_bss_end <= ORIGIN(FW_RAM) + LENGTH(FW_RAM),
       "SYS_DATA overflow: .data+.bss must stay below 0x0304A000 (AP RAM ceiling, DFIU 15e1c9f5)")
ASSERT(LOADADDR(.data) == ADDR(.text) + SIZEOF(.text),
       ".data LMA must be contiguous with the end of .text (flat blob)")
ASSERT(LOADADDR(.data) + SIZEOF(.data) <= ORIGIN(FW_CODE) + LENGTH(FW_CODE),
       "the .data load image must fit inside FW_CODE")
ASSERT(SIZEOF(.vectors) + SIZEOF(.text) + SIZEOF(.data) <= 0x56AB8,
       "payload blob exceeds the fw1 window (0x57068 minus the 0x5B0 prefix)")
