# Aerogel changelog

## v1.7.0-test2 (test build), 2026-12-22

Same update steps as test1 below (the SD card files changed again).

### Fixed

- **The library opens much faster on big collections** (#16). Each list
  read the whole index one 512-byte block per card command (about 5 s for
  5,800 tracks); it now reads 16 KB at a time, and merging duplicate names
  skips most comparisons at the first letter.

### Under the hood

- **Uses RAM the boot loader leaves behind** (#19): the read-ahead buffer
  lives in the loader's old data area, which is free once Aerogel runs. The
  system DMA controller, which Aerogel never uses but the loader leaves
  running, is now held in reset so it cannot write there.
- **Settings → System → Keys updates live**, to check what the buttons read
  when two are held (#15).

## v1.7.0-test1 (test build), 2026-12-22

A test build: it works on our player, but the SD card wake fix and the USB
changes need testing on more players and cards before v1.7.0. Please report
how it goes.

Update with the installer: **1. Install or update Aerogel**, then let it
finish **Set up the SD card** (new `aerogel.apx`, `sort.ovl` and `codecs`).
For multi-disc albums, run **Settings → System → Rebuild index** once.

### New

- **Game Boy Color games** (`.gbc`) in Home → Games, with sound: all four
  Game Boy sound channels in stereo, and the volume wheel works in games
  (contributed by KGersio in #17, Walnut-CGB emulator).
- **USB storage at high speed**: about 6 MB/s instead of 1 MB/s. If a
  computer does not connect at high speed within 5 s, the player falls back
  to full speed (contributed by junivillegas in #20).

### Fixed

- **The SD card no longer disappears when you wake the screen** ("no audio
  renderer", then "empty index" until a reboot). A short power dip at wake
  can reset the card, which then ignores every read. Now a failed read or
  write sets the card up again and retries, so playback carries on; each
  time is logged as `sd: reinit` in `/.rechord/LOG`. The card-detect line
  must also stay changed for a quarter second before the player acts on it,
  and a card that is in but did not mount is tried again.
- **Multi-disc albums play disc by disc** (1-1, 1-2, ... 2-1) instead of
  1-1, 2-1, 1-2. Aerogel reads the disc number (`DISCNUMBER`, ID3 `TPOS`,
  MP4 `disk`). Run **Rebuild index** once so it reads your existing files.
- **USB storage rides out a weak cable** instead of ending the session at the
  first read error, which is a likely cause of the card not mounting on
  Windows in #10 (contributed by ensui-dev in #14).
- **Skipping FLAC tracks is faster**: about 50 ms instead of 0.65 s on files
  with an embedded cover (contributed by junivillegas in #18).

### Under the hood

- The settings screen's link to the settings file is table-driven, which
  frees about 1.1 KB of main code for the above.

### Limitations

- **Game Boy checkpoints made before v1.7.0 do not load** (the new emulator
  saves a different state). In-game saves (`.sav`) are kept. New
  checkpoints are `.cp1`-`.cp5` in `.rechord/`; the old `.st1`-`.st5` files
  can be deleted.
- **Disc order needs disc tags.** Files without one sort as before.
- **Memory is full again** (about 120 bytes of main code left).

## v1.6.0, 2026-12-18

Update with the installer: **1. Install or update Aerogel**, then let it
finish **Set up the SD card** (it copies the new `aerogel.apx` and the new
`sort.ovl`; the old `aerogel.apx` is refused by this firmware). No index
rebuild is needed.

### New

- **Files is sorted** (contributed by bmsuseluda in #13). Folders come first, then files, A–Z. Upper and lower
  case sort together, and numbers sort by value ("2 Track" before
  "10 Track"), the same order the Library's folder queues use. The order is
  kept on the card (`/.rechord/SORT.IDX`, created on first use), so a folder
  is sorted once; when it changes (copied from a PC, another card, the
  hidden-files setting) it is sorted again by itself the next time it is
  opened.
- **Settings → System → Sort files** turns the sorting off: Files shows the
  order the card stores, and playing from Files follows it. On by default.
- **Playing a folder that is not in the library index yet follows the same
  order**, so Next and Previous match the list on screen.
- **Files opens on the SD card** instead of a list with the SD card as its
  only entry. Back at the top of the card leaves Files.
- **Installer for macOS**, also by bmsuseluda (`Install-Aerogel.command` / `install-aerogel.py`):
  the same steps, checks and backups as the Windows installer, no driver
  needed. The USB tool is built once on the Mac with
  `build-rkdeveloptool-mac.sh` (needs Homebrew). See
  [Installation → macOS](docs/ap30/Installation.md#macos).

### Changed

- **Folder names in Files no longer end in `/`.**

### Fixed

- **Plugging into a charger no longer asks for a USB mode** (#12). The
  question appears only when a computer answers on the cable, about a second
  after you plug it in.
- **Quick settings: a long track name no longer covers the "Track" label.**
  The last row is now just the name of the track that Favourite and Add to
  playlist act on.

### Under the hood

- The sort runs from the SD card: `/.rechord/sort.ovl` is loaded only while
  Files needs it, into the 32 KB work area the library index and USB storage
  also use, so it takes almost no room in the flashed firmware. The same
  loader checks `aerogel.apx` and `sort.ovl` against this firmware build.
- The settings file is read and written from one key table, which frees about
  1.6 KB of main code.

### Limitations

- **The macOS installer is new and has not been tested on a Mac by the
  maintainer.** It builds exactly the same image as the Windows installer for
  both stock versions. Please report how it goes.
- **A folder with more than 2048 entries is not sorted**; it shows the order
  it is stored in on the card, as before.
- **Very large folders compare names on their first characters only**
  (about 11 at 2048 entries; small folders use the whole name). Names that
  are the same that far keep the card's order.
- **Without `sort.ovl`** (or with one from another release) Files shows the
  card's order, and a folder that is not in the index plays only the chosen
  track. Run the installer's **Set up the SD card**.
- **A computer that is asleep, or takes longer than 3 seconds to answer, is
  taken for a charger.** Unplug the cable and plug it in again.
- **The first visit to a folder, or the first after it changed, takes a
  little longer** while it is sorted.

## v1.5.0, 2026-12-17

Update with the installer: **1. Install or update Aerogel**, then let it
finish **Set up the SD card** (it copies the new `aerogel.apx`; the old one
is refused by this firmware). No index rebuild is needed. New settings start
at their defaults, so nothing changes until you switch it on.

### New

- **Jump to a letter** in the Library (GitHub issue #11, suggested by
  jnacar85). In Artists, Albums, Genres, the other name lists and All Songs,
  press **Left** (hold Left in Page mode) to open a grid of `#`, A–Z and `…`.
  Pick one and press A to jump to the first entry that starts with it:
  - `#` is the top of the list (digits and symbols sort first);
  - `…` is the first name that does not start with an English letter, digit
    or symbol (Chinese, Japanese, Cyrillic, ...: those sort after Z).
- **Page up / down** (Settings → System → Left/Right → **Page**). In Files and
  the Library lists, Left goes up one screen and Right down one screen; hold
  to keep going. A still opens. The default, **Open**, keeps Right = open.
- **Clock** (Settings → System → Date & time): set the year, month, day, hour
  and minute with Left/Right. The time shows at the left of the top bar
  (switch it off on the same screen). A PC can set it by writing the Unix
  time into `/.rechord/clock.txt`; it is read at start and when USB storage
  ends, then used once.
- **Scrobble log** (Settings → System → Date & time → Scrobble log, off by
  default). Each track that played is added to `/.scrobbler.log` in the
  Audioscrobbler 1.1 format Rockbox writes, so scrobbler tools for Rockbox
  can submit it to Last.fm or ListenBrainz. `L` = at least half the track or
  4 minutes played, `S` = skipped.

### Fixed

- **Right in a list no longer skips the track it opened.** Opening a track
  with D-pad Right brought up Now Playing, which then took the end of the
  same press as "next track".
- **Files the player adds to on exFAT cards now show their real size** on a
  PC. Before, a file grown by the player reported its whole preallocated
  cluster (128 KB on many cards), with the end read as NUL bytes.

### Under the hood

- Memory freed for these features: the eMMC driver (unused: the AP30's
  internal storage is an SD NAND) is left out of the AP30 build, the log
  writer borrows the shared work buffer, and folder creation on exFAT uses
  the sector cache instead of its own 2 KB zero block. The SD-card code area
  (`aerogel.apx`) starts 4 KB lower and grew to 35 KB.

### Limitations

- **The clock is lost on a real power-off.** The AP30 has no
  battery-backed clock. Switching off on battery stores the time, and the
  next start carries on from it, so the clock is behind by however long the
  player was off until you set it again or sync it from a PC. With the cable
  in, "off" keeps the clock running.
- **The scrobble log needs the clock.** Without it the start time is written
  as `0`. Times are local (`#TZ/UNKNOWN`), like Rockbox. Tracks without
  artist and title tags are left out.
- **Files is not sorted.** It lists entries in the order they are stored on
  the card. Sorting needs the whole folder in memory while you browse, and
  there is no RAM for it. The Library views are sorted.
- **The letter jump works on names, not on song lists inside an album or
  artist** (those are in track order). Names that start with other
  characters are grouped under `…`, not by letter.
- **Little room is left for new features.** See "Status" in the README.

## v1.4.0, 2026-12-17

Update with the installer: **1. Install or update Aerogel**, then let it
finish **Set up the SD card** (it copies the new `aerogel.apx`; the old one
is refused by this firmware). No index rebuild is needed.

### New

- **Volume knob settings** (Settings → Playback → Volume knob), replacing
  Interface → Controls (GitHub issue #2, suggested by Plandercozeron):
  - **Volume shown**: dB or %. 100% = 0 dB, 1% = -90 dB, 0% = -∞, the same
    scale as the volume bars.
  - **Volume step**: 1, 5 or 10 per wheel click or Up/Down press, in the
    unit shown. The level lands on a multiple of the step: with 5, 73% goes
    up to 75% then 80%, or down to 70% then 65%. On the way down, -90 dB
    comes before -∞.
  - The VOL keys and Hold VOL rows are gone: they had no effect on the
    AP30.
- **Top bar icons.** The volume shows as a speaker with one to three waves
  (a cross when muted), a Bluetooth mark appears while Bluetooth is on, and
  the battery shows as an icon that fills with the charge, next to the
  charging bolt. **Settings → System → Battery** shows the icon, the
  percentage or both.
- **Hidden files** (Settings → System → Hidden files, on by default). Files
  shows no more `.Trashes`, `.Spotlight-V100`, `._` files, `System Volume
  Information` or `$RECYCLE.BIN`: names starting with a dot and anything
  marked hidden are left out. Choose **Show** to list them.
- **Gain in USB DAC mode.** In USB DAC mode, **B** switches the headphone
  gain between Low and High (the same setting as Settings → Playback →
  Gain). The output mutes briefly while it changes. The "Idle (D-pad)" test
  row is gone.

### Changed

- **Screen on returns to where you were.** Turning the screen back on no
  longer jumps to Now Playing. While the screen is off, Now Playing still
  takes the keys so play/pause and skip work in a pocket. Select still opens
  Now Playing from any screen.
- Settings → Playback now starts Volume, Gain, Volume knob, Equalizer,
  Bluetooth level.
- The volume no longer goes above 0 dB (the wheel could reach +20 dB, which
  played as loud as 0 dB).

### Fixed

Contributed by ensui-dev and tested on a device:

- **Installer:** stock module 1 is switched off in the module table. The
  boot loader copied it over part of Aerogel's code at every boot (on
  v1.8.3, over the theme settings code). Installs made by older installers
  are still recognised, and Restore is unchanged.
- **Panel and audio pins:** GPIO2.14 and GPIO2.15 are released from JTAG at
  boot, as the stock firmware does, so the panel reset pulse and the audio
  pin writes reach the pins without waiting for Bluetooth. The DAC is now
  powered down (GPIO2.2) when the output turns off, and the charger's
  "full" input (GPIO2.3) is never driven.
- Docs: loader USB mode, internal storage vs SD card, DAC filter names.

### Known issues

- With 1% volume steps a few percentages are skipped (the volume has 92
  levels of 1 dB).
- PNG covers are stretched to a square, where JPEG covers are cropped to
  the centre.
- Covers inside M4A, Ogg, Opus and WAV files are not read; use a
  `cover.jpg` in the album folder.
- With roughly 4,900 or more tracks, the index update after USB reads every
  file again instead of only the new ones.
- Pairing a new Bluetooth device works most reliably if you turn Bluetooth
  off, put the device in pairing mode, wait about 10 s, turn Bluetooth on and
  search.

## v1.3.0, 2026-12-17

Update with the installer: **1. Install or update Aerogel**, then let it
finish **Set up the SD card** (it copies the new `codecs/png.bin`). After
updating, run **Settings → System → Rebuild index** once while nothing plays
so every PNG cover is prepared.

### New

- **PNG album covers.** Covers stored as PNG (embedded in FLAC, MP3, DSF or
  DFF, or a `cover.png` / `folder.png` in the album folder) now show. The
  player has no memory to spare for a PNG decoder, so the decode core decodes
  each PNG cover once, while playback is paused or stopped or while the
  library is indexed, and keeps the result in `.rechord/ARTCACHE` (about
  3 MB, created by the player). After that the cover shows straight away,
  like a JPEG.
  - The first time a track with a new PNG cover plays, its cover appears
    when you pause. Pressing play then continues from the same spot.
  - Rebuild index (or the automatic update after USB) prepares PNG covers
    ahead of time when nothing is playing.
  - Large covers take a few seconds, once per album.
- **Covers in older MP3 tags.** Pictures in ID3v2.2 tags (PIC frames) are
  now found, JPEG or PNG.

### Known issues

- PNG covers are stretched to a square, where JPEG covers are cropped to
  the centre. This only shows on covers that are far from square.
- Covers inside M4A, Ogg, Opus and WAV files are not read; use a
  `cover.jpg` in the album folder.
- With roughly 4,900 or more tracks, the index update after USB reads every
  file again instead of only the new ones.
- Pairing a new Bluetooth device works most reliably if you turn Bluetooth
  off, put the device in pairing mode, wait about 10 s, turn Bluetooth on and
  search.

## v1.2.2, 2026-12-16

Stable release: everything in the v1.2.1 test below, plus the index fix.
Update with the installer: **1. Install or update Aerogel**, then let it
finish **Set up the SD card**. After updating, run **Settings → System →
Rebuild index** once so older MP3s get their tags.

### Fixed

- **"Failed, previous index kept" after copying files over USB.** With
  roughly 4,900 or more tracks, the automatic index update that runs after
  you eject the player wrote its data into the wrong place in memory, then
  failed (a manual Rebuild index was never affected). This also explains
  index crashes and hangs on large libraries. The update now finishes.
- Index failures now leave more detail in `.rechord/LOG` (lines starting with
  `idx:`), so a report shows where it stopped.
- The log notes the first line it lost when it overflows.

### Known issues

- With roughly 4,900 or more tracks, the index update after USB reads every
  file again (about 3.5 minutes for 6,000 tracks) instead of only the new
  ones.
- Album art is JPEG only: embedded PNG covers do not show. Use a JPEG cover
  or a `cover.jpg` in the album folder.
- Pairing a new Bluetooth device works most reliably if you turn Bluetooth
  off, put the device in pairing mode, wait about 10 s, turn Bluetooth on and
  search.

## v1.2.1 (test release), 2026-12-16

A test release: please report anything that is off. Update the same way as
v1.2.0 (**1. Install or update Aerogel**, then **Set up the SD card**). After
updating, run **Settings → System → Rebuild index** once so older MP3s get
their tags.

### Fixed

- **Older MP3s no longer show "Undefined" album and artist.** Files tagged
  with ID3v2.2 (common in older rips) are now read. Run Rebuild index once.
- **Hebrew text shows** in file, folder and tag names, right to left, instead
  of `?`. The letters come with the updated `FONT12.BIN` from **Set up the SD
  card**.
- **Bluetooth: the volume wheel works in Louder.** Louder used to send a
  fixed full level; now both levels follow the wheel, Louder higher at every
  position.
- **Adding to a playlist copied from a PC** no longer fails when the file has
  to grow (exFAT cards).
- When an index update fails, the screen shows an error code and the log
  (`.rechord/LOG`) records it, so reports can say what went wrong.

### Known issues

- Album art is JPEG only: embedded PNG covers do not show. Use a JPEG cover
  or a `cover.jpg` in the album folder.
- Pairing a new Bluetooth device works most reliably if you turn Bluetooth
  off, put the device in pairing mode, wait about 10 s, turn Bluetooth on and
  search.

## v1.2.0, 2026-12-16

Update with the installer: **1. Install or update Aerogel**, then let it
finish **Set up the SD card**. The firmware and `aerogel.apx` must come from
the same release, or the player shows "Needs the SD card files".

### New

- **Bluetooth audio** (Settings → Bluetooth). Send music to headphones,
  speakers and car stereos (SBC):
  - Search, pair, and keep up to 16 saved devices. Hold A on one to forget it.
  - Saved devices reconnect by themselves, each tried in turn. A car that
    connects on its own is saved too.
  - After 5 minutes with nothing connected the module switches off to save
    power. Pressing play switches it back on, so the car reconnects when you
    press play.
  - **Bluetooth level** (Settings → Playback): Standard follows the volume
    wheel, Louder sends full line level for quiet car stereos and speakers.
  - Headphone and car buttons control playback.
- **Bookmarks** for audiobooks and long recordings:
  - While a track plays: Start → **Add bookmark** saves the track and time.
  - Each book gets its own file in `Bookmarks` on the SD card, named after
    the track's folder.
  - **Library → Bookmarks** lists the books. Opening a bookmark plays from
    the saved time and carries on into the next chapter.
  - Remove bookmarks, rename or delete books from Quick settings.
  - **Settings → Playback → Bookmarks** turns the feature off.
- **Artists open their albums first** (Artists and Album Artists), with
  **All songs** at the top of the list.
- **Charging icon** in the status bar while USB power is in.

### Fixed

- **Updating the index after USB storage is much faster.** Each folder was
  re-read from the start for every file in it, so a folder with hundreds or
  thousands of files (a Game Boy ROM collection, say) took minutes and
  looked stuck.
- The index screen no longer leaves old text behind ("32 files..." over
  "scanning...", stacked file names).
- On the keyboard, **B now cancels** without saving (naming or renaming a
  playlist or book). Use **Del** on the bottom row to delete a letter.
- A quick press of another key while one is held (Down, then A) is no longer
  dropped.
- In the small font, `#`, `+` and `-` no longer touch the next character.

## v1.1.0, 2026-12-15

- **Supports AP30 stock firmware v1.8.3.** The installer now accepts
  `HIFIYF23.IMG` (v1.8.3) as well as `HIFIYF18.IMG` (v1.7.8). It reads the
  player, picks the file that matches it, and installs over that version.
  Players updated to v1.8.3 no longer need to go back to v1.7.8 first.
- **Restore stock firmware** puts back the version Aerogel was installed
  over (v1.7.8 or v1.8.3). The full rewrite asks which version when it finds
  both files.
- The firmware and SD card files are the same as v1.0.0. A player already
  on Aerogel v1.0.0 has nothing new to install.

## v1.0.0 (stable), 2026-12-15

First stable release. Update with the installer: **1. Install or update
Aerogel**, then let it finish **Set up the SD card**. The firmware and the
SD card files must come from the same release.

### New

- **More formats:** ALAC, AAC-LC, Ogg Vorbis and Opus. Their decoders are
  loaded from the SD card (`/.rechord/codecs/`).
- **Smooth MP3:** a fixed-point MP3 decoder (libmad) is loaded from the SD
  card. The built-in decoder stuttered on 44.1 kHz files.
- **Game Boy games** (Home → Games, Peanut-GB emulator):
  - Put `.gb` ROMs in `Games` on the card.
  - Battery saves are kept on the SD card.
  - Each game has 5 checkpoints, which you can load and delete.
  - The Power key opens a pause menu: Resume, Save checkpoint, Load
    checkpoint, Save and quit, Quit without saving, Restart game. Quitting
    without saving and restarting ask you to confirm.
  - Plugging in USB during a game saves a checkpoint and opens the USB
    screen.
- **Playlists** (Library → Playlists):
  - Create, name and rename playlists with an on-screen keyboard.
  - Add, remove and reorder tracks, and delete playlists.
  - Import M3U / M3U8 playlists from a PC. Relative and absolute paths,
    drive letters and `file://` URLs all work.
  - `.m3u` files also play from Files.
- **Favourites now save.** Hold A in Now Playing, where the status line
  shows "Favourite", or use Quick settings. They are listed in
  Library → Favourites.
- **Quick settings** on the Start key: Favourite, Add to playlist, the
  playlist edits, Shuffle, Repeat and Queue, for the track you are on.
- **Next / previous** now work for tracks opened from Files.
- **Features loaded from the SD card:** Library, playlists, Quick settings
  and games load from `/.rechord/aerogel.apx`. This keeps room free in the
  player's memory.
- **Installer:** the SD card step is now required. It creates the `Music`,
  `Playlists` and `Games` folders, and copies the decoders and
  `aerogel.apx`.

### Changed

- On Home, Games replaces More. Library tools moved to
  Settings → System (Update index, Rebuild index). The index also updates
  by itself after USB storage.
- In Now Playing, A plays or pauses when you let go, so holding A for a
  favourite no longer pauses the track.
- The battery gauge now reaches 100%, with a new charge curve and averaged
  readings.
- Games: text on the game screens is centred correctly, and `.sav` files
  are hidden in the Games list.

### Fixed

- Game buttons (A, B, Select, Start) sometimes needed two presses.
- Leaving a game powered the player off. It now returns to Home.
- Loading the newest checkpoint from a game's start menu started a new game.
- Add to playlist did nothing when many screens were open.
- With the mono theme, pop-up messages and the keyboard cursor were
  invisible.

## v0.1.0 (experimental), 2026-12-15

First public build: AP30 firmware target, Windows installer and docs.
