"""ELF32 m68k object (gcc -c or ld -r) -> BSD a.out object for jaglink (E157), as jagasm -fb writes it.

Usage: python tools/elf2aout.py IN.o OUT.o [--localize PREFIX ...]

This lets C that jagc does not compile (floating point, E155) be built with an m68k-elf gcc and linked with
jaglink to the other parts:
    m68k-elf-gcc -m68000 -O2 -fomit-frame-pointer -fno-common -c float.c -o float.elf
    m68k-elf-ld -r -o float_all.elf float.elf <libgcc.a>      (soft float and helper routines from libgcc)
    python tools/elf2aout.py float_all.elf float.o --localize __
tools/cbuild.py --gcc GCC does these steps itself (--with-gcc FILE.c).

Sections: executable or read-only content (.text, .rodata*) becomes a.out TEXT, writable content (.data*) DATA,
NOBITS (.bss*) and COMMON symbols BSS; non-ALLOC sections (debug, .comment) are dropped. Relocations: R_68K_32/16/8
become a.out relocations (against a section or an external symbol, addend in the field); PC-relative ones
(R_68K_PC32/16/8) are resolved by the tool itself if the target is in the same a.out section, otherwise it is an
error (jaglink has no PC-relative relocations). --localize __ makes global symbols with this prefix local, so that
libgcc routines (__mulsi3 ...) do not clash with those of the same name in rt/jagrt32.s.

Own code (no third-party converter).
"""
import struct
import sys

N_UNDF, N_EXT, N_ABS, N_TEXT, N_DATA, N_BSS = 0, 1, 2, 4, 6, 8
SHT_PROGBITS, SHT_SYMTAB, SHT_STRTAB, SHT_RELA, SHT_NOBITS, SHT_REL = 1, 2, 3, 4, 8, 9
SHF_WRITE, SHF_ALLOC, SHF_EXECINSTR = 1, 2, 4
SHN_UNDEF, SHN_ABS, SHN_COMMON = 0, 0xFFF1, 0xFFF2
STB_LOCAL, STB_GLOBAL, STB_WEAK = 0, 1, 2
STT_SECTION, STT_FILE = 3, 4
R_68K_NONE, R_68K_32, R_68K_16, R_68K_8, R_68K_PC32, R_68K_PC16, R_68K_PC8 = 0, 1, 2, 3, 4, 5, 6
WIDTH = {R_68K_32: 4, R_68K_16: 2, R_68K_8: 1, R_68K_PC32: 4, R_68K_PC16: 2, R_68K_PC8: 1}


class Err(Exception):
    pass


def align(v, a):
    return (v + a - 1) // a * a if a > 1 else v


def convert(elf: bytes, localize=()) -> bytes:
    if elf[:4] != b"\x7fELF" or elf[4] != 1 or elf[5] != 2:
        raise Err("not a 32-bit big-endian ELF object")
    e_type, e_machine = struct.unpack_from(">HH", elf, 16)
    if e_type != 1 or e_machine != 4:
        raise Err("not a relocatable m68k ELF object (gcc -c or ld -r)")
    shoff = struct.unpack_from(">I", elf, 32)[0]
    shentsize, shnum, shstrndx = struct.unpack_from(">HHH", elf, 46)
    sh = [struct.unpack_from(">10I", elf, shoff + i * shentsize) for i in range(shnum)]

    def cstr(off):
        return elf[off:elf.index(b"\0", off)].decode("latin-1")

    secname = [cstr(sh[shstrndx][4] + s[0]) for s in sh]

    # distribute sections to TEXT / DATA / BSS
    kind, base = {}, {}
    size = {"t": 0, "d": 0, "b": 0}
    for i, s in enumerate(sh):
        typ, flags, addralign, ssize = s[1], s[2], s[8], s[5]
        if not flags & SHF_ALLOC or typ not in (SHT_PROGBITS, SHT_NOBITS):
            continue
        k = "b" if typ == SHT_NOBITS else "t" if (flags & SHF_EXECINSTR or not flags & SHF_WRITE) else "d"
        kind[i] = k
        size[k] = align(size[k], max(addralign, 2))
        base[i] = size[k]
        size[k] += ssize

    symtab = next((i for i, s in enumerate(sh) if s[1] == SHT_SYMTAB), None)
    syms = []
    if symtab is not None:
        s = sh[symtab]
        strtab = sh[s[6]][4]
        for k in range(s[5] // 16):
            nm, val, sz, info, other, shndx = struct.unpack_from(">IIIBBH", elf, s[4] + k * 16)
            syms.append({"name": cstr(strtab + nm) if nm else "", "val": val, "size": sz, "bind": info >> 4,
                         "type": info & 15, "shndx": shndx})
    # COMMON symbols (without -fno-common) at the end of BSS
    for y in syms:
        if y["shndx"] == SHN_COMMON:
            size["b"] = align(size["b"], max(y["val"], 2))
            y["common"] = size["b"]
            size["b"] += y["size"]
    for k in size:
        size[k] = align(size[k], 4)
    T, D = size["t"], size["d"]
    img_base = {"t": 0, "d": T, "b": T + D}
    seg_type = {"t": N_TEXT, "d": N_DATA, "b": N_BSS}

    def place(y):
        """(kind, offset in the a.out image) of a defined symbol, otherwise None."""
        if "common" in y:
            return "b", T + D + y["common"]
        if y["shndx"] in kind:
            k = kind[y["shndx"]]
            off = base[y["shndx"]] + (0 if y["type"] == STT_SECTION else y["val"])
            return k, img_base[k] + off
        return None

    # contents
    text, data = bytearray(T), bytearray(D)
    for i, k in kind.items():
        s = sh[i]
        if k == "b":
            continue
        buf = text if k == "t" else data
        buf[base[i]:base[i] + s[5]] = elf[s[4]:s[4] + s[5]]

    # a.out symbols: all named ones except section/file; undefined ones only if global
    out_syms, index_of = [], {}
    for n, y in enumerate(syms):
        if n == 0 or y["type"] in (STT_SECTION, STT_FILE) or not y["name"]:
            continue
        glob = y["bind"] in (STB_GLOBAL, STB_WEAK)
        if glob and any(y["name"].startswith(p) for p in localize) and y["shndx"] != SHN_UNDEF:
            glob = False
        if y["shndx"] == SHN_UNDEF:
            if not glob:
                continue
            t, v = N_UNDF | N_EXT, 0
        elif y["shndx"] == SHN_ABS:
            t, v = N_ABS | (N_EXT if glob else 0), y["val"]
        else:
            p = place(y)
            if p is None:
                continue  # symbol in a debug section
            t, v = seg_type[p[0]] | (N_EXT if glob else 0), p[1]
        index_of[n] = len(out_syms)
        out_syms.append((y["name"], t, v))

    # relocations
    rel = {"t": [], "d": []}
    for i, s in enumerate(sh):
        if s[1] not in (SHT_RELA, SHT_REL) or s[7] not in kind:
            continue
        tk = kind[s[7]]
        if tk == "b":
            raise Err(f"relocations in BSS section {secname[s[7]]}")
        buf = text if tk == "t" else data
        ent = 12 if s[1] == SHT_RELA else 8
        for k in range(s[5] // ent):
            r_off, r_info = struct.unpack_from(">II", elf, s[4] + k * ent)
            rtype, rsym = r_info & 0xFF, r_info >> 8
            if rtype == R_68K_NONE:
                continue
            if rtype not in WIDTH:
                raise Err(f"relocation type {rtype} in {secname[s[7]]}+${r_off:X} not supported")
            w = WIDTH[rtype]
            pos = base[s[7]] + r_off  # within the a.out section
            fmt = {4: ">i", 2: ">h", 1: ">b"}[w]
            if s[1] == SHT_RELA:
                addend = struct.unpack_from(">i", elf, s[4] + k * ent + 8)[0]
            else:
                addend = struct.unpack_from(fmt, buf, pos)[0]
            y = syms[rsym]
            p = place(y) if y["shndx"] not in (SHN_UNDEF, SHN_ABS) else None
            P = img_base[tk] + pos
            if rtype in (R_68K_PC32, R_68K_PC16, R_68K_PC8):
                if p is None or p[0] != tk:
                    raise Err(f"PC-relative reference from {secname[s[7]]}+${r_off:X} to "
                              f"{y['name'] or secname[y['shndx']]} in another section or another object; jaglink "
                              "has no PC-relative relocations (link the gcc files together with ld -r first)")
                val, ext = p[1] + addend - P, None
            elif y["shndx"] == SHN_ABS:
                val, ext = y["val"] + addend, None
            elif p is not None:
                val, ext = p[1] + addend, p[0]
            else:
                if rsym not in index_of:
                    raise Err(f"relocation against unknown symbol {y['name']}")
                val, ext = addend, "x"
            lim = 1 << (8 * w)
            if not -(lim >> 1) <= val < lim:
                raise Err(f"value ${val:X} does not fit {w} bytes at {secname[s[7]]}+${r_off:X}")
            struct.pack_into({4: ">I", 2: ">H", 1: ">B"}[w], buf, pos, val & (lim - 1))
            if rtype in (R_68K_PC32, R_68K_PC16, R_68K_PC8) or y["shndx"] == SHN_ABS:
                continue
            ln = {4: 2, 2: 1, 1: 0}[w] << 5
            if ext == "x":
                info = index_of[rsym] << 8 | 0x10 | ln
            else:
                info = seg_type[ext] << 8 | ln
            rel[tk].append((pos, info))

    # write a.out
    strs = bytearray()
    ent = bytearray()
    for name, t, v in out_syms:
        ent += struct.pack(">IBBhI", 4 + len(strs), t, 0, 0, v & 0xFFFFFFFF)
        strs += name.encode("latin-1") + b"\0"
    trel = b"".join(struct.pack(">II", a, i) for a, i in sorted(rel["t"]))
    drel = b"".join(struct.pack(">II", a, i) for a, i in sorted(rel["d"]))
    hdr = struct.pack(">8I", 0x107, T, D, size["b"], len(ent), 0, len(trel), len(drel))
    return hdr + bytes(text) + bytes(data) + trel + drel + bytes(ent) + struct.pack(">I", 4 + len(strs)) + bytes(strs)


def main(argv):
    args, loc = [], []
    k = 0
    while k < len(argv):
        if argv[k] == "--localize" and k + 1 < len(argv):
            loc.append(argv[k + 1])
            k += 2
        else:
            args.append(argv[k])
            k += 1
    if len(args) != 2:
        sys.exit(__doc__)
    try:
        out = convert(open(args[0], "rb").read(), tuple(loc))
    except Err as e:
        sys.exit(f"elf2aout: {args[0]}: {e}")
    open(args[1], "wb").write(out)


if __name__ == "__main__":
    main(sys.argv[1:])
