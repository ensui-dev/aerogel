<div align="center">

# Aerogel

### *"it just works."*

**A free, open-source replacement firmware for the Hidizs AP30.**

Built from source on [ReChord](https://github.com/brnomt/ReChord) (the
from-source firmware for the FiiO/Snowsky Echo Mini, which uses the same
Rockchip RKnanoD chip). `GPL-3.0`

**Installs on AP30s running stock firmware v1.7.8 or v1.8.3.**

[Install](docs/ap30/Installation.md) · [SD card](docs/ap30/SD-Card.md) · [Formats](docs/ap30/Formats.md) · [Troubleshooting](docs/ap30/Troubleshooting.md) · [Recovery](docs/ap30/Recovery.md) · [Building](docs/ap30/Building.md)

</div>

> [!WARNING]
> **Stable, but use at your own risk.** Aerogel replaces the player's
> firmware. It has been tested on one AP30, not on many. The installer always backs up the player
> first and can put the stock firmware back, and the player's recovery mode
> (the boot loader's USB mode) lives in a flash area that firmware updates and
> the installer never write. Still,
> you use this at your own risk, and it is not supported by Hidizs.

## What you get

- **Clean, fast UI.** A big-row home screen (Now Playing, Library, Files,
  Settings, Games) laid out for the AP30's rounded screen. The volume wheel
  works everywhere and shows a small volume overlay.
- **Library.** Browse by Artist, Album, Genre, Year, Album Artist, Composer
  and All Songs, or browse folders. The index lives on the SD card and only
  rescans new or changed files.
- **Formats.** MP3, FLAC, WAV, AIFF and DSD (DSF/DFF) up to **24-bit / 192 kHz**.
  See [Formats](docs/ap30/Formats.md) for the full list.
- **Hi-res path.** A dual-core design: Core B decodes, the main core drives
  the CS43198 DAC. Gapless playback within one format, and bit-exact PCM.
- **Album art.** Embedded JPEG and PNG covers, with `cover.jpg` / `folder.jpg`
  (or `.png`) as a fallback.
- **Chinese, Japanese and Korean text** in titles and tags, using an optional
  12 px font on the SD card.
- **USB.** USB storage (read/write the SD card from your PC) and a
  **USB DAC** mode (UAC2, up to 24/192 on Windows 10/11 without a driver).
- **Resume, shuffle and repeat** (all / one), with settings kept on the SD card.
- **Playlists.** Make, name, rename and edit M3U / M3U8 playlists on the
  player (on-screen keyboard), or import them from a PC.
- **Favourites.** Hold A in Now Playing, or use Quick settings.
- **Quick settings** (the Start key): favourite, add to playlist, edit the
  playlist, shuffle, repeat and the play queue, for the track you are on.
- **Game Boy games.** Put `.gb` ROMs in `Games`; battery saves plus five
  checkpoints per game, all on the SD card.
- **Bluetooth.** Send audio to headphones, speakers and car stereos (SBC),
  with saved devices that reconnect by themselves.
- **Bookmarks.** Save your place in audiobooks and long recordings, one
  bookmark file per book in `Bookmarks` on the SD card.
- **Fast browsing.** Jump to a letter (`#`, A–Z, `…` for non-English names)
  in the Library, and optional page up / down with Left / Right.
- **Clock and scrobbling.** A clock in the top bar (set on the player or from
  a PC), and an optional `.scrobbler.log` in the Rockbox format for Last.fm
  or ListenBrainz.
- **Your choice of display.** Volume in dB or %, volume step 1 / 5 / 10,
  battery as icon, percentage or both, hidden files shown or not.

## Status

Aerogel covers what the stock firmware did for music, and a lot more: the
whole list above works and has been tested on a v1.8.3 player. Each release
is tested on the player before it ships.

**Memory is nearly full.** The AP30 runs Aerogel from a few hundred KB of
on-chip RAM, and after v1.7.0 this is what is left:

| Area | Size | Free |
|---|---|---|
| Main code (flashed) | 196 KB | about 120 bytes |
| Second code window (flashed) | 20 KB | about 16 bytes |
| SD-card code (`aerogel.apx`) | 35 KB | about 130 bytes |
| Working RAM | 245 KB | about 400 bytes |

What this means going forward:

- **Releases will mostly be bug fixes** and small changes that fit in what
  is left, or that save as much as they add.
- **A new feature of any size needs memory freed first.** That is possible,
  but it is real work and some risk on every step, so it will be slow:
  - an 8 KB block the stock boot loader used to overwrite could be reused
    now that the installer turns that off, once every player has been
    updated with the current installer;
  - the decode core's program (74 KB) is part of the flashed image and
    could move to the SD card, like the extra decoders did;
  - more screens could move into `aerogel.apx`, each one freeing main code
    but making the feature depend on the SD card files;
  - code that runs only now and then can load from the card when needed, the
    way sorting in Files does.
- **Things that do not fit now:** a battery-backed clock (no such hardware),
  native DSD / DoP and rates above 192 kHz (the I2S path stops there), and
  Bluetooth codecs other than SBC.

Feature requests are still welcome as
[issues](https://github.com/mime-r/aerogel/issues): small ones may fit, and
big ones are noted for when memory is freed.

## Format support at a glance

| Format | Status |
|---|---|
| MP3 | ✅ smooth playback needs `codecs/mp3.bin` on the SD card |
| FLAC (16/24-bit, up to 192 kHz) | ✅ |
| WAV (PCM 8/16/24/32-bit) | ✅ |
| AIFF / AIFC (uncompressed) | ✅ new, needs more testing |
| DSD: DSF / DFF (DSD64, DSD128, DSD256) | ✅ converted to PCM |
| ALAC (.m4a, 16/24-bit) | ✅ new, needs `codecs/` on the SD card |
| AAC-LC (.m4a) | ✅ new, needs `codecs/` on the SD card |
| Ogg Vorbis (.ogg / .oga) | ✅ new, needs `codecs/` on the SD card |
| Opus (.opus, or Opus in .ogg) | ✅ new, needs `codecs/` on the SD card |

## Known limitations

- **ALAC, AAC, Vorbis and Opus are loaded from the SD card.** Their decoders
  live in `/.rechord/codecs/` (copied by the installer). Without that folder
  those files show an error. They have no album art yet, and switching
  between two of these formats has a short gap. HE-AAC (AAC+), raw `.aac`
  files and Vorbis above quality 9 are not supported.
- **The maximum sample rate is 192 kHz**, the limit of the RKnanoD's I2S
  (the CS43198 DAC itself goes to 384 kHz). 352.8 / 384 kHz PCM files do
  not play.
- **DSD is converted to PCM** at 176.4 or 192 kHz, with -6 dB of headroom.
  There is no native DSD and no DoP. DST-compressed DFF files are not
  supported.
- **FLAC blocks up to 16384 samples** (every common encoder setting).
  32768-sample blocks are refused.
- **PNG covers appear after a pause or an index run.** The PNG decoder needs
  the decode core, so a PNG cover is decoded once while playback is paused or
  stopped (or while the library is indexed) and cached; after that it shows
  straight away. Progressive JPEGs show at reduced detail.
- **Bluetooth is SBC only** (no aptX, AAC or LDAC), sending only: the player
  cannot receive audio from a phone.
- **USB storage runs at full speed (12 Mbit/s)**, so copying lots of music is
  faster with a card reader. USB DAC mode runs at high speed.
- **Faint background hiss** is audible on sensitive IEMs. A fix is in
  testing.
- **No battery-backed clock.** The time survives the screen turning off and
  "off" with a cable in, but after a real power-off it carries on from when
  the player was switched off. Set it again or sync it from a PC.
- **Installer for Windows and macOS.** On Linux you can install by hand; see
  [Building](docs/ap30/Building.md). The Mac installer needs a one-time build
  of the USB tool, see [Installation → macOS](docs/ap30/Installation.md#macos).

## Install (short version)

You need:

- a Windows 10/11 PC and a USB data cable;
- the official AP30 firmware file for the version your player runs:
  **v1.7.8** (`HIFIYF18.IMG`) or **v1.8.3** (`HIFIYF23.IMG`), downloaded from
  Hidizs. Aerogel ships no Hidizs code, so the installer builds the image on
  your PC from your own copy of this file;
- a microSD card formatted FAT32 or exFAT (see [SD card](docs/ap30/SD-Card.md)).

Then:

1. Download `aerogel-ap30-<version>.zip` from
   [Releases](https://github.com/mime-r/aerogel/releases) and extract the **whole** zip.
2. Put `HIFIYF18.IMG` (v1.7.8) or `HIFIYF23.IMG` (v1.8.3) in the same
   folder, or in Downloads.
3. Double-click **`Install-Aerogel.cmd`** and choose **1. Install or update Aerogel**.
4. Follow the prompts. The installer explains how to put the player into
   recovery mode and walks you through the one-time Zadig driver setup.
5. Finish the last step, **Set up the SD card** (required: Library,
   playlists, Quick settings, games and the extra decoders live there), then
   restart the player.

Full guide: **[docs/ap30/Installation.md](docs/ap30/Installation.md)**.
To go back to stock, run the same installer and choose
**2. Restore stock firmware** ([Recovery](docs/ap30/Recovery.md)).

## SD card requirements

| | |
|---|---|
| Card | microSD / SDHC / SDXC |
| File system | **FAT32 or exFAT**, one partition (MBR). NTFS is not supported |
| Free space | 8 MB or more for Aerogel's files (`/.rechord`) plus your music |
| Folders | Any layout, up to 8 folders deep. Paths up to about 200 characters |
| Needed files | `/.rechord/codecs/` (about 290 KB) for ALAC, AAC, Vorbis, Opus and smooth MP3. `/.rechord/FONT12.BIN` (about 1.5 MB) adds CJK text; without it the player uses its built-in Latin font |

More detail: [docs/ap30/SD-Card.md](docs/ap30/SD-Card.md).

## Documentation

| Page | |
|---|---|
| [Installation](docs/ap30/Installation.md) | Step-by-step install, driver setup, updating |
| [SD card](docs/ap30/SD-Card.md) | Card requirements, folder layout, Aerogel's files |
| [Formats](docs/ap30/Formats.md) | Codecs, sample rates, tags and album art |
| [Using Aerogel](docs/ap30/Usage.md) | Buttons, menus, USB modes |
| [Troubleshooting](docs/ap30/Troubleshooting.md) | Common problems and fixes |
| [Recovery](docs/ap30/Recovery.md) | Back to stock, restoring backups, a player that won't boot |
| [Building](docs/ap30/Building.md) | Toolchain, build, release, manual flashing |
| [Hardware notes](docs/ap30/Hardware.md) | What is known about the AP30 internals |

The ReChord (Echo Mini) documentation is still in [docs/](docs/), and the
original ReChord README is in [docs/RECHORD-README.md](docs/RECHORD-README.md).

## Credits and license

- **[ReChord](https://github.com/brnomt/ReChord)** by Bruno Moraga: the
  from-source RKnanoD firmware Aerogel is built on. This repository is a fork
  that keeps its full history.
- **[rkdeveloptool](https://github.com/rockchip-linux/rkdeveloptool)**
  (GPL-2.0), patched with `tools/patch-rkdeveloptool-echo-mini.sh`, which the
  installer uses to talk to the player's boot loader (recovery mode).
- **[Fusion Pixel Font](https://github.com/TakWolf/fusion-pixel-font)** by
  TakWolf (SIL OFL 1.1), the CJK font in `FONT12.BIN`.
- Decoders loaded from the SD card: Apple's
  [ALAC](https://github.com/macosforge/alac) decoder (Apache-2.0),
  [FAAD2](https://github.com/knik0/faad2) (GPL-2.0-or-later),
  [Tremor](https://gitlab.xiph.org/xiph/tremor) (BSD),
  [libopus](https://opus-codec.org) (BSD) and
  [libmad](https://www.underbit.com/products/mad/) (GPL-2.0-or-later) and
  [Walnut-CGB](https://github.com/Mr-PauI/Walnut-CGB) (MIT, Game Boy and Game Boy Color),
  based on [Peanut-GB](https://github.com/deltabeard/Peanut-GB).
- Earlier AP30 research: [nkahoang/hidizs-ap30-game-emu](https://github.com/nkahoang/hidizs-ap30-game-emu).

Aerogel is licensed under the **GNU GPL v3.0** ([LICENSE](LICENSE)). It is
not affiliated with or endorsed by Hidizs, FiiO, Snowsky or Rockchip. "Hidizs"
and "AP30" are trademarks of their owners. No stock firmware is distributed
here: the installer uses your own copy of it.
