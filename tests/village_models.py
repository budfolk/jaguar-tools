"""Writes the OBJ models of the 3D example (own designs): examples/house.obj, tree.obj, field.obj and village.mtl.
python tests/village_models.py [DIR]"""
import math
import sys
from pathlib import Path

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


if __name__ == "__main__":
    out.mkdir(parents=True, exist_ok=True)
    (out / "village.mtl").write_text(MTL, encoding="utf-8", newline="\n")
    for name, fn in (("house", house), ("tree", tree), ("field", field)):
        write(name, *fn())
