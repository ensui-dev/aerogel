# Hidizs AP30: hardware notes for a from-source firmware

Findings from static analysis of stock firmware v1.7.8 (`HIFIYF18.IMG`,
SHA-256 `c7601873…9840`) and from reading the player in its boot loader's
USB mode (Rockusb; the patched rkdeveloptool lists it as "Maskrom").
Addresses are run addresses in the stock firmware unless marked otherwise.
"Confirmed" means seen on the device; everything else is static analysis.

The analysis scripts and the disassembly are not part of this repository
(they contain stock firmware). Addresses are given so others can check.

## Summary

| Area | Finding | Status |
|---|---|---|
| SoC | Rockchip RKnanoC/D, 2× Cortex-M3, same SDK as Snowsky Echo Mini | static |
| Recovery USB | `2207:262D` = the boot loader's Rockusb mode (IDB area of the internal flash, not the chip's mask ROM), entered with D-pad Right + Power while on USB | **confirmed** |
| Storage | SD NAND (marked `TM3F4GUAI`, Titan Micro TM3F series), SD 2.0 protocol on the EMMC host; 480 MB (983,040 sectors), the loader's LBAs cover 974,848 | **confirmed** (size; protocol: see below) |
| fw1 / fw2 | loader LBA 0 = fw1 (= IMG bytes 0..0x1BFFFFF); fw2 at LBA 0xF800 on this unit (0xF000 on others, see below) | **confirmed** |
| Panel | JADARD **JD9853** (240×320), 296 lines used, x offset 24 | static |
| Panel bus | SoC LCD controller (VOP) at `0x60070000`, 8-bit 8080, DMA for frames | static |
| Panel reset | GPIO2.15, active low | static |
| Keys | ADC channel 1 resistor ladder, 8 keys (values measured, see below) | **confirmed** (game-emu project) |
| ADC use | Round-robin over channels 1,1,1,0 (keys ×3, battery ×1) | static |
| Volume wheel | Quadrature encoder: A = GPIO2.0, B = GPIO2.9, polled; press = power key GPIO2.5 | static + user |
| DAC | Cirrus **CS43198** (user), I²C bus 5, 7-bit address `0x33` | static + user |
| Amp | Richtek RT6863 (user) | user |

## Firmware container and boot

- Image: 0x200-byte header (`RKnanoFW` at 0x1F8, fw size at 0x1F4, header
  copy at fw size), then the `code` section at IMG 0x200.
- `code` starts with the module table: `u32 base = 0x03050000`,
  `u32 count = 113`, then 113 × 8 words: code load, code run, code len,
  data load, data run, data len, bss addr, bss len. "load" = base + offset in
  the code section.
- Module 0 (resident): code at code-section offset `0x2988C` (IMG `0x29A8C`),
  runs at `0x03050000`, length `0x2E300`; data at offset `0x5BB8C`, runs at
  `0x03004000`, length `0x1A8A`; bss `0x03005A8C`, length `0x1E0B8`.
- Module 0 starts with the vector table: initial SP `0x03004000`, reset
  `0x030631D7`. The reset handler starts by configuring GPIO outputs, so
  module 0 is already in RAM when it runs. The module table is read by the
  boot loader in the IDB area of the internal flash (not the chip ROM). It
  checks `RKnanoFW` and the header copy, then **copies code and data and
  zeroes bss for entries 0, 1 and 2**, sets VTOR to the table at the start
  of entry 0's data and jumps
  ([loader disassembly](https://ap30.ensui.dev/firmware/boot_loader#what-the-loader-checks-and-loads),
  [module table](https://ap30.ensui.dev/formats/stage3_sections#what-the-loader-loads-what-the-firmware-loads)).
  Entry 1 is the stock boot overlay (the "module 1" boot init below);
  entry 2 is empty in v1.7.8 and v1.8.3.
- **Boot contract (confirmed on the device 2026-12-14):**
  - The loader enters through the vector table at the **start of module 0's
    data section** (run address `0x03004000`), not the code's. Stock data
    starts `03004000 030563B9`; the stub at `0x030563B8` zeroes bss, sets
    VTOR = `0x03050000`, clears NVIC/SysTick and jumps through
    `[0x03050004]`. An image that overwrites the data section's first two
    words with anything else does not boot at all (no backlight). Our
    images put their own SP + reset there and set VTOR themselves.
  - The loader honours a larger module 0 code length in the table: with
    `0x38000` (run `0x03050000..0x03088000`) every 4 KiB block was loaded,
    except blocks `0x03081000..0x03083000`, which were partly changed before
    our code ran. That is **stock entry 1**, which the loader copies after
    entry 0: code `0x030815C4..0x03082C68` in v1.7.8 (`0x03081A94..0x03083138`
    in v1.8.3, i.e. 0x138 bytes past `0x03083000`), read from the stock
    overlay's stage-3 offset, which now lies inside our own code window.
    The installer therefore sets entry 1's code and data lengths to 0
    (IMG `0x230` / `0x23C`). **Keep resident code below `0x03081000`** for
    now: installs made by older installers still have entry 1 in the table,
    and the two entry words (next point) also land in this range.
  - After the first two words, `0x03004000..` did **not** hold the data
    section's bytes. The loader does copy entry 0's data (`0x1A8A` bytes in
    v1.7.8), but from the stock data offset (stage-3 `0x5BB8C`), which is now
    inside our code (run `0x03082300`; `0x030827D0` in v1.8.3), so it copies
    a slice of our image. Copy `.data` in our own reset code (ReChord's
    `PowerOn_Reset` already does).
- The Echo Mini uses 16-byte table entries and a separate second-stage
  loader section; the AP30 has neither. ReChord's packer can't be used as is.
- System config block at code-section offset `0xE28`–`0x104C`, between the
  module table and module 63. It ends in two 60-byte LCD driver records
  (15 function pointers each, see below).

## Internal user volume

From the backup read over the loader's USB mode: an MBR at loader LBA
`0x83000` (physical sector `0x85000`) with one FAT32 partition (type
`0x0B`, start +64, 438208 sectors ≈ 214 MB, "MSDOS5.0"), running to the end
of the readable area (974848). Loader LBA = physical sector − `0x2000`; the
IDB area with the boot loader (physical `0..0x1FFF`) is outside the
loader's LBA range. Between fw2 and the user volume sits the stock
reserved partition (settings, favourites, media-library database).

**The layout differs between units.** The stock firmware takes the
"system zone" size from IDB sector 1 (+0x02, in MiB), puts fw2 at half of
it and the user volume 200 MiB after it. This unit's IDB says 62 MiB (fw2
at loader LBA `0xF800`, user MBR at `0x83000`); another unit reads 60 MiB
(`0xF000` / `0x82000`). Read the size from the device rather than
hard-coding the offsets. The reserved partition can also hold a stale MBR
+ FAT32 from an older layout (one unit: loader LBA `0x71000`), so a scan
for the first volume start can stop there
([flash layout](https://ap30.ensui.dev/formats/idb_and_flash_layout)).

**The storage is an SD NAND, not eMMC and not raw NAND.** The chip is an
8-pad LGA marked `TM3F4GUAI` (a Titan Micro TM3F-series SD NAND) and speaks
the **SD 2.0 protocol** on the EMMC host (DW-MMC `0x60030000`): it answers
CMD8 and ACMD41 and reports OCR CCS = 0 (standard capacity, so byte
addressing) and a 1/4-bit bus. That is why the Echo Mini eMMC bring-up
(same pinmux and clocks as the stock SDK code at `0x03061004`) never gets
an answer to CMD1 (`emmc_init` -3): SD cards ignore CMD1. The stock driver
auto-detects SD vs MMC and takes the SD path; the controller inside the
chip does the flash management, so the sectors above are the card's own.
The loader's `rfi` answer ("Samsung", block and page sizes) is a
placeholder, not read from the chip
([storage](https://ap30.ensui.dev/hardware/storage#internal-storage-sd-nand-on-the-emmc-controller)).
No driver yet, so Aerogel keeps its files on the SD card: `/Internal/…`
resolves to the card (`fs_target.c`), with block writes through
`sd_write()`.

## Display

### Driver selection

Boot init (module 1, `0x03081CC0`) reads a config block from flash, prints
`pSystemLcdPara->LcdDriverIndex= %d`, copies the selected 60-byte record to
RAM and calls word 1 (init). Both records point into **module 4**
(code-section `0x5D618`, runs at `0x03080E9C`, 0x726 bytes), the panel
driver. Record layout (function pointers into module 4):

| Word | Function |
|---|---|
| 0 | `0x0308106E` start memory write: mode 0, `0x2C`, mode 2 |
| 1 | `0x0308108C` **init** (below) |
| 2 | `0x03081066` write one data word |
| 3 | `0x03080F28` set window (x0, y0, x1, y1) |
| 4 | `0x03080FBA` clear to colour |
| 5 | `0x03080FEC` DMA blit of a rectangle |
| 6 | `0x03080EB4` sleep: `0x28`, `0x10`, 120 ms |
| 7 | `0x03080EE2` wake: `0x11`, 120 ms, `0x29` |
| 12 | `0x03081552` clear to black |
| 13 | `0x03081584` fill rectangle |

### VOP (LCD controller) registers, `0x60070000`, stride 0x34 per instance

From the helpers at `0x0306DD04`–`0x0306DEF0` and the SDK's `driver/vop`:

| Offset | Use |
|---|---|
| `+0x00` | control; driver writes `0x800`, then sets bits [2:1] = mode (0, 2, 6) |
| `+0x08` | MCU timing: `csrw << 12 \| rwpw << 5 \| rwcs` (set from the bus clock by `0x030545C0`: x = hz / 8 MHz, rwcs = csrw = x/16, rwpw = x/12, min 1). ReChord uses 2/4/2 at 200 MHz, **confirmed** clean on the device; 15/63/31 works but is ~20× slower |
| `+0x0C` | width/height |
| `+0x28` | **command** byte (`0x0306DEE8`) |
| `+0x2C` | **data** byte/word (`0x0306DED6`); DMA target for frames |

SDK reference: `firmware/rockchip/display/LcdInterface.c` (`PowerOnLcdinit`:
LCDC soft reset release, pin mux), `driver/vop/vop.c`. LCD pins per the SDK
mux table: GPIO0 C0–C7 = D0–D7, GPIO0 D0 = WRN, GPIO0 D1 = RS (D/C),
GPIO0 B7 = CSN (the same pins the Echo Mini bit-bangs).

### JD9853 init sequence (module 4, `0x0308108C`)

```
GPIO2.15: mux GPIO, output, 1; 10 ms; 0; 100 ms; 1; 10 ms   (reset pulse)
VOP ctrl = 0x800
01                      ; software reset
delay 10 ms
DF 98 53                ; JD9853 password
DE 00                   ; page 0
B2 25
B7 00 29 00 51
BB 4F 1A 55 73 63 F0
C0 44 A4
C1 12
C3 7D 07 14 06 C8 71 6C 77
C4 00 00 94 79 25 0A 16 79 25 0A 16 82
C8 3F 32 2A 22 26 25 1E 1E 1C 1C 19 0E 09 02 06 00
   3F 32 2A 22 26 25 1E 1E 1C 1C 19 0E 09 02 06 00   ; gamma
D0 04 06 6B 0F 00
D7 00 30
E6 10
DE 01                   ; page 1
B7 03 13 EF 35 35
C1 14 15 C0
C2 06 3A
C4 72 12
BE 00
DE 00                   ; page 0
35 00                   ; tearing effect on
36 A0                   ; MADCTL: MY | MV (landscape)
3A 05                   ; 16-bit RGB565
2A 00 00 00 EF          ; columns 0..239
2B 00 00 01 27          ; rows 0..295
11                      ; sleep out
delay 120 ms
29                      ; display on
delay 1 ms
VOP mode = 2
```

Commands go through `+0x28`, parameter bytes through `+0x2C`.

### Drawing

- Set window (`0x03080F28`): `2A` ← x0+24 .. x1+24 (16-bit each), `2B` ←
  y0 .. y1, then `2C`. Screen is 296 × 240; the panel's 320-pixel axis is
  used from 24 to 319.
- Clear: window (0, 0, 295, 239), then 296 × 240 data writes.
- Frames are sent by DMA (`0x030614F8` allocates a channel, `0x03061524`
  starts it) to `0x6007002C`.

## Keys and ADC

- SAR-ADC at `0x400D0000`. The scan (`0x030613BC`) cycles a 4-entry channel
  list, default `{1, 1, 1, 0}`: the key ladder 3 times, battery once.
- Ladder (channel 1, 10-bit), measured on the device by the game-emu project:
  Right 0, Up 120, Left 241, Down 365, Select 488, Start 610, B 733, A 855,
  idle ≥ 950. Only one ladder key can be read at a time.
- Power key on a GPIO (port 2 pin 5 per the game-emu notes, also the Echo
  Mini's pin).

## Volume wheel (ALPS, with push = power)

The user reports that turning the wheel shows the firmware's volume bar and
that pressing it is the power button, so it is read in software.

- Decoder at `0x030534CC` (polled, not interrupt driven): GPIO2.0 and GPIO2.9
  are muxed to GPIO and set as inputs (`0x03062654(port, pin, 0)` is called
  on both, probably pull configuration), then read every poll.
- Phase A = GPIO2.0, phase B = GPIO2.9. A step is counted on every change of
  A; direction comes from B:
  - A 0→1 with B = 1, or A 1→0 with B = 0: counter at the `ip` pool address
    +1 (one direction)
  - A 0→1 with B = 0, or A 1→0 with B = 1: counter at the `r3` pool address
    +1 (other direction)
  - every step also increments a total at the `r2` pool address
  - B changing while A is steady counts nothing.
- Which direction is "volume up" is not traced; check on the device.
- Push: the power key, GPIO2.5 input, 1 = pressed (key scan `0x03062CCC`
  checks it before the ADC ladder).
- On the Echo Mini, ReChord uses GPIO2.0 for Bluetooth audio routing. On the
  AP30 it is the encoder, so that part of ReChord must not be carried over
  (see "Bluetooth" below for the AP30 route).

## Bluetooth (static, stock v1.7.8; device-verified in Aerogel v1.2.0)

The AP30 has the same kind of external module as the Echo Mini (own stack,
SBC transmit, ASCII frames over UART1; docs/rewrite/bluetooth.md):

- Reset code (`0x030631D6`) and the BT off path (`0x030667A8`, `0x0306338C`)
  park GPIO2.7 (power), GPIO2.16 and GPIO2.17 (UART1) low, as on the Echo.
- UART table at `0x0306E52C`: index 1 = UART1 `0x400B0000`; reset 8, gates
  0x1D/0x89 (`0x03057274`); group A with GPIO2.16/2.17 on function 1
  (`0x03057132`). Same as ReChord's `bt_hw.c`.
- Frames are built at `0x03066946`: `C`, letter, `0`, digit, then sent with
  `0x030517C0`. The stream frame uses level **0x14** (`0x03066C2A`; the Echo
  uses 0x1E).
- Hardware mute is **GPIO2.1** (DAC volume code `0x03062466`, high at
  "system powerdown" `0x030688EA`), so the AP30 route is GPIO2.1 high +
  GPIO2.14 low. The Echo panel-strap housekeeping (GPIO2.9) is not applied:
  GPIO2.9 is wheel phase B.

Verified on the device:

- **GPIO2.14 low sends the DAC output to the module.** Without it the module
  plays silence. GPIO2.1 high only mutes the headphone amp.
- **The Echo CRU/GRF writes are required** on every route and every I2S
  start: CRU+0x84 = 0x00920092, CRU+0xA0 = 0x00020002, CRU+0xC0 =
  0x00680068, GRF+0xC4 = 0x00010000, GRF+0x14 = 0x00200020, GRF+0x54 =
  0x00010001. Without them there is no audio.
- An idle or relocking DAC while routed to the module gives loud static, so
  GPIO2.14 is held high whenever I2S1 is stopped.
- The module expects line level: -29 dB was inaudible. Stock firmware keeps
  a BT volume table at `0x03062570`.
- Pairing can take about 8 s; a reconnect request sent during it cancels
  the pairing.

## Audio: CS43198 DAC + RT6863 amp (static, stock v1.7.8)

Very close to the Echo Mini (ReChord `audio/audio_output.c`,
`drivers/cs43131.c`): same SDK, same Cirrus 24-bit MAP register protocol, a
near-identical register sequence. Differences: **one** chip, on **I2C1**.

- **Register access** `0x030621FC(map24, val)` / read `0x03062270(map24, *out)`:
  opens SDK I²C device 5 at 8-bit address `0x66` (7-bit `0x33`), 400 kHz,
  frame `[map>>16, map>>8, map, 0x01, val]` (5 bytes; for MAP `0x05000A` /
  `0x05000B` the value is forced to 7 / 15). Retries counted at
  `[0x030625A4+1]`, gives up after 2 failures.
- **SDK I²C device 5** (`0x030617CC`, device / 3 = controller): **I2C1**
  (`0x40050000`), pins **GPIO2.13 + GPIO2.12, function 3**, GRF_IOMUX_CON
  (`0x500100BC`) I2C1 select = 2 (bits 3:2, write-enable bits 19:18). Clock
  gate `0x84` (132) on, soft reset 27 pulsed. (Device 0–2 = I2C0 on
  2.10/2.11, 2.17/2.16, 0.6/0.5; device 3–4 = I2C1 on 2.9/2.8, 1.9/1.10.)
- **Codec open** (m033 AudioControl `0x0308DDD0`), when not already open:
  1. GPIO0.12 → GPIO, output, **low**
  2. GPIO1.4 → GPIO, output, **high** (Echo Mini: amp enable)
  3. GPIO2.14 → GPIO, output, **high** (twice) (Echo Mini: wired output select)
  4. GPIO2.2 → GPIO, output, **high** (probably DAC reset/power)
  5. delays 2 + 1 + 8 ms; `0x03062858` writes `0x76` to a peripheral reg
  6. DAC init `0x03051F8E`: MAP `0x0B0000 = 0x1E`, then `0x03051CB2` (below)
  7. `0x03056960(1, 2, 1, 48000, …)`: I²S setup at 48 kHz (not traced yet)
  8. `0x0305094E(1, 4)`, 100 ms, `0x03050A00(1, 4)`, release reset 4
- **DAC register sequence** `0x03051CB2` (MAP = value, in order; MAPs from
  the literal pool `0x03051F14..0x03051F80`):
  1. `020052=02`; read `0F0000`; `0F0010=E7`; `020000=F6`; read `020000`
  2. `01000C=04`
  3. `040010=01 040011=00 040012=08 040013=00 040014=1F 040015=00
     040016=3F 040017=00 040018=0C 040019=0A`
  4. `050000=00 050001=00 05000A=07 05000B=0F`
  5. `090000` = filter by setting byte `[0x03022894+0x2E6]`: 0→`02`,
     1→`42`, 2→`82`, 3→`C2`, 4→`22`
  6. `090001=00 090002=00` (**volume 0 dB, written straight away**),
     `090003=EC 090004=00`
  7. `0B0000=1E`, 80 ms
  8. `080000` = `31` if `[+0x2E7]` else `10`
  9. `0D0000=04 0D0001=00`; read `0F0000`, `0F0001`; `0F0010=87
     0F0011=07`; read `0F0000`
  10. `010006=04 01000D=02`; `010010=99 180000=45 010010=00`
  11. `020000 &= ~0x40` (PDN_ASP off), `010010=99 080032=20`,
      `020000 &= ~0x10` (PDN_HP off), 10 ms, `080032=00 010010=00`
  Before it, `0x03051F8E` writes `0B0000=1E`. `0x03051BE0` (other path)
  writes `030001..030004=00 030005=40 030008=08 03000A=80 03001B=02
  040002=02 030001=01`.
  Echo Mini differences: `0B0000` is `1F` there, `080000` is `10`, it writes
  to two chips, and it mutes (`090001/2 = FF`) and fades in instead of 0 dB.
- ReChord's Echo sequence matches this almost line for line (its
  `DAC_REGS2`/`DAC_REGS3` blocks), so the port reuses `ao_configure_rate`
  with an AP30 branch: I2C1 + GPIO2.12/13, one chip at `0x66`, the pins
  above, no Echo hardware mute (GPIO2.0 is the wheel on the AP30).

## Other GPIO inputs read by the firmware

| Pin | Where | Likely role |
|---|---|---|
| GPIO0.11 | `0x03057CAA`, `0x03063730` | microSD card detect (game-emu notes) |
| GPIO2.5 | key scan `0x03062CCC` | power key / wheel push |
| GPIO2.0, GPIO2.9 | `0x030534CC` | volume wheel A / B |
| GPIO2.8 + GPIO0.13 | `0x03065FAE`, debounced 50 ticks | headphone jack detect (probably) |
| GPIO2.3 | `0x03065CFE`, 20 consecutive reads | charger / USB detect (probably) |
| GPIO2.8, GPIO2.13 | DAC volume code `0x030624AA` | read, result unused |

GPIO ports (table at `0x0306E520`): GPIO0 `0x40160000`, GPIO1 `0x40170000`,
GPIO2 `0x50030000`, 4th `0x400A0000`. DesignWare layout: DR `+0x00`, DDR
`+0x04`, int enable `+0x30`, mask `+0x34`, type `+0x38`, polarity `+0x3C`,
status `+0x40`, EOI `+0x4C`, input `+0x50`. A GPIO interrupt dispatcher
exists (`0x03062176`) but the stock firmware registers no pin callbacks.

## Early GPIO setup (reset handler, `0x030631D6`)

Configured as GPIO outputs and driven low first: GPIO2.2, GPIO2.7, GPIO2.17,
GPIO2.16, GPIO2.14 (pulsed high then low), GPIO0.12. Roles not identified yet
(candidates: power hold, DAC/amp enable, mute). The USB-audio module toggles
GPIO2.14, GPIO2.2 and GPIO0.12 around codec start (game-emu notes), so those
three are likely DAC/amp power and mute.

Helpers: `0x03052BFC(port, pin, func)` = pin mux, `0x03056C2C(port, pin, dir)`
= direction, `0x03056C66(port, pin, level)` = output level,
`0x03065B58(ms)` = delay.

## Power hold, backlight, clocks

- **Power hold: GPIO2.6 high** (board init `0x030538D6`: mux GPIO, output,
  1). Same pin as the Echo Mini.
- **Backlight: PWM channel 0 on GPIO2.4** (pin function 1). The PWM start
  routine (`0x030626F0`) opens clock gate 144 (`PCLK_PWM0_GATE`), pulses
  soft reset 23, enables the channel at `0x400F0000`, then always muxes
  GPIO2.4. Same as the Echo Mini. As a plain GPIO output, high = full
  brightness.
- PWM pin table (`0x03052FC4`): PWM0 GPIO2.4, PWM1 GPIO2.3, PWM2 GPIO2.2,
  PWM3 GPIO2.1, PWM4 GPIO2.0.
- **CRU `0x40180000`:** clock gates at `+0x80 + 4 × (id / 16)`, soft resets
  at `+0xC0 + 4 × (id / 16)`, both write-masked (upper half selects bits).
  Gate bit 0 = clock running; reset bit 0 = out of reset. Helpers:
  `0x03052AB0(id, on)`, `0x03052B20(id, assert)`. IDs from the SDK's
  `Hw_cru.h`: `HCLK_LCDC_GATE` 127, `LCDC_SRST` 13, `PCLK_PWM0_GATE` 144.
- **GRF pin mux `0x50010000`:** `+ port × 0x20 + (pin / 8) × 4`, value
  `(0x30000 + func) << ((pin % 8) × 2)`; function 0 = GPIO. LCD bus: GPIO0.15
  to GPIO0.25 function 1 (board init `0x030539DA`–`0x03053A3E`).
- Delay helper `0x03065B58(ms)`: busy loop of `ms × (cpu_hz / 3000)`.

## First hardware test (`hello`)

`hello.c` (1,188 bytes) replaces the first 3 sectors of module 0
(loader LBA `0x14D`–`0x14F`) with its own vector table and code: hold
power, blink the backlight 3 times, enable the LCD controller, run the
JD9853 init, fill red/green/blue stripes. (An early test program, not
included here.)

**Result on the device (2026-12-14): works.** A one-sector pattern write
first proved Rockusb writes reach the flash (pattern written, read back,
zeros restored). After writing hello: 3 backlight blinks, then three horizontal
bands, red on top, green, blue, each a third of the height. So:

- the boot loader starts module 0 through the stock entry words at
  `0x03004000` (the stub at `0x030563B8` sets VTOR = `0x03050000` and jumps
  through `[0x03050004]`), so hello's vector table at `0x03050000` is used
  (tested with the stock module table left in place);
- power hold, backlight GPIO, LCDC gate/reset, pin mux and the JD9853 init
  in this file are correct;
- the pixel stream after `2C` fills row-major, 296 pixels per row, top row
  first. The photo proves it: hello changes colour every 99×240 pixels, not
  on whole rows. 23760 = 80×296 + 80 and 47520 = 160×296 + 160, and the
  photo shows steps in the band edges at about 27% and 54% of the width. Red
  sits left of the first step, so pixel order runs left to right and the
  image is not mirrored;
- RGB565 is in the expected order (red is `0xF800`).

## Open items

1. ~~Volume wheel~~: found, see above. Still to check: which way is up, and
   the poll rate.
2. ~~Boot contract~~: see "Boot contract" above. `0x03081000..0x03083000`
   is stock entry 1 (now zeroed by the installer), and the data section is
   copied from the stock data offset.
3. ~~Backlight~~: GPIO2.4 / PWM0, see above.
4. ~~Power hold / power key~~: GPIO2.6 / GPIO2.5.
5. **CS43198 bring-up:** register writes, clocks, the RT6863 enable.
6. ~~VOP clock gate and LCDC reset bits~~: gate 127, reset 13.
