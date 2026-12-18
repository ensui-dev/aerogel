# Troubleshooting

## Installer

### "Could not find the official AP30 firmware file" / "not a supported AP30 firmware file"

The installer needs the official v1.7.8 (`HIFIYF18.IMG`) or v1.8.3
(`HIFIYF23.IMG`) file, unmodified. Other versions (for example
`HIFIYF15.IMG`) are refused, because Aerogel is checked against these two
layouts only. Download the file again from Hidizs. The SHA-256 values are
listed in [Installation](Installation.md).

### Windows says the script is not digitally signed / blocked

Start the installer with `Install-Aerogel.cmd`, which runs PowerShell with
`-ExecutionPolicy Bypass` for that one window. If SmartScreen appears, click
*More info → Run anyway*. You can also right-click the zip before you
extract it, choose *Properties* and tick *Unblock*.

### The installer keeps "Waiting for the player…"

- Check the cable. Many USB-C cables only charge, so try another cable.

- Plug straight into the PC, not through a hub or dock.

- Redo the key combination: with USB connected and the player **on**, hold
  **Right + Power**. When the player switches off (about 5 s), release
  **Power only**, and keep holding **Right** until the PC plays its
  "device connected" sound. If the player is hung, keep holding: the
  hardware reset comes at about 8 s.

- In Device Manager, a new device should appear when you do this. If nothing
  appears at all, the player is not in recovery mode yet.

### "Windows has no driver for it yet"

Install WinUSB with Zadig ([Installation, step 4](Installation.md#step-4-driver-first-time-only)).
In Zadig, tick *Options → List All Devices*, or the device does not show.
Pick the entry with USB ID **2207 262D** and nothing else.

### "the player did not answer the test command" / "reading … failed"

Unplug the player, hold Power for 15 s, enter recovery mode again and re-run.
A different USB port (a rear port on a desktop) often helps.

### "the player's firmware is not a stock version this installer knows"

Your player runs another stock version, the file next to the installer is
for a different version than the player (for example `HIFIYF18.IMG` on a
v1.8.3 player), or it holds something else. Nothing was written, but a
backup was saved. Choose one:

- put the file for the player's version (`HIFIYF18.IMG` for v1.7.8,
  `HIFIYF23.IMG` for v1.8.3) next to the installer and run it again;
- update the player to stock v1.8.3 with the official Hidizs method, then
  install; or
- use menu option **6. Restore stock firmware (full rewrite)**, which writes
  a complete stock firmware slot, then install.

### "the write could not be read back" / "the read-back does not match"

The write was cut short (cable, hub, the player dropped off USB) or did not
land as written, so firmware slot 1 may be half-written. Do **not** start the
player normally. If it dropped off USB, enter recovery mode again (D-pad
Right + Power; if the player does not react, keep holding until the hardware
reset at about 8 s). Then run the same action again: the installer
recognises the half-written sectors ("hold neither stock ... nor a complete
Aerogel build") and writes them again. If it fails twice, choose
**2. Restore stock firmware** (or **6.**). Recovery mode still works even if
the write was incomplete (it belongs to the boot loader, which the installer
never writes), so the player can always be rewritten.

### "does not start with the header of any official AP30 firmware"

The full rewrite (6.) and restoring a backup only write to a player whose
firmware slot 1 starts with an AP30 firmware header, because other players
(the Snowsky Echo Mini, for one) use the same USB ID in recovery mode. If
this is an AP30 running a stock version the installer does not know, see
[Recovery, full rewrite](Recovery.md#full-rewrite-when-option-2-refuses).

## On the player

### The screen stays black after installing

The player is probably still in recovery mode. Unplug USB, hold Power for 10
to 15 s, then press Power. If it still does not start, see [Recovery](Recovery.md).

### "No index" / the library is empty

Run **Settings → System → Update index**. The library is built from the SD card
and starts empty.

### New music or a new format doesn't show up

Run **Settings → System → Update index** (it also runs by itself after USB
storage). After
updating Aerogel to a version that adds formats,
use **Settings → System → Rebuild index**.

### A track says it cannot be opened

Check [Formats](Formats.md). Common causes are 352.8/384 kHz files, FLAC
with 32768-sample blocks, float WAV, DST-compressed DFF, HE-AAC (AAC+) and
Vorbis at quality 10.

If **every** `.m4a`, `.ogg` or `.opus` file fails, the decoders are missing:
the card needs `/.rechord/codecs/` with `alac.bin`, `aac.bin`, `vorbis.bin`
and `opus.bin`. Run the installer's **3. Set up the SD card** again, or copy
`sd/.rechord/codecs` from the release zip. Use the decoders from the same
release as the firmware.

### No album art

- **PNG cover:** it appears the first time you pause or stop that track (or
  after **Rebuild index** while stopped). Check that
  `.rechord/codecs/png.bin` is on the card (**Set up the SD card**).
- **M4A, Ogg, Opus or WAV:** covers inside these files are not read. Put a
  `cover.jpg` (baseline JPEG, about 500×500) in the album folder.
- An MP3 tag written with ID3 "unsynchronisation" or a compressed picture
  frame is not read. Re-save the tag (e.g. in Mp3tag) or add a `cover.jpg`.

### Chinese / Japanese / Korean text shows as boxes

Copy `.rechord/FONT12.BIN` to the SD card ([SD card](SD-Card.md)).

### Hiss in quiet passages

A faint hiss on sensitive IEMs is a known issue that is being worked on. It
comes from CPU activity. Report it with your IEM model and the `LOG` file.

### Clicks when changing volume

Some small clicks remain on large volume jumps. Turn the wheel slowly.

### Settings are not saved

The SD card is missing, write-protected, or formatted NTFS. See [SD card](SD-Card.md).

## USB

### The PC doesn't see "Aerogel USB DAC"

Choose **USB DAC** on the player after plugging in. On Windows 10/11 it
installs by itself as a UAC2 device. Try another cable or port. Some hubs
don't pass high-speed audio.

### USB storage is slow

Transfers run at USB full speed (about 1 MB/s) for now. Use a card reader
for large copies.

## Reporting a bug

Open an issue at <https://github.com/mime-r/aerogel/issues> and include:

- the Aerogel release name (e.g. `aerogel-ap30-v0.1.0`);

- what you did and what happened;

- `/.rechord/LOG` from the SD card;

- for playback problems, the file's format (codec, bit depth, rate) and,
  if you can share it, a short sample.
