"""Pack Core B's image as one raw LZ4 block after its length (no LZ4 frame header).

    lz4pack.py IN OUT

The AP keeps the packed image in its flashed code and unpacks it into
HIGHRAM0 at every Core B start (firmware/drivers/core_b.c lz4_unpack). The
output is the LZ4 block format: a token (literal length << 4 | match length
- 4), the literals, a 2-byte little-endian offset, length bytes of 255 when a
field is 15 or more; the last 5 bytes are literals and the last match starts
at least 12 bytes before the end. Matches are chosen by an optimal parse over
hash chains, so the result is as small as `lz4 -12` with no extra tool. The
script unpacks its own output again and stops if it does not give back IN.
OUT starts with the unpacked length (u32 little-endian), so the unpacker can
refuse a stream that ends early.
"""
import sys

MIN_MATCH, LAST_LITERALS, MATCH_LIMIT = 4, 5, 12


def _extra(n):
    """Length bytes for a field value n (literal count or match length - 4)."""
    return 0 if n < 15 else 1 + (n - 15) // 255


def compress(d, chain=256):
    n = len(d)
    # Hash chains on 4-byte prefixes, then the longest match per length class.
    head, prev = {}, [-1] * n
    for i in range(n - 3):
        k = d[i:i + 4]
        prev[i] = head.get(k, -1)
        head[k] = i
    cands = [()] * n
    for i in range(n - MATCH_LIMIT - MIN_MATCH + 1):
        found, j, tries, best = [], prev[i], 0, 0
        lim = n - MATCH_LIMIT - i
        while j >= 0 and i - j <= 65535 and tries < chain:
            m = 0
            while m < lim and d[j + m] == d[i + m]:
                m += 1
            if m > best and m >= MIN_MATCH:
                best = m
                found.append((m, i - j))
            j = prev[j]
            tries += 1
        cands[i] = found
    # Cheapest encoding of d[i:] (bytes), from the end backwards. A literal
    # costs 1 byte; a match 3 bytes (token, offset) plus its length bytes.
    cost, pick = [0] * (n + 1), [None] * (n + 1)
    for i in range(n - 1, -1, -1):
        cost[i], pick[i] = cost[i + 1] + 1, None
        for m, off in cands[i]:
            for ml in sorted({m, m - 1, 18, 19}):   # fixed order: same output on every Python
                if MIN_MATCH <= ml <= m:
                    c = 3 + _extra(ml - MIN_MATCH) + cost[i + ml]
                    if c < cost[i]:
                        cost[i], pick[i] = c, (ml, off)
    out = bytearray()

    def emit(lit, match):
        ml = match[0] - MIN_MATCH if match else 0
        out.append(min(len(lit), 15) << 4 | min(ml, 15))
        if len(lit) >= 15:
            r = len(lit) - 15
            out.extend(b'\xff' * (r // 255))
            out.append(r % 255)
        out.extend(lit)
        if match:
            out.extend((match[1] & 255, match[1] >> 8))
            if ml >= 15:
                r = ml - 15
                out.extend(b'\xff' * (r // 255))
                out.append(r % 255)

    i = start = 0
    while i < n:
        p = pick[i]
        if p is None or i + p[0] > n - LAST_LITERALS:
            i += 1
            continue
        emit(d[start:i], p)
        i += p[0]
        start = i
    emit(d[start:], None)
    return bytes(out)


def decompress(s):
    d, i = bytearray(), 0
    while i < len(s):
        tok = s[i]
        i += 1
        n = tok >> 4
        if n == 15:
            while True:
                n += s[i]
                i += 1
                if s[i - 1] != 255:
                    break
        d += s[i:i + n]
        i += n
        if i >= len(s):
            break
        off = s[i] | s[i + 1] << 8
        i += 2
        n = (tok & 15) + MIN_MATCH
        if tok & 15 == 15:
            while True:
                n += s[i]
                i += 1
                if s[i - 1] != 255:
                    break
        for _ in range(n):
            d.append(d[-off])
    return bytes(d)


if __name__ == '__main__':
    data = open(sys.argv[1], 'rb').read()
    packed = compress(data)
    if decompress(packed) != data:
        sys.exit('lz4pack: round trip failed for ' + sys.argv[1])
    packed = len(data).to_bytes(4, 'little') + packed
    open(sys.argv[2], 'wb').write(packed)
    print('%s: %d -> %d bytes' % (sys.argv[2], len(data), len(packed)))
