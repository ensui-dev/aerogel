# Installing Aerogel

This takes about 10 minutes the first time and 2 minutes after that.

> [!IMPORTANT]
> Charge the player to at least 50% first. Keep the USB cable plugged in
> from start to finish, and plug it straight into the PC rather than through
> a hub.

## What you need

| | |
|---|---|
| PC | Windows 10 or 11, 64-bit, or a Mac (see [macOS](#macos)). For Linux, see [Building → manual install](Building.md#manual-install-linux--macos--advanced) |
| Cable | A USB-C **data** cable. Charge-only cables do not work |
| Player | A Hidizs AP30 running stock firmware **v1.7.8** or **v1.8.3**, or any Aerogel build |
| Stock file | The official Hidizs update file for that version: `HIFIYF18.IMG` (v1.7.8) or `HIFIYF23.IMG` (v1.8.3) |
| SD card | microSD formatted FAT32 or exFAT, see [SD card](SD-Card.md) |
| Driver | Windows: WinUSB for the recovery device, installed once with [Zadig](https://zadig.akeo.ie). Mac: none |

### Why the installer needs the stock file

Aerogel replaces the main program of the stock firmware but keeps the
container around it (header, boot data, resources). That container is Hidizs
code, which this project cannot redistribute. So the release ships only the
Aerogel part (`aerogel_ap30.bin`), and the installer combines it with your
own copy of the stock file on your PC. The installer checks the file's
SHA-256 and accepts only these two versions:

```text
c7601873cb3be8d1320225c69669e504576f7bcb1126595a9040492338e79840  HIFIYF18.IMG  (v1.7.8)
79d186f5f2fe60e46a3ff3a54f91221675fdfe2802654f7fab8d046f12aaba55  HIFIYF23.IMG  (v1.8.3)
```

Use the file for the version your player runs now. If you have both, put
both in the folder: the installer reads the player and picks the matching
one. If your player runs another stock version, update it to v1.8.3 with the
official Hidizs method first. Going back to stock later restores the same
version you installed over.

## Step 1: Download

1. Download `aerogel-ap30-<version>.zip` from the
   [Releases page](https://github.com/mime-r/aerogel/releases) and **extract all of it** (right-click →
   *Extract All…*). Do not run the installer from inside the zip.
2. Put `HIFIYF18.IMG` (v1.7.8) or `HIFIYF23.IMG` (v1.8.3) into the extracted folder. The installer also looks in
   *Downloads* and on the *Desktop*, and opens a file picker if it still
   can't find the file.

The extracted folder contains:

```text
aerogel-ap30-<version>/
  Install-Aerogel.cmd        double-click this
  Install-Aerogel.ps1        the installer itself (plain text, read it if you like)
  aerogel_ap30.bin           Aerogel
  aerogel_ap30.bin.sha256
  rkdeveloptool/             USB recovery tool (GPL-2.0) + DLLs
  sd/.rechord/               files for the SD card (CJK font + license)
  README.txt  LICENSE.txt
```

## Step 2: Start the installer

Double-click **`Install-Aerogel.cmd`**. If Windows SmartScreen warns
"Windows protected your PC", click *More info* → *Run anyway*. The
installer is an unsigned script.

Choose **1. Install or update Aerogel**. The installer checks both files,
then waits for the player.

## Step 3: Recovery (loader) mode

The installer tells you this too:

1. Connect the AP30 to the PC and switch it on.
2. Hold **D-pad Right + Power** together. After about 5 seconds the player
   switches off and the screen goes dark. If the player is hung or already
   dark, keep holding: a hardware reset comes after about 8 seconds.
3. Let go of **Power only**. Keep holding **Right** until the PC plays its
   "device connected" sound, then let go.

The screen stays black. That is normal. Windows now sees a USB device with
ID `2207:262D`: the USB (Rockusb) mode of the player's boot loader. The
installer and rkdeveloptool call it "maskrom". If no sound plays (for example, the PC
is muted), the installer still notices the device by itself. The boot loader
sits in a reserved area at the start of the internal flash that firmware
updates and this installer never write, and it checks the keys before it
starts any firmware, so this mode works whatever firmware is installed,
including a broken one.

## Step 4: Driver (first time only)

If the installer says *"Windows has no driver for it yet"*:

1. Download and run **Zadig** from <https://zadig.akeo.ie>.
2. Open **Options → List All Devices**.
3. In the drop-down list, pick the device whose USB ID shows **2207 262D**.
   It is often called *Unknown Device*.
4. Make sure the target driver is **WinUSB**, then click **Install Driver**
   (or **Replace Driver**).
5. Wait for "The driver was installed successfully". The installer notices
   on its own and continues.

## Step 5: Back up and flash

The installer then:

1. Reads the player's whole firmware area (28 MB) and saves it as
   `backups\ap30-fw1-<state>-<date>.bin`. **Keep this file.**
2. Checks what the player holds:
   - **stock v1.7.8 or v1.8.3** (matching the file), or **an Aerogel build**: OK, the installer continues;
   - anything else: it stops and writes nothing.
3. Asks *"Install Aerogel now?"*. Type `y`.
4. Writes 781 sectors (about 400 KB) and reads them back to verify. The
   second firmware slot, the internal music area and the SD card are not
   touched.

## Step 6: Restart

1. Unplug the USB cable.
2. Hold **Power for 10 to 15 seconds**. This forces the player off and out of
   recovery mode.
3. Press **Power**. Aerogel boots.

## Step 7: SD card (required)

The installer runs this straight after flashing and does not finish until the
card is done. Restart the player, plug it in and choose **USB storage** on it
(or put the card in a card reader), press Enter and pick the card. It copies
`/.rechord/aerogel.apx` (Library, playlists, Quick settings and games run from
it), `/.rechord/bbcore.bin` (Core B's program: all playback), `/.rechord/codecs/` (the ALAC, AAC, Vorbis, Opus and MP3 decoders and the
Game Boy player) and `/.rechord/FONT12.BIN` (the CJK font), and creates
`Music`, `Playlists` and `Games` folders.

`aerogel.apx` and `bbcore.bin` must come from the same release as the
firmware. A missing or mismatched `aerogel.apx` makes Library, playlists,
Quick settings and games show "Needs the SD card files"; a missing or
mismatched `bbcore.bin` shows the same message at the first track and
nothing plays. **3. Set up the SD card** fixes both.

Then copy your music over USB storage; the library updates by itself when
you unplug. (After copying with a card reader: **Settings → System → Update
index**.)

Doing it by hand works too: copy the `sd\.rechord` folder from the zip to the
root of the card. See [SD card](SD-Card.md).

## macOS

The Mac installer does the same as the Windows one (same checks, backup,
image and SD card step), as a Terminal script: `Install-Aerogel.command` and
`install-aerogel.py`, in the release zip and in `ap30/installer/`.

1. **One time: build the USB tool.** The installer needs the *patched*
   rkdeveloptool (see [Building → rkdeveloptool](Building.md#rkdeveloptool));
   upstream's, and Homebrew's `rkdeveloptool` formula, can wedge the player.
   With [Homebrew](https://brew.sh) installed, run in Terminal:

   ```sh
   bash build-rkdeveloptool-mac.sh
   ```

   It installs libusb and the build tools with Homebrew, downloads
   rkdeveloptool, applies the patch and puts the program in
   `rkdeveloptool/rkdeveloptool` next to the installer.
2. **Start the installer:** double-click `Install-Aerogel.command` (the first
   time: right-click → Open), or run `python3 install-aerogel.py` in
   Terminal. Choose **1. Install or update Aerogel**.
3. Follow steps 3, 5, 6 and 7 above. A Mac needs no driver (step 4) and plays
   no sound when the player enters recovery mode: keep holding RIGHT until the
   installer says *Player found*.
4. The SD card step lists the external drives; the card must be FAT32
   ("MS-DOS (FAT)" in Disk Utility) or exFAT. The installer copies the files
   without Finder metadata (no `._` files) and keeps Spotlight off the card.

Command line:

```sh
python3 install-aerogel.py install [--stock ~/Downloads/HIFIYF23.IMG] [--bin aerogel_ap30.bin] [--yes]
python3 install-aerogel.py restore          # back to the stock version you installed over
python3 install-aerogel.py check            # what is installed?
python3 install-aerogel.py backup           # backup only
python3 install-aerogel.py sdcard [--sd /Volumes/AP30]
python3 install-aerogel.py image --out out  # build image_sectors.bin, no player needed
```

## Updating Aerogel

Download the new release, then repeat steps 2, 3, 5, 6 and 7 (the installer
leads through 7 by itself). The driver step is not needed again. The
installer recognises any earlier Aerogel build and replaces it. Settings, the
library index, playlists, saves and your music on the card stay as they are.

## Command-line use

```powershell
.\Install-Aerogel.ps1 -Action Install  [-Stock D:\fw\HIFIYF23.IMG] [-Bin .\aerogel_ap30.bin] [-Yes]
.\Install-Aerogel.ps1 -Action Restore            # back to the stock version you installed over
.\Install-Aerogel.ps1 -Action Check              # what is installed?
.\Install-Aerogel.ps1 -Action Backup             # backup only
.\Install-Aerogel.ps1 -Action SdCard -SdDrive E:
.\Install-Aerogel.ps1 -Action Image  -OutDir out # build image_sectors.bin, no player needed
```

Something went wrong? See [Troubleshooting](Troubleshooting.md) and
[Recovery](Recovery.md).
