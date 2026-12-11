"""Find the hardware-proven bug-13 hazard in JRISC sources:
an instruction that writes rN through the ALU, multiplier, divider or a load, IMMEDIATELY followed by an instruction that
only writes rN with a one-word instruction (move, moveq, movefa). On Tom and Jerry the second write comes out with
mixed bits or is lost, 1024 of 1024 times. movei (three words) is safe, and so is one instruction in between.
The usual way in: an ALU op in the delay slot of a conditional jump that is not taken, then moveq/move.
An ALU op in the delay slot of an unconditional jump is skipped (the next line is not reached from it).

    python tools/b13scan.py <source dir or file> ...

Macros are not expanded: run it on listings (lstnorm.py) for full coverage. Labels between the two lines count as a
possible branch target and are reported with "(label between)".

--late ("late writers"): a div or a load whose target is overwritten by
move/moveq/movefa before anything reads it, within 16 instructions after a div or 30 after a load (a DRAM load
lands after about 13 cycles on Tom and 28 on Jerry; the late result wins). Loads from local RAM are harmless but
cannot be told apart here, so load hits say "load (DRAM?)". A label or jump ends the window (not followed).
"""
import re
import sys
from pathlib import Path

# writes the destination (last operand) through the ALU / multiplier / divider
ALU = {"add", "addc", "addq", "addqt", "sub", "subc", "subq", "subqt", "neg", "and", "or", "xor", "not", "bset",
       "bclr", "mult", "imult", "imultn", "resmac", "div", "abs", "sh", "shlq", "shrq", "sha", "sharq", "ror", "rorq",
       "sat8", "sat16", "sat16s", "sat24", "sat32s", "normi", "mmult", "addqmod", "subqmod", "mirror",
       "load", "loadb", "loadw"}
# only write the destination
OVER = {"move", "moveq", "movefa"}
INS = re.compile(r"^\s*(?:([.\w]+):+)?\s*([a-z][a-z0-9]*)\b\s*([^;]*)", re.I)
LABEL = re.compile(r"^\s*[.\w]+:+\s*(;.*)?$")


def dest(args):
    ops = [a.strip().lower() for a in args.split(",") if a.strip()]
    return ops[-1] if ops else None


def scan(p):
    hits = []
    lines = p.read_text(encoding="latin-1").splitlines()
    prev = None                     # (line no, op, dest)
    label_between = False
    uncond = False                  # the last instruction was an unconditional jump: its delay slot does not fall through
    slot = False
    for i, l in enumerate(lines, 1):
        s = l.split(";", 1)[0]
        if not s.strip():
            continue
        if LABEL.match(l):
            label_between = True
            continue
        m = INS.match(s)
        if not m:
            prev = None
            continue
        if m.group(1):
            label_between = True
        op = m.group(2).lower()
        if op.startswith(".") or op in ("if", "else", "endif", "macro", "endm", "rept", "endr"):
            prev = None
            continue
        d = dest(m.group(3))
        if prev and op in OVER and d and d == prev[2] and re.fullmatch(r"r\d+", d):
            hits.append((prev[0], i, prev[1], op, d, label_between))
        slot = uncond
        prev = (i, op, d) if op in ALU and not slot else (i, op, None)
        args = m.group(3).lower().replace(" ", "").replace("	", "")
        uncond = op in ("jr", "jump") and (args.startswith("t,") or args.startswith("(") or "," not in args)
        label_between = False
    return hits


KNOWN = ALU | OVER | {"movei", "moveta", "store", "storeb", "storew", "storep", "loadp", "cmp", "cmpq", "btst", "jr", "jump",
                       "nop", "mtoi", "unpack", "pack", "addqmod", "subqmod"}
REG = re.compile(r"\br(\d+)\b")


def scan_late(p):
    hits = []
    pend = {}                       # reg -> (line, op, instructions left)
    for i, l in enumerate(p.read_text(encoding="latin-1").splitlines(), 1):
        s = l.split(";", 1)[0]
        if not s.strip():
            continue
        if LABEL.match(l):
            pend.clear()
            continue
        m = INS.match(s)
        if not m or s.strip().startswith("."):
            pend.clear()
            continue
        if m.group(1):
            pend.clear()
        op = m.group(2).lower()
        if op not in KNOWN:
            pend.clear()           # macro (CALL27 ...) or directive: control flow unknown
            continue
        if op.startswith(".") or op in ("if", "else", "endif", "macro", "endm", "rept", "endr"):
            pend.clear()
            continue
        ops = [a.strip().lower() for a in m.group(3).split(",") if a.strip()]
        d = ops[-1] if ops else None
        if op in OVER and d in pend:
            a, o1, _ = pend.pop(d)
            hits.append((a, i, o1, op, d))
        srcs = ops[:-1] if op in OVER or op in ("movei", "load", "loadb", "loadw") else ops
        for o in srcs + ([d] if op in ("load", "loadb", "loadw", "store", "storeb", "storew") and False else []):
            for r in REG.findall(o):
                pend.pop("r" + r, None)
        if op in ("store", "storeb", "storew", "storep") and ops:
            for o in ops:
                for r in REG.findall(o):
                    pend.pop("r" + r, None)
        for r in list(pend):
            a, o1, left = pend[r]
            pend[r] = (a, o1, left - 1) if left > 1 else None
            if pend[r] is None:
                del pend[r]
        if op in ("jr", "jump"):
            pend.clear()
            continue
        if d and re.fullmatch(r"r\d+", d):
            if op == "div":
                pend[d] = (i, op, 16)
            elif op in ("load", "loadb", "loadw"):
                pend[d] = (i, op, 30)
            elif op not in ("store", "storeb", "storew", "cmp", "cmpq", "btst"):
                pend.pop(d, None)
    return hits


def main():
    n = 0
    if sys.argv[1:2] == ["--late"]:
        for root in sys.argv[2:]:
            rp = Path(root)
            files = [rp] if rp.is_file() else [q for q in rp.rglob("*") if q.suffix.lower() in (".s", ".inc", ".gas")]
            for q in files:
                for a, b, o1, o2, d in scan_late(q):
                    n += 1
                    k = "load (DRAM?)" if o1.startswith("load") else o1
                    print(f"{q}:{a}: {k} {d} -> {b}: {o2} {d} before any read (late)")
        print(f"late hits: {n}")
        return
    for root in sys.argv[1:]:
        rp = Path(root)
        files = [rp] if rp.is_file() else [p for p in rp.rglob("*") if p.suffix.lower() in (".s", ".inc", ".gas")]
        for p in files:
            for a, b, o1, o2, d, lab in scan(p):
                n += 1
                print(f"{p}:{a}: {o1} -> {b}: {o2} {d}" + ("  (label between)" if lab else ""))
    print(f"hits: {n}")


if __name__ == "__main__":
    main()
