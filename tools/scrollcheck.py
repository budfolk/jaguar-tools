"""Scrolling acceptance: builds examples/scroll.jc, runs it in jagrun and compares two pictures pixel by pixel with a
model: the title section (frame buffer only) and the last picture of the game section (the far layer with the hills,
wrapped in x, the tile map in front of it after 240 passes of scrolling right and back left, down and up, so the ring
buffer was redrawn column by column and row by row in all four directions, and six sprites in the order of
sprite_sort, by their feet; the check makes sure that order differs from the order of the sprite numbers).
It also checks that jagmap.py still makes examples/scroll_data.jc from examples/scroll_level.png.

Usage: python tools/scrollcheck.py [--work DIR]     jagrun from $JAGRUN, bin/ beside tools/ or build/release
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
EX = HERE.parent / "examples"
sys.path.insert(0, str(HERE))
from jagimg import read_png, rgb16_to_rgb  # noqa: E402

PASSES = 240
FAR_PAL = [0, 0x3E1F, 0x45DF, 0x4D9F, 0x555F, 0x5D1F, 0x64DF, 0x6C9F, 0,
           0x6210, 0x5A0E, 0x520C, 0x4A0A, 0x4208, 0x3A06, 0x3204]
CX = [40, 52, 120, 130, 210, 222]
SW, SH = 320, 240


def find_jagrun():
    for c in [os.environ.get("JAGRUN"), HERE.parent / "bin" / "jagrun.exe", HERE.parent / "bin" / "jagrun",
              HERE.parent / "build" / "release" / "jagrun.exe", HERE.parent / "build" / "release" / "jagrun"]:
        if c and Path(c).exists():
            return Path(c)
    sys.exit("scrollcheck: jagrun not found (set JAGRUN)")


def hill(x):
    return 100 + (abs((x & 255) - 128) >> 1) + (abs((x & 63) - 32) >> 2)


def far_pixel(x, y):
    h = hill(x)
    if y > h:
        return min(15, 9 + (y - h) // 24)
    return 1 + y // 40


def critter(k):
    c = 0xF8C0 if k == 0 else 0x17C8
    img = []
    for y in range(16):
        for x in range(16):
            dx, dy = x - 7, y - 8
            v = c if dx * dx + dy * dy < 50 else 0
            if 9 <= x <= 10 and 5 <= y <= 6:
                v = 1
            img.append(v)
    return img


def read_tables(path):
    import re
    src = Path(path).read_text(encoding="utf-8")

    def tab(name):
        m = re.search(r"data " + name + r": dram u32\[\d+\] = \{(.*?)\};", src, re.S)
        return [int(x.strip().replace("$", "0x"), 0) for x in m.group(1).replace("\n", " ").split(",")]

    def const(name):
        return int(re.search(r"const " + name + r" = (\d+);", src).group(1))
    return tab("level_tiles"), tab("level_map"), const("level_mw"), const("level_mh")


def model_game(tiles, mp, mw, mh, order=sorted):
    n = PASSES - 1
    cam = n * 3 if n < 160 else 480 - ((n - 160) << 1)
    fx, nx, ny = (cam >> 1) + 300, cam, abs(((n >> 3) & 31) - 16)
    tpx = [(w >> s) & 0xFFFF for w in tiles for s in (16, 0)]
    mpx = [(w >> s) & 0xFFFF for w in mp for s in (16, 0)]
    W, H = mw * 16, mh * 16
    img = [[0] * SW for _ in range(SH)]
    for y in range(SH):
        for x in range(SW):
            c = FAR_PAL[far_pixel((fx + x) % 512, y % 240)]
            wx, wy = (nx + x) % W, (ny + y) % H
            t = mpx[(wy // 16) * mw + wx // 16]
            v = tpx[t * 256 + (wy % 16) * 16 + wx % 16]
            img[y][x] = v if v else c
    sprites = []
    for k in range(6):
        ph = (n << 1) + k * 37
        y = 120 + (abs((ph & 63) - 32) >> 1) - (k & 1) * 6
        sprites.append((y + 16, k, CX[k], y))
    imgs = [critter(0), critter(1)]
    for _, k, sx, sy in order(sprites):
        im = imgs[k & 1]
        for y in range(16):
            for x in range(16):
                v = im[y * 16 + x]
                if v and 0 <= sy + y < SH and 0 <= sx + x < SW:
                    img[sy + y][sx + x] = v
    return img


def model_title():
    return [[FAR_PAL[8 + y // 30] for _ in range(SW)] for y in range(SH)]


def compare(name, shot, model):
    """jagrun's picture starts one line above the first line of the objects (YPOS = VDB): its row 0 is black and row
    y + 1 shows line y of the screen, for every object alike; the last line of the screen is not in the picture"""
    w, h, rows = read_png(shot)
    if (w, h) != (SW, SH):
        sys.exit(f"{name}: picture {w} x {h}, expected {SW} x {SH}")
    if any(px[:3] != (0, 0, 0) for px in rows[0]):
        sys.exit(f"{name}: row 0 of jagrun's picture is not black")
    bad = [(x, y) for y in range(SH - 1) for x in range(SW) if rows[y + 1][x][:3] != rgb16_to_rgb(model[y][x])]
    if bad:
        x, y = bad[0]
        sys.exit(f"{name}: {len(bad)} of {SW * (SH - 1)} pixels differ, first at {x},{y}: jagrun {rows[y + 1][x][:3]}, "
                 f"model {rgb16_to_rgb(model[y][x])}")
    print(f"{name}: all {SW * (SH - 1)} pixels equal to the model")


def main():
    work = Path(sys.argv[2]) if len(sys.argv) == 3 and sys.argv[1] == "--work" else Path(tempfile.mkdtemp(prefix="scrollcheck"))
    work.mkdir(parents=True, exist_ok=True)
    r = subprocess.run([sys.executable, str(HERE / "jagmap.py"), str(EX / "scroll_level.png"), "--name", "level", "-o",
                        str(work / "scroll_data.jc")], capture_output=True, text=True)
    if r.returncode or (work / "scroll_data.jc").read_text(encoding="utf-8") != (EX / "scroll_data.jc").read_text(encoding="utf-8"):
        sys.exit("scrollcheck: jagmap.py does not make examples/scroll_data.jc again\n" + r.stdout + r.stderr)
    print("map: jagmap.py makes examples/scroll_data.jc again byte for byte")
    shutil.copy2(EX / "scroll.jc", work / "scroll.jc")
    r = subprocess.run([sys.executable, str(HERE / "jcbuild.py"), str(work / "scroll.jc")], capture_output=True, text=True)
    if r.returncode:
        sys.exit("scrollcheck: build failed\n" + r.stdout + r.stderr)
    jr = find_jagrun()
    cof = work / "build" / "scroll.cof"
    data = read_tables(work / "scroll_data.jc")
    if model_game(*data) == model_game(*data, order=lambda s: sorted(s, key=lambda e: e[1])):
        sys.exit("scrollcheck: the last picture does not depend on the sprite order")
    for name, frames, model in (("title", 20, model_title()), ("game", 600, model_game(*read_tables(work / "scroll_data.jc")))):
        shot = work / f"{name}.png"
        r = subprocess.run([str(jr), str(cof), "--frames", str(frames), "--shot", str(shot)], capture_output=True, text=True)
        if r.returncode or not shot.exists():
            sys.exit(f"scrollcheck: jagrun failed\n{r.stdout}{r.stderr}")
        compare(name, shot, model)


if __name__ == "__main__":
    main()
