# Using Aerogel

## Buttons

| Button | In lists | In Now Playing |
|---|---|---|
| D-pad Up / Down | Move | Volume (one step per press, repeats while held) |
| D-pad Right / **A** | Open / select | Right: next track, hold to fast-forward. A: play / pause. Hold A: add to or remove from favourites |
| D-pad Left / **B** | Back | Left: previous track, hold to rewind. B: back |
| **Select** | Jump to Now Playing | |
| **Start** | Quick settings | Quick settings |
| Volume wheel | Volume, everywhere (with an on-screen overlay) | Volume |
| Power | Short press: screen off / on. Hold: switch off | |

**Settings → System → Sort files**: On lists folders first, then files, A–Z;
Off keeps the order stored on the card. Playing from Files follows the list.

**Settings → System → Left/Right** changes D-pad Left / Right in Files and
the Library lists: **Open** (Right opens, like A; Left does nothing) or
**Page** (Left = one page up, Right = one page down; hold to keep going).
A still opens.

**Jump to a letter** in the Library's name lists (Artists, Albums, Genres,
...) and in All Songs: press **Left** (hold Left when Left/Right is set to
Page). A grid of `#`, A–Z and `…` opens; pick one with the D-pad and press
A to jump to the first entry starting with it (`#` = the top of the list,
`…` = the first name that does not start with an English letter, digit or
symbol, e.g. Chinese, Japanese or Cyrillic: those sort after Z), or B to go
back. Song lists inside an album or artist are in track order,
so they have no letter jump.

**Settings → Playback → Volume knob** sets how the volume is shown and how
far one step moves it:

- **Volume shown**: `dB` (0 dB down to -90 dB, then -∞) or `%` (100% = 0 dB,
  1% = -90 dB, 0% = -∞; the same scale as the volume bars).
- **Volume step**: 1, 5 or 10 per wheel click or Up/Down press, in the unit
  shown (dB or %). The level lands on a multiple of the step: with 5, 73%
  goes up to 75% then 80%, or down to 70% then 65% (and -23 dB to -20 /
  -25 dB). On the way down, -90 dB (1%) comes before -∞. The volume has
  92 levels (1 dB each), so with 1% steps a few percentages are skipped.

## Home

| Row | |
|---|---|
| Now Playing | The current track, with art, format (e.g. `24/96`, `DSD64`), position, shuffle and repeat |
| Library | All Songs, Playlists, Bookmarks, Albums, Artists, Genres, Years, Album Artists, Composers, Favourites, Recently / Most played. An artist (or album artist) opens their albums first, with **All songs** at the top |
| Files | Browse the SD card folders. Opening a track queues its folder. Names starting with `.` (`.Trashes`, `.Spotlight-V100`, `._` files, `.rechord`) and hidden items (`System Volume Information`, `$RECYCLE.BIN`) are left out; **Settings → System → Hidden files → Show** lists them |
| Settings | Bluetooth, playback (resume, bookmarks, shuffle, repeat, DAC options), interface, system |
| Games | Game Boy games from the `Games` folder on the SD card (see below) |

The top bar shows the time once the clock is set (see below), a Bluetooth
mark while Bluetooth is on, the volume as a
speaker with one to three waves (a cross when muted), and the battery: a
charging bolt on USB power, a battery icon that fills with the charge, and
the percentage. **Settings → System → Battery** shows the icon, the
percentage or both.

## Date & time and the scrobble log

**Settings → System → Date & time** sets the clock: Up / Down picks a row,
Left / Right (or A) changes it. The clock starts the moment you change a
field (seconds at 0). The same screen turns the top bar clock on or off and
switches the scrobble log on.

The AP30 has a clock chip with its own crystal (an AT85163S, the same chip
the stock firmware uses). Aerogel reads it at start and when USB storage
ends, and setting the clock (here or from a PC) also sets the chip, so the
time should survive a power-off. If the chip has lost the time (it reports that
itself), or no time was ever set, the next start carries on from the time
stored when the player was switched off, until you set it again or sync it.

**Sync from a PC:** write the current Unix time (seconds, local time) as
plain text into `/.rechord/clock.txt` on the card, for example `1798000000`.
Aerogel reads it at start and when USB storage ends, then marks it
`… saved` so it is used once.

**Scrobble log:** with it on, every track that played is added to
`/.scrobbler.log` on the card in the Audioscrobbler 1.1 format Rockbox
writes (`#TZ/UNKNOWN`; tab-separated artist, album, title, track number,
length, `L` or `S`, start time). `L` means at least half the track or
4 minutes played, `S` means skipped. Tracks without artist and title tags
are left out. A scrobbler tool for Rockbox logs can submit the file and
then delete or empty it. Set the clock first: tracks are only logged while
the time is known (read from the clock chip, set, or synced), so a missing or
stale time is never written into the log.

## Quick settings (Start)

Start opens a short menu for whatever is on screen. "The track" is the one
selected in Files or a Library song list, otherwise the one playing (its name
is the last row).

| Item | |
|---|---|
| Favourite | on / off for the track (also: hold A in a song list or Now Playing) |
| Add to playlist | pick a playlist, or **+ New playlist** |
| Remove from playlist, Move up, Move down | when a playlist's track list is open |
| Rename playlist | when a playlist, or its track list, is selected |
| Delete playlist | when **Library → Playlists** is open |
| Add bookmark | while a track plays, if bookmarks are on (see below) |
| Remove bookmark, Rename book, Delete book | in **Library → Bookmarks** |
| Shuffle, Repeat | |
| Queue | the tracks queued now; A jumps to one |

## Playlists

**Library → Playlists** lists the `.m3u` / `.m3u8` files in the `Playlists`
folder of the card; A opens one, and A on a track plays the playlist from
there. **+ New playlist** opens a keyboard to name the playlist (it suggests
`Playlist 1`, `Playlist 2`, …) and saves it as `<name>.m3u8`.

On the keyboard the D-pad moves, A types the key, and B cancels without
saving. The bottom row has **aA** (letter case),
**Space**, **Del** and **Done**. **Rename playlist** (Quick settings) changes
the name shown on the player; it is stored as a `#PLAYLIST:` line inside the
file, so the file name on the card stays the same.

- Import: copy M3U / M3U8 playlists from a computer into `Playlists`.
  Paths may be relative to the playlist (`../Music/Album/01.flac`) or
  absolute (`E:\Music\...`, `/Music/...`); the drive letter is ignored.
  A playlist opened in **Files** plays too.
- Tracks the player adds are written relative to the playlist, so the files
  also work in computer players.
- Up to 1024 tracks play from one playlist.
- **Delete playlist** empties the file and hides it; delete the empty file
  on a computer if you want it gone.

## Bookmarks

Bookmarks save a place in a long recording (an audiobook, a lecture) so you
can come back to it.

- While a track plays, press **Start** and pick **Add bookmark**. The player
  saves the track and the time ("Bookmarked at 12:34").
- Each book gets its own file in `Bookmarks` on the SD card, named after the
  track's folder (`Bookmarks/<folder>.m3u8`). A track in the card's top
  folder makes a book with its own name.
- **Library → Bookmarks** lists the books; open one to see its bookmarks and
  their times. A plays from that point and carries on into the next chapter
  (the rest of the folder).
- Quick settings there: **Remove bookmark**, **Rename book**, **Delete book**.
- The files are ordinary M3U8 playlists with a
  `#EXTVLCOPT:start-time=<seconds>` line before each track, so VLC opens
  them at the same places.
- **Settings → Playback → Bookmarks** turns the feature off. That hides
  Library → Bookmarks and Add bookmark; the files stay on the card.

## Bluetooth

Aerogel sends audio to Bluetooth headphones, speakers and car stereos (SBC).

- **Settings → Bluetooth**: turn it on, then **Search for devices**. Pick a
  device to pair; some ask you to accept the pairing on the device. Paired
  devices are saved (up to 16) and listed as Saved / Nearby / Connected.
- Hold A on a saved device to forget it.
- While Bluetooth is on, the player reconnects to saved devices by itself,
  trying each in turn. A car that connects on its own is saved too.
- After 5 minutes with nothing connected the Bluetooth module switches off
  to save power. Pressing play switches it back on, so getting into the car
  and pressing play reconnects.
- **Settings → Playback → Bluetooth level**: both follow the volume wheel.
  **Louder** sends a higher level at every wheel position, for car stereos
  and speakers that are too quiet. Start low and turn up.
- Play / pause and next / previous on the headphones or car control the
  player.
- Wired output is muted while Bluetooth audio plays.

## Games (Game Boy)

Put Game Boy ROMs (`.gb`, also black-and-white compatible `.gbc`) in a folder
named `Games` at the top of the SD card, then **Home → Games** and pick one.
The decoder file `.rechord/codecs/gb.bin` must be on the card too.

| AP30 button | Game Boy |
|---|---|
| D-pad | D-pad |
| A / B | A / B |
| Start / Select | Start / Select |
| Power | Pause menu |

- **Pause menu:** Resume, Save checkpoint, Load checkpoint, Save and quit,
  Quit without saving, Restart game (asks first; restarting or quitting
  without saving loses only the progress since your last save).
- **Checkpoints:** up to 5 per game, each the whole game at that moment.
  A new one replaces the oldest. When you open a game that has some, you
  can **Continue** the newest, pick one from **Checkpoints** (A loads,
  Select deletes), or **Start game** from the title screen.
- Plugging in a USB cable mid-game saves a checkpoint, leaves the game and
  shows the USB prompt.
- The game's own save (for example SAVE in Pokémon's menu) is kept too,
  2 s after the game writes it and again when you quit.
- Saves live in `.rechord/` on the card (`gb-<number>.sav` for the game's
  own save, `.cp1`-`.cp5` for checkpoints), so the `Games` folder lists only
  games.
- Music stops while a game runs; the game plays its own sound, and the
  volume wheel sets its level.
- Only one button is read at a time (the buttons share one ADC line), so
  "hold Right and press A" sees only Right.
- Game Boy Color games (`.gbc`) run in colour.

## USB

When you connect a running player to a computer, it asks what to do. On a
charger it doesn't ask; it just charges. (If the computer was asleep or took
longer than 3 seconds to answer, unplug the cable and plug it in again.)

- **USB DAC**: the AP30 becomes a USB sound card (UAC2, up to 24-bit/192 kHz).
  Windows 10/11, macOS and Linux need no driver. On the PC, pick the output
  called **"Aerogel USB DAC"**. The wheel still controls volume. **B**
  switches the headphone gain between Low and High (the same setting as
  Settings → Gain; the output mutes briefly while it changes). Unplug or
  hold Power to leave.
- **USB storage**: the SD card shows up as a drive on the PC. Eject it in
  the OS before you unplug.
- **Charge only**: charges, nothing else.

USB DAC starts muted and fades in, and it mutes itself after about 0.3 s of
silence, so starting and stopping streams doesn't click.

## Library maintenance

- The library updates by itself after a USB storage session in which the PC
  wrote to the card. It reads only new and changed files; Power stops it.
- **Settings → System → Update index**: the same, by hand (for example after
  copying music with a card reader).
- **Settings → System → Rebuild index**: re-reads every file. Use it after
  updating Aerogel to a version with new formats, or if the library looks
  wrong.

## Resetting

Delete the `/.rechord` folder on the SD card to reset all settings and the
index. See [SD card](SD-Card.md#fallbacks).

## Log

Aerogel writes a short diagnostic log to `/.rechord/LOG` on the SD card.
If you report a bug, attaching it helps a lot. Get it through USB storage.
