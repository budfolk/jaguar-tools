"""Picture converter for the Jaguar: PNG -> 16-bit RGB, 16-bit CRY or 8-bit palette pixels, as jc data, C array,
assembler table and raw big-endian file. Python 3 only, no extra packages.

Usage: python tools/jagimg.py PICTURE.png [--format rgb16|cry16|clut8] [--lang jc|c|asm|bin] [--name NAME]
       [--out FILE] [--key RRGGBB] [--align PIXELS]

  --format rgb16   16 bits per pixel, red 15..11, blue 10..6, green 5..0 (screen mode rgb16, jc sprites); default
  --format cry16   16 bits per pixel, colour byte (cyan nibble 15..12, red nibble 11..8) and intensity 7..0. The
                   colour table follows the TRM drawing (the silicon table is not published or measured yet), so
                   colours can be slightly off on a real console; intensity is exact
  --format clut8   one byte per pixel and a palette of up to 256 rgb16 entries (NAME_pal), for Object Processor
                   bitmaps with 8 bits per pixel; more than 256 colours are reduced (median cut)
  --lang jc        `data NAME: dram u32[N] = {...};` two pixels per longword, the left one in the high half (as
                   jc's sprite() and blit functions read them); default
  --lang c         `static const uint16_t NAME[]` (uint8_t for clut8) and NAME_W / NAME_H defines
  --lang asm       `.dc.w` / `.dc.b` table, phrase aligned, label NAME, NAME_W and NAME_H as .equ
  --lang bin       the raw pixels, big-endian, row after row (for .incbin)
  --key RRGGBB     this colour becomes transparent (pixel value 0); pixels with alpha below 128 always do
  --align N        pad each row with transparent pixels to a multiple of N (default 4 for 16 bits = one phrase,
                   8 for clut8)

Pixel value 0 is transparent for sprites, so an opaque black pixel becomes 1 (rgb16: the lowest green step, cry16:
intensity 1, clut8: palette entry 1 is black).
The output (default NAME.jc/.h/.s/.bin next to the picture) starts with a comment: size, format, source.
"""
import argparse
import math
import struct
import sys
import zlib
from pathlib import Path

# ------------------------------------------------------------------------------------------------ PNG


def read_png(path):
    """Returns (width, height, rows) with rows as lists of (r, g, b, a) tuples, 8 bits each."""
    data = Path(path).read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path}: not a PNG file")
    pos, idat, plte, trns = 8, b"", None, None
    w = h = depth = ctype = interlace = None
    while pos < len(data):
        n, typ = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if typ == b"IHDR":
            w, h, depth, ctype, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif typ == b"PLTE":
            plte = [tuple(body[i:i + 3]) for i in range(0, len(body), 3)]
        elif typ == b"tRNS":
            trns = body
        elif typ == b"IDAT":
            idat += body
        elif typ == b"IEND":
            break
    if w is None:
        raise ValueError(f"{path}: no IHDR")
    if interlace:
        raise ValueError(f"{path}: interlaced PNG, save it without interlacing")
    chans = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    bpp_bits = chans * depth
    stride = (w * bpp_bits + 7) // 8
    bpp = max(1, bpp_bits // 8)
    raw = zlib.decompress(idat)
    rows, prev = [], bytearray(stride)
    for y in range(h):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 255
            elif f == 2:
                line[i] = (line[i] + b) & 255
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        prev = line

        def samples():
            if depth == 8:
                return list(line)
            if depth == 16:
                return [line[i] for i in range(0, len(line), 2)]  # high byte
            per = 8 // depth
            mask = (1 << depth) - 1
            out = []
            for byte in line:
                for k in range(per):
                    out.append((byte >> (8 - depth * (k + 1))) & mask)
            return out
        s = samples()
        row = []
        for x in range(w):
            if ctype == 3:
                i = s[x]
                r, g, b = plte[i]
                al = trns[i] if trns is not None and i < len(trns) else 255
            elif ctype in (0, 4):
                v = s[x * chans]
                if depth < 8:
                    v = v * 255 // ((1 << depth) - 1)
                r = g = b = v
                al = s[x * chans + 1] if ctype == 4 else 255
                if ctype == 0 and trns is not None and depth <= 8:
                    al = 0 if s[x] == struct.unpack(">H", trns[:2])[0] else 255
            else:
                r, g, b = s[x * chans:x * chans + 3]
                al = s[x * chans + 3] if ctype == 6 else 255
            row.append((r, g, b, al))
        rows.append(row)
    return w, h, rows


def write_png(path, w, h, rows):
    """Writes an RGBA PNG (rows of (r, g, b, a)); used by the tests and for previews."""
    raw = b"".join(b"\0" + bytes(v for px in row for v in px) for row in rows)

    def chunk(t, b):
        return struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b) & 0xFFFFFFFF)
    Path(path).write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)) +
                           chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))

# ------------------------------------------------------------------------------------------------ colours


def rgb16(r, g, b):
    return ((r >> 3) << 11) | ((b >> 3) << 6) | (g >> 2)


def rgb16_to_rgb(v):
    r, b, g = (v >> 11) & 31, (v >> 6) & 31, v & 63
    return (r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)


def _hex_boundary(x, y):
    # Edge of the CRY square -> edge of the RGB hexagon, piecewise linear (TRM pages 25-27, the same model as the
    # emulator): blue at the lower left, cyan upper left, green top, yellow upper right, red lower right, magenta
    # bottom. X (to the right, towards red) = high nibble, Y (up, towards green) = low nibble.
    a = [(0.0, (0, 0, 1)), (0.5, (0, .5, 1)), (1.0, (0, 1, 1)), (1.5, (0, 1, 0)), (2.0, (1, 1, 0)),
         (2.5, (1, .5, 0)), (3.0, (1, 0, 0)), (3.5, (1, 0, 1)), (4.0, (0, 0, 1))]
    if x <= 0.0:
        s = y
    elif y >= 1.0:
        s = 1.0 + x
    elif x >= 1.0:
        s = 2.0 + (1.0 - y)
    else:
        s = 3.0 + (1.0 - x)
    for i in range(8):
        if s <= a[i + 1][0]:
            f = (s - a[i][0]) / (a[i + 1][0] - a[i][0])
            return tuple(a[i][1][k] + f * (a[i + 1][1][k] - a[i][1][k]) for k in range(3))
    return a[0][1]


def cry_table():
    """256 colours at full intensity, index = colour byte (cyan nibble high, red nibble low)."""
    t = [None] * 256
    for c in range(16):
        for r in range(16):
            x, y = c / 15.0, r / 15.0
            dx, dy = x - .5, y - .5
            m = max(abs(dx), abs(dy))
            out = (1.0, 1.0, 1.0)
            if m > 0:
                k = .5 / m
                b = _hex_boundary(.5 + dx * k, .5 + dy * k)
                f = m / .5
                out = tuple(1 + f * (b[i] - 1) for i in range(3))
            t[(c << 4) | r] = tuple(int(math.floor(min(1.0, max(0.0, v)) * 255.0 + 0.5)) for v in out)
    return t


_CRY = None


def cry16(r, g, b, cache={}):
    global _CRY
    key = (r, g, b)
    if key in cache:
        return cache[key]
    if _CRY is None:
        _CRY = cry_table()
    y = max(r, g, b)
    if y == 0:
        v = 0
    else:
        best, bi = None, 0
        for i, (tr, tg, tb) in enumerate(_CRY):
            # compare the colour scaled to the pixel's intensity, as the hardware shows it
            d = (tr * y // 255 - r) ** 2 + (tg * y // 255 - g) ** 2 + (tb * y // 255 - b) ** 2
            if best is None or d < best:
                best, bi = d, i
        v = (bi << 8) | y
    cache[key] = v
    return v


def cry16_to_rgb(v):
    global _CRY
    if _CRY is None:
        _CRY = cry_table()
    c, y = _CRY[v >> 8], v & 255
    return tuple(c[i] * y // 255 for i in range(3))


def median_cut(colours, n):
    """colours: dict (r, g, b) -> count. Returns up to n representative colours."""
    boxes = [list(colours.items())]
    while len(boxes) < n:
        boxes.sort(key=lambda bx: -len(bx))
        bx = boxes[0]
        if len(bx) < 2:
            break
        rng = [max(c[0][k] for c in bx) - min(c[0][k] for c in bx) for k in range(3)]
        k = rng.index(max(rng))
        bx.sort(key=lambda c: c[0][k])
        total, acc, cut = sum(c[1] for c in bx), 0, 1
        for i, c in enumerate(bx):
            acc += c[1]
            if acc * 2 >= total:
                cut = max(1, min(len(bx) - 1, i + 1))
                break
        boxes[0:1] = [bx[:cut], bx[cut:]]
    out = []
    for bx in boxes:
        t = sum(c[1] for c in bx)
        out.append(tuple(sum(c[0][k] * c[1] for c in bx) // t for k in range(3)))
    return out

# ------------------------------------------------------------------------------------------------ conversion


def convert(rows, w, fmt, key=None, align=None):
    """Returns (pixels per row (list of rows of ints), padded width, palette or None)."""
    align = align or (8 if fmt == "clut8" else 4)
    pw = (w + align - 1) // align * align

    def clear(px):
        return px[3] < 128 or (key is not None and px[:3] == key)
    pal = None
    if fmt == "clut8":
        cols = {}
        for row in rows:
            for px in row:
                if not clear(px):
                    cols[px[:3]] = cols.get(px[:3], 0) + 1
        reps = list(cols) if len(cols) <= 255 else median_cut(cols, 255)
        pal = [0] + [rgb16(*c) or 1 for c in reps]
        near = {}

        def index(c):
            if c not in near:
                near[c] = 1 + min(range(len(reps)), key=lambda i: sum((reps[i][k] - c[k]) ** 2 for k in range(3)))
            return near[c]
        out = [[0 if clear(px) else index(px[:3]) for px in row] + [0] * (pw - w) for row in rows]
        return out, pw, pal
    f = rgb16 if fmt == "rgb16" else cry16
    out = [[0 if clear(px) else (f(*px[:3]) or 1) for px in row] + [0] * (pw - w) for row in rows]
    return out, pw, pal


def emit(name, fmt, lang, pix, pw, h, w, pal, src):
    head = f"{name}: {w} x {h} pixels from {Path(src).name}, {fmt}" + (f", rows padded to {pw}" if pw != w else "")
    flat = [v for row in pix for v in row]
    wide = fmt != "clut8"
    if lang == "bin":
        return (b"".join(struct.pack(">H", v) for v in flat) if wide else bytes(flat)), None
    if lang == "jc":
        if wide:
            longs = [(flat[i] << 16) | flat[i + 1] for i in range(0, len(flat), 2)]
        else:
            longs = [int.from_bytes(bytes(flat[i:i + 4]), "big") for i in range(0, len(flat), 4)]
        lines = [f"// {head}; generated by jagimg.py", f"const {name}_w = {pw};", f"const {name}_h = {h};"]
        lines.append(f"data {name}: dram u32[{len(longs)}] = {{")
        for i in range(0, len(longs), 8):
            lines.append("    " + ", ".join(f"${v:08X}" for v in longs[i:i + 8]) + ",")
        lines[-1] = lines[-1].rstrip(",")
        lines.append("};")
        if pal:
            pl = pal + [0] * (len(pal) & 1)
            lines.append(f"data {name}_pal: dram u32[{len(pl) // 2}] = {{")
            for i in range(0, len(pl), 16):
                lines.append("    " + ", ".join(f"${(pl[j] << 16) | pl[j + 1]:08X}" for j in range(i, min(i + 16, len(pl)), 2)) + ",")
            lines[-1] = lines[-1].rstrip(",")
            lines.append("};")
        return "\n".join(lines) + "\n", None
    if lang == "c":
        typ = "uint16_t" if wide else "uint8_t"
        fmtv = (lambda v: f"0x{v:04X}") if wide else (lambda v: f"0x{v:02X}")
        per = 12 if wide else 16
        lines = [f"/* {head}; generated by jagimg.py */", "#include <stdint.h>",
                 f"#define {name}_W {pw}", f"#define {name}_H {h}",
                 f"static const {typ} {name}[{len(flat)}] __attribute__((aligned(8))) = {{"]
        for i in range(0, len(flat), per):
            lines.append("    " + ", ".join(fmtv(v) for v in flat[i:i + per]) + ",")
        lines.append("};")
        if pal:
            lines.append(f"static const uint16_t {name}_pal[{len(pal)}] = {{")
            for i in range(0, len(pal), 12):
                lines.append("    " + ", ".join(f"0x{v:04X}" for v in pal[i:i + 12]) + ",")
            lines.append("};")
        return "\n".join(lines) + "\n", None
    # asm
    d = ".dc.w" if wide else ".dc.b"
    fmtv = (lambda v: f"${v:04X}") if wide else (lambda v: f"${v:02X}")
    per = 12 if wide else 16
    lines = [f"; {head}; generated by jagimg.py", f"{name}_W\t.equ\t{pw}", f"{name}_H\t.equ\t{h}", "\t.phrase",
             f"{name}::"]
    for i in range(0, len(flat), per):
        lines.append(f"\t{d}\t" + ",".join(fmtv(v) for v in flat[i:i + per]))
    if pal:
        lines += ["\t.phrase", f"{name}_pal::"]
        for i in range(0, len(pal), 12):
            lines.append("\t.dc.w\t" + ",".join(f"${v:04X}" for v in pal[i:i + 12]))
    return "\n".join(lines) + "\n", None


def ident(s):
    out = "".join(c if c.isalnum() or c == "_" else "_" for c in s)
    return out if out and not out[0].isdigit() else "img_" + out


def main(argv=None):
    ap = argparse.ArgumentParser(description="PNG -> Jaguar pixels (rgb16, cry16, clut8) for jc, C, assembler")
    ap.add_argument("png")
    ap.add_argument("--format", choices=["rgb16", "cry16", "clut8"], default="rgb16")
    ap.add_argument("--lang", choices=["jc", "c", "asm", "bin"], default="jc")
    ap.add_argument("--name")
    ap.add_argument("--out")
    ap.add_argument("--key", help="transparent colour RRGGBB")
    ap.add_argument("--align", type=int)
    a = ap.parse_args(argv)
    src = Path(a.png)
    try:
        w, h, rows = read_png(src)
    except (OSError, ValueError, KeyError, zlib.error) as e:
        sys.exit(f"jagimg: {e}")
    key = None
    if a.key:
        k = a.key.lstrip("#$")
        key = (int(k[0:2], 16), int(k[2:4], 16), int(k[4:6], 16))
    name = a.name or ident(src.stem)
    pix, pw, pal = convert(rows, w, a.format, key, a.align)
    text, _ = emit(name, a.format, a.lang, pix, pw, h, w, pal, src)
    ext = {"jc": ".jc", "c": ".h", "asm": ".s", "bin": ".bin"}[a.lang]
    out = Path(a.out) if a.out else src.with_name(name + ext)
    if isinstance(text, bytes):
        out.write_bytes(text)
    else:
        out.write_text(text, encoding="utf-8", newline="\n")
    extra = f", palette {len(pal)} colours" if pal else ""
    print(f"jagimg: {src.name} {w} x {h} -> {out} ({a.format}, {pw} x {h}{extra})")


if __name__ == "__main__":
    main()
