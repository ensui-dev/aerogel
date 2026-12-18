# Recovery and going back to stock

## Why the AP30 is hard to brick

The AP30's **boot loader** has a recovery mode: a USB mode (Rockusb,
`2207:262D`) that the installer and rkdeveloptool call "maskrom". It is
not the chip's mask ROM. The loader is stored in a reserved area (IDB) at
the start of the internal flash, before the firmware slots. Firmware
updates, stock or Aerogel, never write that area, and the installer cannot
reach it (its sector numbers start after it). The loader reads the keys
before it starts any firmware, so even when the firmware area is empty or
corrupt, the key combination brings up recovery mode and the installer can
rewrite the firmware. Details:
[the AP30 boot loader](https://ap30.ensui.dev/firmware/boot_loader).

(The chip's real mask-ROM mode is a different USB mode that needs a loader
download, `db`, before it can reach the flash. The installer never uses it.)

Aerogel also only ever changes **firmware slot 1** (sectors 1 to 0x30D,
about 400 KB). The stock firmware's second slot stays untouched.

## Back to stock (normal case)

1. Run `Install-Aerogel.cmd`.
2. Choose **2. Restore stock firmware**. It puts back the stock version
   Aerogel was installed over (v1.7.8 or v1.8.3), so that version's file
   (`HIFIYF18.IMG` or `HIFIYF23.IMG`) must be in the folder.
3. Put the player into recovery mode: USB plugged in and the player on, hold
   D-pad Right + Power. When it switches off (about 5 s; on a hung player
   keep holding, the hardware reset comes at about 8 s), release Power
   only, and keep holding Right until the PC plays its "device connected" sound.
4. Confirm. The installer backs up the current state, writes the stock
   sectors from your stock file and verifies them.
5. Unplug, hold Power 10 to 15 s, then press Power. The stock Hidizs firmware boots.

Your SD card is not changed. Aerogel's `/.rechord` folder stays on it and
can be deleted.

## Full rewrite (when option 2 refuses)

If the player holds something the installer does not recognise, for example
after an interrupted third-party flash, use **6. Restore stock firmware
(full rewrite)**. It writes the complete firmware slot 1 (57344
sectors, 28 MB) of the stock file you pick (v1.7.8 or v1.8.3), after you
type `YES`. A backup of the current contents is
saved first.

Before it writes, it checks that the player is an AP30: firmware slot 1 must
start with the header of an official AP30 firmware (HIFIYF26, HIFIYF05,
v1.7.8 or v1.8.3, with or without Aerogel installed over it; an interrupted
install or full rewrite keeps that header). Other players answer with the
same USB ID in recovery mode, for example the Snowsky Echo Mini, and this
check keeps the installer from writing AP30 firmware to them. If your AP30
runs a stock version the installer does not know yet, run the full rewrite
from the command line with `-Force` (Windows: `-Action RestoreFull -Force`)
or `--force` (Mac: `restore-full --force`).

## Restoring a backup

Every install, restore and backup saves the player's firmware slot as
`backups\ap30-fw1-<state>-<date>.bin` next to the installer. To write one
back exactly:

```powershell
.\Install-Aerogel.ps1 -Action RestoreBackup -BackupFile .\backups\ap30-fw1-stock-20261215-120000.bin
```

On a Mac: `python3 install-aerogel.py restore-backup --backup backups/ap30-fw1-stock-20261215-120000.bin`.
The same AP30 check applies to the player, and the backup must start with an
AP30 firmware header too (`-Force` / `--force` overrides both).

## Getting out of recovery mode

Recovery mode has no screen output. To leave it:

1. Unplug USB.
2. Hold **Power for 10 to 15 s**. A hardware reset fires about 8 s into the
   hold and ends recovery mode.
3. Press **Power**.

## The player looks dead

- **Black screen, no response:** hold Power for 15 s, then press Power. If
  it is on USB, the PC may show it as a Rockchip device (2207:262D). In that
  case it is in recovery mode, so run the installer.
- **The battery is empty:** charge for 30 minutes before trying again.
  Recovery mode over USB works on a low battery, but booting needs some charge.
- **Aerogel boots but crashes at once:** enter recovery mode and install again
  (option 1), or restore stock (option 2). A crash screen or the
  `/.rechord/LOG` file on the SD card helps with a bug report.
- **Nothing on USB in any mode:** try another cable and port, then redo the
  key combination slowly. Release only Power when the screen goes off, and
  keep holding Right until the PC's "device connected" sound.

## What the installer never does

- erase the flash (`ef`), download a boot loader (`db` / `ul`) or change
  the partition layout;
- write the boot loader's area (the LBA commands it uses cannot reach it);
- write outside firmware slot 1;
- write without reading the whole slot back first and saving a backup;
- write over firmware it does not recognise, unless you ask for the full
  rewrite and type `YES`;
- do the full rewrite on a player that does not hold an AP30 firmware
  header, unless you add `-Force` / `--force`;
- let Ctrl+C stop a write half-way (it waits until the write is read back).
