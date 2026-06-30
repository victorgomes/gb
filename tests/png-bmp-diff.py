#!/usr/bin/env python3
# png-bmp-diff.py [--struct] REFERENCE.png OUTPUT.bmp
# Print the number of differing pixels between a reference PNG (any bit depth /
# palette / grayscale / truecolor) and a 32-bit ARGB BMP screenshot. Prints just an
# integer (0 = pixel-perfect) so callers can test `[ "$d" = 0 ]`. Pure stdlib — no
# PIL/sips, which aren't available on the dev box.
#
# --struct: palette-invariant ("structural") diff. Finds the optimal 1:1 mapping
# between the two images' colour sets (the assignment that matches the most pixels)
# and counts the pixels that still disagree. This is for the mealybug-tearoom CGB
# references, whose DMG-compat colourisation (e.g. green) differs from ours (grey)
# even when the rendered *layout* is identical — exact-RGB diff is dominated by that
# palette gap, but the structural diff strips it and reports only real layout/timing
# differences. 0 => structurally identical (correct PPU behaviour, any palette).
import sys, struct, zlib, itertools

def load_png(path):
    d = open(path, "rb").read()
    assert d[:8] == b"\x89PNG\r\n\x1a\n", "not a PNG"
    off = 8; w = h = bd = ct = 0; idat = b""; plte = b""
    while off < len(d):
        ln = struct.unpack(">I", d[off:off+4])[0]; typ = d[off+4:off+8]; ch = d[off+8:off+8+ln]
        if typ == b"IHDR": w, h, bd, ct = struct.unpack(">IIBB", ch[:10])
        elif typ == b"PLTE": plte = ch
        elif typ == b"IDAT": idat += ch
        elif typ == b"IEND": break
        off += 12 + ln
    raw = zlib.decompress(idat)
    chans = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ct]
    stride = (w * chans * bd + 7) // 8
    bpp = max(1, chans * bd // 8)
    prev = bytearray(stride); rows = []; pos = 0
    for _ in range(h):
        f = raw[pos]; pos += 1
        line = bytearray(raw[pos:pos+stride]); pos += stride
        for i in range(stride):
            a = line[i-bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i-bpp] if i >= bpp else 0
            if f == 1: line[i] = (line[i] + a) & 255
            elif f == 2: line[i] = (line[i] + b) & 255
            elif f == 3: line[i] = (line[i] + ((a + b) >> 1)) & 255
            elif f == 4:
                p = a + b - c; pa = abs(p-a); pb = abs(p-b); pc = abs(p-c)
                line[i] = (line[i] + (a if (pa <= pb and pa <= pc) else (b if pb <= pc else c))) & 255
        prev = line[:]
        px = []
        if ct == 3:  # indexed: unpack bd-bit samples MSB-first
            if bd == 8: idxs = list(line[:w])
            else:
                per = 8 // bd; mask = (1 << bd) - 1; idxs = []
                for byte in line:
                    for k in range(per): idxs.append((byte >> (8 - bd * (k + 1))) & mask)
                idxs = idxs[:w]
            for ix in idxs: px.append(plte[ix*3:ix*3+3])
        elif ct == 2:
            for x in range(w): px.append(bytes(line[x*3:x*3+3]))
        elif ct == 6:
            for x in range(w): px.append(bytes(line[x*4:x*4+3]))
        elif ct == 0:  # grayscale: unpack bd-bit samples (1/2/4/8) MSB-first, scale to 8-bit
            if bd == 8: samples = list(line[:w])
            else:
                per = 8 // bd; mask = (1 << bd) - 1; samples = []
                for byte in line:
                    for k in range(per): samples.append((byte >> (8 - bd * (k + 1))) & mask)
                samples = samples[:w]
            scale = 255 // ((1 << bd) - 1)
            for s in samples: px.append(bytes([s * scale]) * 3)
        rows.append(px)
    return w, h, rows

def load_bmp(path):
    d = open(path, "rb").read()
    off = struct.unpack("<I", d[10:14])[0]
    w = struct.unpack("<i", d[18:22])[0]; h = struct.unpack("<i", d[22:26])[0]
    bpp = struct.unpack("<H", d[28:30])[0]
    assert bpp == 32, "expected 32-bit BMP, got %d" % bpp
    flip = h > 0; h = abs(h); px = d[off:]; rows = []
    for y in range(h):
        sy = (h - 1 - y) if flip else y
        row = px[sy*w*4:(sy+1)*w*4]; out = []
        for x in range(w):
            b, g, r, _ = row[x*4:x*4+4]
            out.append(bytes([r, g, b]))
        rows.append(out)
    return w, h, rows

# Palette-invariant diff: pick the colour bijection that matches the most pixels,
# then count the rest. Builds a confusion matrix (ref colour x got colour -> count)
# and solves the assignment by brute force over the smaller colour set (both images
# are <=4-shade-ish, so this is tiny); falls back to a greedy match if a test ever
# exceeds 8 distinct colours. Returns the number of pixels left unmatched.
def struct_diff(ref, got, w, h):
    conf = {}
    for y in range(h):
        rr, gr = ref[y], got[y]
        for x in range(w):
            k = (rr[x], gr[x])
            conf[k] = conf.get(k, 0) + 1
    R = sorted({k[0] for k in conf}); G = sorted({k[1] for k in conf})
    small, big, flip = (R, G, False) if len(R) <= len(G) else (G, R, True)
    if len(big) > 8:  # greedy: claim the biggest confusion cells first (rare path)
        used_s, used_b, matched = set(), set(), 0
        for (a, b), n in sorted(conf.items(), key=lambda kv: -kv[1]):
            s, bb = (a, b) if not flip else (b, a)
            if s not in used_s and bb not in used_b:
                used_s.add(s); used_b.add(bb); matched += n
        return w * h - matched
    best = 0
    for perm in itertools.permutations(big, len(small)):
        m = sum(conf.get((s, b) if not flip else (b, s), 0) for s, b in zip(small, perm))
        if m > best: best = m
    return w * h - best

def main():
    struct_mode = len(sys.argv) > 1 and sys.argv[1] == "--struct"
    args = sys.argv[2:] if struct_mode else sys.argv[1:]
    pw, ph, ref = load_png(args[0])
    bw, bh, got = load_bmp(args[1])
    if (pw, ph) != (bw, bh):
        print("SIZE-MISMATCH %dx%d vs %dx%d" % (pw, ph, bw, bh)); return 2
    if struct_mode:
        diff = struct_diff(ref, got, pw, ph)
    else:
        diff = sum(1 for y in range(ph) for x in range(pw) if ref[y][x] != got[y][x])
    print(diff)
    return 0 if diff == 0 else 1

if __name__ == "__main__":
    sys.exit(main())
