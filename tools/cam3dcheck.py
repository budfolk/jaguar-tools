"""3D acceptance: builds small jc programs with the built-in camera (lib/jc/camera.jc), runs them in jagrun and
compares the pictures pixel by pixel with tools/cam3dmodel.py: a turned cube, the village of examples/village.jc
(field, house, trees) from above, the camera so close to the house that walls and the field cross the near plane and
the guard band, and the camera low over the field (the field reaches the horizon). Every scene must actually need
what it tests: the check counts clipped polygons and polygons whose order matters in the model.
Also checks that jagobj.py makes examples/village_data.jc again from the OBJ files.

Usage: python tools/cam3dcheck.py [--work DIR] [--keep]      jagrun from $JAGRUN, bin/ beside tools/ or build/release
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
EX = HERE.parent / "examples"
sys.path.insert(0, str(HERE))
import jagobj  # noqa: E402
from cam3dmodel import render  # noqa: E402
from jagimg import read_png, rgb16_to_rgb  # noqa: E402

SW, SH, FOCAL = 320, 240, 160
SKY = 0x18C6

CUBE = """v -1 -1 -1
v 1 -1 -1
v 1 1 -1
v -1 1 -1
v -1 -1 1
v 1 -1 1
v 1 1 1
v -1 1 1
f 5 6 7 8
f 2 1 4 3
f 1 5 8 4
f 6 2 3 7
f 8 7 3 4
f 1 2 6 5
"""

# name: camera (x, y, z, yaw, pitch), objects [(model, x, y, z, yaw)]
SCENES = {
    "cube": ((0, 150, -600, 0, 240), [("cube", 0, 0, 0, 40)]),
    "village": ((100, 260, -1300, 10, 244), [("field", 0, 0, 0, 0), ("house", 0, 0, 300, 20), ("tree", -520, 0, 120, 0),
                                            ("tree", 470, 0, -160, 30), ("house", -300, 0, 900, 200)]),
    "near": ((330, 120, 40, 232, 250), [("field", 0, 0, 0, 0), ("house", 0, 0, 300, 20), ("tree", -520, 0, 120, 0),
                                        ("tree", 470, 0, -160, 30)]),
    "low": ((0, 30, -1400, 6, 0), [("field", 0, 0, 0, 0), ("tree", -200, 0, 600, 0), ("house", 300, 0, 200, 64)]),
}


def find_jagrun():
    for c in [os.environ.get("JAGRUN"), HERE.parent / "bin" / "jagrun.exe", HERE.parent / "bin" / "jagrun",
              HERE.parent / "build" / "release" / "jagrun.exe", HERE.parent / "build" / "release" / "jagrun"]:
        if c and Path(c).exists():
            return Path(c)
    sys.exit("cam3dcheck: jagrun not found (set JAGRUN)")


def model_words(path, scale=1.0, colour="C0C0C0"):
    c = int(colour, 16)
    v, f = jagobj.read_obj(str(path), jagobj.rgb16(((c >> 16) & 255) / 255, ((c >> 8) & 255) / 255, (c & 255) / 255))
    pts, out, r = jagobj.convert(v, f, scale)
    words = [len(pts), len(out), r, 0]
    for p in pts:
        words += [p[0], p[1], p[2], 0]
    for q, col, nn, d in out:
        words += [len(q), col] + (q + [0])[:4] + list(nn) + [d]
    return pts, out, r, words


def program(scene):
    (cx, cy, cz, yaw, pitch), objs = SCENES[scene]
    lines = ["screen scr: 320 x 240 rgb16;", f"camera cam: focal {FOCAL};", 'import "models.jc";', "",
             "gpu fn main() -> u32 {", "    var done: u32 = 0;", "    frame {", "        if done == 0 {",
             f"            blit_fill(scr, 38400, ${SKY:04X}{SKY:04X});",
             f"            cam_look({cx}, {cy}, {cz}, {yaw}, {pitch});"]
    for m, x, y, z, w in objs:
        if m == "field":
            lines.append(f"            cam_floor({m}, {x}, {y}, {z});")
        else:
            lines.append(f"            cam_model({m}, {x}, {y}, {z}, {w});")
    lines += ["            cam_draw(scr);", "            done = 1;", "        }", "    }", "    return 0;", "}"]
    return "\n".join(lines) + "\n"


def compare(name, shot, model):
    """jagrun's picture starts one line above the first screen line: row 0 is black, row y + 1 is line y"""
    w, h, rows = read_png(shot)
    if (w, h) != (SW, SH):
        sys.exit(f"{name}: picture {w} x {h}, expected {SW} x {SH}")
    bad = [(x, y) for y in range(SH - 1) for x in range(SW) if rows[y + 1][x][:3] != rgb16_to_rgb(model[y * SW + x])]
    if bad:
        x, y = bad[0]
        sys.exit(f"{name}: {len(bad)} of {SW * (SH - 1)} pixels differ, first at {x},{y}: jagrun {rows[y + 1][x][:3]}, "
                 f"model {rgb16_to_rgb(model[y * SW + x])}")
    return SW * (SH - 1)


def main():
    args = sys.argv[1:]
    work = Path(args[args.index("--work") + 1]) if "--work" in args else Path(tempfile.mkdtemp(prefix="cam3dcheck"))
    work.mkdir(parents=True, exist_ok=True)
    (work / "cube.obj").write_text(CUBE, encoding="utf-8")
    words, text = {}, []
    for name, path, scale in (("cube", work / "cube.obj", 100.0), ("house", EX / "house.obj", 1.0),
                              ("tree", EX / "tree.obj", 1.0), ("field", EX / "field.obj", 1.0)):
        pts, out, r, w = model_words(path, scale)
        words[name] = w
        text.append(jagobj.jc_text(name, path.name, pts, out, r))
    (work / "models.jc").write_text("\n".join(text), encoding="utf-8", newline="\n")
    # the example's data must come from the OBJ files
    data = ""
    for m in ("field", "house", "tree"):
        r = subprocess.run([sys.executable, str(HERE / "jagobj.py"), str(EX / f"{m}.obj")], capture_output=True, text=True)
        if r.returncode:
            sys.exit("cam3dcheck: jagobj.py failed\n" + r.stdout + r.stderr)
        data += r.stdout
    if data != (EX / "village_data.jc").read_text(encoding="utf-8"):
        sys.exit("cam3dcheck: jagobj.py does not make examples/village_data.jc again")
    print("data: jagobj.py makes examples/village_data.jc again byte for byte")
    jr = find_jagrun()
    total = 0
    for scene in SCENES:
        src = work / f"{scene}.jc"
        src.write_text(program(scene), encoding="utf-8", newline="\n")
        r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(src)], capture_output=True, text=True)
        if r.returncode:
            sys.exit(f"cam3dcheck: {scene}: build failed\n" + r.stdout + r.stderr)
        shot = work / f"{scene}.png"
        r = subprocess.run([str(jr), str(work / "build" / f"{scene}.cof"), "--frames", "30", "--shot", str(shot)],
                           capture_output=True, text=True)
        if r.returncode or not shot.exists():
            sys.exit(f"cam3dcheck: {scene}: jagrun failed\n{r.stdout}{r.stderr}")
        cam, objs = SCENES[scene]
        img = [SKY] * (SW * SH)
        stats = {}
        n = render(img, SW, SH, cam, [(words[m], x, y, z, 256 if m == "field" else w) for m, x, y, z, w in objs], FOCAL,
                   stats=stats)
        total += compare(scene, shot, img)
        print(f"{scene}: all {SW * (SH - 1)} pixels equal to the model ({n} polygons, {stats['clipped']} clipped, "
              f"{stats['near']} at the near plane)")
    # the example: the last picture of the flight
    (work / "village.jc").write_text((EX / "village.jc").read_text(encoding="utf-8"), encoding="utf-8", newline="\n")
    (work / "village_data.jc").write_text(data, encoding="utf-8", newline="\n")
    r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(work / "village.jc")], capture_output=True, text=True)
    if r.returncode:
        sys.exit("cam3dcheck: village.jc: build failed\n" + r.stdout + r.stderr)
    shot = work / "village_end.png"
    r = subprocess.run([str(jr), str(work / "build" / "village.cof"), "--frames", "1200", "--shot", str(shot)],
                       capture_output=True, text=True)
    if r.returncode or not shot.exists():
        sys.exit(f"cam3dcheck: village.jc: jagrun failed\n{r.stdout}{r.stderr}")
    img = [0x672C] * (SW * SH)
    stats = {}
    n = render(img, SW, SH, village_camera(299), village_objects(words), FOCAL, stats=stats)
    total += compare("village.jc", shot, img)
    print(f"village.jc: last picture of the flight, all {SW * (SH - 1)} pixels equal to the model ({n} polygons, "
          f"{stats['clipped']} clipped, {stats['near']} at the near plane)")
    print(f"cam3dcheck: {len(SCENES) + 1} pictures, {total} pixels equal")


def village_camera(n):
    """the flight of examples/village.jc in pass n"""
    from cam3dmodel import SIN, imul16
    r = 1500 - 3 * n
    yaw = n & 255
    return (-(imul16(SIN[yaw], r) >> 14), 420 - (n >> 1), 300 - (imul16(SIN[(yaw + 64) & 255], r) >> 14), yaw, 248)


def village_objects(words):
    houses = [(0, 300, 20), (-450, 820, 200), (600, 700, 100), (-650, -200, 64)]
    trees = [(-520, 120, 0), (470, -160, 30), (250, 1100, 0), (-200, -700, 0), (820, 200, 0), (-900, 500, 0)]
    return ([(words["field"], 0, 0, 300, 256)] + [(words["house"], x, 0, z, w) for x, z, w in houses] +
            [(words["tree"], x, 0, z, w) for x, z, w in trees])


if __name__ == "__main__":
    main()
