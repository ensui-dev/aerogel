"""Pack Core B's image for the AP: ARM-Thumb BL filter + raw LZMA.

    lzmapack.py IN OUT

OUT = unpacked length and zlib CRC-32 of IN (two u32 little-endian), then a
raw LZMA stream (lc=0, lp=1, pb=1, end marker) of IN with every Thumb BL
pair's offset made absolute (smaller: calls to one function become the same
bytes). The AP unpacks it into HIGHRAM0 at the first Core B start after
power-on (firmware/drivers/core_b.c, lzma_unpack + thumb_bl_unfilter);
later starts only check the CRC. The encoder is Python's lzma module
(liblzma, part of the standard library); the script undoes its own output
with it again and stops if that does not give back IN, or if the stream has
no end marker. The same liblzma version gives the same bytes.
"""
import struct
import sys
import zlib

try:
    import lzma
except ImportError:
    sys.exit('lzmapack: this Python has no lzma module (built without liblzma)')

LC, LP, PB = 0, 1, 1                     # fixed in core_b.c


def bl_filter(d, encode):
    """Thumb BL pairs (F000-F7FF then F800-FFFF): relative <-> absolute."""
    b = bytearray(d)
    i = 0
    while i + 4 <= len(b):
        if (b[i + 1] & 0xF8) == 0xF0 and (b[i + 3] & 0xF8) == 0xF8:
            v = ((b[i + 1] & 7) << 19) | (b[i] << 11) | ((b[i + 3] & 7) << 8) | b[i + 2]
            v = (v + (i + 4) // 2 if encode else v - (i + 4) // 2) & 0x3FFFFF
            b[i + 1] = 0xF0 | (v >> 19)
            b[i] = (v >> 11) & 0xFF
            b[i + 3] = 0xF8 | ((v >> 8) & 7)
            b[i + 2] = v & 0xFF
            i += 4
        else:
            i += 2
    return bytes(b)


def filters():
    dict_size = 1 << 17                  # >= the image: one window
    return [{'id': lzma.FILTER_LZMA1, 'preset': 9 | lzma.PRESET_EXTREME,
             'lc': LC, 'lp': LP, 'pb': PB, 'dict_size': dict_size}]


def main():
    src, dst = sys.argv[1], sys.argv[2]
    d = open(src, 'rb').read()
    if not d or len(d) % 4 or len(d) > 1 << 17:
        sys.exit('lzmapack: bad input size %d' % len(d))
    z = lzma.compress(bl_filter(d, True), format=lzma.FORMAT_RAW, filters=filters())
    dec = lzma.LZMADecompressor(format=lzma.FORMAT_RAW, filters=filters())
    back = dec.decompress(z)
    if not dec.eof or dec.unused_data or bl_filter(back, False) != d:
        sys.exit('lzmapack: round trip failed')
    open(dst, 'wb').write(struct.pack('<II', len(d), zlib.crc32(d)) + z)


if __name__ == '__main__':
    main()
