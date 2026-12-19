Aerogel for the Hidizs AP30
===========================

Free, open-source replacement firmware (GPL-3.0), based on ReChord.
Project page and full documentation: https://github.com/mime-r/aerogel

EXPERIMENTAL. Use at your own risk. Not made or supported by Hidizs.


QUICK START (Windows 10/11)
---------------------------
1. Get the official AP30 firmware file for the version your player runs:
   v1.7.8 "HIFIYF18.IMG" or v1.8.3 "HIFIYF23.IMG", from Hidizs.
   Put it in this folder (or in Downloads).
2. Double-click Install-Aerogel.cmd and choose
      1. Install or update Aerogel
3. Follow the on-screen steps:
   - recovery mode: USB plugged in, player ON, hold D-pad RIGHT + POWER;
     when it switches off (a few seconds; on a hung player keep holding,
     the hardware reset comes at about 8 s) release POWER only, and keep
     holding RIGHT until the PC plays its "device connected" sound;
   - first time only: install the WinUSB driver with Zadig
     (https://zadig.akeo.ie, Options > List All Devices, device 2207 262D).
4. When it says "Written and verified": unplug, hold POWER 10-15 s,
   then press POWER.
5. The installer then sets up the SD card (required, part of Aerogel):
   plug the player in, choose "USB storage" on it (or use a card reader),
   press Enter and pick the card.
6. Copy your music to the card (Music\), playlists to Playlists\ and
   Game Boy games to Games\. Eject: the library updates by itself.


QUICK START (macOS)
-------------------
1. Get the stock firmware file as in step 1 above.
2. One time: build the USB tool. With Homebrew (https://brew.sh) installed,
   open Terminal in this folder and run
      bash build-rkdeveloptool-mac.sh
3. Double-click Install-Aerogel.command and choose 1. Install or update
   Aerogel. If macOS refuses to open it the first time: on macOS 15 and
   later, System Settings > Privacy & Security > Open Anyway; on older
   macOS, right-click > Open. No driver is needed; keep holding RIGHT
   until the installer says "Player found".
4. The SD card step works as on Windows (the card shows up in Finder).


SD CARD
-------
microSD formatted FAT32 or exFAT (NTFS is not supported), one partition,
at least 8 MB free for Aerogel's /.rechord folder.
The installer copies sd\.rechord\ to the card: aerogel.apx (Library,
playlists, quick settings, games), the decoders and the CJK font. They must
come from the same release as the firmware, so every update copies them
again.


GOING BACK TO STOCK
-------------------
Run the installer and choose
   2. Restore stock firmware
(it puts back the stock version Aerogel was installed over, v1.7.8 or v1.8.3)
Every run saves a backup of the player's firmware in the "backups" folder.
Keep those files.


SUPPORTED FORMATS
-----------------
MP3, FLAC (up to 24/192), WAV, AIFF, ALAC, AAC, Ogg Vorbis, Opus,
DSD (DSF/DFF: DSD64/128/256, played as PCM). Maximum sample rate 192 kHz.
Playlists: M3U / M3U8. Game Boy games: .gb.


FILES
-----
Install-Aerogel.cmd / .ps1   the installer (Windows)
Install-Aerogel.command,
install-aerogel.py           the installer (macOS)
build-rkdeveloptool-mac.sh,
patch-rkdeveloptool-echo-mini.sh  builds the USB tool on a Mac (one time)
aerogel_ap30.bin             Aerogel (GPL-3.0; source at the project page)
rkdeveloptool\               USB recovery tool (GPL-2.0), see its README.txt
sd\.rechord\                 files for the SD card (font: SIL OFL 1.1)
LICENSE.txt                  GNU GPL v3
