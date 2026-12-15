"""Writes the OBJ models of the 3D examples (own designs): examples/house.obj, tree.obj, field.obj and village.mtl, and
for the textures cottage.obj, crate.obj, street.mtl with their pictures front.png, bricks.png, tiles.png, crate.png.
python tests/village_models.py [DIR]"""
import math
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from jagimg import write_png  # noqa: E402

out = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "examples"

MTL = """# colours of the 3D example (village.jc)
newmtl wall
Kd 0.92 0.84 0.62
newmtl wall2
Kd 0.80 0.55 0.40
newmtl roof
Kd 0.70 0.18 0.12
newmtl gable
Kd 0.85 0.75 0.55
newmtl trunk
Kd 0.45 0.28 0.12
newmtl leaves
Kd 0.15 0.60 0.18
newmtl grass
Kd 0.30 0.62 0.25
newmtl grass2
Kd 0.24 0.52 0.20
"""


def write(name, verts, faces):
    lines = [f"# {name}: own model for the 3D example (tests/village_models.py)", "mtllib village.mtl"]
    lines += [f"v {x:g} {y:g} {z:g}" for x, y, z in verts]
    cur = None
    for mat, idx in faces:
        if mat != cur:
            lines.append(f"usemtl {mat}")
            cur = mat
        lines.append("f " + " ".join(str(i + 1) for i in idx))
    (out / f"{name}.obj").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


def house():
    # box 400 x 240 x 320 (OBJ: y up, z toward the viewer), roof ridge along x
    w, h, d, rh, ov = 200, 240, 160, 150, 20
    v = [(-w, 0, d), (w, 0, d), (w, h, d), (-w, h, d), (-w, 0, -d), (w, 0, -d), (w, h, -d), (-w, h, -d)]
    v += [(-w - ov, h, d + ov), (w + ov, h, d + ov), (w + ov, h, -d - ov), (-w - ov, h, -d - ov),
          (-w - ov, h + rh, 0), (w + ov, h + rh, 0), (-w, h + rh - 20, 0), (w, h + rh - 20, 0)]
    f = [("wall", [0, 1, 2, 3]), ("wall", [5, 4, 7, 6]), ("wall2", [4, 0, 3, 7]), ("wall2", [1, 5, 6, 2])]
    # roof: two slopes, the underside of the eaves, gables
    f += [("roof", [8, 9, 13, 12]), ("roof", [10, 11, 12, 13]), ("roof", [11, 10, 9, 8])]
    f += [("gable", [7, 3, 14]), ("gable", [2, 6, 15])]
    return v, f


def tree():
    v, f = [], []
    s, th = 18, 90
    v += [(-s, 0, s), (s, 0, s), (s, th, s), (-s, th, s), (-s, 0, -s), (s, 0, -s), (s, th, -s), (-s, th, -s)]
    f += [("trunk", [0, 1, 2, 3]), ("trunk", [5, 4, 7, 6]), ("trunk", [4, 0, 3, 7]), ("trunk", [1, 5, 6, 2])]
    n, r, top = 8, 110, 380
    base = len(v)
    for k in range(n):
        a = 2 * math.pi * (k + 0.5) / n
        v.append((round(r * math.cos(a)), th - 10, round(r * math.sin(a))))
    v.append((0, top, 0))
    tip = len(v) - 1
    for k in range(n):
        a, b = base + k, base + (k + 1) % n
        f.append(("leaves", [b, a, tip]))
    f.append(("leaves", [base + k for k in range(n)]))
    return v, f


def field():
    # 4 x 4 squares of 512 units, a checkerboard in two greens, the top at y = 0
    v, f = [], []
    for j in range(5):
        for i in range(5):
            v.append((-1024 + 512 * i, 0, -1024 + 512 * j))
    for j in range(4):
        for i in range(4):
            a = j * 5 + i
            f.append(("grass" if (i + j) % 2 == 0 else "grass2", [a, a + 5, a + 6, a + 1]))
    return v, f


STREET = """# materials of the textured 3D example (street.jc)
newmtl front
Kd 1 1 1
map_Kd front.png
newmtl bricks
Kd 1 1 1
map_Kd bricks.png
newmtl tiles
Kd 1 1 1
map_Kd tiles.png
newmtl crate
Kd 1 1 1
map_Kd crate.png
newmtl eaves
Kd 0.35 0.22 0.14
"""


def noise(x, y, k):
    return ((x * 73 + y * 151 + k * 31 + x * y * 7) * 2654435761 >> 13) % 17 - 8


def shade(c, d):
    return tuple(max(0, min(255, v + d)) for v in c) + (255,)


def bricks(x, y):
    row = y // 8
    bx = (x + (8 if row % 2 else 0)) % 64
    if y % 8 == 7 or bx % 16 == 15:
        return shade((176, 168, 152), noise(x, y, 1) // 2)
    return shade((168, 72, 48), noise(bx // 16, row, 2) * 3 + noise(x, y, 3))


def tiles(x, y):
    row = y // 8
    bx = (x + (4 if row % 2 else 0)) % 64
    edge = 40 if y % 8 == 7 or bx % 8 == 0 else 0
    return shade((120, 44, 40), noise(bx // 8, row, 4) * 2 + (y % 8) * 4 - edge)


def front(x, y):
    # 64 x 38 (400 x 240 units): a door, two windows, a stone base
    if 26 <= x < 38 and y >= 14:
        if x in (26, 37) or y == 14:
            return (232, 224, 200, 255)
        return (240, 208, 64, 255) if (x, y) == (35, 26) else shade((56, 92, 56), -24 if x % 4 == 0 else 0)
    for wx in (7, 45):
        if wx <= x < wx + 12 and 10 <= y < 24:
            if x in (wx, wx + 11, wx + 5, wx + 6) or y in (10, 23, 16):
                return (232, 224, 200, 255)
            return shade((96, 148, 200), (x - wx - y + 10) * 4)
    if y >= 33:
        return shade((112, 112, 108), noise(x // 5, y // 3, 5) * 2)
    return shade((224, 204, 156), noise(x, y, 6) // 2)


def crate(x, y):
    if x < 7 or x >= 57 or y < 7 or y >= 57:
        nail = (x % 57 in (3, 60 - 57) and y % 57 == 3)
        return (72, 72, 76, 255) if nail else shade((176, 124, 64), noise(x // 9, y // 9, 7))
    if abs(x - y) < 5:
        return shade((184, 132, 72), -30 if abs(x - y) == 4 else noise(x, y, 8) // 2)
    return shade((140, 92, 44), -36 if y % 10 == 9 else noise(x // 12, y // 10, 9))


def cottage():
    """the house of village.jc with texture coordinates: bricks and roof tiles repeat, the gables
    close the roof (no overhang at the sides)"""
    v, _ = house()
    v = [(max(-200, min(200, x)), y, z) for x, y, z in v[:14]]
    vt, f = [], []

    def face(mat, idx, uv):
        f.append((mat, [(i, len(vt) + k) for k, i in enumerate(idx)]))
        vt.extend(uv)
    box = [(0, 0), (1, 0), (1, 1), (0, 1)]
    face("front", [0, 1, 2, 3], box)
    for idx, u in (([5, 4, 7, 6], 2), ([4, 0, 3, 7], 1.6), ([1, 5, 6, 2], 1.6)):
        face("bricks", idx, [(x * u, y * 1.2) for x, y in box])
    for idx in ([8, 9, 13, 12], [10, 11, 12, 13]):
        face("tiles", idx, [(x * 3, y * 2) for x, y in box])
    face("eaves", [11, 10, 9, 8], box)
    for idx in ([11, 8, 12], [9, 10, 13]):
        face("bricks", idx, [(0, 0.2), (1.6, 0.2), (0.8, 0.85)])
    return v, vt, f


def crate_box():
    s = 60
    v = [(-s, 0, s), (s, 0, s), (s, 2 * s, s), (-s, 2 * s, s), (-s, 0, -s), (s, 0, -s), (s, 2 * s, -s), (-s, 2 * s, -s)]
    f = [("crate", [(i, k) for k, i in enumerate(idx)]) for idx in
         ([0, 1, 2, 3], [5, 4, 7, 6], [4, 0, 3, 7], [1, 5, 6, 2], [3, 2, 6, 7])]
    return v, [(0, 0), (1, 0), (1, 1), (0, 1)], f


def write_textured(name, verts, uvs, faces):
    lines = [f"# {name}: own model for the textured 3D example (tests/village_models.py)", "mtllib street.mtl"]
    lines += [f"v {x:g} {y:g} {z:g}" for x, y, z in verts] + [f"vt {u:g} {w:g}" for u, w in uvs]
    cur = None
    for mat, cs in faces:
        if mat != cur:
            lines.append(f"usemtl {mat}")
            cur = mat
        lines.append("f " + " ".join(f"{i + 1}/{t + 1}" for i, t in cs))
    (out / f"{name}.obj").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")


if __name__ == "__main__":
    out.mkdir(parents=True, exist_ok=True)
    (out / "village.mtl").write_text(MTL, encoding="utf-8", newline="\n")
    for name, fn in (("house", house), ("tree", tree), ("field", field)):
        write(name, *fn())
    (out / "street.mtl").write_text(STREET, encoding="utf-8", newline="\n")
    write_textured("cottage", *cottage())
    write_textured("crate", *crate_box())
    for name, fn, w, h in (("front", front, 64, 38), ("bricks", bricks, 64, 64), ("tiles", tiles, 64, 32),
                           ("crate", crate, 64, 64)):
        write_png(out / f"{name}.png", w, h, [[fn(x, y) for x in range(w)] for y in range(h)])
