# SD card

Aerogel keeps your music **and its own data** (settings, library index,
resume state, log) on the microSD card. It does not use the AP30's internal
storage yet (an SD NAND chip that Aerogel has no driver for so far).

## Requirements

| | Requirement |
|---|---|
| Card type | microSD, SDHC or SDXC |
| Capacity | No fixed limit. Larger libraries take longer to index |
| File system | **FAT32 or exFAT**. NTFS, ext4 and APFS are **not** supported |
| Partitioning | One partition. An MBR partition table or a "superfloppy" (no partition table) both work. **GPT does not**: on a Mac, pick *Master Boot Record* as the scheme in Disk Utility |
| Allocation unit | Any. The Windows default is fine |
| Free space | **8 MB or more** for `/.rechord` (font about 1.5 MB, index, log), plus your music |
| Write protection | Must be writable. Aerogel writes settings and the index to the card |

Cards over 32 GB are usually sold as exFAT and work as they are. To format
a card, use the Windows format dialog (FAT32 for 32 GB and smaller, exFAT
above that) or the SD Association's *SD Memory Card Formatter*. **Formatting
erases the card, so copy your files off first.**

Without a card, Aerogel still boots and its menus work, but there is
nothing to play, and settings are not saved.

## Folder layout

Any layout works. A common one:

```text
SD card
├── .rechord/             Aerogel's folder (created on first boot)
│   ├── FONT12.BIN        optional CJK font (from the release zip)
│   ├── FONT12-OFL.txt    its license
│   ├── aerogel.apx       Library, playlists, quick settings, games (from the release zip)
│   ├── sort.ovl          A-Z order in Files, loaded when needed (from the release zip)
│   ├── codecs/           ALAC, AAC, Vorbis, Opus, MP3 decoders, Game Boy, PNG covers (from the release zip)
│   │   ├── alac.bin  aac.bin  vorbis.bin  opus.bin  mp3.bin  gb.bin  png.bin
│   │   └── LICENSES.txt
│   ├── png_a.ovl         PNG cover decoder, loaded when needed (from the release zip)
│   ├── rechord.cfg       settings            (written by the player)
│   ├── state             resume position     (written by the player)
│   ├── INDEX.A, INDEX.B  library index       (written by the player)
│   ├── ARTCACHE          PNG cover cache     (written by the player)
│   ├── SORT.IDX          Files order per folder (written by the player)
│   └── LOG               diagnostic log      (written by the player)
├── Playlists/            M3U / M3U8 playlists
├── Games/                Game Boy ROMs (.gb)
└── Music/
    └── Artist/
        └── Album/
            ├── 01 Track.flac
            ├── 02 Track.flac
            └── cover.jpg
```

Limits:

- Folders can be up to **8 levels** deep.
- A file's full path (`Music/Artist/Album/01 Track.flac`) can be up to
  **about 200 characters**. Longer paths are skipped by the library, but
  you can still open them from **Files**.
- Library tags (artist, album, …) are shortened to 24 bytes for the lists.
  Now Playing shows the full title.
- Keep single files under **2 GB**.
- **Files** sorts folders of up to 2048 entries; larger ones show the order
  stored on the card.
- Long file names and Unicode names are supported. Chinese, Japanese and
  Korean characters show only when `FONT12.BIN` is present.

## Setting up the card

The easiest way is the installer: **3. Set up the SD card**. It checks
that the file system is FAT32 or exFAT, copies everything in the release's
`sd/.rechord` (`FONT12.BIN`, `aerogel.apx`, `codecs/`), and creates `Music/`,
`Playlists/` and `Games/`. The installer offers this right after installing
or updating: `aerogel.apx` must come from the same release as the firmware.

By hand: copy the `sd/.rechord` folder from the release zip to the root of the
card, so that the card has `\.rechord\FONT12.BIN` and
`\.rechord\codecs\aac.bin` (and the other decoders).

To get music onto the card, either:

- take the card out and use a **card reader** (fastest), or
- with Aerogel running, plug in USB and pick **USB storage**. This runs at
  full speed, about 1 MB/s, so it is fine for a few albums. Eject the drive
  in Windows before you unplug.

## After copying music

The player updates the library by itself when you leave USB storage after the
PC wrote to the card. It reads only new or changed files, and its progress
shows on screen (Power stops it). If you changed the card another way (card
reader), run **Settings → System → Update index**. Until the library is updated,
new files still play from **Files**, with next/previous through their folder,
but don't appear under Artists or Albums.

## Album art

For each track Aerogel uses the first of these that it finds:

1. a JPEG or PNG embedded in the file (a FLAC PICTURE block, or an ID3 APIC /
   PIC frame in MP3, DSF or DFF; the front cover wins when there are several);
2. `cover.jpg`, then `folder.jpg`, in the same folder;
3. `cover.png`, then `folder.png`, in the same folder.

JPEG covers are decoded every time a track starts. PNG covers are decoded
once and kept in `.rechord/ARTCACHE` (about 3 MB, made by the player the
first time, while nothing plays). A new PNG cover is decoded in the
background, also while the track plays: it appears after a moment (a few
seconds for a large PNG), and straight away from then on. Interlaced PNGs and
very wide ones (more than 4096 pixels with transparency, 5461 without) are
decoded on the decode core instead, which is free only while nothing plays:
those appear when you pause or stop, or when the library is indexed
(**Rebuild index** while stopped prepares every PNG cover at once).

Baseline JPEG gives the best quality. Progressive JPEG works but is shown at
reduced detail. PNG covers up to 8192 pixels wide work, in any colour type.
About 500×500 pixels is plenty, since the screen is 296×240.

## Fallbacks

| Missing or broken | What happens |
|---|---|
| `FONT12.BIN` | The built-in 8×8 Latin font is used. CJK characters show as boxes |
| `aerogel.apx` (or one from another release) | Library, playlists, Quick settings and games show "Needs the SD card files". Files, Now Playing and Settings work. Run the installer's **Set up the SD card** |
| `sort.ovl` (or one from another release) | Files lists folders in card order, and a folder that is not in the library index yet plays only the chosen track. Run the installer's **Set up the SD card** |
| `SORT.IDX` | Created again; each folder is sorted once more the next time it is opened |
| `codecs/*.bin` | ALAC, AAC, Vorbis and Opus tracks show an error; MP3 falls back to the slower built-in decoder and may stutter. Other formats play normally. A damaged file is detected (CRC check) and not run |
| `png_a.ovl` (or one from another release) | A new PNG cover appears only when you pause or stop (it is decoded on the decode core, as in v1.6). Run the installer's **Set up the SD card** |
| `rechord.cfg` | Defaults are used, and the file is created again on the next save |
| `INDEX.A/B` | The library is empty until it is updated (after USB storage, or **Settings → System → Update index**). A damaged index is detected (CRC check) and ignored |
| `state` | Nothing to resume. The player starts at Home |
| The whole `.rechord` | Created again on first boot |

You can delete `.rechord` at any time to reset Aerogel completely. Keep a
copy of `FONT12.BIN` and `codecs/` if you want to put them back (or run the
installer's SD card step again).
