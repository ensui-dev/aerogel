#!/bin/bash
# Assemble the release zip (Windows + macOS installers) after ap30/tools/build.sh:
#
#   dist/aerogel-ap30-<version>/
#     Install-Aerogel.cmd  Install-Aerogel.ps1   installer (Windows)
#     install-aerogel.py  Install-Aerogel.command installer (macOS)
#     build-rkdeveloptool-mac.sh  patch-rkdeveloptool-echo-mini.sh
#                                                 one-time USB tool build (macOS)
#     aerogel_ap30.bin  aerogel_ap30.bin.sha256  Aerogel module 0 (GPL-3.0)
#     rkdeveloptool/                              patched rkdeveloptool (GPL-2.0) + DLLs
#     sd/.rechord/FONT12.BIN  FONT12-OFL.txt      SD card files
#     sd/.rechord/aerogel.apx                     features loaded from the card
#     sd/.rechord/sort.ovl                        Files sort, loaded on demand
#                                                 (Library, playlists, quick
#                                                 settings, games); must match
#                                                 aerogel_ap30.bin
#     sd/.rechord/bbcore.bin                      Core B's program (decoding),
#                                                 loaded at play; must match too
#     sd/.rechord/codecs/*.bin                    ALAC/AAC/Vorbis/Opus/MP3 decoders, Game Boy, PNG covers
#     README.txt  LICENSE.txt
#
# Inputs (environment):
#   RKDEV_DIR  folder with rkdeveloptool.exe and its DLLs, built from
#              rockchip-linux/rkdeveloptool + tools/patch-rkdeveloptool-echo-mini.sh
#   FONT12     FONT12.BIN built with ap30/tools/font12_build.py, Hebrew added
#              with ap30/tools/font12_merge.py
#   VERSION    release name, e.g. v0.1.0
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
: "${RKDEV_DIR:?set RKDEV_DIR}" "${FONT12:?set FONT12}" "${VERSION:?set VERSION}"
NAME="aerogel-ap30-$VERSION"
D="$ROOT/dist/$NAME"
rm -rf "$D" "$ROOT/dist/$NAME.zip"
mkdir -p "$D/rkdeveloptool" "$D/sd/.rechord/codecs"

cp "$ROOT/ap30/installer/Install-Aerogel.cmd" "$ROOT/ap30/installer/Install-Aerogel.ps1" "$D/"
# macOS installer: the script, its Finder launcher and the one-time USB tool
# build (rkdeveloptool/ then gets the Mac binary next to the Windows one).
cp "$ROOT/ap30/installer/install-aerogel.py" "$ROOT/ap30/installer/Install-Aerogel.command" \
   "$ROOT/ap30/installer/build-rkdeveloptool-mac.sh" "$ROOT/tools/patch-rkdeveloptool-echo-mini.sh" "$D/"
chmod +x "$D/install-aerogel.py" "$D/Install-Aerogel.command" "$D/build-rkdeveloptool-mac.sh"
cp "$ROOT/build/ap30/aerogel_ap30.bin" "$ROOT/build/ap30/aerogel_ap30.bin.sha256" "$D/"
cp "$RKDEV_DIR"/rkdeveloptool.exe "$RKDEV_DIR"/*.dll "$D/rkdeveloptool/"
cp "$ROOT/ap30/installer/RKDEVELOPTOOL.txt" "$D/rkdeveloptool/README.txt"
cp "$FONT12" "$D/sd/.rechord/FONT12.BIN"
cp "$ROOT/ap30/sd/FONT12-OFL.txt" "$D/sd/.rechord/FONT12-OFL.txt"
cp "$ROOT/ap30/sd/FONT12-HEBREW.txt" "$D/sd/.rechord/FONT12-HEBREW.txt"
cp "$ROOT/build/ap30/aerogel.apx" "$D/sd/.rechord/aerogel.apx"
cp "$ROOT/build/ap30/sort.ovl" "$D/sd/.rechord/sort.ovl"
cp "$ROOT/build/ap30/bbcore.bin" "$D/sd/.rechord/bbcore.bin"
for c in alac aac vorbis opus mp3 gb png; do
    cp "$ROOT/build/ap30/codecs/$c.bin" "$D/sd/.rechord/codecs/"
done
cp "$ROOT/ap30/sd/CODECS-LICENSES.txt" "$D/sd/.rechord/codecs/LICENSES.txt"
cp "$ROOT/ap30/installer/README.txt" "$D/README.txt"
cp "$ROOT/LICENSE" "$D/LICENSE.txt"
# Windows line endings for the files people open in Notepad / cmd.
for f in "$D/README.txt" "$D/Install-Aerogel.cmd" "$D/Install-Aerogel.ps1" "$D/rkdeveloptool/README.txt"; do
    sed -i 's/\r$//; s/$/\r/' "$f"
done
# The macOS scripts need LF line endings, also when packed on Windows.
for f in "$D/install-aerogel.py" "$D/Install-Aerogel.command" \
         "$D/build-rkdeveloptool-mac.sh" "$D/patch-rkdeveloptool-echo-mini.sh"; do
    sed -i 's/\r$//' "$f"
done
PY="${PYTHON:-$(command -v python3 || command -v python)}"
# Unix modes are written explicitly: Windows has no executable bit, and
# Finder only runs a .command file that has it.
( cd "$ROOT/dist" && "$PY" - "$NAME" <<'EOF'
import os, sys, zipfile
name = sys.argv[1]
run = ("install-aerogel.py", ".command", ".sh")
with zipfile.ZipFile(name + ".zip", "w", zipfile.ZIP_DEFLATED) as z:
    for root, dirs, files in os.walk(name):
        dirs.sort()
        for f in sorted(files):
            p = os.path.join(root, f)
            i = zipfile.ZipInfo.from_file(p, p.replace(os.sep, "/"))
            i.create_system = 3
            i.external_attr = (0o100755 if f.endswith(run) else 0o100644) << 16
            i.compress_type = zipfile.ZIP_DEFLATED
            with open(p, "rb") as src:
                z.writestr(i, src.read())
EOF
)
( cd "$ROOT/dist" && sha256sum "$NAME.zip" > "$NAME.zip.sha256" )
echo "dist/$NAME.zip"
