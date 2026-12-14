"""jagobj.py: a Wavefront OBJ model to jc data for the built-in 3D camera.

python tools/jagobj.py MODEL.obj [--name N] [--scale S | --fit U] [--colour RRGGBB] [-o OUT.jc]

Reads corners (`v`), faces (`f`, also with /vt/vn and negative numbers) and colours from `usemtl` with the `Kd` of the
material file named by `mtllib` (or `--colour`). OBJ is right-handed with z toward the viewer; the camera's world
has z into the screen, so z is mirrored (the model looks the same). Corners are rounded to whole units after
--scale (or scaled so that the largest coordinate is --fit units) and must stay within +-16383 (MAC chain, 16 bits).
Faces with more than four corners become a fan of quads and a triangle; quads that are not flat or not convex
become two triangles; faces without area are dropped. Normals: Newell's method from the rounded corners, length
16384 (2.14).

Output (`data N: dram i32[...]`): [0] corners, [1] faces, [2] radius, [3] 0; four longs per corner (x, y, z, 0);
ten per face: [0] 3 or 4, [1] colour rgb16 (red 15..11, blue 10..6, green 5..0), [2..5] corner numbers,
[6..8] normal, [9] normal . first corner. Also `const N_faces` and `const N_corners`.
"""
import argparse
import math
import os
import sys


def rgb16(r, g, b):
    """r, g, b 0..1 to Jaguar RGB16: red 5 bits 15..11, blue 5 bits 10..6, green 6 bits 5..0."""
    def q(v, bits):
        return max(0, min((1 << bits) - 1, int(round(v * ((1 << bits) - 1)))))
    return (q(r, 5) << 11) | (q(b, 5) << 6) | q(g, 6)


def read_mtl(path):
    mats, cur = {}, None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            p = line.split()
            if not p:
                continue
            if p[0] == "newmtl":
                cur = " ".join(p[1:])
                mats[cur] = (0.8, 0.8, 0.8)
            elif p[0] == "Kd" and cur is not None:
                mats[cur] = tuple(float(x) for x in p[1:4])
    return mats


def read_obj(path, default):
    verts, faces, mats, col = [], [], {}, default
    base = os.path.dirname(os.path.abspath(path))
    with open(path, encoding="utf-8", errors="replace") as f:
        for n, line in enumerate(f, 1):
            p = line.split()
            if not p or p[0].startswith("#"):
                continue
            if p[0] == "v":
                verts.append(tuple(float(x) for x in p[1:4]))
            elif p[0] == "f":
                idx = []
                for w in p[1:]:
                    i = int(w.split("/")[0])
                    idx.append(i - 1 if i > 0 else len(verts) + i)
                if any(i < 0 or i >= len(verts) for i in idx):
                    sys.exit(f"{path}:{n}: corner number outside the list")
                faces.append((idx, col))
            elif p[0] == "mtllib":
                mats.update(read_mtl(os.path.join(base, " ".join(p[1:]))))
            elif p[0] == "usemtl":
                name = " ".join(p[1:])
                if name not in mats:
                    sys.exit(f"{path}:{n}: material {name} not in the material file")
                col = rgb16(*mats[name])
    return verts, faces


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


def convert(verts, faces, scale):
    # mirror z (OBJ: toward the viewer; camera world: into the screen), round to whole units
    pts = [(round(x * scale), round(y * scale), round(-z * scale)) for x, y, z in verts]
    big = max((max(abs(c) for c in p) for p in pts), default=0)
    if big > 16383:
        sys.exit(f"a corner lies {big} units from the centre; at most 16383 (use --scale or --fit)")
    out = []
    for idx, col in faces:
        for q in split(idx, pts):
            # outward normal of the OBJ face; the mirror turns the corner order around, so the sign flips
            n = newell([pts[i] for i in q])
            n = (-n[0], -n[1], -n[2])
            ln = math.sqrt(dot(n, n))
            if ln == 0:
                continue
            nn = tuple(int(round(16384 * c / ln)) for c in n)
            out.append((q, col, nn, dot(nn, pts[q[0]])))
    used = sorted({i for q, _, _, _ in out for i in q})
    remap = {old: new for new, old in enumerate(used)}
    pts = [pts[i] for i in used]
    out = [([remap[i] for i in q], col, nn, d) for q, col, nn, d in out]
    radius = int(math.ceil(max((math.sqrt(dot(p, p)) for p in pts), default=0)))
    return pts, out, radius


def jc_text(name, src, pts, faces, radius):
    words = [len(pts), len(faces), radius, 0]
    for p in pts:
        words += [p[0], p[1], p[2], 0]
    for q, col, nn, d in faces:
        words += [len(q), col] + (q + [0])[:4] + list(nn) + [d]
    lines = [f"// {name}: {len(pts)} corners, {len(faces)} faces, radius {radius} (tools/jagobj.py {src})",
             f"const {name}_corners = {len(pts)};", f"const {name}_faces = {len(faces)};",
             f"data {name}: dram i32[{len(words)}] = {{"]
    rows = [words[:4]] + [words[4 + 4 * i: 8 + 4 * i] for i in range(len(pts))]
    base = 4 + 4 * len(pts)
    rows += [words[base + 10 * i: base + 10 * i + 10] for i in range(len(faces))]
    for i, r in enumerate(rows):
        lines.append("    " + ", ".join(str(w) for w in r) + ("," if i + 1 < len(rows) else ""))
    lines.append("};")
    return "\n".join(lines) + "\n"


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("obj")
    ap.add_argument("--name", help="name of the data (default: the file name)")
    ap.add_argument("--scale", type=float, default=None, help="units per OBJ unit")
    ap.add_argument("--fit", type=int, default=None, help="scale so that the largest coordinate is this many units")
    ap.add_argument("--colour", default="C0C0C0", help="colour of faces without material (RRGGBB)")
    ap.add_argument("-o", "--out", help="output .jc (default: standard output)")
    a = ap.parse_args()
    c = int(a.colour, 16)
    verts, faces = read_obj(a.obj, rgb16(((c >> 16) & 255) / 255, ((c >> 8) & 255) / 255, (c & 255) / 255))
    if not faces:
        sys.exit(f"{a.obj}: no faces")
    scale = a.scale if a.scale is not None else 1.0
    if a.fit is not None:
        big = max(max(abs(x) for x in v) for v in verts)
        scale = a.fit / big if big else 1.0
    name = a.name or os.path.splitext(os.path.basename(a.obj))[0].replace("-", "_")
    pts, out, radius = convert(verts, faces, scale)
    text = jc_text(name, os.path.basename(a.obj), pts, out, radius)
    if a.out:
        with open(a.out, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)
    else:
        sys.stdout.write(text)
    print(f"{name}: {len(pts)} corners, {len(out)} faces, radius {radius}", file=sys.stderr)


if __name__ == "__main__":
    main()
