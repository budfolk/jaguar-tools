"""jagobj.py: Wavefront OBJ models to jc data for the built-in 3D camera.

python tools/jagobj.py MODEL.obj [MORE.obj ...] [--name N] [--scale S | --fit U] [--colour RRGGBB] [--split U]
                       [--tex W] [--shades N] [--textures NAME] [--no-textures] [-o OUT.jc]

Reads corners (`v`), faces (`f`, also with /vt/vn and negative numbers) and colours from `usemtl` with the `Kd` of the
material file named by `mtllib` (or `--colour`). OBJ is right-handed with z toward the viewer; the camera's world
has z into the screen, so z is mirrored (the model looks the same). Corners are rounded to whole units after
--scale (or scaled so that the largest coordinate is --fit units) and must stay within +-16383 (MAC chain, 16 bits).
Faces with more than four corners become a fan of quads and a triangle; quads that are not flat or not convex
become two triangles; faces without area are dropped. Normals: Newell's method from the rounded corners, length
16384 (2.14). --split U cuts faces until no edge is longer than U units (less distortion in textures close to the
camera, better depth order).

Textures: materials with `map_Kd FILE.png` and faces with `vt` numbers. All models of one call share one table (each
picture once), so convert the models of a program together. Every picture is scaled to W pixels (32, 64, 128 or 256,
default 64; `camera cam: ... textures W;`) and to a height that keeps its shape (at most 256), in rgb16, N times with
brightness 1/N .. 1 (--shades, default 4) for the light. `Kd` does not change a texture; transparent pixels are opaque
here. Where a face repeats its picture (u, v outside 0..1) it is cut along the borders, because the blitter does not
wrap textures.

Output (`data N: dram i32[...]`): [0] corners, [1] faces, [2] radius, [3] 0; four longs per corner (x, y, z, 0);
ten per face: [0] 3 or 4, [1] colour rgb16 (red 15..11, blue 10..6, green 5..0), [2..5] corner numbers,
[6..8] normal, [9] normal . first corner. Also `const N_faces` and `const N_corners`. A model with textures has
[3] = 6 and six more longs per face: [10] place of the texture in the table (bytes), [11] bytes / 8 of one brightness
level (0: face without texture), [12..15] u << 16 | v per corner (8.8, in texels); [1] is then the mean colour.
Table `data NAME: dram u32[...]`: [0] brightness levels, [1] width, [2], [3] 0, then the pictures.
"""
import argparse
import math
import os
import sys

from jagimg import read_png


def rgb16(r, g, b):
    """r, g, b 0..1 to Jaguar RGB16: red 5 bits 15..11, blue 5 bits 10..6, green 6 bits 5..0."""
    def q(v, bits):
        return max(0, min((1 << bits) - 1, int(round(v * ((1 << bits) - 1)))))
    return (q(r, 5) << 11) | (q(b, 5) << 6) | q(g, 6)


def read_mtl(path):
    """material name -> (Kd, PNG file or None)"""
    mats, cur = {}, None
    base = os.path.dirname(os.path.abspath(path))
    with open(path, encoding="utf-8", errors="replace") as f:
        for n, line in enumerate(f, 1):
            p = line.split()
            if not p:
                continue
            if p[0] == "newmtl":
                cur = " ".join(p[1:])
                mats[cur] = ((0.8, 0.8, 0.8), None)
            elif p[0] == "Kd" and cur is not None:
                mats[cur] = (tuple(float(x) for x in p[1:4]), mats[cur][1])
            elif p[0] == "map_Kd" and cur is not None:
                mats[cur] = (mats[cur][0], map_file(base, p[1:], f"{path}:{n}"))
    return mats


def map_file(base, words, where):
    """file name of a map_Kd line; options in front of it (-s 1 1 1, -clamp on ...) change nothing here"""
    count = {"-blendu": 1, "-blendv": 1, "-cc": 1, "-clamp": 1, "-mm": 2, "-o": 3, "-s": 3, "-t": 3, "-texres": 1,
             "-bm": 1, "-boost": 1, "-imfchan": 1, "-type": 1}
    while words and words[0] in count:
        opt, words = words[0], words[1:]
        k = 0
        while k < count[opt] and len(words) > 1 and (k == 0 or is_number(words[0])):
            if opt in ("-s", "-o", "-t") and float(words[0]) != (1.0 if opt == "-s" else 0.0):
                sys.exit(f"{where}: {opt} {words[0]}: moved or scaled textures are not supported, put it into the vt lines")
            words, k = words[1:], k + 1
    name = " ".join(words).replace("\\", "/")
    for c in (os.path.join(base, name), os.path.join(base, os.path.basename(name))):
        if os.path.isfile(c):
            if not c.lower().endswith(".png"):
                sys.exit(f"{where}: {name}: only PNG pictures, please convert it")
            return os.path.normpath(c)
    sys.exit(f"{where}: picture {name} not found")


def is_number(w):
    try:
        float(w)
        return True
    except ValueError:
        return False


def read_obj(path, default, maps=None):
    """corners and faces [(corner numbers, colour)]. With maps (a dict) faces with a texture are (corner numbers,
    colour, [(u, v)], file) and maps gets the files in order of use."""
    verts, uvs, faces, mats, col, pic = [], [], [], {}, default, None
    base = os.path.dirname(os.path.abspath(path))
    with open(path, encoding="utf-8", errors="replace") as f:
        for n, line in enumerate(f, 1):
            p = line.split()
            if not p or p[0].startswith("#"):
                continue
            if p[0] == "v":
                verts.append(tuple(float(x) for x in p[1:4]))
            elif p[0] == "vt":
                uvs.append((float(p[1]), float(p[2]) if len(p) > 2 else 0.0))
            elif p[0] == "f":
                idx, uv = [], []
                for w in p[1:]:
                    q = w.split("/")
                    i = int(q[0])
                    idx.append(i - 1 if i > 0 else len(verts) + i)
                    if len(q) > 1 and q[1]:
                        i = int(q[1])
                        i = i - 1 if i > 0 else len(uvs) + i
                        if i < 0 or i >= len(uvs):
                            sys.exit(f"{path}:{n}: texture corner number outside the list")
                        uv.append(uvs[i])
                if any(i < 0 or i >= len(verts) for i in idx):
                    sys.exit(f"{path}:{n}: corner number outside the list")
                if pic is not None and maps is not None and len(uv) == len(idx):
                    maps.setdefault(pic, None)
                    faces.append((idx, col, uv, pic))
                else:
                    faces.append((idx, col))
            elif p[0] == "mtllib":
                mats.update(read_mtl(os.path.join(base, " ".join(p[1:]))))
            elif p[0] == "usemtl":
                name = " ".join(p[1:])
                if name not in mats:
                    sys.exit(f"{path}:{n}: material {name} not in the material file")
                col, pic = rgb16(*mats[name][0]), mats[name][1]
    return verts, faces


class Texture:
    """a picture scaled to w pixels (mean over the area of each new pixel) with its brightness levels"""

    def __init__(self, path, w, shades):
        sw, sh, rows = read_png(path)
        h = max(1, min(256, int(round(w * sh / sw))))
        self.path, self.w, self.h = path, w, h
        px = scale_picture(sw, sh, rows, w, h)
        n = w * h
        self.mean = rgb16(*(sum(p[c] for p in px) / (255.0 * n) for c in range(3)))
        self.levels = [[rgb16(*(p[c] * (k + 1) / (255.0 * shades) for c in range(3))) for p in px]
                       for k in range(shades)]
        self.size = 2 * n          # bytes per level
        self.offset = 0


def scale_picture(sw, sh, rows, w, h):
    def weights(a, b):
        out = []
        for i in range(b):
            lo, hi = i * a / b, (i + 1) * a / b
            out.append([(k, min(hi, k + 1) - max(lo, k)) for k in range(int(lo), min(a, int(math.ceil(hi))))
                        if min(hi, k + 1) - max(lo, k) > 1e-9])
        return out
    xs, ys = weights(sw, w), weights(sh, h)
    out = []
    for wy in ys:
        for wx in xs:
            t = [0.0, 0.0, 0.0]
            s = 0.0
            for y, fy in wy:
                for x, fx in wx:
                    p = rows[y][x]
                    s += fx * fy
                    for c in range(3):
                        t[c] += p[c] * fx * fy
            out.append(tuple(c / s for c in t))
    return out


def sub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def dot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def newell(pts):
    nx = ny = nz = 0
    for i, a in enumerate(pts):
        b = pts[(i + 1) % len(pts)]
        nx += (a[1] - b[1]) * (a[2] + b[2])
        ny += (a[2] - b[2]) * (a[0] + b[0])
        nz += (a[0] - b[0]) * (a[1] + b[1])
    return (nx, ny, nz)


def flat_convex(pts):
    """a quad that is flat (fourth corner within half a unit of the plane) and convex"""
    n = newell(pts)
    ln = math.sqrt(dot(n, n))
    if ln == 0:
        return False
    for p in pts:
        if abs(dot(n, sub(p, pts[0]))) / ln > 0.5:
            return False
    for i in range(4):
        c = cross(sub(pts[(i + 1) % 4], pts[i]), sub(pts[(i + 2) % 4], pts[(i + 1) % 4]))
        if dot(c, n) <= 0:
            return False
    return True


def split(idx, pts):
    """corner lists of 3 or 4 for one OBJ face"""
    if len(idx) == 3:
        return [idx]
    if len(idx) == 4:
        if flat_convex([pts[i] for i in idx]):
            return [idx]
        # two triangles over the shorter diagonal
        a, b, c, d = idx
        d1 = dot(sub(pts[a], pts[c]), sub(pts[a], pts[c]))
        d2 = dot(sub(pts[b], pts[d]), sub(pts[b], pts[d]))
        return [[a, b, c], [a, c, d]] if d1 <= d2 else [[a, b, d], [b, c, d]]
    out, k = [], 1
    while k + 2 < len(idx):
        out += split([idx[0], idx[k], idx[k + 1], idx[k + 2]], pts)
        k += 2
    if k + 2 == len(idx):
        out.append([idx[0], idx[k], idx[k + 1]])
    return out


def lerp(a, b, t):
    return tuple(x + (y - x) * t for x, y in zip(a, b))


def cut(poly, axis, at):
    """a polygon of (x, y, z, u, v) corners cut at coordinate `axis` = at: the parts below and above"""
    low, high = [], []
    for i, p in enumerate(poly):
        q = poly[(i + 1) % len(poly)]
        dp, dq = p[axis] - at, q[axis] - at
        if abs(dp) < 1e-6:
            dp = 0.0
        if abs(dq) < 1e-6:
            dq = 0.0
        if dp <= 0:
            low.append(p)
        if dp >= 0:
            high.append(p)
        if dp * dq < 0:
            m = lerp(p, q, dp / (dp - dq))
            m = m[:axis] + (float(at),) + m[axis + 1:]
            low.append(m)
            high.append(m)
    return low, high


def tiles(poly, where):
    """cuts a face where its picture repeats; u, v of every part in 0..1"""
    parts = [poly]
    for axis in (3, 4):
        lo = math.floor(min(p[axis] for p in poly) + 1e-4)
        hi = math.ceil(max(p[axis] for p in poly) - 1e-4)
        if hi - lo > 64:
            sys.exit(f"{where}: a face repeats its picture {hi - lo} times; at most 64, use a picture with more repeats in it")
        for at in range(lo + 1, hi):
            new = []
            for q in parts:
                new += [r for r in cut(q, axis, at) if len(r) >= 3]
            parts = new
    out = []
    for q in parts:
        bu = math.floor(sum(p[3] for p in q) / len(q))
        bv = math.floor(sum(p[4] for p in q) / len(q))
        out.append([p[:3] + (p[3] - bu, p[4] - bv) for p in q])
    return out


def smaller(poly, size):
    """cuts a face with 3 or 4 corners in halves until no edge is longer than size"""
    n = len(poly)
    e = [math.dist(poly[i][:3], poly[(i + 1) % n][:3]) for i in range(n)]
    if max(e) <= size:
        return [poly]
    i = e.index(max(e))
    r = poly[i:] + poly[:i]
    a = lerp(r[0], r[1], 0.5)
    if n == 3:
        return smaller([r[0], a, r[2]], size) + smaller([a, r[1], r[2]], size)
    b = lerp(r[2], r[3], 0.5)
    return smaller([r[0], a, b, r[3]], size) + smaller([a, r[1], r[2], b], size)


def normal(pts):
    """outward normal of the OBJ face in 2.14; the mirror of z turns the corner order around, so the sign flips"""
    n = newell(pts)
    n = (-n[0], -n[1], -n[2])
    ln = math.sqrt(dot(n, n))
    return tuple(int(round(16384 * c / ln)) for c in n) if ln else None


def texel(u, v, tex):
    """u << 16 | v in 8.8 texels, kept half a texel inside the picture (OBJ: v = 0 is the bottom row)"""
    def fix(x, size):
        return int(round(256 * min(max(x * size, 0.5), size - 0.5)))
    return fix(u, tex.w) << 16 | fix(1.0 - v, tex.h)


def convert(verts, faces, scale, textures=None, size=None, where="model"):
    """textures: file -> Texture; size: longest edge in units (--split)"""
    # mirror z (OBJ: toward the viewer; camera world: into the screen), round to whole units
    exact = [(x * scale, y * scale, -z * scale) for x, y, z in verts]
    pts = [tuple(round(c) for c in p) for p in exact]
    big = max((max(abs(c) for c in p) for p in pts), default=0)
    if big > 16383:
        sys.exit(f"a corner lies {big} units from the centre; at most 16383 (use --scale or --fit)")
    textured = any(len(f) > 2 for f in faces)
    places = {}              # rounded place -> number, for corners made by cutting
    for i, p in enumerate(pts):
        places.setdefault(p, i)

    def number(p):
        q = tuple(round(c) for c in p[:3])
        if q not in places:
            places[q] = len(pts)
            pts.append(q)
        return places[q]

    out = []                 # corner numbers, colour, normal, normal . first corner[, texture, u/v per corner]
    for f in faces:
        idx, col = f[0], f[1]
        tex = textures[f[3]] if len(f) > 2 else None
        if tex is None and size is None:
            for q in split(idx, pts):
                nn = normal([pts[i] for i in q])
                if nn:
                    out.append((q, col, nn, dot(nn, pts[q[0]]), None, None))
            continue
        uv = f[2] if tex else [(0.0, 0.0)] * len(idx)
        at = {i: t for i, t in zip(idx, uv)}
        for q in split(idx, pts):
            # the parts of a face keep its normal, so that they get the same light
            nn = normal([pts[i] for i in q])
            if not nn:
                continue
            face = [tuple(float(c) for c in pts[i]) + at[i] for i in q]
            parts = []
            for t in tiles(face, where) if tex else [face]:
                k = 1
                while k + 1 < len(t):          # more than four corners: quads and a triangle
                    parts.append([t[0]] + t[k:k + 3])
                    k += 2
            if size is not None:
                parts = [r for t in parts for r in smaller(t, size)]
            for t in parts:
                num = [number(p) for p in t]
                by = {}
                for i, p in zip(num, t):
                    by.setdefault(i, p)
                num = list(dict.fromkeys(num))
                if len(num) < 3:
                    continue
                for r in split(num, pts):
                    m = newell([pts[i] for i in r])
                    if dot(m, m) == 0:
                        continue
                    words = [texel(by[i][3], by[i][4], tex) for i in r] if tex else None
                    out.append((r, tex.mean if tex else col, nn, dot(nn, pts[r[0]]), tex, words))
    used = sorted({i for f in out for i in f[0]})
    remap = {old: new for new, old in enumerate(used)}
    pts = [pts[i] for i in used]
    if textured:
        out = [([remap[i] for i in q], col, nn, d, tex, w) for q, col, nn, d, tex, w in out]
    else:
        out = [([remap[i] for i in q], col, nn, d) for q, col, nn, d, _, _ in out]
    radius = int(math.ceil(max((math.sqrt(dot(p, p)) for p in pts), default=0)))
    return pts, out, radius


def model_rows(pts, faces, radius):
    """the longs of a model, row by row (header, corners, faces)"""
    textured = bool(faces) and len(faces[0]) > 4
    rows = [[len(pts), len(faces), radius, 6 if textured else 0]] + [[p[0], p[1], p[2], 0] for p in pts]
    for f in faces:
        q, col, nn, d = f[:4]
        r = [len(q), col] + (q + [0])[:4] + list(nn) + [d]
        if textured:
            tex, w = f[4:]
            r += ([tex.offset, tex.size // 8] + (w + [0])[:4]) if tex else [0] * 6
        rows.append(r)
    return rows


def jc_text(name, src, pts, faces, radius):
    rows = model_rows(pts, faces, radius)
    lines = [f"// {name}: {len(pts)} corners, {len(faces)} faces, radius {radius} (tools/jagobj.py {src})",
             f"const {name}_corners = {len(pts)};", f"const {name}_faces = {len(faces)};",
             f"data {name}: dram i32[{sum(len(r) for r in rows)}] = {{"]
    for i, r in enumerate(rows):
        lines.append("    " + ", ".join(str(w) for w in r) + ("," if i + 1 < len(rows) else ""))
    lines.append("};")
    return "\n".join(lines) + "\n"


def load_textures(maps, w, shades):
    """file -> None to file -> Texture, with the places in the table"""
    at = 16
    for path in maps:
        t = maps[path] = Texture(path, w, shades)
        t.offset = at
        at += t.size * shades
    return maps


def table_words(maps, w, shades):
    words = [shades, w, 0, 0]
    for t in maps.values():
        for px in t.levels:
            words += [px[i] << 16 | px[i + 1] for i in range(0, len(px), 2)]
    return words


def table_text(name, maps, w, shades):
    words = table_words(maps, w, shades)
    lines = [f"// {name}: textures for `camera ... textures {w};`, {shades} brightness levels, {4 * len(words)} bytes: " +
             ", ".join(f"{os.path.basename(t.path)} {t.w} x {t.h}" for t in maps.values()),
             f"data {name}: dram u32[{len(words)}] = {{", "    " + ", ".join(str(x) for x in words[:4]) + ","]
    body = [", ".join(f"${x:X}" for x in words[i:i + 16]) for i in range(4, len(words), 16)]
    lines += ["    " + r + ("," if i + 1 < len(body) else "") for i, r in enumerate(body)]
    lines.append("};")
    return "\n".join(lines) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("obj", nargs="+")
    ap.add_argument("--name", help="name of the data (default: the file name; only with one model)")
    ap.add_argument("--scale", type=float, default=None, help="units per OBJ unit")
    ap.add_argument("--fit", type=int, default=None, help="scale each model so that its largest coordinate is this many units")
    ap.add_argument("--colour", default="C0C0C0", help="colour of faces without material (RRGGBB)")
    ap.add_argument("--split", type=int, default=None, help="cut faces until no edge is longer than this many units")
    ap.add_argument("--tex", type=int, default=64, choices=(32, 64, 128, 256), help="texture width in pixels (default 64)")
    ap.add_argument("--shades", type=int, default=4, choices=range(1, 17), metavar="1..16",
                    help="brightness levels per texture (default 4)")
    ap.add_argument("--textures", help="name of the texture table (default: textures)")
    ap.add_argument("--no-textures", action="store_true", help="only the colours (Kd)")
    ap.add_argument("-o", "--out", help="output .jc (default: standard output)")
    a = ap.parse_args()
    if a.name and len(a.obj) > 1:
        sys.exit("--name works with one model only")
    if a.split is not None and a.split < 4:
        sys.exit("--split: at least 4 units")
    c = int(a.colour, 16)
    default = rgb16(((c >> 16) & 255) / 255, ((c >> 8) & 255) / 255, (c & 255) / 255)
    maps = None if a.no_textures else {}
    models = []
    for path in a.obj:
        verts, faces = read_obj(path, default, maps)
        if not faces:
            sys.exit(f"{path}: no faces")
        models.append((path, verts, faces))
    if maps:
        load_textures(maps, a.tex, a.shades)
    text = []
    for path, verts, faces in models:
        scale = a.scale if a.scale is not None else 1.0
        if a.fit is not None:
            big = max(max(abs(x) for x in v) for v in verts)
            scale = a.fit / big if big else 1.0
        name = a.name or os.path.splitext(os.path.basename(path))[0].replace("-", "_")
        pts, out, radius = convert(verts, faces, scale, maps, a.split, path)
        text.append(jc_text(name, os.path.basename(path), pts, out, radius))
        print(f"{name}: {len(pts)} corners, {len(out)} faces, radius {radius}", file=sys.stderr)
    if maps:
        name = a.textures or "textures"
        text.append(table_text(name, maps, a.tex, a.shades))
        size = 16 + sum(t.size for t in maps.values()) * a.shades
        print(f"{name}: {len(maps)} textures {a.tex} wide, {a.shades} brightness levels, {size} bytes; in the program: "
              f"`camera cam: ... textures {a.tex};` and cam_textures({name});", file=sys.stderr)
    if a.out:
        with open(a.out, "w", encoding="utf-8", newline="\n") as f:
            f.write("".join(text))
    else:
        sys.stdout.write("".join(text))


if __name__ == "__main__":
    main()
