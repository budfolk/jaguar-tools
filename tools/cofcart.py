"""Cartridge image from a program: PROGRAM.cof (linked for RAM, as jcbuild.py, cbuild.py and jaglink -e write it)
-> PROGRAM.j64 that a real console starts (GameDrive, MiSTer, a burned cartridge) and the emulators load.

Usage: python tools/cofcart.py PROGRAM.cof [-o OUT.j64] [--size BYTES] [--no-boot]

Layout of the image: jagcart's signed boot block at $800000 (rt/boot/jagboot.s, no Atari file needed), at $802000
the stub lib/cartstub.s, from $802400 the program's text and data. The stub stops Tom and Jerry, copies the program
to its RAM address (from the .cof, normally $4000), clears .bss and jumps to the entry, so the program finds the
same memory as when jagrun or jcp load the .cof. The size is the next power of two, at least 2 MB (what
GameDrive and MiSTer expect). --no-boot leaves the boot block out (for the Skunkboard's flash).
"""
import argparse
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
COMP = HERE.parent
IMGSRC = 0x802400


def read_cof(path):
    """Returns (entry, image start, image bytes, bss start, bss size) of a COFF file as jaglink -e writes it."""
    d = Path(path).read_bytes()
    magic, nsec = struct.unpack(">HH", d[:4])
    if magic != 0x150:
        raise ValueError(f"{path}: not a COFF program (magic ${magic:X})")
    opt = struct.unpack(">H", d[16:18])[0]
    entry = struct.unpack(">I", d[20 + 16:20 + 20])[0]
    secs = {}
    for i in range(nsec):
        h = d[20 + opt + 40 * i:20 + opt + 40 * (i + 1)]
        name = h[:8].rstrip(b"\0").decode("ascii", "replace")
        paddr, _, size, ptr = struct.unpack(">IIII", h[8:24])
        secs[name] = (paddr, size, ptr)
    t, dt = secs[".text"], secs.get(".data", (secs[".text"][0] + secs[".text"][1], 0, 0))
    start = t[0]
    img = bytearray(max(t[0] + t[1], dt[0] + dt[1]) - start)
    img[0:t[1]] = d[t[2]:t[2] + t[1]]
    if dt[1]:
        img[dt[0] - start:dt[0] - start + dt[1]] = d[dt[2]:dt[2] + dt[1]]
    bss = secs.get(".bss", (0, 0, 0))
    return entry, start, bytes(img), bss[0], bss[1]


def tool(name, env_name):
    p = os.environ.get(env_name)
    if p:
        return p
    for d in (COMP / "build", COMP / "bin", HERE.parent / "bin"):
        for e in (".exe", ""):
            if (d / (name + e)).exists():
                return str(d / (name + e))
    w = shutil.which(name)
    if w:
        return w
    sys.exit(f"cofcart: {name} not found (set {env_name})")


def make_cart(cof, out=None, size=None, boot=True, quiet=False):
    cof = Path(cof)
    out = Path(out) if out else cof.with_suffix(".j64")
    entry, start, img, bss, bss_size = read_cof(cof)
    img += bytes(-len(img) % 4)
    if bss and bss < start + len(img):  # .bss starts inside the last longword of data: clear from the next one
        cut = start + len(img) - bss
        bss, bss_size = bss + cut, max(0, bss_size - cut)
    bss_longs = (bss_size + 3) // 4
    need = IMGSRC - 0x800000 + len(img)
    if size is None:
        size = 0x200000
        while size < need:
            size *= 2
    if need > size:
        sys.exit(f"cofcart: the program ({len(img)} bytes) does not fit into {size} bytes")
    work = out.parent
    stub_s = COMP / "lib" / "cartstub.s"
    if not stub_s.exists():
        stub_s = HERE.parent / "lib" / "cartstub.s"
    stub = work / (out.stem + "_stub.bin")
    imgf = work / (out.stem + "_image.bin")
    imgf.write_bytes(img)
    defs = [f"-dIMGSRC=${IMGSRC:X}", f"-dRUNADDR=${start:X}", f"-dIMGLONGS={len(img) // 4}",
            f"-dBSSADDR=${bss:X}", f"-dBSSLONGS={bss_longs}", f"-dENTRY=${entry:X}"]
    r = subprocess.run([tool("jagasm", "JAGASM"), "-fr", "-4"] + defs + ["-o", str(stub), str(stub_s)],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit("cofcart: jagasm failed\n" + r.stdout + r.stderr)
    cmd = [tool("jagcart", "JAGCART"), "--size", hex(size)] + (["--boot"] if boot else []) + \
          ["--put", "0x802000", str(stub), str(IMGSRC - 0x802000), "--put", hex(IMGSRC), str(imgf), "-o", str(out)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit("cofcart: jagcart failed\n" + r.stdout + r.stderr)
    stub.unlink()
    imgf.unlink()
    if not quiet:
        print(f"cartridge: {out} ({size // 1024} KB; program {len(img)} bytes copied to ${start:X}, "
              f".bss {bss_size} bytes cleared, entry ${entry:X}{', signed boot block' if boot else ''})")
    return out


def main():
    ap = argparse.ArgumentParser(description="Cartridge image (.j64) from a .cof program")
    ap.add_argument("cof")
    ap.add_argument("-o", "--out")
    ap.add_argument("--size", type=lambda s: int(s, 0))
    ap.add_argument("--no-boot", action="store_true")
    a = ap.parse_args()
    try:
        make_cart(a.cof, a.out, a.size, not a.no_boot)
    except (OSError, ValueError, KeyError) as e:
        sys.exit(f"cofcart: {e}")


if __name__ == "__main__":
    main()
