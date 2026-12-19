#!/bin/bash
# Build Aerogel (the AP30 target of this ReChord fork) and produce
# build/ap30/aerogel_ap30.bin, the file the installer flashes.
#
# Run in an MSYS2 UCRT64 shell (Windows) or any Linux/macOS shell with
# arm-none-eabi-gcc and python3 on PATH:
#
#   ap30/tools/build.sh            # build + bin + codec overlays
#   ap30/tools/build.sh clean
#
# PYTHON can point at a specific interpreter (default: python3, then python).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
PY="${PYTHON:-$(command -v python3 || command -v python)}"
OUT=build/ap30

if [ "${1:-}" = clean ]; then
    rm -rf "$OUT"
    exit 0
fi

make PYTHON="$PY" BOARD=ap30 CFW_BUILD_DIR="$OUT" "$OUT/rechord_ap.elf"

# Module 0 load image: .vectors .text .data from 0x03050000 plus .text2 at
# 0x03083000. objcopy zero-fills the 0x03081000..0x03083000 hole (where the
# boot loader copies stock module 1 on older installs; keep it unused).
arm-none-eabi-objcopy -O binary -j .vectors -j .text -j .data -j .text2 \
    "$OUT/rechord_ap.elf" "$OUT/aerogel_ap30.bin"

# aerogel.apx (firmware/startup/apx.h): the FW_EXT code for the SD card.
# Its CRC goes into the file's header and into the main image's
# apx_expect_crc, so the player only runs the matching file.
# sort.ovl (services/folder_sort.h): the Files sort, loaded on demand into
# the scratch region. Same header and CRC scheme as aerogel.apx.
arm-none-eabi-objcopy -O binary -j .apx "$OUT/rechord_ap.elf" "$OUT/aerogel.apx"
arm-none-eabi-objcopy -O binary -j .ovl_sort "$OUT/rechord_ap.elf" "$OUT/sort.ovl"
stamp() {   # stamp <image file> <header magic> <firmware symbol for the CRC>
    local addr
    addr=$(arm-none-eabi-nm "$OUT/rechord_ap.elf" | awk -v s="$3" '$3 == s {print $1}')
    "$PY" - "$1" "$OUT/aerogel_ap30.bin" "$addr" "$2" <<'PYEOF'
import struct, sys, zlib, os
apx, img, addr, magic = sys.argv[1], sys.argv[2], int(sys.argv[3], 16), int(sys.argv[4], 16)
a = bytearray(open(apx, 'rb').read())
assert struct.unpack_from('<I', a, 0)[0] == magic, 'header of ' + apx
crc = zlib.crc32(bytes(a[16:])) & 0xFFFFFFFF
struct.pack_into('<I', a, 12, crc)
open(apx, 'wb').write(a)
b = bytearray(open(img, 'rb').read())
off = addr - 0x03050000
assert 0 <= off <= len(b) - 4 and struct.unpack_from('<I', b, off)[0] == 0
struct.pack_into('<I', b, off, crc)
open(img, 'wb').write(b)
print('%s: %d bytes, crc %08x' % (os.path.basename(apx), len(a), crc))
PYEOF
}
stamp "$OUT/aerogel.apx" 0x58504141 apx_expect_crc
stamp "$OUT/sort.ovl" 0x54524F53 fsort_expect_crc

# bbcore.bin (drivers/core_b.c): Core B's image for the SD card, read into
# Core B's work RAM (0x01031000) and copied to 0x01000000 at every start.
# Same header and CRC as aerogel.apx; the image length goes into
# bb_expect_len.
"$PY" - "$OUT/bbcore/bb_core.bin" "$OUT/bbcore.bin" "$OUT/aerogel_ap30.bin" \
    "$(arm-none-eabi-nm "$OUT/rechord_ap.elf" | awk '$3 == "bb_expect_len" {print $1}')" <<'PYEOF'
import struct, sys
img = open(sys.argv[1], 'rb').read()
assert img and len(img) % 4 == 0, 'bb_core.bin'
open(sys.argv[2], 'wb').write(struct.pack('<4I', 0x524F4342, 0x01031000 + 16 + len(img), 0, 0) + img)
b = bytearray(open(sys.argv[3], 'rb').read())
off = int(sys.argv[4], 16) - 0x03050000
assert 0 <= off <= len(b) - 4 and struct.unpack_from('<I', b, off)[0] == 0
struct.pack_into('<I', b, off, len(img))
open(sys.argv[3], 'wb').write(b)
PYEOF
stamp "$OUT/bbcore.bin" 0x524F4342 bb_expect_crc

size=$(wc -c < "$OUT/aerogel_ap30.bin")
if [ "$size" -gt $((0x38000)) ]; then
    echo "aerogel_ap30.bin is $size bytes: larger than the 0x38000 code window" >&2
    exit 1
fi
first=$(od -An -tx4 -N4 "$OUT/aerogel_ap30.bin" | tr -d ' ')
if [ "$first" != "03004000" ]; then
    echo "aerogel_ap30.bin does not start with SP 0x03004000 (got $first)" >&2
    exit 1
fi
( cd "$OUT" && sha256sum aerogel_ap30.bin > aerogel_ap30.bin.sha256 )
echo "$OUT/aerogel_ap30.bin: $size bytes, $(cut -d' ' -f1 "$OUT/aerogel_ap30.bin.sha256")"

# Core B decoder overlays for the SD card (/.rechord/codecs/*.bin):
# ALAC, AAC, Vorbis, Opus.
make PYTHON="$PY" BOARD=ap30 CFW_BUILD_DIR="$OUT" codecs
ls -l "$OUT"/codecs/*.bin
