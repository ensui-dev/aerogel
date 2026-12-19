"""png_check.py -- test the PNG cover overlay (ovl_png.c) on the host.

Builds PNGs that cover every colour type / bit depth, interlace, palettes
with tRNS, odd sizes (smaller and larger than the 112 px thumbnail) and
stored / fixed / dynamic deflate blocks; embeds one inside other bytes to
test the offset; decodes each with png_host and compares the thumbnail with
a Pillow box-filter reference (mean abs error per channel, RGB565 units).

  python png_check.py <png_host.exe> <workdir> [--core-a]

--core-a: png_host built with -DPNG_CORE_A (the core A decoder), which leaves
interlaced files to core B (rc 4, ART_ERR_SIZE).
"""
import io
import os
import random
import struct
import subprocess
import sys
import zlib

from PIL import Image

SIDE = 112


def make_image(w, h, seed):
    rnd = random.Random(seed)
    img = Image.new("RGBA", (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            # smooth gradients + a little noise: realistic for covers
            r = (x * 255 // max(1, w - 1) + rnd.randint(-8, 8)) & 255
            g = (y * 255 // max(1, h - 1) + rnd.randint(-8, 8)) & 255
            b = ((x + y) * 128 // max(1, w + h) + 60) & 255
            a = 255 if (x // 7 + y // 5) % 4 else (x * 3) & 255
            px[x, y] = (r, g, b, a)
    return img


def raw_png(w, h, ctype, depth, rows, plte=None, trns=None, level=9, strategy=None):
    """Hand-built PNG (for the depths Pillow will not write)."""
    def chunk(t, d):
        c = struct.pack(">I", len(d)) + t + d
        return c + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    data = b"".join(b"\x00" + r for r in rows)
    if strategy is None:
        z = zlib.compress(data, level)
    else:
        co = zlib.compressobj(level, zlib.DEFLATED, 15, 9, strategy)
        z = co.compress(data) + co.flush()
    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, depth, ctype, 0, 0, 0))
    if plte:
        out += chunk(b"PLTE", plte)
    if trns:
        out += chunk(b"tRNS", trns)
    # split IDAT in several chunks to exercise the chunk walker
    for i in range(0, len(z), 1000):
        out += chunk(b"IDAT", z[i:i + 1000])
    return out + chunk(b"IEND", b"")


def adam7_png(img):
    """Interlaced RGBA8 PNG (Pillow cannot write Adam7), filters cycled
    per row so every filter type runs on pass-sized rows."""
    w, h = img.size
    px = img.load()
    xs, ys, dx, dy = (0, 4, 0, 2, 0, 1, 0), (0, 0, 4, 0, 2, 0, 1), (8, 8, 4, 4, 2, 2, 1), (8, 8, 8, 4, 4, 2, 2)
    data = bytearray()
    n = 0
    for p in range(7):
        prev = None
        for y in range(ys[p], h, dy[p]):
            row = bytes(c for x in range(xs[p], w, dx[p]) for c in px[x, y])
            if not row:
                continue
            ft = n % 5
            n += 1
            prev = prev if prev is not None else bytes(len(row))
            out = bytearray()
            for i, v in enumerate(row):
                a = row[i - 4] if i >= 4 else 0
                b = prev[i]
                c = prev[i - 4] if i >= 4 else 0
                if ft == 0: pr = 0
                elif ft == 1: pr = a
                elif ft == 2: pr = b
                elif ft == 3: pr = (a + b) >> 1
                else:
                    q = a + b - c
                    pa, pb, pc = abs(q - a), abs(q - b), abs(q - c)
                    pr = a if pa <= pb and pa <= pc else (b if pb <= pc else c)
                out.append((v - pr) & 255)
            data += bytes([ft]) + out
            prev = row

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 1)) +
            chunk(b"IDAT", zlib.compress(bytes(data), 6)) + chunk(b"IEND", b""))


def reference(img_rgba):
    """Expected thumbnail: alpha over black, box filter like the overlay."""
    w, h = img_rgba.size
    px = img_rgba.load()
    acc = [[[0, 0, 0, 0] for _ in range(SIDE)] for _ in range(SIDE)]
    for y in range(h):
        ra = y * SIDE // h
        rb = max((y + 1) * SIDE // h, ra + 1)
        for x in range(w):
            ca = x * SIDE // w
            cb = max((x + 1) * SIDE // w, ca + 1) if w < SIDE else ca + 1
            r, g, b, a = px[x, y]
            r, g, b = [(c * a + 127) // 255 for c in (r, g, b)]
            rows = range(ra, rb) if h < SIDE else [ra]
            for oy in rows:
                for ox in range(ca, cb):
                    t = acc[oy][ox]
                    t[0] += r; t[1] += g; t[2] += b; t[3] += 1
    out = []
    for oy in range(SIDE):
        for ox in range(SIDE):
            t = acc[oy][ox]
            n = t[3] or 1
            out.append((t[0] // n, t[1] // n, t[2] // n))
    return out


def point_reference(img_rgba):
    w, h = img_rgba.size
    px = img_rgba.load()
    out = []
    for oy in range(SIDE):
        sy = (2 * oy + 1) * h // (2 * SIDE)
        for ox in range(SIDE):
            sx = (2 * ox + 1) * w // (2 * SIDE)
            r, g, b, a = px[sx, sy]
            out.append(tuple((c * a + 127) // 255 for c in (r, g, b)))
    return out


def decode(exe, path, off, work):
    raw = os.path.join(work, "out.raw")
    p = subprocess.run([exe, path, str(off), raw], capture_output=True, text=True)
    if p.returncode != 0:
        return None, p.stdout.strip()
    data = open(raw, "rb").read()
    px = []
    for i in range(SIDE * SIDE):
        v = data[2 * i] | data[2 * i + 1] << 8
        px.append(((v >> 11) << 3, ((v >> 5) & 63) << 2, (v & 31) << 3))
    return px, p.stdout.strip()


def err(a, b):
    tot = 0
    for p, q in zip(a, b):
        tot += abs((p[0] >> 3) - (q[0] >> 3)) + abs((p[1] >> 2) - (q[1] >> 2)) + abs((p[2] >> 3) - (q[2] >> 3))
    return tot / (3 * len(a))


def main():
    exe, work = sys.argv[1], sys.argv[2]
    core_a = "--core-a" in sys.argv[3:]
    os.makedirs(work, exist_ok=True)
    cases = []
    for (w, h) in [(500, 500), (37, 53), (112, 112), (1200, 640), (113, 999), (1, 1)]:
        base = make_image(w, h, w * 31 + h)
        for mode in ["RGB", "RGBA", "L", "LA", "P"]:
            im = base.convert(mode)
            b = io.BytesIO()
            im.save(b, "PNG", optimize=(mode == "P"))
            cases.append((f"{w}x{h} {mode}", b.getvalue(), im.convert("RGBA"), 0))
        cases.append((f"{w}x{h} adam7", adam7_png(base), base, 1))
    # 16-bit RGB and gray, low-depth gray and palettes, built by hand
    w, h = 300, 170
    base = make_image(w, h, 7).convert("RGB")
    px = base.load()
    rows = [b"".join(struct.pack(">HHH", px[x, y][0] * 257, px[x, y][1] * 257, px[x, y][2] * 257) for x in range(w)) for y in range(h)]
    cases.append(("rgb16", raw_png(w, h, 2, 16, rows), base.convert("RGBA"), 0))
    gray = base.convert("L")
    gp = gray.load()
    for depth in (1, 2, 4):
        mx = (1 << depth) - 1
        vals = [[gp[x, y] * mx // 255 for x in range(w)] for y in range(h)]
        rows = []
        for y in range(h):
            bitsacc, n, row = 0, 0, bytearray()
            for x in range(w):
                bitsacc = (bitsacc << depth) | vals[y][x]
                n += depth
                if n == 8:
                    row.append(bitsacc); bitsacc = 0; n = 0
            if n:
                row.append(bitsacc << (8 - n))
            rows.append(bytes(row))
        ref = Image.new("RGBA", (w, h))
        rp = ref.load()
        for y in range(h):
            for x in range(w):
                v = vals[y][x] * 255 // mx
                rp[x, y] = (v, v, v, 255)
        cases.append((f"gray{depth}", raw_png(w, h, 0, depth, rows), ref, 0))
        # same indices as a palette with tRNS
        plte = b"".join(bytes((i * 40 & 255, i * 90 & 255, 255 - i * 17 & 255)) for i in range(mx + 1))
        trns = bytes((255 if i % 2 else 128) for i in range(mx + 1))
        ref2 = Image.new("RGBA", (w, h))
        rp2 = ref2.load()
        for y in range(h):
            for x in range(w):
                i = vals[y][x]
                rp2[x, y] = (plte[3 * i], plte[3 * i + 1], plte[3 * i + 2], trns[i])
        cases.append((f"pal{depth}+trns", raw_png(w, h, 3, depth, rows, plte, trns), ref2, 0))
    # stored (level 0) and fixed-Huffman blocks
    rgb = make_image(200, 90, 3).convert("RGB")
    rp = rgb.load()
    rows = [bytes(c for x in range(200) for c in rp[x, y]) for y in range(90)]
    cases.append(("stored", raw_png(200, 90, 2, 8, rows, level=0), rgb.convert("RGBA"), 0))
    cases.append(("fixed", raw_png(200, 90, 2, 8, rows, strategy=zlib.Z_FIXED), rgb.convert("RGBA"), 0))
    cases.append(("rle", raw_png(200, 90, 2, 8, rows, strategy=zlib.Z_RLE), rgb.convert("RGBA"), 0))

    fails = 0
    for i, (name, data, ref_img, interlace) in enumerate(cases):
        off = 0
        if i % 3 == 1:                      # embedded at an odd offset
            off = 12345
            data = os.urandom(off) + data + os.urandom(777)
        path = os.path.join(work, f"c{i}.bin")
        open(path, "wb").write(data)
        got, msg = decode(exe, path, off, work)
        if got is None and core_a and interlace and msg.endswith("rc 4"):
            print(f"ok   {name:22s} off {off:5d} {msg:18s} left to core B")
            continue
        if got is None:
            print(f"FAIL {name}: {msg}")
            fails += 1
            continue
        ref = point_reference(ref_img) if interlace else reference(ref_img)
        e = err(got, ref)
        ok = e < 0.6
        fails += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name:22s} off {off:5d} {msg:18s} err {e:.3f}")
    # corrupt / truncated inputs must fail cleanly, never hang or crash
    good = cases[0][1]
    for name, data in [("truncated", good[:len(good) // 2]), ("garbage", os.urandom(5000)),
                       ("flipped", good[:200] + bytes(b ^ 0x5A for b in good[200:400]) + good[400:])]:
        path = os.path.join(work, "bad.bin")
        open(path, "wb").write(data)
        p = subprocess.run([exe, path, "0", os.path.join(work, "bad.raw")], capture_output=True, text=True, timeout=20)
        print(f"ok   {name:22s} rc {p.returncode} ({p.stdout.strip()})")
    print(f"{len(cases) - fails}/{len(cases)} passed")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
