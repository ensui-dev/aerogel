# Building Aerogel

Aerogel is the `BOARD=ap30` target of this ReChord fork. The firmware is two
programs:

- the **AP core** image (UI, file system, DAC, USB), linked at `0x03050000`;
- the **Core B** image (decoders), embedded in the AP image and started by it.

## Toolchain

| | |
|---|---|
| Compiler | `arm-none-eabi-gcc` 12 or newer (Arm GNU Toolchain) |
| Build | GNU make, bash, coreutils |
| Python | 3.8+ (build helpers). `numpy` only to regenerate the DSD filters |
| Windows | [MSYS2](https://www.msys2.org) UCRT64 shell: `pacman -S make mingw-w64-ucrt-x86_64-arm-none-eabi-gcc python` |
| Linux | `apt install gcc-arm-none-eabi make python3`, or the Arm GNU Toolchain tarball |
| macOS | `brew install --cask gcc-arm-embedded` plus `make` |

## Build

```sh
git clone https://github.com/mime-r/aerogel.git
cd aerogel
ap30/tools/build.sh
```

The output is `build/ap30/aerogel_ap30.bin` plus a `.sha256` file. `build.sh`
checks that the image fits the 0x38000-byte code window and starts with the
expected vector table.

It then builds the Core B decoder overlays, `build/ap30/codecs/alac.bin`,
`aac.bin`, `vorbis.bin`, `opus.bin` and `mp3.bin` (`make ... codecs`), which go to
`/.rechord/codecs/` on the SD card.

### Codec overlays

Each overlay (`firmware/ovl/`) is linked on its own to run from Core B's
decode work buffer at `0x01031000` (155648 bytes, `firmware/ovl/ovl.ld`;
ABI in `firmware/player/ovl_abi.h`). The image starts with a 40-byte header
(magic `BOVL`, ABI version, codec id, size, `.bss` range, CRC-32, entry
point), which `ap30/tools/ovl_pack.py` fills in. Before an OPEN the AP stops
Core B, copies the file into the buffer and sends the codec id; Core B checks
the header and CRC, zeroes `.bss` and calls the entry point, which returns a
`codec_t`. What is left of the buffer after `.bss` is the overlay's heap
(`firmware/ovl/ovl_rt.c`); Core B's stack is only about 20 KB, so large
decoder buffers live there or in `.bss`.

| Overlay | Sources | Host test |
|---|---|---|
| `alac.bin` | `ovl/alac/`, `ovl/ovl_mp4.c`, `player/mp4_lite.c` | bit-exact against ffmpeg |
| `aac.bin` | `ovl/aac/` (FAAD2), MP4 shell as above | lag 0, > 100 dB SNR against ffmpeg |
| `vorbis.bin` | `ovl/vorbis/` (Tremor, `ogg_slim.c`) | sample-exact length, ~64 dB SNR (16-bit output) |
| `opus.bin` | `ovl/opus/` (libopus), `ovl/ogg_lite.c` | SILK bit-exact against libopus |
| `mp3.bin` | `ovl/mp3/` (libmad behind minimp3's API), `player/codecs/mp3.c` | same length and LAME delay as minimp3, ~70 dB SNR (16-bit output) |

`firmware/ovl/tests/ovl_host.c` runs an overlay's `codec_t` on a PC
(build it with `-DOVL_HOST` and the overlay's sources) and
`firmware/ovl/tests/cmp_pcm.py` compares its output with an ffmpeg decode
(`ffmpeg -i x -f s32le -c:a pcm_s32le ref.raw`).

Memory map (see `firmware/firmware_ap30.ld`, `firmware/bb/bb.ld` and
`firmware/player/ipc_shared.h`):

| Region | Range | Use |
|---|---|---|
| FW_CODE | `0x03050000–0x03081000` | AP `.vectors .text .data` |
| (hole) | `0x03081000–0x03083000` | stock module 1, copied here by the boot loader on installs made by older installers. Keep unused for now |
| FW_CODE2 | `0x03083000–0x03088000` | AP `.text2` (theme, art, JPEG) |
| BCODE | `0x01000000–0x01014000` | Core B code (80 KB) |
| file rings | `0x01014000–0x01020000` | file read-ahead, 32 + 16 KB |
| ctrl / PCM | `0x01020000–0x01031000` | IPC block, 64 KB PCM ring |
| BB_RAM | `0x01031000–0x01060000` | Core B data and decoder work buffer |

## Install your build

On Windows, flash it with the installer (it accepts any Aerogel build):

```powershell
ap30\installer\Install-Aerogel.ps1 -Action Install -Bin build\ap30\aerogel_ap30.bin
```

`ap30\installer\` needs `rkdeveloptool\` next to the script (copy it from a
release zip, or build it as below).

To check the image without a player:

```powershell
ap30\installer\Install-Aerogel.ps1 -Action Image -Bin build\ap30\aerogel_ap30.bin -OutDir out
```

## Host tests

The ReChord host tests still run (`make test`, see
[docs/RECHORD-README.md](../RECHORD-README.md)). Aerogel's new code (DSD,
AIFF, progressive JPEG) was checked with host harnesses that decode
synthetic files.

## rkdeveloptool

The installer uses
[rockchip-linux/rkdeveloptool](https://github.com/rockchip-linux/rkdeveloptool)
(GPL-2.0) with the patch in `tools/patch-rkdeveloptool-echo-mini.sh`. The
patch sets a finite USB timeout and 32-sector transfers, which the player's
boot loader needs in its USB (Rockusb) mode: upstream's 128-sector
transfers can wedge it, and upstream waits forever on a stuck command. The
patch also makes `ld` list `2207:262d` as "Maskrom" (upstream says
"Loader", which is what it really is); the installer looks for that word.
Build it on Windows in MSYS2 UCRT64:

```sh
pacman -S git autoconf automake libtool pkgconf mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-libusb
git clone https://github.com/rockchip-linux/rkdeveloptool.git
cd rkdeveloptool
git checkout <commit>   # the RKDEV_COMMIT in ap30/installer/build-rkdeveloptool-mac.sh
bash /path/to/aerogel/tools/patch-rkdeveloptool-echo-mini.sh
autoreconf -i && ./configure && make
# ship rkdeveloptool.exe with libusb-1.0.dll, libstdc++-6.dll,
# libgcc_s_seh-1.dll, libwinpthread-1.dll from /ucrt64/bin
```

Linux and macOS builds work the same way (`libusb-1.0-0-dev` / `brew install libusb`).
Build from the pinned commit, and note it in `ap30/installer/RKDEVELOPTOOL.txt`
when you ship a new `rkdeveloptool.exe`, so every build can be traced to its source.

## Manual install (Linux / macOS / advanced)

> [!CAUTION]
> These are raw writes to the player's flash. Make the backup first and
> read every command before you run it. Never use `db`, `ul`, `ef` or `gpt`.

1. Build the image to write. PowerShell 7 (`pwsh`) runs the installer's
   offline mode on any OS:

   ```sh
   pwsh ap30/installer/Install-Aerogel.ps1 -Action Image \
        -Stock HIFIYF18.IMG -Bin build/ap30/aerogel_ap30.bin -OutDir out
   ```

   This gives `out/image_sectors.bin`: 781 sectors, to be written at LBA 1.

2. Put the player into recovery (loader) mode
   ([Installation, step 3](Installation.md#step-3-recovery-loader-mode)),
   then run the **patched** rkdeveloptool built above. An unpatched upstream
   build lists the player as "Loader" and moves 128 sectors per transfer,
   which can wedge the loader (128-sector reads did on an AP30), for example
   in the middle of `wl`:

   ```sh
   rkdeveloptool ld                         # patched build: lists Maskrom 2207:262d
   rkdeveloptool td                         # Test Device OK
   rkdeveloptool rl 0 57344 fw1-backup.bin  # back up firmware slot 1 (28 MB)
   cmp <(head -c 29360128 HIFIYF18.IMG) fw1-backup.bin && echo stock-v1.7.8
   rkdeveloptool wl 1 out/image_sectors.bin
   rkdeveloptool rl 1 781 readback.bin && cmp readback.bin out/image_sectors.bin && echo OK
   ```

   Only continue past the backup if the player is stock v1.7.8 (the `cmp`
   prints `stock-v1.7.8`) or already runs Aerogel.
   For a v1.8.3 player, use `HIFIYF23.IMG` in place of `HIFIYF18.IMG` in
   these commands; the layout is the same.

3. To go back to stock: `rkdeveloptool wl 0 fw1-backup.bin` (your own backup),
   or write the first 29360128 bytes of `HIFIYF18.IMG` at LBA 0.

## Releasing

```sh
ap30/tools/build.sh
RKDEV_DIR=/path/to/rkdeveloptool-win FONT12=/path/to/FONT12.BIN VERSION=v0.1.0 ap30/tools/release.sh
# -> dist/aerogel-ap30-v0.1.0.zip
```

`FONT12.BIN` is built from the
[Fusion Pixel 12px monospaced (zh_hans) BDF](https://github.com/TakWolf/fusion-pixel-font/releases):

```sh
python3 ap30/tools/font12_build.py fusion-pixel-12px-monospaced-zh_hans.bdf FONT12.BIN
```

## Source layout (AP30-specific parts)

| Path | |
|---|---|
| `ap30/installer/` | Windows installer |
| `ap30/tools/` | build, release, font and DSD filter scripts |
| `firmware/firmware_ap30.ld` | AP linker script for the AP30 |
| `firmware/ui/screens/home_ap30.c`, `vol_osd_ap30.c` | AP30 home screen, volume overlay |
| `firmware/drivers/wheel_ap30.c` | volume wheel |
| `firmware/drivers/cs43131.c` | CS43131/CS43198 DAC, async volume |
| `firmware/drivers/font12.c` | SD-card CJK font |
| `firmware/drivers/usb_dac_rknanoc.c` | UAC2 USB DAC |
| `firmware/player/codecs/dsd.c` | DSF/DFF → PCM |
| `firmware/player/codecs/wav.c` | WAV + AIFF |
| `firmware/player/codecs/m4a.c`, `ogg.c` | AP-side probes (tags, length) for M4A, Ogg, Opus |
| `firmware/player/mp4_lite.c` | MP4/M4A demuxer (AP probe and overlays) |
| `firmware/ovl/` | Core B codec overlays (ALAC, AAC, Vorbis, Opus) |
| `firmware/services/art_embed.c`, `jpeg_small.c`, `art_png.c`, `firmware/ovl/png/` | album art (JPEG on the AP; PNG on Core B, cached) |

Hardware findings: [Hardware.md](Hardware.md).
