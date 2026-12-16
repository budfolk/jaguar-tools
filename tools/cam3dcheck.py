"""3D acceptance: builds small jc programs with the built-in camera (lib/jc/camera.jc), runs them in jagrun and
compares the pictures pixel by pixel with tools/cam3dmodel.py: a turned cube, the village of examples/village.jc
(field, house, trees) from above, the camera so close to the house that walls and the field cross the near plane and
the guard band, and the camera low over the field (the field reaches the horizon). Every scene must actually need
what it tests: the check counts clipped polygons and polygons whose order matters in the model.
The same with textures: a crate, cottages with repeated bricks and tiles beside models in plain colours, a wall
across the near plane, cut faces (--split), and textured models without `textures` in their mean colours.
With a `sound` the geometry works in portions with the mixer in between: the village near the house and the
textured street again with music playing, and the music of examples/street.jc sample by sample against the same program
without cam_draw.
With `ahead` (two lists, Jerry works on the next picture while Tom draws): the camera moves in every pass, and the
third pass must show exactly the picture of the second one.
Also checks that jagobj.py makes examples/village_data.jc and street_data.jc again from the OBJ files.

Usage: python tools/cam3dcheck.py [--work DIR] [--keep]      jagrun from $JAGRUN, bin/ beside tools/ or build/release
"""
import os
import subprocess
import sys
import tempfile
import wave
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

# textured scenes: texture width of the camera declaration (0 = none), camera, objects; "cut_" models with --split 100
TEXTURED = {
    "tcrate": (64, (0, 130, -260, 0, 240), [("crate", 0, 0, 0, 40)]),
    "tstreet": (64, (60, 260, -700, 4, 246), [("field", 0, 0, 300, 0), ("cottage", 0, 0, 300, 20),
                                             ("cottage", -620, 0, 700, 220), ("crate", -330, 0, 40, 10),
                                             ("crate", -310, 120, 60, 25), ("tree", 560, 0, -120, 0)]),
    "tnear": (64, (150, 110, 10, 232, 250), [("field", 0, 0, 300, 0), ("cottage", 0, 0, 300, 20),
                                             ("crate", 60, 0, 90, 12)]),
    "tcut": (64, (200, 120, -100, 240, 250), [("cut_cottage", 0, 0, 300, 20), ("cut_crate", 120, 0, 60, 30)]),
    "tplain": (0, (60, 260, -700, 4, 246), [("field", 0, 0, 300, 0), ("cottage", 0, 0, 300, 20),
                                            ("crate", -330, 0, 40, 10)]),
}

SOUND = ("near", "tstreet", "tnear")   # these again with a sound playing
AHEAD = ("near", "tstreet", "tnear", "tnear_music")   # and these with `ahead`


def samples(path):
    with wave.open(str(path)) as w:
        return w.readframes(w.getnframes())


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
    return pts, out, r, flat(pts, out, r)


def flat(pts, out, r):
    return [w for row in jagobj.model_rows(pts, out, r) for w in row]


def program(cam, objs, tex=0, models="models.jc", sound=False, ahead=False):
    cx, cy, cz, yaw, pitch = cam
    lines = ["screen scr: 320 x 240 rgb16;", *(["sound snd: 22050 voices 6 music 4;", 'import "music_data.jc";'] if sound else []),
             f"camera cam: focal {FOCAL}{f' textures {tex}' if tex else ''}{' ahead' if ahead else ''};",
             f'import "{models}";', "",
             # with textures the list of objects goes into an overlay (Tom's RAM), cam_draw stays in main
             # with ahead the camera stands at the scene's place only in the second pass (d = 0)
             f"gpu {'overlay' if tex or sound else 'call'} fn world({'d: i32' if ahead else ''}) {{",
             f"    blit_fill(scr, 38400, ${SKY:04X}{SKY:04X});", *(["    music_play(tune);"] if sound else []),
             f"    cam_look({cx}{' + d' if ahead else ''}, {cy}, {cz}, {yaw}, {pitch});"]
    for m, x, y, z, w in objs:
        if m == "field":
            lines.append(f"    cam_floor({m}, {x}, {y}, {z});")
        else:
            lines.append(f"    cam_model({m}, {x}, {y}, {z}, {w});")
    lines += ["}", "", "gpu fn main() -> u32 {", *(["    cam_textures(tex);"] if tex else []), "    var done: u32 = 0;",
              "    frame {", f"        if done < {3 if ahead else 1} {{"]
    lines += (["            var d: i32 = 70;", "            if done == 1 {", "                d = 0;", "            }",
               "            world(d);"] if ahead else ["            world();"])
    lines += ["            cam_draw(scr);", "            done += 1;", "        }", "    }", "    return 0;", "}"]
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
    r = subprocess.run([sys.executable, str(HERE / "jagobj.py")] + [str(EX / f"{m}.obj") for m in
                       ("field", "cottage", "crate", "tree")] + ["--textures", "street_tex"], capture_output=True, text=True)
    if r.returncode:
        sys.exit("cam3dcheck: jagobj.py failed\n" + r.stdout + r.stderr)
    street = r.stdout
    if street != (EX / "street_data.jc").read_text(encoding="utf-8"):
        sys.exit("cam3dcheck: jagobj.py does not make examples/street_data.jc again")
    print("data: jagobj.py makes examples/street_data.jc again byte for byte")
    # the textured models with one table, as jagobj.py converts them together
    maps, text = {}, []
    read = {m: jagobj.read_obj(str(EX / f"{m}.obj"), 0xFFFF, maps) for m in ("cottage", "crate")}
    jagobj.load_textures(maps, 64, 4)
    for m, (v, f) in read.items():
        for name, size in ((m, None), (f"cut_{m}", 100)):
            pts, out, r = jagobj.convert(v, f, 1.0, maps, size)
            words[name] = flat(pts, out, r)
            text.append(jagobj.jc_text(name, m, pts, out, r))
    words["table"] = jagobj.table_words(maps, 64, 4)
    plain = (work / "models.jc").read_text(encoding="utf-8")
    (work / "tmodels.jc").write_text(plain + "\n".join(text) + jagobj.table_text("tex", maps, 64, 4), encoding="utf-8",
                                     newline="\n")
    jr = find_jagrun()
    total = 0
    (work / "music_data.jc").write_text((EX / "music_data.jc").read_text(encoding="utf-8"), encoding="utf-8", newline="\n")
    for run in list(SCENES) + list(TEXTURED) + [f"{s}_music" for s in SOUND] + [f"{s}_ahead" for s in AHEAD]:
        ahead = run.endswith("_ahead")
        sound = "_music" in run
        scene = run.removesuffix("_ahead").removesuffix("_music")
        tex, cam, objs = TEXTURED[scene] if scene in TEXTURED else (0,) + SCENES[scene]
        src = work / f"{run}.jc"
        src.write_text(program(cam, objs, tex, "tmodels.jc" if scene in TEXTURED else "models.jc",
                               sound, ahead), encoding="utf-8",
                       newline="\n")
        r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(src)], capture_output=True, text=True)
        if r.returncode:
            sys.exit(f"cam3dcheck: {scene}: build failed\n" + r.stdout + r.stderr)
        shot = work / f"{run}.png"
        r = subprocess.run([str(jr), str(work / "build" / f"{run}.cof"), "--frames", "80" if ahead else "30", "--shot", str(shot)],
                           capture_output=True, text=True)
        if r.returncode or not shot.exists():
            sys.exit(f"cam3dcheck: {scene}: jagrun failed\n{r.stdout}{r.stderr}")
        img = [SKY] * (SW * SH)
        stats = {}
        n = render(img, SW, SH, cam, [(words[m], x, y, z, 256 if m == "field" else w) for m, x, y, z, w in objs], FOCAL,
                   stats=stats, textures=words["table"], tw=tex)
        if (stats["textured"] > 0) != (tex > 0):
            sys.exit(f"cam3dcheck: {scene}: {stats['textured']} textured polygons in the model")
        total += compare(run, shot, img)
        print(f"{run}: all {SW * (SH - 1)} pixels equal to the model ({n} polygons, {stats['textured']} textured, "
              f"{stats['clipped']} clipped, "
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
    # the music of examples/street.jc must be the same with and without the camera's work on Jerry
    (work / "street_data.jc").write_text(street, encoding="utf-8", newline="\n")
    text = (EX / "street.jc").read_text(encoding="utf-8")
    wavs = []
    for name, t in (("street", text), ("street_quiet", text.replace("        cam_draw(p);\n", ""))):
        (work / f"{name}.jc").write_text(t, encoding="utf-8", newline="\n")
        r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(work / f"{name}.jc")], capture_output=True, text=True)
        if r.returncode or "can drop out" in r.stdout:
            sys.exit(f"cam3dcheck: {name}.jc: build failed\n" + r.stdout + r.stderr)
        wavs.append(work / f"{name}.wav")
        subprocess.run([str(jr), str(work / "build" / f"{name}.cof"), "--frames", "1200", "--wav", str(wavs[-1])],
                       capture_output=True, text=True)
    a, b = samples(wavs[0]), samples(wavs[1])
    n = min(len(a), len(b))   # the recordings may end a few samples apart
    same = a[:n] == b[:n] and abs(len(a) - len(b)) <= 64
    if not same or not any(a) or text.count("        cam_draw(p);\n") != 1:
        n = sum(a[i:i + 4] != b[i:i + 4] for i in range(0, min(len(a), len(b)), 4))
        sys.exit(f"cam3dcheck: street.jc: {n} of {len(a) // 4} sound samples differ with the camera")
    print(f"street.jc: {n // 4} sound samples equal with and without the camera")
    print(f"cam3dcheck: {len(SCENES) + len(TEXTURED) + len(SOUND) + len(AHEAD) + 1} pictures, {total} pixels equal")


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
