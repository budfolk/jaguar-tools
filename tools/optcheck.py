"""Check a jagasm --opt result: the optimized object differs from the original only inside the reordered
blocks, and each block holds the same instructions (same bytes per instruction), only in another order.

  python tools/optcheck.py ref.o ref.trace opt.o opt-report.txt

ref.o / opt.o: a.out objects (jagasm -fb) of the original and the optimized source, ref.trace: jagasm --trace of the
original. Relocations are compared as (section, offset) sets after mapping moved instructions to their new offsets.
Prints one line per block and SAME/DIFFERENT at the end; exit code 0 only if all checks pass.
"""
import re
import struct
import sys


def aout(p):
    b = open(p, 'rb').read()
    _, ts, ds, bs, syms, _, trs, drs = struct.unpack('>8I', b[:32])
    text = b[32:32 + ts]
    data = b[32 + ts:32 + ts + ds]
    rel_at = 32 + ts + ds
    def rels(at, n):
        out = []
        for k in range(n // 8):
            a, info = struct.unpack('>2I', b[at + 8 * k:at + 8 * k + 8])
            out.append((a, info))
        return out
    return {'text': text, 'data': data}, {'text': rels(rel_at, trs), 'data': rels(rel_at + trs, drs)}


def trace(p):
    lines = {}
    for l in open(p, encoding='utf-8', errors='replace'):
        m = re.match(r'(.*):(\d+) (\w+) ([0-9A-F]{8}) ([0-9A-F]+)', l.strip())
        if m:
            lines.setdefault((m.group(1).replace('\\', '/'), int(m.group(2))), []).append(
                (m.group(3), int(m.group(4), 16), len(m.group(5)) // 2))
    return lines


def main():
    ref_o, ref_tr, opt_o, rep = sys.argv[1:5]
    rs, rr = aout(ref_o)
    os_, orr = aout(opt_o)
    tr = trace(ref_tr)
    blocks = []
    for l in open(rep, encoding='utf-8', errors='replace'):
        m = re.match(r'(\S+):(\d+)-(\d+) ', l)
        if m:
            blocks.append((m.group(1).replace('\\', '/'), int(m.group(2)), int(m.group(3))))
    ok = True
    moved = {}          # (sect, old offset) -> new offset
    covered = set()     # (sect, byte offset) inside blocks
    for f, a, e in blocks:
        units = []
        for (tf, ln), recs in tr.items():
            if tf.endswith(f) and a <= ln <= e:
                for s, off, n in recs:
                    units.append((s, off, n))
        units.sort(key=lambda u: u[1])
        if not units:
            print(f'{f}:{a}-{e}: no trace lines'); ok = False; continue
        s = units[0][0]
        lo, hi = units[0][1], units[-1][1] + units[-1][2]
        old = rs[s][lo:hi]
        new = os_[s][lo:hi]
        ou = sorted(bytes(old[u[1] - lo:u[1] - lo + u[2]]) for u in units)
        # new decomposition: instructions of length 2 or 6 (movei, opcode 38)
        nu, k = [], 0
        while k < len(new):
            n = 6 if (new[k] >> 2) == 38 else 2
            nu.append((k, bytes(new[k:k + n])))
            k += n
        same = sorted(x[1] for x in nu) == ou
        # position of each old instruction in the new sequence (for relocations): match equal bytes in order
        used = set()
        for u in units:
            ub = bytes(old[u[1] - lo:u[1] - lo + u[2]])
            for j, (k2, b2) in enumerate(nu):
                if j not in used and b2 == ub:
                    used.add(j); moved[(s, u[1])] = lo + k2; break
        for x in range(lo, hi):
            covered.add((s, x))
        print(f'{f}:{a}-{e} {s} ${lo:06X}..${hi:06X} {len(units)} instructions: {"same set" if same else "DIFFERENT"}')
        ok = ok and same
    for s in ('text', 'data'):
        if len(rs[s]) != len(os_[s]):
            print(f'{s}: size differs'); ok = False; continue
        out = [x for x in range(len(rs[s])) if rs[s][x] != os_[s][x] and (s, x) not in covered]
        if out:
            print(f'{s}: {len(out)} bytes differ outside the blocks, first ${out[0]:06X}'); ok = False
        # relocations: map the old position inside a moved instruction to the new position
        def remap(a):
            for (ss, old_off), new_off in moved.items():
                if ss == s and old_off <= a < old_off + 6:
                    return a - old_off + new_off
            return a
        ra = sorted((remap(a), i) for a, i in rr[s])
        rb = sorted(orr[s])
        if ra != rb:
            print(f'{s}: relocations differ ({len(ra)} / {len(rb)})'); ok = False
    print('SAME (only reordered inside blocks)' if ok else 'DIFFERENT')
    sys.exit(0 if ok else 1)


main()
