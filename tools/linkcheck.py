"""jaglink robustness (E156): overlapping sections and damaged objects must fail with exit code 1, a normal link
must succeed and (if rln is available, $JAGRLN or rln in the PATH) be byte-identical to rln 1.7.7.

Reason (audit): -a 4000 4000 4000 succeeded with 0 (rln: error); a 32-byte file with 512 bytes of TEXT in the header
was accepted and read outside the buffer.

Usage: python tools/linkcheck.py
"""
import os, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

COMP = Path(__file__).resolve().parent.parent
EXE = ".exe" if os.name == "nt" else ""
ASM, LNK = COMP / "build" / f"jagasm{EXE}", COMP / "build" / f"jaglink{EXE}"
RLN = Path(os.environ.get("JAGRLN") or shutil.which("rln") or "rln")

d = Path(tempfile.mkdtemp(prefix="linkcheck"))
(d / "l.s").write_text("\t.68000\n\tnop\n\tmove.l #dat,d0\n\trts\n\t.data\ndat:\tdc.l 1\n\t.bss\n\tds.l 4\n")
subprocess.run([str(ASM), "-fb", str(d / "l.s"), "-o", str(d / "l.o")], check=True, capture_output=True)
good = (d / "l.o").read_bytes()


def obj(name, data):
    (d / name).write_bytes(data)
    return d / name


hdr = struct.unpack(">8I", good[:32])
cases = [  # (name, -a, object, expected exit code, text in the message)
    ("normal", ["4000", "x", "x"], d / "l.o", 0, ""),
    ("TEXT=DATA=BSS", ["4000", "4000", "4000"], d / "l.o", 1, "overlaps"),
    ("DATA in TEXT", ["4000", "4002", "x"], d / "l.o", 1, "overlaps"),
    ("BSS in DATA", ["4000", "5000", "4ffc"], d / "l.o", 1, "overlaps"),
    ("TEXT too large", ["4000", "x", "x"], obj("t.o", struct.pack(">8I", 0x107, 512, 0, 0, 0, 0, 0, 0)), 1,
     "exceed the file"),
    ("relocations too large", ["4000", "x", "x"],
     obj("r.o", struct.pack(">8I", *hdr[:6], hdr[6] + 800, hdr[7]) + good[32:]), 1, "exceed the file"),
    ("symbol table misaligned", ["4000", "x", "x"],
     obj("s.o", struct.pack(">8I", *hdr[:4], hdr[4] + 1, *hdr[5:]) + good[32:]), 1, "multiple of 12"),
    ("relocation outside", ["4000", "x", "x"],
     obj("o.o", good[:32 + hdr[1] + hdr[2]] + struct.pack(">I", 0x7000) + good[36 + hdr[1] + hdr[2]:]), 1,
     "outside its section"),
    ("-a not hex", ["40g0", "x", "x"], d / "l.o", 2, "hex"),
]
ok = bad = 0
for name, a, o, want, text in cases:
    out = d / "x.cof"
    r = subprocess.run([str(LNK), "-a", *a, "-e", "-o", str(out), str(o)], capture_output=True, text=True, timeout=20)
    msg = r.stdout + r.stderr
    res = r.returncode == want and text in msg
    if res and name == "normal" and RLN.exists():
        rr = subprocess.run([str(RLN), "-a", *a, "-e", "-o", str(d / "r.cof"), str(o)], capture_output=True)
        res = rr.returncode == 0 and (d / "r.cof").read_bytes() == out.read_bytes()
        msg += " (not byte-identical to rln)" if not res else ""
    if res:
        ok += 1
    else:
        bad += 1
        print(f"WRONG {name}: rc {r.returncode} instead of {want}: {msg.strip()}")
# duplicate global symbols as in rln: the first definition wins, silent for the same value, else a warning (exit 0)
(d / "e1.s").write_text("\t.globl int1_en\nint1_en equ $1234\n\t.text\n\tmove.l #int1_en,d0\n\trts\n")
(d / "e2.s").write_text("\t.globl int1_en\nint1_en equ $1234\n\t.text\n\tmove.l #int1_en,d1\n\trts\n")
(d / "e3.s").write_text("\t.globl int1_en\n\t.text\nint1_en:\n\tnop\n\trts\n")
for f in ("e1", "e2", "e3"):
    subprocess.run([str(ASM), "-fb", str(d / f"{f}.s"), "-o", str(d / f"{f}.o")], check=True, capture_output=True)
for name, objs, warn in (("same equ twice", ["e1", "e2"], False), ("label and equ", ["e1", "e3"], True)):
    out = d / "dup.bin"
    r = subprocess.run([str(LNK), "-n", "-a", "4000", "x", "x", "-o", str(out)] + [str(d / f"{o}.o") for o in objs],
                       capture_output=True, text=True, timeout=20)
    res = r.returncode == 0 and ("duplicate symbol int1_en" in r.stderr) == warn and out.read_bytes()[2:6] == b"\x00\x00\x12\x34"
    if res and RLN.exists():
        rr = subprocess.run([str(RLN), "-n", "-a", "4000", "x", "x", "-o", str(d / "dup_r.bin")] + [str(d / f"{o}.o") for o in objs],
                            capture_output=True)
        res = (d / "dup_r.bin").read_bytes() == out.read_bytes()
    if res:
        ok += 1
    else:
        bad += 1
        print(f"WRONG {name}: rc {r.returncode}: {r.stderr.strip()}")
print(f"linkcheck: {ok} right, {bad} wrong")
sys.exit(1 if bad else 0)
