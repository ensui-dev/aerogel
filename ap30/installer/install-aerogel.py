#!/usr/bin/env python3
"""
Aerogel installer for the Hidizs AP30 (macOS; also runs on Linux).

The macOS counterpart of Install-Aerogel.ps1: the same actions, the same image
and the same safety rules, in plain Python 3 (standard library only, the
python3 that comes with the Xcode command line tools is enough).

Installs, updates or removes Aerogel on a Hidizs AP30 over USB, using the
player's Rockchip recovery ("maskrom") mode and the patched rkdeveloptool
(rkdeveloptool/rkdeveloptool next to this script; build-rkdeveloptool-mac.sh
builds it).

Aerogel is distributed WITHOUT any Hidizs code. The installer builds the flash
image on your computer from YOUR copy of the official firmware file
HIFIYF18.IMG (AP30 firmware v1.7.8) or HIFIYF23.IMG (v1.8.3) plus
aerogel_ap30.bin. Use the file for the version the player runs.

Safety rules this script follows:
  * It only talks to a player in maskrom mode (USB ID 2207:262D).
  * Before any write it reads the whole firmware area back and saves it in
    ./backups/ (about 28 MB).
  * It only writes when the player holds stock v1.7.8 / v1.8.3 (matching the
    file given), an earlier Aerogel, or one of these with sectors 1..0x30D
    left half-written by an interrupted run. Anything else is refused.
  * The full rewrites (restore-full, restore-backup) only write to a player
    whose firmware slot 1 starts with a known AP30 firmware header, and only
    a backup that starts with one (--force overrides this).
  * Ctrl+C is held back while a write and its read-back run.
  * It writes 781 sectors of firmware slot 1 (LBA 1..0x30D) and reads them
    back to confirm. The second firmware slot, the music area and the SD card
    are never touched.
  * It never erases, never uploads a loader and never reformats anything.

Usage:
  ./install-aerogel.py                      menu
  ./install-aerogel.py install
  ./install-aerogel.py restore              back to stock firmware
  ./install-aerogel.py sdcard [--sd /Volumes/AP30]
  ./install-aerogel.py image --out out      build only, no player
  ./install-aerogel.py --help
"""
import argparse
import contextlib
import datetime
import glob
import hashlib
import os
import plistlib
import shutil
import signal
import struct
import subprocess
import sys
import time

# ---- constants (keep in step with Install-Aerogel.ps1) ----------------------
# Stock AP30 firmware files Aerogel can be installed over. Both share the
# layout below (module 0 at the same file offset, load address and stack); the
# data section offset is read from the file. Module 1 differs between them, so
# it is switched off in the table instead of being relied on.
KNOWN = [
    {"ver": "1.7.8", "name": "HIFIYF18",
     "sha": "C7601873CB3BE8D1320225C69669E504576F7BCB1126595A9040492338E79840"},
    {"ver": "1.8.3", "name": "HIFIYF23",
     "sha": "79D186F5F2FE60E46A3FF3A54F91221675FDFE2802654F7FAB8D046F12AABA55"},
]
FILES_TEXT = "HIFIYF18.IMG (v1.7.8) or HIFIYF23.IMG (v1.8.3)"
# SHA-256 of the first sector (the RKnanoFW header) of every official AP30
# firmware file known. Firmware slot 1 starts with this sector after a stock
# update, an Aerogel install (which writes from sector 1 on) and a full
# rewrite, so it tells an AP30 from another player with the same Rockchip
# loader USB ID (the Snowsky Echo Mini also shows up as 2207:262D).
AP30_HEADERS = {
    "8B3574C6A2C7A85081F4DA3A631358BAA19BA0EC2DCEE92B3BB824E7AB35494E": "HIFIYF26 (2026-07-23)",
    "4BEFDC40F0CE7F0BEEC81D62BCEE277EE708C3650C12B67109846850DA098F43": "HIFIYF05 (2026-08-19)",
    "D1ABCB919D0D5BE000139F6907E320004B8FEB3253C580BA8D4C2F8A30144132": "HIFIYF18 v1.7.8",
    "677605D362E78DB86FBBE0BB7E84BE86BF746F53FE465E8F7B57B0A7936350F1": "HIFIYF23 v1.8.3",
}
# Sector of each header's copy (header.size / 512). A full rewrite cut in its
# first chunk can leave sector 0 erased; the copy then still tells an AP30.
AP30_HEADER_COPY_LBA = {
    "8B3574C6A2C7A85081F4DA3A631358BAA19BA0EC2DCEE92B3BB824E7AB35494E": 55584,
    "4BEFDC40F0CE7F0BEEC81D62BCEE277EE708C3650C12B67109846850DA098F43": 55776,
    "D1ABCB919D0D5BE000139F6907E320004B8FEB3253C580BA8D4C2F8A30144132": 56448,
    "677605D362E78DB86FBBE0BB7E84BE86BF746F53FE465E8F7B57B0A7936350F1": 56512,
}
FW1_SECTORS = 57344          # firmware slot 1 = IMG bytes 0 .. 57344*512
RUN_BASE = 0x03050000        # module 0 run address
STACK_TOP = 0x03004000       # first word of every Aerogel build
LEN_FIELD = 0x210            # module 0 code length (module table entry 0, word 2)
# The boot loader copies modules 0, 1 and 2 before it jumps. Module 1 is the
# stock boot overlay; left in the table it is copied over our code, so its code
# and data lengths are set to 0. (Module 2 is empty in both stock files.)
M1_CODE_LEN = 0x230          # module 1 code length (entry 1, word 2)
M1_DATA_LEN = 0x23C          # module 1 data length (entry 1, word 5)
M1_BSS_LEN = 0x244           # module 1 bss length (entry 1, word 7): 0 in stock
WIN_OFF = 0x29A8C            # module 0 code in the IMG
WIN_MAX = 0x38000            # largest code window (ends at 0x03088000)
FIRST_LBA = 1
LAST_LBA = (WIN_OFF + WIN_MAX - 1) // 512                     # 0x30D
COUNT = LAST_LBA - FIRST_LBA + 1                              # 781

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))   # when run from the source tree
TOOL = os.path.join(HERE, "rkdeveloptool", "rkdeveloptool")
WORK = os.path.join(HERE, "work")
BACKUPS = os.path.join(HERE, "backups")
IS_MAC = sys.platform == "darwin"

ARGS = None                  # parsed command line
SHIELD = False               # True while a write and its read-back run


class Stop(Exception):
    """A refused or failed step: the message says why; nothing more is written."""


# ---- output helpers ----------------------------------------------------------
def _c(code, m):
    return "\033[%sm%s\033[0m" % (code, m) if sys.stdout.isatty() else m


def say(m=""):
    print(m)


def good(m):
    print(_c("32", m))


def warn(m):
    print(_c("33", m))


def step(m):
    print()
    print(_c("36", "== %s ==" % m))


def fail(m):
    print()
    print(_c("31", "STOPPED: " + m))
    print("Nothing more was written to the player.")
    raise Stop(m)


def ask(q):
    try:
        return input(q)
    except EOFError:
        return ""


def confirm(q):
    if ARGS.yes:
        return True
    return ask(q + " [y/N] ").strip().lower() in ("y", "yes")


def sha(b, off=0, n=None):
    if n is None:
        n = len(b) - off
    return hashlib.sha256(memoryview(b)[off:off + n]).hexdigest().upper()


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


# ---- inputs -----------------------------------------------------------------
def choose_file_dialog(prompt):
    """macOS file picker (AppleScript); None when cancelled or unavailable."""
    if not IS_MAC:
        return None
    script = 'POSIX path of (choose file with prompt "%s")' % prompt.replace('"', "'")
    try:
        r = subprocess.run(["osascript", "-e", script], capture_output=True,
                           text=True, timeout=600)
    except (OSError, subprocess.TimeoutExpired):
        return None
    p = r.stdout.strip()
    return p if r.returncode == 0 and p else None


def find_stocks():
    if ARGS.stock:
        if not os.path.isfile(ARGS.stock):
            fail("stock firmware file not found: %s" % ARGS.stock)
        return [os.path.abspath(ARGS.stock)]
    home = os.path.expanduser("~")
    dirs = [HERE, os.path.dirname(HERE), os.path.join(home, "Downloads"),
            os.path.join(home, "Desktop"), os.getcwd()]
    found = []
    for k in KNOWN:
        for d in dirs:
            try:
                hits = sorted(p for p in glob.glob(os.path.join(d, "*"))
                              if os.path.basename(p).upper().startswith(k["name"])
                              and p.upper().endswith(".IMG") and os.path.isfile(p))
            except OSError:
                hits = []
            if hits:
                found.append(hits[0])
                break
    if found:
        return found
    warn("Could not find the official AP30 firmware file: %s." % FILES_TEXT)
    say("Use the file for the version your player runs now (Settings > About on the stock firmware).")
    say("Download it from Hidizs, then choose it in the window that opens,")
    say("or put it next to this script and run the installer again.")
    p = choose_file_dialog("Select %s (Hidizs AP30 firmware)" % FILES_TEXT)
    if p:
        return [p]
    fail("the official firmware file is needed (%s). See docs/ap30/Installation.md, step 1." % FILES_TEXT)


def read_stocks():
    """Every usable stock file found: dicts with ver, path, bytes, data_off."""
    out = []
    for p in find_stocks():
        with open(p, "rb") as f:
            b = f.read()
        h = sha(b)
        k = next((k for k in KNOWN if k["sha"] == h), None)
        if k is None:
            if ARGS.stock:
                fail("%s is not a supported AP30 firmware file (SHA-256 does not match %s)." % (p, FILES_TEXT))
            warn("Skipping %s (not an unmodified %s)." % (p, FILES_TEXT))
            continue
        out.append(check_stock_layout(p, k["ver"], b))
    if not out:
        fail("no usable stock firmware file (%s)." % FILES_TEXT)
    return out


def check_stock_layout(p, ver, b):
    """The layout this script relies on; the stock entry, or Stop."""
    base = u32(b, 0x200)
    if base != RUN_BASE or u32(b, 0x20C) != RUN_BASE:
        fail("unexpected module table in %s" % p)
    if 0x200 + u32(b, 0x208) - base != WIN_OFF:
        fail("unexpected module 0 offset in %s" % p)
    data_off = 0x200 + u32(b, 0x214) - base
    data_len = u32(b, 0x21C)
    if (u32(b, 0x218) != STACK_TOP or data_off < WIN_OFF or
            data_off + data_len > WIN_OFF + WIN_MAX):
        fail("unexpected module 0 data section in %s" % p)
    if u32(b, M1_BSS_LEN) != 0:
        fail("unexpected module 1 in %s" % p)
    say("Stock firmware v%s: %s" % (ver, p))
    return {"ver": ver, "path": p, "bytes": b, "data_off": data_off}


def select_stock(stocks, live):
    """The stock file the player's firmware belongs to: (stock, state) or None."""
    for st in stocks:
        state = get_state(st, live)
        if state != "unknown":
            return st, state
    return None


def pick_stock(stocks):
    """One stock file for actions that do not depend on the player."""
    if len(stocks) == 1:
        return stocks[0]
    say("More than one stock firmware file was found:")
    for i, st in enumerate(stocks):
        say("  %d. v%s  %s" % (i + 1, st["ver"], st["path"]))
    pick = ask("Which version (number): ").strip()
    if not pick.isdigit() or not 1 <= int(pick) <= len(stocks):
        fail("no such file")
    return stocks[int(pick) - 1]


def unknown_firmware():
    fail("the player's firmware is not a stock version this installer knows, and not Aerogel. "
         "Supported: stock v1.7.8 and v1.8.3 (put the matching file, %s, next to the installer). "
         "Or update the player with the official Hidizs updater first, or use "
         "'Restore stock firmware (full rewrite)'." % FILES_TEXT)


def bin_path():
    if ARGS.bin:
        return ARGS.bin
    for p in (os.path.join(HERE, "aerogel_ap30.bin"),
              os.path.join(REPO, "build", "ap30", "aerogel_ap30.bin")):
        if os.path.isfile(p):
            return p
    return os.path.join(HERE, "aerogel_ap30.bin")


def read_bin():
    p = bin_path()
    if not os.path.isfile(p):
        fail("aerogel_ap30.bin not found (%s). Download the release zip and extract all of it." % p)
    p = os.path.abspath(p)
    with open(p, "rb") as f:
        b = f.read()
    sum_file = p + ".sha256"
    if os.path.isfile(sum_file):
        with open(sum_file) as f:
            want = f.read().split()[0].upper()
        if sha(b) != want:
            fail("aerogel_ap30.bin is damaged (checksum mismatch). Download it again.")
    if len(b) < 1024 or len(b) > WIN_MAX:
        fail("aerogel_ap30.bin has the wrong size (%d bytes)" % len(b))
    if u32(b, 0) != STACK_TOP:
        fail("aerogel_ap30.bin is not an Aerogel build (bad vector table)")
    say("Aerogel build: %s (%d bytes)" % (p, len(b)))
    return b


# ---- image ------------------------------------------------------------------
def new_fw1_image(stock, prog):
    """Stock fw1 with module 0 replaced by Aerogel (same as the .ps1)."""
    img = bytearray(stock["bytes"][:FW1_SECTORS * 512])
    n = (len(prog) + 3) & ~3
    struct.pack_into("<I", img, LEN_FIELD, n)
    # Module 1 off: the loader would otherwise copy it over our code.
    struct.pack_into("<I", img, M1_CODE_LEN, 0)
    struct.pack_into("<I", img, M1_DATA_LEN, 0)
    img[WIN_OFF:WIN_OFF + n] = bytes(n)
    img[WIN_OFF:WIN_OFF + len(prog)] = prog
    # The boot loader enters through the first two words of module 0's data section.
    img[stock["data_off"]:stock["data_off"] + 8] = prog[:8]
    return bytes(img)


def get_range(fw1):
    return fw1[FIRST_LBA * 512:(FIRST_LBA + COUNT) * 512]


def get_state(stock, live):
    """'stock', 'aerogel' (only module 0 and the module 1 lengths differ from
    stock), 'partial' (stock outside sectors FIRST_LBA..LAST_LBA, something
    else inside: most likely a write that did not finish) or 'unknown'.
    Install and Restore rewrite that whole range, so both may run on
    'partial'. (A write cut off cleanly usually still reads as 'aerogel':
    the stock module 0 also starts with STACK_TOP.)"""
    s = stock["bytes"]
    if len(live) != FW1_SECTORS * 512:
        return "unknown"
    if sha(live) == sha(s, 0, FW1_SECTORS * 512):
        return "stock"
    # Outside the range Install and Restore write, every byte must be stock.
    rng_end = (FIRST_LBA + COUNT) * 512
    if (sha(live, 0, FIRST_LBA * 512) != sha(s, 0, FIRST_LBA * 512) or
            sha(live, rng_end, FW1_SECTORS * 512 - rng_end) !=
            sha(s, rng_end, FW1_SECTORS * 512 - rng_end)):
        return "unknown"
    win_end = WIN_OFF + WIN_MAX
    parts = [(0, LEN_FIELD),
             (LEN_FIELD + 4, M1_CODE_LEN - LEN_FIELD - 4),
             (M1_CODE_LEN + 4, M1_DATA_LEN - M1_CODE_LEN - 4),
             (M1_DATA_LEN + 4, WIN_OFF - M1_DATA_LEN - 4),
             (win_end, FW1_SECTORS * 512 - win_end)]
    for off, n in parts:
        if sha(live, off, n) != sha(s, off, n):
            return "partial"
    # Module 1 lengths: stock (installs made by older installers) or both 0.
    m1_code, m1_data = u32(live, M1_CODE_LEN), u32(live, M1_DATA_LEN)
    m1_stock = m1_code == u32(s, M1_CODE_LEN) and m1_data == u32(s, M1_DATA_LEN)
    if not m1_stock and (m1_code != 0 or m1_data != 0):
        return "partial"
    if u32(live, WIN_OFF) != STACK_TOP or u32(live, stock["data_off"]) != STACK_TOP:
        return "partial"
    return "aerogel"


def ap30_header(fw1):
    """Which official AP30 firmware the first sector (or, if sector 0 is
    damaged, that firmware's header copy) belongs to, or None."""
    if len(fw1) < 512:
        return None
    hit = AP30_HEADERS.get(sha(fw1, 0, 512))
    if hit:
        return hit
    for h, lba in AP30_HEADER_COPY_LBA.items():
        if len(fw1) >= (lba + 1) * 512 and sha(fw1, lba * 512, 512) == h:
            return AP30_HEADERS[h] + " (sector 0 damaged, found by its header copy)"
    return None


def say_partial(stock):
    warn("Sectors %d..0x%X of firmware slot 1 hold neither stock v%s nor a complete Aerogel build, "
         "most likely because an earlier write did not finish. Everything else is stock v%s. "
         "Install or Restore writes these sectors again and repairs it."
         % (FIRST_LBA, LAST_LBA, stock["ver"], stock["ver"]))


# ---- player (maskrom) ---------------------------------------------------------
def test_tool():
    if os.access(TOOL, os.X_OK):
        return
    msg = "rkdeveloptool is missing (%s)." % TOOL
    builder = os.path.join(HERE, "build-rkdeveloptool-mac.sh")
    if IS_MAC and os.path.isfile(builder):
        msg += " Build it once with: bash \"%s\" (needs Homebrew)." % builder
    fail(msg)


def rk(*a, timeout=600):
    # While SHIELD is set, rkdeveloptool runs in its own session, so a Ctrl+C
    # in the terminal (sent to the foreground process group) cannot reach it.
    try:
        r = subprocess.run([TOOL] + list(a), capture_output=True, text=True,
                           timeout=timeout, start_new_session=SHIELD)
    except subprocess.TimeoutExpired:
        return "(rkdeveloptool timed out)"
    return (r.stdout or "") + (r.stderr or "")


def usb_state():
    ld = rk("ld", timeout=30)
    low = ld.lower()
    if "vid=0x2207" in low and "pid=0x262d" in low and "maskrom" in low:
        return "ready"
    return "absent"


def show_maskrom_help():
    say()
    say("Put the AP30 in recovery (maskrom) mode:")
    say("  1. Connect the player to this computer with a data USB cable and switch it on.")
    say("  2. Hold D-pad RIGHT and POWER together. After about 5 seconds the player")
    say("     switches off (screen goes dark).")
    say("  3. Release POWER only. Keep holding RIGHT until this window says")
    say("     'Player found', then release RIGHT. (A Mac plays no connect sound.)")
    say("  The screen stays dark; that is normal. No driver is needed on a Mac.")
    say("  Plug the player in directly: USB hubs and some adapters can drop it.")


def wait_player():
    test_tool()
    step("Looking for the player")
    deadline = time.time() + 300
    shown = False
    while usb_state() != "ready":
        if not shown:
            show_maskrom_help()
            say()
            say("Waiting for the player... (Ctrl+C to cancel)")
            shown = True
        if time.time() > deadline:
            fail("no player in maskrom mode after 5 minutes")
        time.sleep(2)
    td = rk("td", timeout=30)
    if "Test Device OK" not in td:
        fail("the player did not answer the test command: %s\n"
             "Unplug it, hold POWER 15 s, and enter maskrom again." % td.strip())
    good("Player found in maskrom mode.")


def try_read_sectors(lba, count, name):
    """The sectors, or None when the read fails."""
    os.makedirs(WORK, exist_ok=True)
    p = os.path.join(WORK, name)
    if os.path.exists(p):
        os.remove(p)
    rk("rl", str(lba), str(count), p)
    if not os.path.isfile(p) or os.path.getsize(p) != count * 512:
        return None
    with open(p, "rb") as f:
        return f.read()


def read_sectors(lba, count, name):
    b = try_read_sectors(lba, count, name)
    if b is None:
        fail("reading %d sectors at 0x%X failed. Re-plug the cable (avoid USB hubs) and try again." % (count, lba))
    return b


def read_fw1():
    say("Reading the player's firmware area (28 MB, about 20 s)...")
    return read_sectors(0, FW1_SECTORS, "fw1-live.bin")


def save_backup(fw1, state):
    os.makedirs(BACKUPS, exist_ok=True)
    name = "ap30-fw1-%s-%s.bin" % (state, datetime.datetime.now().strftime("%Y%m%d-%H%M%S"))
    p = os.path.join(BACKUPS, name)
    with open(p, "wb") as f:
        f.write(fw1)
        f.flush()
        os.fsync(f.fileno())
    good("Backup saved: %s" % p)


@contextlib.contextmanager
def shielded():
    """Ctrl+C cannot stop a write half-way: SIGINT is held back here and
    rkdeveloptool runs in its own session (see rk)."""
    global SHIELD
    def held(signum, frame):
        print()
        warn("Ctrl+C is ignored until the write has been read back. Please wait.")
    old = signal.signal(signal.SIGINT, held)
    SHIELD = True
    try:
        yield
    finally:
        SHIELD = False
        signal.signal(signal.SIGINT, old)


def write_failed(out, why):
    if out.strip():
        print(out.strip())
    print()
    print(_c("31", "STOPPED: %s" % why))
    print(_c("31", "Firmware slot 1 may now be only partly written. The boot loader and its"))
    print(_c("31", "recovery mode are not affected, so this can always be repaired:"))
    say("  - Do NOT start the player normally (a half-written firmware may not boot).")
    say("  - If it dropped off USB: plug it in again and enter recovery mode the usual")
    say("    way (hold D-pad RIGHT and POWER; on a player that does not react, keep")
    say("    holding: a hardware reset comes after about 8 seconds).")
    say("  - Run this installer again and choose the same action: it recognises the")
    say("    half-written sectors and writes them again.")
    say("  - If it still fails, use 'Restore stock firmware (full rewrite)', or write")
    say("    back (restore-backup) the backup saved before the FIRST attempt. Backups")
    say("    saved by later attempts hold the half-written slot: do not use those.")
    raise Stop(why)


def write_sectors(lba, data, what):
    if len(data) % 512:
        fail("internal: %s is not whole sectors" % what)
    n = len(data) // 512
    os.makedirs(WORK, exist_ok=True)
    p = os.path.join(WORK, "to-write.bin")
    with open(p, "wb") as f:
        f.write(data)
    say("Writing %s: %d sectors at 0x%X... do not unplug" % (what, n, lba))
    with shielded():
        out = rk("wl", str(lba), p)
        back = try_read_sectors(lba, n, "readback.bin")
    if back is None:
        write_failed(out, "the write could not be read back (the player stopped answering).")
    if sha(back) != sha(data):
        write_failed(out, "the read-back does not match what was written.")
    good("Written and verified (read-back identical).")


def show_restart():
    say()
    say("Restart the player:")
    say("  1. Unplug the USB cable.")
    say("  2. Hold POWER for 10-15 seconds (forces it off).")
    say("  3. Press POWER to switch it on.")


# ---- actions ------------------------------------------------------------------
def do_install():
    step("Checking files")
    stocks = read_stocks()
    prog = read_bin()
    wait_player()
    step("Checking what is on the player")
    live = read_fw1()
    sel = select_stock(stocks, live)
    if sel is None:
        save_backup(live, "unknown")
        unknown_firmware()
    stock, state = sel
    rng = get_range(new_fw1_image(stock, prog))
    if sha(get_range(live)) == sha(rng):
        good("This Aerogel build is already installed. Nothing to write.")
        show_restart()
        offer_sdcard()
        return
    if state == "stock":
        say("The player runs stock firmware v%s." % stock["ver"])
    elif state == "partial":
        say_partial(stock)
    else:
        say("The player runs another Aerogel build (on v%s); it will be updated." % stock["ver"])
    save_backup(live, state)
    if not confirm("Install Aerogel now?"):
        say("Cancelled. Nothing was written.")
        return
    step("Installing")
    write_sectors(FIRST_LBA, rng, "Aerogel")
    good("Aerogel is installed.")
    show_restart()
    offer_sdcard()


def offer_sdcard():
    """The SD card files must match the firmware, so an install or update is
    only finished once they are on the card: this step is not optional."""
    if ARGS.sd and do_sdcard():
        return
    say()
    step("Last step: the SD card (required)")
    say("Aerogel keeps part of itself on the SD card (Library, playlists, quick")
    say("settings, games, decoders, the Files sort). The files must match this firmware.")
    say("  1. Restart the player as above.")
    say("  2. Plug it in and choose 'USB storage' on the player")
    say("     (or put its microSD card in a card reader).")
    while True:
        ask("Press Enter when the card shows up in Finder: ")
        ok = False
        try:
            ok = do_sdcard()
        except Stop:
            pass
        if ok:
            good("Aerogel is fully installed.")
            return
        warn("The SD card is not set up yet. The install is not finished without it.")


def do_restore():
    step("Checking files")
    stocks = read_stocks()
    wait_player()
    step("Checking what is on the player")
    live = read_fw1()
    sel = select_stock(stocks, live)
    if sel is None:
        save_backup(live, "unknown")
        fail("the player's firmware does not match any stock file found (%s). "
             "Put the file for the version the player had before Aerogel next to the installer, "
             "or use 'Restore stock firmware (full rewrite)'." % FILES_TEXT)
    stock, state = sel
    if state == "stock":
        good("The player already runs stock firmware v%s. Nothing to write." % stock["ver"])
        show_restart()
        return
    if state == "partial":
        say_partial(stock)
    save_backup(live, state)
    if not confirm("Put stock firmware v%s back?" % stock["ver"]):
        say("Cancelled. Nothing was written.")
        return
    step("Restoring stock firmware")
    write_sectors(FIRST_LBA, get_range(stock["bytes"]), "stock firmware")
    good("Stock firmware restored.")
    show_restart()


def do_restore_full(body, what):
    """Last resort: rewrite the whole firmware slot 1."""
    wait_player()
    step("Reading the player first")
    live = read_fw1()
    if sha(live) == sha(body):
        good("The player already holds exactly this. Nothing to write.")
        show_restart()
        return
    save_backup(live, "before-full-restore")
    hdr = ap30_header(live)
    if hdr:
        say("Firmware slot 1 starts with the AP30 firmware header of %s." % hdr)
    elif ARGS.force:
        warn("Firmware slot 1 does not start with a known AP30 firmware header (--force given).")
    else:
        fail("firmware slot 1 of the connected player does not start with the header of any official "
             "AP30 firmware this installer knows. Other players use the same Rockchip USB ID "
             "(2207:262D), for example the Snowsky Echo Mini, so nothing is written. If you are sure "
             "this is an AP30 (for example one running a newer stock version), run the full rewrite "
             "again from the command line with --force.")
    warn("This rewrites the whole firmware slot 1 (57344 sectors) with %s." % what)
    warn("Use it only when the normal install/restore refuses. Your music and the SD card are not touched.")
    if not ARGS.yes and ask("Type YES to continue: ").strip() != "YES":
        say("Cancelled. Nothing was written.")
        return
    step("Writing")
    write_sectors(0, body, what)
    good("Done.")
    show_restart()


def do_backup():
    wait_player()
    live = read_fw1()
    state = "unknown"
    try:
        sel = select_stock(read_stocks(), live)
        if sel:
            state = sel[1]
    except Stop:
        pass
    save_backup(live, state)


def do_check():
    step("Checking files")
    stocks = read_stocks()
    prog = None
    try:
        prog = read_bin()
    except Stop:
        warn("(no usable aerogel_ap30.bin; checking the player only)")
    wait_player()
    live = read_fw1()
    sel = select_stock(stocks, live)
    say()
    if sel is None:
        say("Player firmware: unknown (not a stock file found here, not Aerogel)")
        show_restart()
        return
    stock, state = sel
    say("Player firmware: %s (v%s)" % (state, stock["ver"]))
    if state == "partial":
        say_partial(stock)
    if prog is not None:
        same = sha(get_range(live)) == sha(get_range(new_fw1_image(stock, prog)))
        say("This Aerogel build installed: %s" % ("yes" if same else "no"))
    show_restart()


def do_image():
    if not ARGS.out:
        fail("--out is needed for the image action")
    stock = pick_stock(read_stocks())
    prog = read_bin()
    rng = get_range(new_fw1_image(stock, prog))
    os.makedirs(ARGS.out, exist_ok=True)
    with open(os.path.join(ARGS.out, "image_sectors.bin"), "wb") as f:
        f.write(rng)
    good("image_sectors.bin: LBA %d, %d sectors, SHA-256 %s" % (FIRST_LBA, COUNT, sha(rng)))


# ---- SD card ------------------------------------------------------------------
def sd_sources():
    """(source path, path under .rechord) for every file the card needs: the
    release's sd/.rechord, or, run from the source tree, this build's files."""
    root = os.path.join(HERE, "sd", ".rechord")
    out = []
    if os.path.isdir(root):
        for d, _, files in os.walk(root):
            for name in sorted(files):
                full = os.path.join(d, name)
                out.append((full, os.path.relpath(full, root)))
        return out
    build = os.path.join(REPO, "build", "ap30")
    if os.path.isfile(os.path.join(build, "aerogel.apx")):
        warn("No sd/ folder here: using this source tree's build/ap30 "
             "(aerogel.apx, sort.ovl, codecs; FONT12.BIN only comes with a release).")
        for name in ("aerogel.apx", "sort.ovl"):
            if os.path.isfile(os.path.join(build, name)):
                out.append((os.path.join(build, name), name))
        for p in sorted(glob.glob(os.path.join(build, "codecs", "*.bin"))):
            out.append((p, os.path.join("codecs", os.path.basename(p))))
        lic = os.path.join(REPO, "ap30", "sd", "CODECS-LICENSES.txt")
        if os.path.isfile(lic):
            out.append((lic, os.path.join("codecs", "LICENSES.txt")))
        return out
    fail("the sd folder is missing next to this script. Extract the whole release zip.")


def volume_info(mount):
    """diskutil's view of a mounted volume (macOS), {} when unknown."""
    try:
        r = subprocess.run(["diskutil", "info", "-plist", mount],
                           capture_output=True, timeout=30)
        return plistlib.loads(r.stdout) if r.returncode == 0 else {}
    except (OSError, subprocess.TimeoutExpired, plistlib.InvalidFileException, ValueError):
        return {}


def removable_volumes():
    """[(mount, info)] for external / removable volumes under /Volumes."""
    out = []
    for m in sorted(glob.glob("/Volumes/*")):
        if not os.path.ismount(m):
            continue
        info = volume_info(m)
        if info.get("Internal", True) and not info.get("RemovableMedia") \
                and not info.get("Ejectable"):
            continue
        out.append((m, info))
    return out


def fs_name(info):
    t = (info.get("FilesystemType") or "").lower()
    return {"msdos": "FAT32", "exfat": "exFAT"}.get(t, t or "?")


def do_sdcard():
    sources = sd_sources()
    mount = ARGS.sd
    if not mount:
        if not IS_MAC:
            fail("give the card's mount point with --sd /path/to/card")
        vols = removable_volumes()
        if not vols:
            warn("No removable drive found.")
            say("Insert the microSD card in a card reader, or switch on the player with Aerogel,")
            say("plug it in and choose 'USB storage'. Then run this option again.")
            return False
        say("Removable drives:")
        for i, (m, info) in enumerate(vols):
            size = info.get("TotalSize") or info.get("Size") or 0
            say("  %d. %-28s %-6s %8.1f GB" % (i + 1, m, fs_name(info), size / 1e9))
        pick = ask("Number of the AP30's SD card (Enter = cancel): ").strip()
        if not pick:
            return False
        if not pick.isdigit() or not 1 <= int(pick) <= len(vols):
            fail("no such drive")
        mount = vols[int(pick) - 1][0]
    mount = os.path.abspath(mount)
    if not os.path.isdir(mount):
        fail("%s not found" % mount)
    if IS_MAC:
        info = volume_info(mount)
        fs = (info.get("FilesystemType") or "").lower()
        if fs not in ("msdos", "exfat"):
            fail("%s is formatted %s. Aerogel reads FAT32 and exFAT only. Back up the card and "
                 "format it as FAT32 (MS-DOS) or exFAT first (see docs/ap30/SD-Card.md)." % (mount, fs_name(info)))
        if info.get("Internal", False) and not info.get("Ejectable"):
            warn("%s is not a removable drive." % mount)
            if not confirm("Use it anyway?"):
                return False
    if shutil.disk_usage(mount).free < 8 * 1024 * 1024:
        fail("%s needs at least 8 MB free" % mount)
    dst = os.path.join(mount, ".rechord")
    os.makedirs(dst, exist_ok=True)
    # Every file under sd/.rechord, sub-folders included. Other files already
    # in the card's .rechord (library, settings) are left alone. copyfile
    # copies the data only: no Finder metadata, so no "._" files on the card.
    for src, rel in sources:
        to = os.path.join(dst, rel)
        os.makedirs(os.path.dirname(to), exist_ok=True)
        shutil.copyfile(src, to)
        say("  copied %s" % rel)
    for name in ("Music", "Playlists", "Games"):
        d = os.path.join(mount, name)
        if not os.path.isdir(d):
            os.makedirs(d)
            say("  created %s folder" % name)
    if IS_MAC:
        # Keep Spotlight from filling the card with its index folder.
        marker = os.path.join(mount, ".metadata_never_index")
        if not os.path.exists(marker):
            open(marker, "w").close()
        subprocess.run(["sync"])
    good("SD card ready. Put your music anywhere on the card (Music/ is a good place),")
    good("M3U playlists in Playlists/ and Game Boy games in Games/.")
    good("Eject the card in Finder (or unplug the player after ejecting): the library updates by itself.")
    return True


# ---- menu ---------------------------------------------------------------------
def restore_full_stock():
    s = pick_stock(read_stocks())
    do_restore_full(s["bytes"][:FW1_SECTORS * 512], "stock firmware v%s" % s["ver"])


def restore_backup():
    if not ARGS.backup or not os.path.isfile(ARGS.backup):
        fail("--backup <ap30-fw1-*.bin> is needed")
    with open(ARGS.backup, "rb") as f:
        b = f.read()
    if len(b) != FW1_SECTORS * 512:
        fail("%s is not a firmware backup made by this installer (wrong size)" % ARGS.backup)
    if ap30_header(b) is None:
        if not ARGS.force:
            fail("%s does not start with the header of any official AP30 firmware this installer "
                 "knows, so it is not an AP30 firmware backup (use --force to write it anyway)." % ARGS.backup)
        warn("%s does not start with a known AP30 firmware header (--force given)." % ARGS.backup)
    do_restore_full(b, "the backup %s" % ARGS.backup)


def menu():
    items = [("1", "Install or update Aerogel", do_install),
             ("2", "Restore stock firmware", do_restore),
             ("3", "Set up the SD card (Aerogel files, folders)", do_sdcard),
             ("4", "Back up the player's firmware only", do_backup),
             ("5", "Check what is installed", do_check),
             ("6", "Restore stock firmware (full rewrite, last resort)", restore_full_stock)]
    while True:
        print()
        print(_c("36", "  Aerogel for the Hidizs AP30"))
        print("  ---------------------------")
        for key, text, _ in items:
            print("  %s. %s" % (key, text))
        print("  Q. Quit")
        c = ask("Choose: ").strip()
        if c.lower() == "q" or c == "":
            return
        for key, _, fn in items:
            if c == key:
                try:
                    fn()
                except Stop:
                    pass
                except KeyboardInterrupt:
                    print()
                    warn("Cancelled.")


ACTIONS = {
    "menu": menu, "install": do_install, "restore": do_restore,
    "restore-full": restore_full_stock, "restore-backup": restore_backup,
    "backup": do_backup, "check": do_check, "sdcard": do_sdcard, "image": do_image,
}


def main(argv=None):
    global ARGS
    ap = argparse.ArgumentParser(description="Aerogel installer for the Hidizs AP30 (macOS / Linux).")
    ap.add_argument("action", nargs="?", default="menu", choices=sorted(ACTIONS))
    ap.add_argument("--stock", help="path to HIFIYF18.IMG / HIFIYF23.IMG (searched for if omitted)")
    ap.add_argument("--bin", help="path to aerogel_ap30.bin (default: next to this script)")
    ap.add_argument("--sd", help="the SD card's mount point, e.g. /Volumes/AP30 (sdcard action)")
    ap.add_argument("--backup", help="firmware backup to write back (restore-backup action)")
    ap.add_argument("--out", help="output folder (image action)")
    ap.add_argument("--yes", action="store_true", help="do not ask for confirmation")
    ap.add_argument("--force", action="store_true",
                    help="restore-full / restore-backup: write even when the player's firmware "
                         "(or the backup) does not start with a known AP30 firmware header")
    ARGS = ap.parse_args(argv)
    try:
        r = ACTIONS[ARGS.action]()
        return 1 if r is False and ARGS.action == "sdcard" else 0
    except Stop:
        return 1
    except KeyboardInterrupt:
        print()
        warn("Cancelled.")
        return 1


if __name__ == "__main__":
    sys.exit(main())
