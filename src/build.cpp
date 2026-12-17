#include "build.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <set>
#include <sstream>

namespace jc {

namespace {

std::string hx(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "$%X", v);
    return b;
}

Ins I(Op o, int rs, int rd, int32_t imm = 0) { return mk(o, rs, rd, imm); }
Ins Ijump(int cc, int rs) {
    Ins i = mk(Op::JUMP, rs, -1);
    i.cc = cc;
    return i;
}
Ins Ijr(int cc, const std::string& s) {
    Ins i = mk(Op::JR, -1, -1);
    i.cc = cc;
    i.sym = s;
    return i;
}

struct Cpuinfo {
    const char* tag;       // gpu / dsp
    uint32_t ram, mbox, pc, ctrl;
};
const Cpuinfo kGpu{"gpu", 0xF03000, kMboxGpu, 0xF02110, 0xF02114};
const Cpuinfo kDsp{"dsp", 0xF1B000, kMboxDsp, 0xF1A110, 0xF1A114};

// Which local data does a function use? (symbols in its code)
std::set<std::string> used_syms(const Compiled& c) {
    std::set<std::string> s;
    for (const Line& l : c.lines)
        if (l.k == Line::K::Ins && !l.ins.sym.empty()) s.insert(l.ins.sym);
    return s;
}

// Picture position per TV standard. Half line HP + 1 cycles (NTSC 845, PAL 851); centred horizontally and vertically
// like the usual video set-up (NTSC 823 / 266, PAL 843 / 322 half lines; ASSUMPTION: the position on a
// TV was not measured). HDE bit 10 = second half of the line. VI odd, otherwise the
// video interrupt never comes. The OP shows an object as soon as VC >= YPOS, so a list switched after the last
// display line would begin already in the blanking interval. Therefore two video interrupts: vib one half line after
// the last display line, where the 68000 writes the list that is not running (the OP reads only the running one), and
// vi at the top, 15 half lines before VDB, where it only switches the head. Before, both lay at the top in 15 half
// lines (12675 cycles); with many sprite slots the list was written only after VDB (32 slots: 21010 cycles, 5 lines
// late). Now vp1 - vib + vdb half lines remain until VDB (NTSC 320 x 240: 43, 36335 cycles).
struct VGeo {
    uint16_t hdb, hde, vdb, vi, vib;
};
VGeo video_geo(const Screen& sc, bool ntsc) {
    const int half = ntsc ? 845 : 851, hmid = ntsc ? 823 : 843, vmid = ntsc ? 266 : 322, vp1 = ntsc ? 524 : 625;
    auto enc = [&](int x) { return uint16_t(x < half ? x : ((x - half) | 0x400)); };
    VGeo g;
    g.hdb = enc(hmid - 2 * sc.w);  // 4 cycles per pixel (PWIDTH4): width 4 x B, half width 2 x B
    g.hde = enc(hmid + 2 * sc.w);
    g.vdb = uint16_t((vmid - sc.h) & ~1);
    if (g.vdb < 16 || g.vdb + 2 * sc.h + 1 >= vp1) throw CompileError(sc.line, "screen: image too tall for the blanking interval");
    g.vi = uint16_t(g.vdb - 15);
    g.vib = uint16_t(g.vdb + 2 * sc.h + 1);   // ungerade (vdb gerade)
    return g;
}

// Cycles from the lower video interrupt until the 68000 has written the list and read the joypads and reports the
// new frame (jagrun, which models the measured 68000 accesses: long read 40.9, write 45.0 cycles). 1952 without
// sprites, 216 + 477 per slot (6 reads, 4 writes, 11 instruction words), sorted 80 more (move.l (a3)+ and lea), scaled
// 172 more (two more longwords, derived), joypads 2070. Calibrated in jagrun: sprites.jc (8 slots, joypads) 8062
// (formula 8054), scroll.jc (14 sorted) 9986 (9966), pad.jc 4144 (4022). Layers taller than the picture are still read
// by the OP after the last display line: in those lines writing the list stretches by their share.
double vbl68_cycles(const Unit& u, const Screen& sc, bool pad) {
    double c = 1952.0 + (pad ? 2070.0 : 0.0);
    if (sc.slots()) c += 216.0 + sc.slots() * (477.0 + (sc.sorted ? 80.0 : 0.0) + (sc.scaled ? 172.0 : 0.0));
    double s = 0;
    int extra = 0;
    for (const Layer& l : u.layers)
        if (!l.tiles && l.h > sc.h) s += (9.5 + sc.w * (l.bits == 16 ? 0.75 : 0.5) + 15.0) / 1690.0, extra = std::max(extra, l.h - sc.h);
    if (s > 0 && s < 1) {
        // lines after the picture in which the layers still run, at most to the end of the field (at the top they start
        // again only at VDB). 62 slots and two 16-bit layers 480 lines high: measured 34510, formula 38287; a game with
        // two 8-bit layers 256 lines high: 24974, formula 23510. A rough estimate: jc_vlate in jagrun is the check.
        const VGeo g = video_geo(sc, true);
        const double span = std::min(extra * 1690.0, double(524 - g.vib) * 845.0);
        c = c * (1.0 - s) <= span ? c / (1.0 - s) : c + span * s / (1.0 - s);
    }
    return c;
}
// Cycles from the lower video interrupt to the first display line (NTSC) and the deadline for the written list: the
// upper handler (about 780 cycles to get in, and 5 instructions) must switch the head before VDB.
double vbl_to_display(const Screen& sc) {
    const VGeo g = video_geo(sc, true);
    return double(524 - g.vib + g.vdb) * 845.0;
}
double vbl_deadline(const Screen& sc) { return vbl_to_display(sc) - 1100.0; }

// Warning when the 68000 does not write the list before the first display line (also printed on the console)
std::string vbl_list_warning(const Unit& u, const Screen& sc, bool pad) {
    const double need = vbl68_cycles(u, sc, pad), have = vbl_deadline(sc);
    const int ns = sc.slots(), per = int(477 + (sc.sorted ? 80 : 0) + (sc.scaled ? 172 : 0));
    char t[700];
    if (need > have) {
        std::snprintf(t, sizeof t,
                      "WARNING: the 68000 does not write the object list before the first display line (%.0f of %.0f "
                      "cycles): the picture starts about %d lines late. Use at most %d sprite slots (%d cycles each)%s.\n",
                      need, have, int(std::ceil((need - have) / 1690.0)),
                      std::max(0, ns - int(std::ceil((need - have) / per))), per, u.layers.empty() ? "" : " or fewer layers");
        return t;
    }
    if (need > 0.85 * have)
        return "Note: writing the object list takes more than 85 % of the time before the first display line; Jerry's "
               "DRAM accesses (music, effects) slow the 68000 down further. jagrun: jc_vlate counts fields with a late "
               "list.\n";
    return "";
}

// 68000 part of the display output: set-up (before the images are loaded, the OLP stub sits briefly in Tom's RAM),
// release at the end of jc_init, VBL handler and tables.
struct VideoAsm {
    std::string init, enable, handler, data, bss;
};
VideoAsm video_asm(const Screen& sc, uint32_t fb, uint32_t olist, bool pad) {
    VideoAsm v;
    // Branch phrase (TYPE 3, YPOS bit 3, CC 0, LINK bit 24 = address / 8); YPOS $7FF always branches
    // (stable on a TV on a real console). Both lists lie in the same 2 KB block: only the word at +4 changes.
    auto branch = [](uint32_t L) { return (uint64_t(L >> 3) << 24) | (0x7FFull << 3) | 3u; };
    const uint32_t S = sc.list_bytes();   // bytes per list (32 without sprites); header (branch, STOP) behind both
    const int ns = sc.slots();   // layer pieces and sprites
    const std::string HD = "jc_ol+" + std::to_string(2 * S);
    const uint64_t head0 = branch(olist), head1 = branch(olist + S);
    const std::string C = sc.name + "_ctl";
    std::ostringstream i, e, h, d;
    i << "; screen " << sc.name << ": " << sc.w << " x " << sc.h << (sc.rgb ? " RGB16" : " CRY16")
      << (sc.dbl ? ", two buffers" : "") << ". Own setup, no boot ROM code.\n"
      << "\tmove.w\t#0,$F000E0\t; INT1: no Tom interrupts\n"
      << "\tmove.w\t#0,$F00028\t; VMODE: video off\n"
      << "\tlea\tjc_vnt,a0\n"
      << "\tbtst\t#4,$F14003\t; JOYBUTS bit 4: 1 = NTSC\n"
      << "\tbne.s\t.ntsc\n"
      << "\tlea\tjc_vpal,a0\n"
      << ".ntsc:\n"
      << "\tmove.w\t(a0),$F00038\t; HDB1\n"
      << "\tmove.w\t(a0)+,$F0003A\t; HDB2\n"
      << "\tmove.w\t(a0)+,$F0003C\t; HDE\n"
      << "\tmove.w\t(a0),$F00046\t; VDB\n"
      << "\tmove.w\t(a0)+,jc_vdb\n"
      << "\tmove.w\t(a0)+,jc_vtop\t; VI at the top: switch the head\n"
      << "\tmove.w\t(a0),jc_vbot\n"
      << "\tmove.w\t(a0)+,$F0004E\t; VI after the last display line: the first interrupt writes a list\n"
      << "\tclr.w\tjc_vph\n\tclr.w\tjc_vlate\n"
      << "\tmove.w\t#$FFFF,$F00048\t; VDE = $FFFF (TRM)\n"
      << "\tmove.w\t#0,$F00058\t; BG\n"
      << "\tmove.w\t#0,$F0002A\t; BORD1\n"
      << "\tmove.w\t#0,$F0002C\t; BORD2\n"
      << "\tlea\tjc_ol,a1\n\t" << (S / 2 + 4 <= 127 ? "moveq" : "move.l") << "\t#" << S / 2 + 4 << ",d1\n\tbsr\tjc_clear\n"
      << "\tmove.l\t#4,jc_ol+4\t; both lists start as just STOP\n"
      << "\tmove.l\t#4,jc_ol+" << S + 4 << "\n"
      << "\t; head: branch with YPOS $7FF (always) to list 0, then STOP. OLP points\n"
      << "\t; there permanently; the VBL only switches the link word in DRAM, never OLP from the 68000\n"
      << "\tmove.l\t#" << hx(uint32_t(head0 >> 32)) << "," << HD << "\n"
      << "\tmove.l\t#" << hx(uint32_t(head0)) << ",jc_ol+" << 2 * S + 4 << "\n"
      << "\tmove.l\t#4,jc_ol+" << 2 * S + 12 << "\n"
      << "\tclr.w\tjc_olsel\n"
      << "\tlea\tjc_ostub,a0\n\tlea\t$F03000,a1\n\tmove.l\t#(jc_ostub_e-$F03000)/4,d1\n\tbsr\tjc_copyv\n"
      << "\tmove.l\t#$F03000,$F02110\t; Tom writes OLP, not the 68000 (TRM)\n"
      << "\tmove.l\t#1,$F02114\n"
      << ".olp:\n\tmove.l\t$F02114,d0\n\tbtst\t#0,d0\n\tbne.s\t.olp\n"
      << "\tmove.l\t#jc_vbl,$100\t; Tom supplies vector $40 at level 2 (m68k.h)\n";
    v.init = i.str();
    e << "\tmove.w\t#$101,$F000E0\t; INT1: enable video interrupt, clear old latch\n"
      << "\tmove.w\t#" << hx(sc.rgb ? 0x06C7u : 0x06C1u) << ",$F00028\t; VMODE: " << (sc.rgb ? "RGB16" : "CRY16")
      << ", CSYNC, BGEN, 4 cycles per pixel, on\n"
      << "\tandi.w\t#$F8FF,sr\t; enable 68000 interrupts\n";
    v.enable = e.str();
    // two video interrupts per field (jc_vph): after the last display line write the list that is not running, only
    // then report the new frame (Tom and his blitter do not compete for the bus until then); at the top before VDB only
    // switch the head. If writing is late beyond VDB, jc_vlate counts it (jcbuild --run reports it).
    h << "; VBL in two steps. After the last display line: rewrite the list not in use (the OP writes HEIGHT and\n"
         "; DATA back, it reads only the list in use), then report the new frame. At the top, before the first display\n"
         "; line: switch the head to that list via the link word. Never overwrite the list in use.\n"
         "; " << C << ": [0] requested buffer, [1] frame count, [2] buffer in the list from the next frame on.\n"
         "jc_vbl:\n"
         "\tmove.w\t#$101,$F000E0\t; clear latch\n"
         "\ttst.w\tjc_vph\n"
         "\tbeq.s\t.copy\n"
         "\tmove.w\td0,-(sp)\n"
         "\tmove.w\tjc_olnext,jc_ol+" << 2 * S + 4 << "\t; top: head to the list written below (never OLP from the 68000)\n"
         "\tmove.w\t$F00006,d0\t; VC right after the switch: it must come before VDB, else the picture starts late\n"
         "\tmove.w\t#0,$F000E2\t; INT2 at once: until then Tom's DRAM accesses wait for the 68000\n"
         "\tclr.w\tjc_vph\n"
         "\tmove.w\tjc_vbot,$F0004E\t; next interrupt after the last display line\n"
         "\tandi.w\t#$7FF,d0\n"
         "\tcmp.w\tjc_vdb,d0\n"
         "\tbcs.s\t.ok\n"
         "\taddq.w\t#1,jc_vlate\n"
         ".ok:\n"
         "\tmove.w\t(sp)+,d0\n"
         "\trte\n"
         ".copy:\n"
         "\tmove.w\tjc_vtop,$F0004E\t; next interrupt at the top, set first: if writing the list takes longer, it waits\n"
         "\t\t\t\t; in the latch and comes right after the rte (set at the end it would come a field late)\n"
      << (sc.sorted ? "\tmovem.l\td0-d4/a0-a4,-(sp)\n" : pad || ns ? "\tmovem.l\td0-d4/a0-a2,-(sp)\n" : "\tmovem.l\td0-d1/a0-a1,-(sp)\n");
    if (sc.dbl) h << "\tmove.l\t" << C << ",d0\n\tandi.l\t#1,d0\n";
    else h << "\tmoveq\t#0,d0\n";
    h << "\tmove.l\td0,-(sp)\t; buffer, reported at the end\n";
    h << "\tmoveq\t#1,d1\n"
         "\teor.w\td1,jc_olsel\n"
         "\tmove.w\tjc_olsel,d1\n"
         "\tadd.w\td1,d1\n"
         "\tadd.w\td0,d1\n"
         "\tmulu\t#24,d1\n"
         "\tlea\tjc_oltab,a0\n"
         "\tadda.w\td1,a0\n"
         "\tmove.w\tjc_olsel,d1\n";
    if (ns) h << "\tmulu\t#" << S << ",d1\n";
    else h << "\tlsl.w\t#5,d1\n";
    h << "\tlea\tjc_ol,a1\n"
         "\tadda.w\td1,a1\n"
         "\tmove.l\ta1,d1\n";
    for (int k = 0; k < (ns ? 4 : 6); ++k) h << "\tmove.l\t(a0)+,(a1)+\n";
    if (ns && sc.scaled) h << "\tlea\t16(a1),a1\t; the sprites lie in 32-byte slots (scaled objects)\n";
    if (ns) {
        // Sprites from the templates (Tom writes them only on change), LINK of the list and VDB added. The
        // list must be rewritten every field because the OP writes HEIGHT and DATA back. 134 68000 cycles per sprite.
        h << "\tlea\t" << sc.name << "_spr,a0\t; sprites: templates from Tom, plus LINK of this list and VDB\n"
             "\tlea\tjc_ollnk,a2\n"
             "\ttst.w\tjc_olsel\n"
             "\tbeq.s\t.sl\n"
             "\tadda.w\t#" << 8 * ns << ",a2\n"
             ".sl:\n"
             "\tmoveq\t#0,d0\n"
             "\tmove.w\tjc_vdb,d0\n"
             "\tlsl.w\t#3,d0\n"
             "\tmoveq\t#" << ns - 1 << ",d2\n";
        // sorted: the template for each slot from NAME_ord (valid half in [0], byte offsets from [1] or [1 + slots])
        const std::string R = sc.sorted ? "(a4)+" : "(a0)+";
        if (sc.sorted)
            h << "\tlea\t" << sc.name << "_ord+4,a3\t; order of the slots (sprite_sort)\n"
                 "\ttst.l\t" << sc.name << "_ord\n"
                 "\tbeq.s\t.so\n"
                 "\tlea\t" << 4 * ns << "(a3),a3\n"
                 ".so:\n";
        h << ".sp:\n"
          << (sc.sorted ? "\tmove.l\t(a3)+,d4\n\tlea\t0(a0,d4.l),a4\n" : "")
          << "\tmove.l\t" << R << ",d3\n"
             "\tor.l\t(a2)+,d3\n"
             "\tmove.l\td3,(a1)+\n"
             "\tmove.l\t" << R << ",d3\n"
             "\tor.l\t(a2)+,d3\n"
             "\tadd.l\td0,d3\t; YPOS = VDB + 2 y\n"
             "\tmove.l\td3,(a1)+\n"
             "\tmove.l\t" << R << ",(a1)+\n"
             "\tmove.l\t" << R << ",(a1)+\n"
          << (sc.scaled ? "\tmove.l\t" + R + ",(a1)+\t; third phrase (HSCALE, VSCALE, REMAINDER)\n"
                          "\tmove.l\t" + R + ",(a1)+\n" + (sc.sorted ? "" : "\taddq.l\t#8,a0\n") + "\taddq.l\t#8,a1\n" : "")
          << "\tdbra\td2,.sp\n"
             "\tclr.l\t(a1)+\t; STOP\n"
             "\tmove.l\t#4,(a1)+\n";
    }
    h << "\tmovea.l\td1,a1\n"
         "\tmove.w\tjc_vdb,d0\n"
         "\tlsl.w\t#3,d0\n"
         "\tor.w\td0,6(a1)\t; YPOS = VDB (half lines)\n";
    if (ns)  // screen_buffer(0): HEIGHT 0, the OP does not show the frame buffer
        h << "\ttst.l\t" << C << "+12\n"
             "\tbeq.s\t.fb\n"
             "\tandi.l\t#$FF003FFF,4(a1)\t; screen_buffer(0): frame buffer object with HEIGHT 0\n"
             ".fb:\n";
    h << ""
         "\tmove.w\tjc_olsel,d1\n"
         "\tadd.w\td1,d1\n"
         "\tlea\tjc_olw,a0\n"
         "\tmove.w\t0(a0,d1.w),jc_olnext\t; link word for the head, written at the top\n"
         "\tmove.w\t#1,jc_vph\n"
         "";
    if (pad) {
        // Read both joypads once per field. JOYSTICK $F14000: written bit 15 (outputs on), bit 8
        // (sound on), bits 0..3 / 4..7 row select port 1 / 2 active low; read bits 8..11 / 12..15 the columns, active
        // low. JOYBUTS $F14002: bits 0, 1 / 2, 3 (row 0: pause and A; 1: B; 2: C; 3: option). See the TRM.
        h << "\tlea\t$F14000,a0\t; joypads: four rows, both ports -> " << C << "[4], [5]\n\tmoveq\t#0,d2\n\tmoveq\t#0,d3\n";
        static const char* sel[4] = {"$81EE", "$81DD", "$81BB", "$8177"};
        for (int r = 0; r < 4; ++r) {
            h << "\tmove.w\t#" << sel[r] << ",(a0)\t; row " << r << "\n\tmove.w\t(a0),d0\n\tnot.w\td0\n\tmove.w\t2(a0),d1\n\tnot.w\td1\n"
                 "\tmove.w\td0,d4\n\tlsr.w\t#8,d4\n\tandi.w\t#15,d4\n";
            // 68000: shifts by at most 8 places, row 3 needs 12
            auto shl = [&](const char* reg) {
                for (int n = 4 * r; n > 0; n -= 8) h << "\tlsl.w\t#" << (n > 8 ? 8 : n) << "," << reg << "\n";
            };
            shl("d4");
            h << "\tor.w\td4,d2\n\trol.w\t#4,d0\n\tandi.w\t#15,d0\n";
            shl("d0");
            h << "\tor.w\td0,d3\n"
              << "\tbtst\t#1,d1\n\tbeq.s\t.pa" << r << "\n\tbset\t#" << 16 + r << ",d2\n.pa" << r << ":\n"
              << "\tbtst\t#3,d1\n\tbeq.s\t.pb" << r << "\n\tbset\t#" << 16 + r << ",d3\n.pb" << r << ":\n";
            if (r == 0)
                h << "\tbtst\t#0,d1\n\tbeq.s\t.pc\n\tbset\t#20,d2\n.pc:\n\tbtst\t#2,d1\n\tbeq.s\t.pd\n\tbset\t#20,d3\n.pd:\n";
        }
        h << "\tmove.l\td2," << C << "+16\n\tmove.l\td3," << C << "+20\n";
    }
    // joypads before the report: Tom starts with the keys of this field, and the 68000 no longer runs next to Tom's
    // blitter (pad.jc in jagrun: 0.97 ms of handler next to the fill, about 2000 cycles more per pass)
    h << "\tmove.l\t(sp)+,d0\n"
         "\taddq.l\t#1," << C << "+4\t; only now, list and joypads done: count first, then report the buffer (Tom waits for [2])\n"
         "\tmove.l\td0," << C << "+8\n"
         "\tmove.w\t#0,$F000E2\t; INT2 only here: until then the 68000 takes precedence over Tom's loads\n";
    h << (sc.sorted ? "\tmovem.l\t(sp)+,d0-d4/a0-a4\n" : pad || ns ? "\tmovem.l\t(sp)+,d0-d4/a0-a2\n" : "\tmovem.l\t(sp)+,d0-d1/a0-a1\n") << "\trte\n\n";
    v.handler = h.str();
    const VGeo n = video_geo(sc, true), p = video_geo(sc, false);
    d << "\t.long\njc_vnt:\n\tdc.w\t" << hx(n.hdb) << "," << hx(n.hde) << "," << hx(n.vdb) << "," << hx(n.vi) << ","
      << hx(n.vib) << "\t; NTSC: HDB, HDE, VDB, VI top, VI bottom\njc_vpal:\n\tdc.w\t" << hx(p.hdb) << "," << hx(p.hde)
      << "," << hx(p.vdb) << "," << hx(p.vi) << "," << hx(p.vib) << "\t; PAL\n";
    d << "jc_olw:\n\tdc.w\t" << hx(uint32_t(head0 >> 16) & 0xFFFF) << "," << hx(uint32_t(head1 >> 16) & 0xFFFF)
      << "\t; link word of the head for list 0 / 1\n";
    // List templates [list][buffer]: BITMAP (TYPE 0, YPOS later, HEIGHT, LINK to the STOP,
    // DATA; depth 4 = 16 bit, PITCH 1, DWIDTH = IWIDTH = phrases per line), then STOP (0, 4)
    d << "\t.long\njc_oltab:\n";
    const uint64_t pw = uint64_t(sc.w) / 4;
    for (int l = 0; l < 2; ++l)
        for (int k = 0; k < 2; ++k) {
            const uint32_t a = fb + (sc.dbl ? uint32_t(k) * sc.buf_longs() * 4 : 0);
            const uint32_t L = olist + S * uint32_t(l);
            const uint64_t p0 = (uint64_t(a >> 3) << 43) | (uint64_t((L + sc.slot()) >> 3) << 24) | (uint64_t(sc.h) << 14);
            const uint64_t p1 = (pw << 28) | (pw << 18) | (1ull << 15) | (4ull << 12);
            d << "\tdc.l\t" << hx(uint32_t(p0 >> 32)) << "," << hx(uint32_t(p0)) << "," << hx(uint32_t(p1 >> 32)) << ","
              << hx(uint32_t(p1)) << ",0,4\t; list " << l << ", buffer " << k << "\n";
        }
    if (ns) {
        // LINK per list and sprite: next object, the last one points to the STOP (bits 24..42 of the first phrase)
        d << "jc_ollnk:\n";
        for (int l = 0; l < 2; ++l)
            for (int k = 0; k < ns; ++k) {
                const uint64_t lk = uint64_t((olist + S * uint32_t(l) + sc.slot() * uint32_t(k + 2)) >> 3) << 24;
                d << "\tdc.l\t" << hx(uint32_t(lk >> 32)) << "," << hx(uint32_t(lk)) << "\n";
            }
    }
    // OLP stub for Tom's RAM (runs once before the images are loaded)
    d << "\t.long\njc_ostub:\n\t.gpu\n\t.org\t$F03000\n"
      << "\tmovei\t#" << HD << ",r0\n\trorq\t#16,r0\t; OLP (to the head) takes the address with swapped halves\n"
      << "\tmovei\t#$F00020,r1\n\tstore\tr0,(r1)\n\tmovei\t#$F02114,r1\n\tmoveq\t#0,r0\n"
      << "\tstore\tr0,(r1)\t; Tom halts itself\n\tnop\n\tnop\n\tnop\njc_ostub_e:\n\t.68000\n";
    v.data = d.str();
    v.bss = "\t.long\njc_olsel:\n\t.ds.w\t1\njc_vdb:\n\t.ds.w\t1\njc_vtop:\n\t.ds.w\t1\njc_vbot:\n\t.ds.w\t1\n"
            "jc_vph:\n\t.ds.w\t1\njc_olnext:\n\t.ds.w\t1\njc_vlate::\n\t.ds.w\t1\n";
    return v;
}

}  // namespace

// The 93C46 in the cartridge (64 words of 16 bits, Microwire) seen from the 68000. Wiring (TRM p. 96): a write to
// GPIO_0 ($F14800) clocks one bit with DI = bit 0, a read there clocks without data; every access to GPIO_1
// ($F15000) pulses CS (ends the command, starts programming after WRITE); DO is bit 0 of JOYSTICK ($F14000).
// Commands from the 93Cx6 datasheet: start bit 1, two command bits, six address bits; READ: dummy 0, then 16 bits,
// highest first; WRITE: 16 data bits, programming up to 10 ms; EWEN/EWDS.
// Clock: at least about 80 68000 cycles between two clocks (6 us, below 170 kHz; the datasheet allows 1 MHz).
// Written from the datasheet and the TRM.
static std::string eeprom_68k() {
    return "; EEPROM 93C46: jc_eep_load fills jc_eep, jc_eep_serve writes one changed word (call it at most\n"
           "; once per 10 ms), jc_eep_flush writes all and waits. Callable from C (d0/d1 are lost).\n"
           "jc_eep_out:\t; d1 bits of d0 to the EEPROM, highest first (a0 = GPIO_0)\n"
           "\tsubq.w\t#1,d1\n"
           ".o:\n\tbtst\td1,d0\n\tsne\td2\n\tandi.w\t#1,d2\n"
           "\tmove.w\td2,(a0)\t; a clock with DI = bit 0\n"
           "\tmoveq\t#3,d2\n.d:\n\tdbra\td2,.d\t; slower clock (datasheet: up to 1 MHz)\n"
           "\tdbra\td1,.o\n\trts\n"
           "jc_eep_cmd:\t; d0: 9 command bits (start, op, address) in a fresh selection\n"
           "\ttst.w\t$F15000\t; CS pulse: ends the previous command\n"
           "\tmoveq\t#9,d1\n\tbra\tjc_eep_out\n"
           "jc_eep_rd:\t; d0 word number -> d0 its value\n"
           "\tori.w\t#$180,d0\t; READ: 1 10 aaaaaa\n"
           "\tbsr\tjc_eep_cmd\n"
           "\tmoveq\t#0,d0\n\tmoveq\t#15,d1\n"
           ".r:\n\ttst.w\t(a0)\t; a clock without data: the next bit appears on DO\n"
           "\tmoveq\t#3,d2\n.rd:\n\tdbra\td2,.rd\n"
           "\tmove.w\t$F14000,d2\t; DO in bit 0 of JOYSTICK\n"
           "\tlsr.w\t#1,d2\n\taddx.w\td0,d0\n"
           "\tdbra\td1,.r\n"
           "\ttst.w\t$F15000\n\trts\n"
           "jc_eep_load::\n_jc_eep_load::\n"
           "\tmovem.l\td0-d4/a0-a2,-(sp)\n"
           "\tlea\t$F14800,a0\n\tlea\tjc_eep,a1\n\tlea\tjc_eepc,a2\n\tmoveq\t#0,d4\n"
           ".l:\n\tmove.l\td4,d0\n\tbsr\tjc_eep_rd\n\tmove.l\td0,(a1)+\n\tmove.w\td0,(a2)+\n"
           "\taddq.w\t#1,d4\n\tcmpi.w\t#64,d4\n\tbne.s\t.l\n"
           "\tclr.l\t(a1)+\t; no request\n\tclr.l\t(a1)\t; not writing\n\tclr.w\tjc_eepw\n"
           "\tmovem.l\t(sp)+,d0-d4/a0-a2\n\trts\n"
           "jc_eep_serve::\n_jc_eep_serve::\t; one step; d0 = 1 while a word is programming\n"
           "\tmovem.l\td1-d4/a0-a2,-(sp)\n"
           "\tlea\t$F14800,a0\n"
           "\ttst.w\tjc_eepw\n\tbeq.s\t.s1\n"
           "\tclr.w\tjc_eepw\n"
           "\tmove.w\t#$100,d0\t; EWDS: 1 00 00xxxx, after the programming time\n"
           "\tbsr\tjc_eep_cmd\n\ttst.w\t$F15000\n"
           ".s1:\n\tlea\tjc_eep,a1\n"
           "\ttst.l\t256(a1)\t; Tom's request\n\tbne.s\t.s2\n"
           "\ttst.l\t260(a1)\t; or words still to write\n\tbeq.s\t.no\n"
           ".s2:\n\tmove.l\t#1,260(a1)\t; busy first, then take the request: eeprom_busy() never sees 0 in between\n"
           "\tclr.l\t256(a1)\n"
           "\tlea\tjc_eepc,a2\n\tmoveq\t#0,d4\n"
           ".s3:\n\tmove.l\t(a1)+,d3\n\tcmp.w\t(a2)+,d3\n\tbne.s\t.wr\t; never write an unchanged word\n"
           "\taddq.w\t#1,d4\n\tcmpi.w\t#64,d4\n\tbne.s\t.s3\n"
           "\tclr.l\tjc_eep+260\t; all words are in the chip\n"
           ".no:\n\tmoveq\t#0,d0\n\tbra.s\t.e\n"
           ".wr:\n\tmove.w\td3,-2(a2)\n"
           "\tmove.w\t#$130,d0\t; EWEN: 1 00 11xxxx\n\tbsr\tjc_eep_cmd\n"
           "\tmove.l\td4,d0\n\tori.w\t#$140,d0\t; WRITE: 1 01 aaaaaa, then 16 data bits\n"
           "\tswap\td0\n\tmove.w\td3,d0\n"
           "\ttst.w\t$F15000\n\tmoveq\t#25,d1\n\tbsr\tjc_eep_out\n"
           "\ttst.w\t$F15000\t; CS low: the chip programs the word (up to 10 ms)\n"
           "\tmove.w\t#1,jc_eepw\n\tmoveq\t#1,d0\n"
           ".e:\n\tmovem.l\t(sp)+,d1-d4/a0-a2\n\trts\n"
           "jc_eep_flush::\n_jc_eep_flush::\t; write all changed words, 11 ms per word\n"
           "\tmove.l\td1,-(sp)\n"
           ".f:\n\tbsr\tjc_eep_serve\n\ttst.w\tjc_eepw\n\tbeq.s\t.fe\n"
           "\tmove.l\t#8200,d1\t; 11 ms: 8200 x 18 cycles at 13.3 MHz\n"
           ".fw:\n\tsubq.l\t#1,d1\n\tbne.s\t.fw\n\tbra.s\t.f\n"
           ".fe:\n\tmove.l\t(sp)+,d1\n\trts\n\n";
}

// Time of the object processor per line against its budget. Numbers measured on hardware:
// about 9.5 cycles per unscaled object on the line, at most 5 per object the OP only
// runs over, 3 cycles per phrase at 16 bit; the OP has about 1610 cycles of an NTSC line.
namespace {
// per call the cost on a line (unscaled); sprite_clut with 1..8 bits: 0.5 per pixel (measured); scaled sprites are
// counted from the largest scale
struct SprUse {
    int widest = 0;        // widest sprite in source pixels
    double cost = 0;       // most expensive unscaled sprite on a line
    int scale = 0;         // largest constant scale from sprite_scale (3.5), 0: none
    bool unknown = false, scale_unknown = false;
};
void sprite_widths(const Expr* e, SprUse& s) {
    if (!e) return;
    const bool spr = e->k == Expr::Call && e->name == "sprite" && e->args.size() == 6;
    const bool clut = e->k == Expr::Call && e->name == "sprite_clut" && e->args.size() == 8;
    if (spr || clut) {
        if (e->args[2]->k == Expr::Num) {
            const int w = int(e->args[2]->num);
            s.widest = std::max(s.widest, w);
            const bool deep = spr || e->args[6]->k != Expr::Num || e->args[6]->num >= 16;
            s.cost = std::max(s.cost, deep ? 9.5 + 3.0 * ((w + 3) / 4) : 9.5 + 0.5 * w);
        } else {
            s.unknown = true;
        }
    }
    if (e->k == Expr::Call && e->name == "sprite_scale" && e->args.size() == 3) {
        for (int k = 1; k < 3; ++k) {
            if (e->args[size_t(k)]->k == Expr::Num) s.scale = std::max(s.scale, int(e->args[size_t(k)]->num) & 255);
            else s.scale_unknown = true;
        }
    }
    sprite_widths(e->a.get(), s);
    sprite_widths(e->b.get(), s);
    for (const auto& x : e->args) sprite_widths(x.get(), s);
}
void sprite_widths(const std::vector<StmtP>& ss, SprUse& u) {
    for (const StmtP& s : ss) {
        for (const Expr* e : {s->e.get(), s->lhs.get(), s->from.get(), s->to.get()}) sprite_widths(e, u);
        sprite_widths(s->body, u);
        sprite_widths(s->els, u);
    }
}
}  // namespace

// Frame budget. Cycles per iteration of `frame` against the time of N fields (NTSC 442780 cycles).
// Cycles of an iteration with the OP. The OP reads only from the first display line (disp_from cycles after the VBL)
// and only disp_len cycles per field; the blitter's running time stretches there by s / (1 - s) with s = share of the
// OP in a display line. Measured: fl_auto 1251 (without OP 1250), fl_dram 1793 (1788), both entirely in the blanking
// interval; pad 46178.
// The iteration begins only when the 68000 has written the list in the VBL and enabled INT2 (vbl68; until then the
// 68000 in its interrupt takes precedence over Tom's loads). The part of it that lies in display lines runs at
// (1 - s): the 68000 copy is bus bound. Tom's own DRAM accesses in display lines: the OP holds the bus in one block of
// B = s * 1690 cycles per line; if Tom accesses DRAM more often than every B cycles (gap I = cycles / accesses), he
// waits for almost the whole block (B - I/2), otherwise only with probability B / I, B / 2 on average. jagrun
// (starfall, 2 layers, 24 sprites): iteration from 21010 cycles after the VBL, 11500 to 13300 cycles long; the model
// predicted 6400 before (start at the VBL assumed).
double frame_start(const BuildMain& bm) {
    if (bm.vbl68 <= bm.disp_from || bm.op_line <= 0 || bm.op_line >= 1) return bm.vbl68;
    return bm.disp_from + (bm.vbl68 - bm.disp_from) / (1.0 - bm.op_line);
}

double frame_with_op(const BuildMain& bm, const FrameStat& f) {
    if (bm.op_line <= 0 || bm.op_line >= 1) return f.cycles;
    const double s = bm.op_line, stretch = s / (1.0 - s), field = double(kFieldCycles);
    auto shown = [&](double t) {  // cycles from 0 (VBL) to t that lie in display lines
        const double full = std::floor(t / field), rest = t - full * field;
        return full * bm.disp_len + std::clamp(rest - bm.disp_from, 0.0, bm.disp_len);
    };
    const double off = frame_start(bm);
    const double acc = double(f.loads + f.stores), blk = s * 1690.0;
    const double gap = acc > 0 ? f.cycles / acc : 1e9;
    const double w = gap < blk ? blk - gap / 2 : blk * blk / (2.0 * gap);   // wait per display line
    const double tom = std::max(0.0, f.cycles - f.blit) * (1690.0 / (1690.0 - std::min(w, 1600.0)) - 1.0);
    double t = f.cycles;
    for (int k = 0; k < 8 && t > 0; ++k) {
        const double frac = (shown(off + t) - shown(off)) / t;
        t = f.cycles + (f.blit * stretch + tom) * frac;
    }
    return t;
}

double frame_cost(const BuildMain& bm) {
    double w = 0;
    for (const FrameStat& f : bm.frames) w = std::max(w, frame_with_op(bm, f));
    return w;
}

std::string frame_report(const Unit& u, const BuildMain& bm) {
    std::ostringstream m;
    char t[700];
    const double budget = double(kFieldCycles) * bm.frame_fields;
    auto with_op = [&](const FrameStat& f) { return frame_with_op(bm, f); };
    m << "\n## Frame budget (Tom, simulator, first " << bm.frames.size() << " passes of `frame`)\n\n";
    std::snprintf(t, sizeof t, "One pass per %d field%s: %.0f cycles (NTSC, %.2f Hz).\n\n", bm.frame_fields,
                  bm.frame_fields > 1 ? "s" : "", budget, 26590906.0 / budget);
    m << t << "| Pass | Cycles | With the OP | Of the budget | Waiting for the bus | Blitter running | DRAM loads | DRAM stores "
              "| Blits | Most expensive line |\n|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|\n";
    size_t worst = 0;
    for (size_t k = 0; k < bm.frames.size(); ++k) {
        const FrameStat& f = bm.frames[k];
        if (with_op(f) > with_op(bm.frames[worst])) worst = k;
        std::string text = f.top_line >= 1 && size_t(f.top_line) <= u.lines.size() ? u.lines[size_t(f.top_line - 1)] : "";
        const size_t b = text.find_first_not_of(" \t");
        text = b == std::string::npos ? "" : text.substr(b, 60);
        // with import, name the line in its file (game.jc:46), not the line in the assembled text
        std::string at = u.files.size() > 1 ? u.where(f.top_line) : "line " + std::to_string(f.top_line);
        if (const size_t sl = at.find_last_of("/\\"); sl != std::string::npos) at = at.substr(sl + 1);
        std::snprintf(t, sizeof t, "| %zu | %.0f | %.0f | %.1f %% | %.0f | %.0f | %lld | %lld | %lld | %s, %.0f cycles: `%s` |\n",
                      k + 1, f.cycles, with_op(f), with_op(f) / budget * 100.0, f.bus, f.blit, (long long)f.loads,
                      (long long)f.stores, (long long)f.blits, at.c_str(), f.top_cycles, text.c_str());
        m << t;
    }
    const FrameStat& w = bm.frames[worst];
    const double wc = with_op(w);
    std::snprintf(t, sizeof t, "\nSlowest pass: %.0f cycles with the OP, %.1f %% of the budget, %.0f cycles free.\n", wc,
                  wc / budget * 100.0, budget - wc);
    m << t;
    if (wc > budget) {
        const int need = int(std::ceil(wc / double(kFieldCycles)));
        std::snprintf(t, sizeof t,
                      "WARNING: the slowest pass does not fit into %d field%s; the program runs at %.1f pictures per "
                      "second there. Use `frame %d { }` or make line %d cheaper.\n",
                      bm.frame_fields, bm.frame_fields > 1 ? "s" : "", 26590906.0 / (double(kFieldCycles) * need), need,
                      w.top_line);
        m << t;
    }
    std::snprintf(t, sizeof t,
                  "\"With the OP\": the Object Processor holds the bus for %.1f %% of a display line (its cycles of "
                  "1690), on %d of 262 lines. The first display line comes %.0f cycles after the vertical blank "
                  "interrupt; a pass starts when the 68000 has written the object list there (%.0f cycles after it, "
                  "until then Tom's DRAM accesses wait). In display lines the blitter's running time is stretched by "
                  "that share and Tom waits for the OP at his DRAM accesses (%.0f per line at this pass's access "
                  "rate). Not in the prediction: Jerry's and the 68000's other bus traffic.\n"
                  "Check in jagrun: pass starts at $%X, waiting starts at $%X (symbols jc_frame_begin, jc_frame_wait).\n",
                  bm.op_line * 100.0, u.screens[0].h, bm.disp_from, frame_start(bm), [&] {
                      const double acc = double(w.loads + w.stores), blk = bm.op_line * 1690.0;
                      const double gap = acc > 0 ? w.cycles / acc : 1e9;
                      return gap < blk ? blk - gap / 2 : blk * blk / (2.0 * gap);
                  }(), bm.frame_begin, bm.frame_wait);
    m << t;
    return m.str();
}

std::string op_budget(const Unit& u) {
    if (u.screens.empty()) return "";
    const Screen& sc = u.screens[0];
    const double kObj = 9.5, kWalk = 5.0, kPhrase = 3.0, kLine = 1610.0;
    const double bg = kObj + kPhrase * sc.w / 4;
    std::ostringstream m;
    char t[400];
    m << "\n## Object Processor: time per display line\n\n";
    std::snprintf(t, sizeof t, "Frame buffer %d pixels wide at 16 bits: %.1f cycles per line (9.5 for the object, 3 per phrase).\n",
                  sc.w, bg);
    m << t;
    // Layers (measured on hardware): at most two pieces on a line (wrap in x), together the screen width plus up to
    // two started phrases; 0.75 cycles per pixel at 16 bits, 0.5 at 8 bits and below (4 bits is not cheaper), 9.5 per
    // object on the line, at most 5 per object walked over (the two pieces of the other half). From the cartridge a
    // phrase costs about 20 cycles instead of 3: the layers read from DRAM.
    double lay = 0;
    for (const Layer& l : u.layers) {
        const double px = sc.w + 2.0 * l.ppp(), per = l.bits == 16 ? 0.75 : 0.5;
        const double one = kObj + sc.w * per + kWalk * 3, two = 2 * kObj + px * per + 2 * kWalk;
        const double c = std::max(one, two);
        lay += c;
        // redrawing a row of tiles: blit_copy per tile line, measured for blitter sprites in phrase mode:
        // 37 + 3.31 cycles per pixel at 16 bits, 39 + 1.65 at 8 bits
        const double tl = l.bits == 16 ? 37 + 3.31 * l.w : 39 + 1.65 * l.w * l.bits / 8;
        char rd[200];
        std::snprintf(rd, sizeof rd, "a new column of tiles costs the blitter about %.0f cycles (%d tiles of %d lines, "
                      "%.0f per line, measured), a new row %.0f", tl * l.h * (l.bh / l.h), l.bh / l.h, l.h, tl,
                      tl * l.h * (l.bw / l.w));
        std::snprintf(t, sizeof t,
                      "%s %s (%s, %d bits%s): %.1f cycles per line where it wraps in x (two objects, %.0f pixels), "
                      "%.1f elsewhere (one object); %s.\n",
                      l.tiles ? "Tile map" : "Layer", l.name.c_str(),
                      (l.tiles ? "tiles " + std::to_string(l.w) + " x " + std::to_string(l.h) + ", ring " + std::to_string(l.bw) +
                                     " x " + std::to_string(l.bh)
                               : std::to_string(l.w) + " x " + std::to_string(l.h)).c_str(),
                      l.bits, l.trans ? ", transparent" : "", two, px, one,
                      l.tiles ? rd : "the image is read from DRAM");
        m << t;
    }
    if (!u.layers.empty()) {
        const double all = bg + lay;
        std::snprintf(t, sizeof t,
                      "Frame buffer and %zu layer%s: %.1f of about 1610 cycles per line (%.0f %%); with `screen_buffer(0)` "
                      "(the frame buffer hidden) %.1f (%.0f %%). Room for about %d layers of 16 bits as wide as the screen "
                      "(measured: 6 screen-wide 16-bit objects per line).\n",
                      u.layers.size(), u.layers.size() > 1 ? "s" : "", all, all / kLine * 100.0, lay + kWalk,
                      (lay + kWalk) / kLine * 100.0, int(kLine / (kObj + sc.w * 0.75)));
        m << t;
        if (all > kLine)
            m << "WARNING: the frame buffer and the layers together do not fit into a display line; hide the frame "
                 "buffer with screen_buffer(0) or use 8-bit layers.\n";
    }
    if (sc.sprites) {
        SprUse su;
        for (const Func& f : u.funcs) sprite_widths(f.body, su);
        int w = su.widest;
        bool unknown = su.unknown;
        if (!w) w = 16, unknown = true;
        double on = std::max(su.cost, kObj + kPhrase * ((w + 3) / 4) * (su.cost > 0 ? 0 : 1));
        if (sc.scaled) {
            // scaled, measured on hardware: 77 sprites per line at 8 source pixels and scale 0.5 and 1, 58 at 2;
            // 8 bits, 16 pixels: 58 at 1, 37 at 2. One line fits all within 6 %: 12 + 0.72 per pixel, counting the
            // larger of source and shown pixels.
            const int s = su.scale_unknown || !su.scale ? std::max(su.scale, 64) : su.scale;
            on = std::max(on, 12.0 + 0.72 * std::max(double(w), w * s / 32.0));
            std::snprintf(t, sizeof t, "Scaled sprites (`scaled`): 12 cycles each plus 0.72 per pixel (the larger of source "
                          "and shown pixels), largest scale %.2f%s.\n", s / 32.0,
                          su.scale_unknown || !su.scale ? " (not constant everywhere: assumed 2.0 or more)" : "");
            m << t;
        }
        const double all = bg + lay + sc.sprites * on, none = bg + lay + sc.sprites * kWalk;
        std::snprintf(t, sizeof t,
                      "%d sprites: %.1f cycles each on a line it covers (widest sprite %d pixels%s), at most 5 on every other "
                      "line (the OP walks over every object of the list on every line).\n"
                      "Worst case, all %d on one line: %.1f of about 1610 cycles (%.0f %%). No sprite on the line: %.1f (%.0f %%).\n",
                      sc.sprites, on, w, unknown ? ", width not constant everywhere: assumed" : "", sc.sprites, all,
                      all / kLine * 100.0, none, none / kLine * 100.0);
        m << t;
        if (all > kLine)
            m << "WARNING: with all sprites on one line the OP does not finish the line; the last sprites of the list "
                 "are cut off there. Use fewer or narrower sprites, or keep them apart vertically.\n";
        std::snprintf(t, sizeof t, "Room on a line next to the frame buffer%s: %d sprites of %d pixels.\n",
                      u.layers.empty() ? "" : " and the layers", int(std::max(0.0, kLine - bg - lay) / on), w);
        m << t;
    }
    {
        // the 68000 writes the list after the last display line; it must be done before VDB (at the top it only
        // switches the head). Later: the picture starts the missing lines late (jagrun counts it in jc_vlate).
        const double need = vbl68_cycles(u, sc, u.uses_pad), have = vbl_deadline(sc);
        const int ns = sc.slots();
        std::snprintf(t, sizeof t,
                      "68000 after the last display line: about %.0f cycles to write the list%s%s (jagrun), "
                      "%.0f available until the first display line (%.0f %%). The next frame is reported only when the "
                      "list is written: Tom and the blitter do not compete for the bus meanwhile.\n",
                      need, ns ? " with " : "", ns ? (std::to_string(ns) + (u.layers.empty() ? " sprite slots" : " sprite slots and layer pieces")).c_str() : "",
                      have, need / have * 100.0);
        m << t;
        m << vbl_list_warning(u, sc, u.uses_pad);
    }
    m << "The OP takes this time from the bus on every display line: Tom's DRAM accesses and the blitter wait meanwhile.\n";
    return m.str();
}

Build make_build(const Unit& u, const std::vector<Compiled>& fs, const BuildOpts& o, const std::string& src_name) {
    Build b;
    // entries: gpu fn main, dsp fn dsp_main (or dsp fn main if Tom has no main)
    const Func* gmain = nullptr;
    const Func* dmain = nullptr;
    for (const Func& f : u.funcs) {
        if (f.name == "main" && f.cpu == Cpu::Gpu) gmain = &f;
        if ((f.name == "dsp_main" || f.name == "main") && f.cpu == Cpu::Dsp) dmain = &f;
    }
    for (const Func* f : {gmain, dmain})
        if (f && !f->params.empty()) throw CompileError(f->line, f->name + ": entry point takes no arguments");
    if (o.start && !gmain && !dmain)
        throw CompileError(0, "program build: gpu fn main() or dsp fn dsp_main() missing (or --lib)");

    // DRAM data (fixed addresses as in the measurement frame) and the result block behind it
    Program dram;
    append_data(dram, u, Cpu::Gpu);
    uint32_t a = kDramData;
    for (const ExtData& d : dram.ext) a = std::max(a, (d.addr + 4u * uint32_t(d.v.size()) + 7u) & ~7u);
    b.result = a;
    if (b.result + 16 > kDramDataEnd) throw CompileError(0, "DRAM data too large for the result block");
    const Screen* scr = u.screens.empty() ? nullptr : &u.screens[0];
    if (scr) {
        // Two object lists of 32 bytes each (BITMAP 2 phrases on 16 bytes, STOP), both in a 64-byte block:
        // same upper 16 address bits, switching with one word write to OLP.
        // with sprites 16 x (N + 2) bytes per list; both in the same 2 KB block (aligned for 2 lists)
        uint32_t al = 64;
        while (al < 2 * scr->list_bytes()) al *= 2;
        b.olist = (b.result + 16 + al - 1) & ~(al - 1);
        if (b.olist + 2 * scr->list_bytes() + 16 > kDramDataEnd) throw CompileError(scr->line, "DRAM data too large for the object lists");
    }
    VideoAsm va;
    if (scr) {
        uint32_t fb = 0;
        for (const ExtData& d : dram.ext)
            if (d.name == scr->name) fb = d.addr;
        // without its own start (--lib) the VBL always reads the pads: the C main program takes them from [4] and [5]
        va = video_asm(*scr, fb, b.olist, u.uses_pad || !o.start);
    }

    // local data: into the image of the processor whose functions use them
    std::map<std::string, std::set<Cpu>> users;
    for (const Compiled& c : fs)
        for (const std::string& s : used_syms(c)) users[s].insert(c.src->cpu);
    bool has_gpu = false, has_dsp = false;
    for (const Compiled& c : fs) (c.src->cpu == Cpu::Gpu ? has_gpu : has_dsp) = true;
    auto data_cpu = [&](const Data& d) {
        const auto it = users.find(d.name);
        if (it != users.end() && it->second.size() > 1)
            throw CompileError(d.line, d.name + ": local data used by both Tom and Jerry; declare separate "
                                                "data per processor (each local RAM has its own copy)");
        if (it != users.end()) return *it->second.begin();
        return has_gpu ? Cpu::Gpu : Cpu::Dsp;
    };

    // with jobs for Jerry first Jerry's image, so that the simulator computes Tom's main with Jerry's runs
    const bool jobs_first = !u.jobs.empty() && has_gpu && has_dsp;
    uint32_t ram_limit[2] = {};  // Tom, Jerry: end of the local RAM a program may use
    const std::vector<Cpu> order = jobs_first ? std::vector<Cpu>{Cpu::Dsp, Cpu::Gpu} : std::vector<Cpu>{Cpu::Gpu, Cpu::Dsp};
    for (Cpu cpu : order) {
        if (!(cpu == Cpu::Gpu ? has_gpu : has_dsp)) continue;
        const Cpuinfo& ci = cpu == Cpu::Gpu ? kGpu : kDsp;
        const std::string T = ci.tag;
        Program p;
        p.cpu = cpu;
        p.org = ci.ram;
        p.ext = dram.ext;
        // interrupt handlers of this processor
        std::vector<const Func*> isr;
        for (const Func& f : u.funcs)
            if (f.cpu == cpu && f.irq >= 0) {
                for (const Func* g : isr)
                    if (g->irq == f.irq) throw CompileError(f.line, "second handler for the same source");
                if (!f.params.empty() || f.ret.k != Type::Void)
                    throw CompileError(f.line, f.name + ": handler must have no arguments and no result");
                isr.push_back(&f);
            }
        uint32_t enables = 0;
        int maxv = -1;
        for (const Func* f : isr) {
            enables |= f->irq == 5 ? (1u << 16) : (1u << (4 + f->irq));
            maxv = std::max(maxv, f->irq);
        }
        const uint32_t flags_addr = ci.ram == 0xF03000 ? 0xF02100 : 0xF1A100;
        if (!isr.empty()) {
            // vectors: 16 bytes each from the start of local RAM (TRM)
            p.comment("interrupt vectors (16 bytes per source)");
            for (int v = 0; v <= maxv; ++v) {
                const Func* h = nullptr;
                for (const Func* f : isr)
                    if (f->irq == v) h = f;
                int words = 0;
                if (h) {
                    Ins mi = I(Op::MOVEI, -1, 30);
                    mi.sym = "jc_isr_" + T + std::to_string(v);
                    p.ins(mi);
                    p.ins(Ijump(cc::T, 30));
                    words = 4;
                }
                for (; words < 8; ++words) p.ins(I(Op::NOP, -1, -1));
            }
        }
        // Entry: read the mailbox (function, r0..r7), call, store r0, halt by itself (GO = 0).
        p.comment("entry from the mailbox " + hx(ci.mbox) + ": function, r0..r7; result r0 to +36");
        p.label("jc_entry_" + T, true);
        if (!isr.empty()) {
            // Bank 0 belongs to the handlers (r31 stack), the main code runs in bank 1 (REGPAGE): no saving in the
            // handler. Clear old latches, sources free.
            p.ins(I(Op::MOVEI, -1, 31, int32_t(ci.mbox)));
            p.ins(I(Op::MOVEI, -1, 29, int32_t(flags_addr)));
            const uint32_t latches = (enables & 0x1F0u) << 5 | (enables & (1u << 16) ? (1u << 17) : 0u);
            p.ins(I(Op::MOVEI, -1, 28, int32_t((1u << 14) | enables | latches)));
            p.ins(I(Op::STORE, 29, 28));
            p.ins(I(Op::NOP, -1, -1));
            p.ins(I(Op::NOP, -1, -1));
            p.ins(I(Op::NOP, -1, -1));
        }
        p.ins(I(Op::MOVEI, -1, 29, int32_t(ci.mbox)));
        p.ins(I(Op::LOAD, 29, 28));
        for (int r = 0; r < 8; ++r) {
            p.ins(I(Op::ADDQT, -1, 29, 4));
            p.ins(I(Op::LOAD, 29, r));
        }
        p.label("jc_call_" + T);
        p.ins(I(Op::MOVEPC, -1, 30));
        p.ins(Ijump(cc::T, 28));
        p.ins(I(Op::ADDQT, -1, 30, 6));
        p.label("jc_back_" + T);
        p.ins(I(Op::MOVEI, -1, 29, int32_t(ci.mbox + 36)));
        p.ins(I(Op::STORE, 29, 0));
        if (!isr.empty()) {  // interrupts off, back to bank 0
            p.ins(I(Op::MOVEI, -1, 29, int32_t(flags_addr)));
            p.ins(I(Op::MOVEQ, -1, 28, 0));
            p.ins(I(Op::STORE, 29, 28));
            p.ins(I(Op::NOP, -1, -1));
            p.ins(I(Op::NOP, -1, -1));
            p.ins(I(Op::NOP, -1, -1));
        }
        // Without display output the 68000 sleeps in the start-up until Tom is done; Tom halts and wakes it in the same
        // write (G_CTRL = CPUINT, GPUGO 0: Tom CPUINT -> 68000 in STOP)
        const bool wake = cpu == Cpu::Gpu && o.start && !scr && gmain;
        p.ins(I(Op::MOVEI, -1, 29, int32_t(ci.ctrl)));
        p.ins(I(Op::MOVEQ, -1, 28, wake ? 2 : 0));
        p.ins(I(Op::STORE, 29, 28));
        p.ins(I(Op::NOP, -1, -1));
        p.ins(I(Op::NOP, -1, -1));
        p.label("jc_halt_" + T);
        p.ins(Ijr(cc::T, "jc_halt_" + T));
        p.ins(I(Op::NOP, -1, -1));
        // Handler frame: save the flags on entry (Z/C/N of the main code), call the handler (convention: bank 0),
        // IMASK off and clear latches in one write in the slot of the return.
        for (const Func* h : isr) {
            const std::string V = std::to_string(h->irq);
            p.comment("Interrupt " + V + ": " + h->name);
            p.label("jc_isr_" + T + V);
            p.ins(I(Op::MOVEI, -1, 30, int32_t(flags_addr)));
            p.ins(I(Op::LOAD, 30, 29));
            Ins mi = I(Op::MOVEI, -1, 28);
            mi.sym = h->name;
            p.ins(mi);
            p.ins(I(Op::MOVEPC, -1, 30));
            p.ins(Ijump(cc::T, 28));
            p.ins(I(Op::ADDQT, -1, 30, 6));
            p.label("jc_isr_" + T + V + "_ret");
            p.ins(I(Op::MOVEI, -1, 30, int32_t(flags_addr)));
            p.ins(I(Op::BCLR, -1, 29, 3));
            p.ins(I(Op::BSET, -1, 29, h->irq == 5 ? 17 : 9 + h->irq));
            p.ins(I(Op::LOAD, 31, 28));
            p.ins(I(Op::ADDQ, -1, 28, 2));
            p.ins(I(Op::ADDQ, -1, 31, 4));
            p.ins(Ijump(cc::T, 28));
            p.ins(I(Op::STORE, 30, 29));
        }
        for (const Compiled& c : fs)
            if (c.src->cpu == cpu && !c.src->overlay) {
                p.comment("jc function " + c.src->name);
                append(p, c);
                if (c.src->irq >= 0)
                    for (const Line& l : c.lines)
                        if (l.k == Line::K::Ins &&
                            (l.ins.op == Op::DIV || l.ins.op == Op::IMULTN || l.ins.op == Op::IMACN))
                            throw CompileError(l.ins.line, c.src->name +
                                                               ": no DIV or MAC in a handler (corrupts a running division "
                                                               "or MAC chain of the main code)");
            }
        // local data of this processor
        Program q;
        append_data(q, u, cpu);
        bool in_skip = false;
        for (const Line& l : q.lines) {
            if (l.k == Line::K::Label) {
                const Data* d = nullptr;
                for (const Data& x : u.data)
                    if (x.name == l.text && x.space == Space::Local) d = &x;
                in_skip = d && data_cpu(*d) != cpu;
            }
            if (in_skip && (l.k == Line::K::Label || l.k == Line::K::Long)) continue;
            p.lines.push_back(l);
        }
        uint32_t after = scr ? b.olist + 2 * scr->list_bytes() + 16 : b.result + 16;
        for (const Program& o : b.progs)  // Jerry's images behind Tom's
            for (const Overlay& v : o.ovls) after = std::max(after, v.img + v.bytes);
        append_overlays(p, fs, cpu, after);  // behind the result block and object lists  // jc_ovl_cur before jc_end (jc_init loads it with 0)
        p.align4();
        p.label("jc_end_" + T);
        p.assign();
        const uint32_t limit = isr.empty() ? ci.mbox : ci.mbox - 16;  // 16 bytes of interrupt stack below the mailbox
        ram_limit[cpu == Cpu::Dsp] = limit;
        if (p.end > limit) {
            char m[160];
            std::snprintf(m, sizeof m, "%s image too large: %u bytes, free up to the mailbox %u", T.c_str(),
                          unsigned(p.end - ci.ram), unsigned(limit - ci.ram));
            throw TooBig(cpu == Cpu::Dsp, uint32_t(p.end - limit), m);
        }
        // prediction for main: one call in the simulator
        const Func* mf = cpu == Cpu::Gpu ? gmain : dmain;
        if (mf) {
            BuildMain bm;
            bm.cpu = cpu;
            bm.func = mf->name;
            uint32_t regs[32] = {};
            regs[28] = p.labels.at(mf->name);
            if (scr && cpu == Cpu::Gpu) {  // field counter and frame limits for the simulator
                for (const ExtData& d : p.ext)
                    if (d.name == scr->name + "_ctl") p.vbl_ctl = d.addr;
                p.vbl_dbl = scr->dbl;
                p.frame_begin_line = u.frame_begin_line;
                p.frame_wait_line = u.frame_wait_line;
            }
            IssOpts jo;
            if (jobs_first && cpu == Cpu::Gpu && dmain) {
                // Jerry's run per job: from the start of dsp_main with the flag set to the STORE of the completion number.
                // Delay to the handler 68 cycles (Tom D_CTRL -> Jerry, median from the stamp before the
                // write), handler frame 37 cycles (13 instructions) plus its body.
                const Program& jp = b.progs.back();
                double body = 0;
                for (const BuildMain& m : b.mains)
                    if (m.cpu == Cpu::Dsp && m.irq == 0) body = m.cycles;
                jo.on_dsp_int = [&jp, &u, &p, body, dmain](const std::map<uint32_t, uint32_t>& e) {
                    IssOpts o;
                    o.ext = &e;
                    o.ram.push_back({jp.labels.at("jc_jobs_flag"), 1u});
                    for (const std::string& n : u.jobs)
                        for (const ExtData& d : p.ext)
                            if (d.name == n + "_box") {
                                const uint32_t q = d.addr + 4u * uint32_t(d.v.size() - 3);
                                const auto a = e.find(q), b2 = e.find(q + 4);
                                if ((a == e.end() ? 0u : a->second) != (b2 == e.end() ? 0u : b2->second)) o.stop_store = q + 4;
                            }
                    uint32_t jr[32] = {};
                    jr[28] = jp.labels.at(dmain->name);
                    const IssResult r = run_iss(jp, "jc_call_dsp", "jc_back_dsp", jr, 20'000'000, &o);
                    std::vector<IssJobWrite> w;
                    const int64_t after = int64_t((68.0 + 37.0 + body + r.st.cycles) * kC);
                    for (const auto& [a, v] : r.ext_out) {
                        const auto f = e.find(a);
                        if (f == e.end() || f->second != v) w.push_back({after, a, v});
                    }
                    return w;
                };
            }
            const IssResult r = run_iss(p, "jc_call_" + T, "jc_back_" + T, regs, u.frame_fields ? 20'000'000 : 2'000'000,
                                        jo.on_dsp_int ? &jo : nullptr);
            for (size_t k = 0; k < r.frame_end.size(); ++k) {
                const IssStats &a = r.frame_begin[k], &e = r.frame_end[k];
                FrameStat fs;
                fs.cycles = e.cycles - a.cycles;
                fs.bus = e.bus - a.bus;
                fs.loads = e.ext_loads - a.ext_loads;
                fs.stores = e.ext_stores - a.ext_stores;
                fs.blits = e.blits - a.blits;
                fs.blit = e.blit_cycles - a.blit_cycles;
                for (const auto& [key, c] : e.by_line) {
                    if (key.second == u.frame_begin_line || key.second == u.frame_wait_line) continue;
                    const auto it = a.by_line.find(key);
                    const double dc = c - (it == a.by_line.end() ? 0.0 : it->second);
                    if (dc > fs.top_cycles) fs.top_cycles = dc, fs.top_line = key.second;
                }
                bm.frames.push_back(fs);
            }
            // the addresses are valid without a predicted pass too (camera, overlays); jagrun counts the pictures with them
            if (cpu == Cpu::Gpu && u.frame_begin_line)
                for (const Line& l : p.lines) {
                    if (l.k != Line::K::Ins) continue;
                    if (!bm.frame_begin && l.ins.line == u.frame_begin_line) bm.frame_begin = l.addr;
                    if (!bm.frame_wait && l.ins.line == u.frame_wait_line) bm.frame_wait = l.addr;
                }
            if (bm.frames.empty() && bm.frame_begin) {
                char t[256];
                std::snprintf(t, sizeof t, "\nFrame loop: no cycle prediction for its passes, measure them in jagrun (--advise).\n"
                              "Check in jagrun: pass starts at $%X, waiting starts at $%X (symbols jc_frame_begin, jc_frame_wait).\n",
                              bm.frame_begin, bm.frame_wait);
                b.frame_report = t;
            }
            if (!bm.frames.empty()) {
                bm.frame_fields = u.frame_fields;
                // Share of the OP on the bus over a field: cycles per display line (frame buffer, sprites only run over) of
                // 1690 cycles per line, on H of 262 lines (524 half lines of 845)
                double lay = 0;   // layers as in op_budget: one piece per layer on the line, three walked over
                for (const Layer& l : u.layers) lay += 9.5 + scr->w * (l.bits == 16 ? 0.75 : 0.5) + 15.0;
                bm.op_line = (9.5 + 3.0 * scr->w / 4 + 5.0 * scr->sprites + lay) / 1690.0;
                bm.op_share = bm.op_line * scr->h / 262.0;
                bm.disp_from = vbl_to_display(*scr);  // from the lower VI to VDB (NTSC 320 x 240: 43 half lines)
                bm.disp_len = scr->h * 1690.0;
                bm.vbl68 = vbl68_cycles(u, *scr, u.uses_pad || !o.start);
                b.frame_report = frame_report(u, bm);
            }
            bm.ok = r.ok;
            bm.err = r.err;
            if (int(r.frame_end.size()) == kIssFrames) bm.endless = true;  // stopped after the first frames
            if (!r.ok && r.err.find("too many steps") != std::string::npos) {  // game loop: runs without end
                bm.ok = true;
                bm.endless = true;
            }
            bm.cycles = r.st.cycles;
            bm.r0 = r.r[0];
            bm.hw = r.hw;
            b.mains.push_back(bm);
        }
        for (const Func* h : isr) {  // cost per interrupt without entry (entry: 38 to 42 cycles in total)
            BuildMain bm;
            bm.cpu = cpu;
            bm.func = h->name;
            bm.irq = h->irq;
            const std::string V = std::to_string(h->irq);
            uint32_t regs[32] = {};
            const IssResult r = run_iss(p, "jc_isr_" + T + V, "jc_isr_" + T + V + "_ret", regs);
            bm.ok = r.ok;
            bm.err = r.err;
            bm.cycles = r.st.cycles;
            bm.hw = r.hw;
            b.mains.push_back(bm);
        }
        b.progs.push_back(std::move(p));
    }

    // ---------------------------------------------------------------- rmac source
    std::ostringstream s;
    s << "; Jaguar program by jagcc from " << src_name << ". Do not edit by hand.\n"
      << "; Build: python tools/jcbuild.py " << src_name << " (rmac + rln, load at $4000).\n"
      << "; 68000 calls (gcc C, cdecl): jc_init(), jc_gpu_call(fn, a0..a7), jc_gpu_start(...), jc_gpu_wait(),\n"
      << ";   the same with dsp. Result r0 in d0. Mailbox Tom " << hx(kMboxGpu) << ", Jerry " << hx(kMboxDsp)
      << ".\n\n";
    // "==": global assignment (rmac), so that foreign 68000 code finds the addresses when linking
    s << "jc_result\t==\t" << hx(b.result) << "\t; 'JCOK', r0 of main (Tom), r0 of dsp_main (Jerry), runs\n";
    for (const ExtData& d : dram.ext) s << d.name << "\t==\t" << hx(d.addr) << "\t; DRAM, " << 4 * d.v.size() << " bytes\n";
    if (scr) s << "jc_ol\t==\t" << hx(b.olist) << "\t; two object lists of " << scr->list_bytes() << " bytes each, head (branch, STOP) at +" << 2 * scr->list_bytes() << "\n";
    s << "\n\t.68000\n\t.text\n";
    if (o.start) {
        s << "jc_start::\n"
             "\tbra.w\tjc_boot\n"
             "\t.dc.b\t'JCRT'\n"
             "\t.dc.l\tjc_result\n"
             "jc_boot:\n"
             "\tmove.w\t#$2700,sr\n"
             "\tlea\tjc_stack_top,sp\n"
             "\tmoveq\t#7,d0\t; eight zero arguments: the starts below copy nine longwords from the stack to the mailbox\n"
             ".jc_sz:\n\tclr.l\t-(sp)\n\tdbra\td0,.jc_sz\n";
        // Measurement version: output through the Skunkboard console (skunk.s is linked in)
        if (u.frame_meter) s << "\t.extern\tskunkRESET\n\t.extern\tskunkNOP\n\t.extern\tskunkCONSOLEWRITE\n\t.extern\tskunkCONSOLECLOSE\n";
        if (u.frame_meter) s << "\tjsr\tskunkRESET\n\tjsr\tskunkNOP\n\tjsr\tskunkNOP\n";
        s << "\tbsr\tjc_init\n";
        if (dmain)
            s << "\tmove.l\t#" << dmain->name << ",-(sp)\n\tbsr\tjc_dsp_start\n\taddq.l\t#4,sp\n";
        // With display output the 68000 sleeps while Tom and Jerry run (STOP, the VBL wakes it once per
        // field). If it polls G_CTRL in a loop, it fetches instructions from DRAM between Tom's accesses: Tom
        // waits for each of these bus cycles and afterwards finds a different DRAM page (framelocal in DRAM: 2252 cycles
        // per iteration on the console against 1924 in the model, which assumes a quiet bus).
        const bool sleep = scr && std::getenv("JC_NO_SLEEP") == nullptr;
        if (gmain && sleep)
            s << "\tmove.l\t#" << gmain->name << ",-(sp)\n\tbsr\tjc_gpu_start\n\taddq.l\t#4,sp\n"
                 ".jc_gw:\n"
                 "\tstop\t#$2000\t; sleep until the next interrupt (VBL): a polling 68000 would slow down Tom's DRAM accesses\n"
              << (u.uses_eeprom ? "\ttst.w\tjc_vph\t; two interrupts per field, serve after the lower one only\n\tbeq.s\t.jc_ne\n"
                                  "\tbsr\tjc_eep_serve\t; at most one EEPROM word per field (programming takes up to 10 ms)\n.jc_ne:\n" : "")
              << "\tmove.l\t$F02114,d0\n\tbtst\t#0,d0\n\tbne.s\t.jc_gw\n"
                 "\tmove.l\t$F03FF4,d0\n"
                 "\tmove.l\td0,jc_result+4\n";
        else if (gmain && !scr && std::getenv("JC_NO_SLEEP") == nullptr)
            // Also without display output the 68000 sleeps (STOP), Tom wakes it with CPUINT when halting.
            // A polling 68000 fetches instructions from DRAM and slows Tom's DRAM accesses (on the console Tom
            // alone 27596 cycles, model with a quiet bus 22845). Check with interrupts disabled, then STOP: an
            // interrupt that arrives in between stays pending and wakes it at once.
            s << "\tmove.l\t#jc_gint,$100\t; Tom's interrupt (vector $40, level 2, as jc_vbl)\n"
                 "\tmove.w\t#$202,$F000E0\t; INT1: enable the GPU interrupt, clear its latch\n"
                 "\tmove.l\t#" << gmain->name << ",-(sp)\n\tbsr\tjc_gpu_start\n\taddq.l\t#4,sp\n"
                 ".jc_gw:\n"
                 "\tmove.w\t#$2700,sr\n"
                 "\tmove.l\t$F02114,d0\n\tbtst\t#0,d0\n\tbeq.s\t.jc_gd\n"
                 "\tstop\t#$2000\t; sleep until Tom halts and raises CPUINT: a polling 68000 slows down Tom's DRAM accesses\n"
                 "\tbra.s\t.jc_gw\n"
                 ".jc_gd:\n"
                 "\tmove.w\t#$2000,sr\n"
                 "\tmove.l\t$F03FF4,d0\n"
                 "\tmove.l\td0,jc_result+4\n";
        else if (gmain)
            s << "\tmove.l\t#" << gmain->name << ",-(sp)\n\tbsr\tjc_gpu_call\n\taddq.l\t#4,sp\n"
              << "\tmove.l\td0,jc_result+4\n";
        // the dsp_main generated by the compiler mixes without end; the start waits only for Tom
        if (dmain && u.dsp_forever) {}
        else if (dmain && sleep)
            s << ".jc_dw:\n\tmove.l\t$F1A114,d0\n\tbtst\t#0,d0\n\tbeq.s\t.jc_dd\n\tstop\t#$2000\n\tbra.s\t.jc_dw\n"
                 ".jc_dd:\n\tbsr\tjc_dsp_wait\n\tmove.l\td0,jc_result+8\n";
        else if (dmain) s << "\tbsr\tjc_dsp_wait\n\tmove.l\td0,jc_result+8\n";
        if (u.uses_eeprom) s << "\tbsr\tjc_eep_flush\t; words Tom changed into the EEPROM\n";
        s << "\taddq.l\t#1,jc_result+12\n"
             "\tmove.l\t#$4A434F4B,jc_result\t; 'JCOK'\n";
        if (u.frame_meter && scr) {
            const std::string C = scr->name + "_ctl";
            s << "; frame meter: one line T,<passes>,<sum of cycles>,<r0 of main>, all hex\n"
                 "\tlea\tjc_mline,a2\n"
                 "\tmove.l\t" << C << "+28,d0\n\tbsr\tjc_hex8\n\tmove.b\t#',',(a2)+\n"
                 "\tmove.l\t" << C << "+24,d0\n\tbsr\tjc_hex8\n\tmove.b\t#',',(a2)+\n"
                 "\tmove.l\tjc_result+4,d0\n\tbsr\tjc_hex8\n"
                 "\tmove.b\t#13,(a2)+\n\tmove.b\t#10,(a2)+\n\tclr.b\t(a2)+\n"
                 "\tlea\tjc_mhead,a0\n\tjsr\tskunkCONSOLEWRITE\n"
                 "\tlea\tjc_mtxt,a0\n\tjsr\tskunkCONSOLEWRITE\n"
                 "\tjsr\tskunkCONSOLECLOSE\n";
        }
        s << "jc_idle:\n"
             "\tbra.s\tjc_idle\n\n";
        if (gmain && !scr && std::getenv("JC_NO_SLEEP") == nullptr)
            s << "jc_gint:\n\tmove.w\t#$202,$F000E0\t; clear the GPU latch, keep it enabled\n"
                 "\tmove.w\t#0,$F000E2\t; INT2: release the bus to Tom\n\trte\n\n";
        if (u.frame_meter && scr)
            s << "jc_hex8:\n\tmoveq\t#7,d1\n\tlea\tjc_hexd,a0\n.h:\n\trol.l\t#4,d0\n\tmove.w\td0,d2\n\tandi.w\t#15,d2\n"
                 "\tmove.b\t0(a0,d2.w),(a2)+\n\tdbra\td1,.h\n\trts\n"
                 "jc_hexd:\n\t.dc.b\t'0123456789ABCDEF'\n"
                 "jc_mhead:\n\t.dc.b\t'#JCFRAME v1',13,10,0\n"
                 "jc_mtxt:\n\t.dc.b\t'T,'\n"
                 "jc_mline:\n\t.dc.b\t0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0\n\t.even\n\n";
    }
    // Runtime: d0-d1/a0-a1 free (gcc), everything else is preserved.
    s << "; jc_init: halt Tom and Jerry, integer divide, load images (with verification: a longword written to\n"
         "; local RAM can get lost, then again), DRAM data to their addresses.\n"
         "jc_init::\n_jc_init::\n"
         "\tmove.l\td2,-(sp)\n"
         "\tmoveq\t#0,d0\n"
         "\tmove.l\td0,$F02114\t; G_CTRL\n"
         "\tmove.l\td0,$F1A114\t; D_CTRL\n"
         "\tmove.l\td0,$F0211C\t; G_DIVCTRL\n"
         "\tmove.l\td0,$F1A11C\t; D_DIVCTRL\n";
    s << va.init;
    for (const Program& p : b.progs) {
        const std::string T = p.cpu == Cpu::Gpu ? "gpu" : "dsp";
        s << "\tlea\tjc_img_" << T << ",a0\n\tlea\t" << hx(p.org) << ",a1\n\tmove.l\t#(jc_end_" << T << "-" << hx(p.org)
          << ")/4,d1\n\tbsr\tjc_copyv\n";
    }
    for (const Program& p : b.progs)  // overlay images into DRAM
        for (const Overlay& v : p.ovls)
            s << "\tlea\tjc_oimg_" << v.func << ",a0\n\tlea\tjc_ovl_" << v.func << ",a1\n\tmove.l\t#jc_ovln_" << v.func
              << ",d1\n\tbsr\tjc_copy\n";
    for (const ExtData& d : dram.ext) {
        bool zero = std::all_of(d.v.begin(), d.v.end(), [](uint32_t v) { return v == 0; });
        s << "\tlea\t" << d.name << ",a1\n\tmove.l\t#" << d.v.size() << ",d1\n";
        if (zero && d.v.size() >= 1024) s << "\tbsr\tjc_bclear\n";
        else if (zero) s << "\tbsr\tjc_clear\n";
        else s << "\tlea\tjc_dinit_" << d.name << ",a0\n\tbsr\tjc_copy\n";
    }
    // Timer and I2S of the handlers: period (prescaler + 1) x (divider + 1) system clocks (prescaler 0
    // stops the timer), I2S: one sample per 64 x (SCLK + 1) cycles (SCLK 18 = 1216)
    for (const Func& f : u.funcs) {
        if (f.irq < 0 || !f.period) continue;
        const bool tim = (f.cpu == Cpu::Gpu && f.irq == 2) || (f.cpu == Cpu::Dsp && (f.irq == 2 || f.irq == 3));
        const bool i2s = f.cpu == Cpu::Dsp && f.irq == 1;
        if (i2s) {
            const double clk = 26590906.0;  // NTSC system clock
            const long sclk = std::lround(clk / (64.0 * f.period)) - 1;
            if (sclk < 1 || sclk > 255) throw CompileError(f.line, "i2s: sample rate outside 1630 to 207741 Hz");
            s << "\tmove.l\t#" << sclk << ",$F1A150\t; SCLK: " << std::lround(clk / (64.0 * double(sclk + 1)))
              << " Hz\n\tmove.l\t#$15,$F1A154\t; SMODE: internal clock, word strobe, falling edge (sndirq.s)\n";
            continue;
        }
        if (!tim) throw CompileError(f.line, "period only for pit, timer1, timer2 and i2s");
        uint32_t pre = 0, div = 0;
        for (uint32_t a = 2; a <= 65536; ++a)
            if (f.period % a == 0 && f.period / a >= 1 && f.period / a <= 65536) {
                pre = a - 1;
                div = f.period / a - 1;
                break;
            }
        if (!pre) throw CompileError(f.line, "period cannot be expressed as (prescaler+1) x (divider+1), prescaler >= 1");
        const uint32_t base = f.cpu == Cpu::Gpu ? 0xF00050 : (f.irq == 2 ? 0xF10000 : 0xF10004);
        s << "\tmove.w\t#" << pre << "," << hx(base) << "\t; prescaler\n\tmove.w\t#" << div << "," << hx(base + 2)
          << "\t; divider: every " << f.period << " cycles\n";
    }
    // the EEPROM into the DRAM copy jc_eep, before Tom runs and before interrupts come
    if (u.uses_eeprom) s << "\tbsr\tjc_eep_load\t; EEPROM -> jc_eep\n";
    s << "\tlea\tjc_result,a1\n\tmoveq\t#4,d1\n\tbsr\tjc_clear\n" << va.enable;
    // Without its own start (--lib) with `sound` and the mixer as dsp_main (from the compiler, without end),
    // jc_init starts Jerry itself, as the start otherwise does; the C main program then hears Tom's play() at once.
    if (!o.start && dmain && u.dsp_forever)
        s << "\tmove.l\t#" << dmain->name << ",-(sp)\t; Jerry mixes from now on (sound)\n\tbsr\tjc_dsp_start\n"
             "\taddq.l\t#4,sp\n";
    s << "\tmove.l\t(sp)+,d2\n"
         "\trts\n\n";
    if (u.uses_eeprom) s << eeprom_68k();
    s << "; a0 source, a1 destination, d1 longwords (> 0)\n"
         "jc_copy:\n"
         "\tmove.l\t(a0)+,(a1)+\n"
         "\tsubq.l\t#1,d1\n"
         "\tbne.s\tjc_copy\n"
         "\trts\n"
         "jc_clear:\n"
         "\tclr.l\t(a1)+\n"
         "\tsubq.l\t#1,d1\n"
         "\tbne.s\tjc_clear\n"
         "\trts\n"
         "; a1 destination (phrase boundary), d1 longwords: the blitter clears (PATDSEL, phrase mode like blit_fill), at\n"
         "; most 65534 longwords per blit; the 68000 clears an odd last longword. Only from jc_init (d2 free,\n"
         "; interrupts masked: reading B_CMD is safe here).\n"
         "jc_bclear:\n"
         "\tmove.l\td1,d0\n"
         "\tcmpi.l\t#65534,d0\n"
         "\tbls.s\t.bk\n"
         "\tmove.l\t#65534,d0\n"
         ".bk:\n"
         "\tandi.w\t#$FFFE,d0\n"
         "\tbeq.s\t.br\n"
         "\tsub.l\td0,d1\n"
         "\tmove.l\td0,d2\n"
         "\tori.l\t#$10000,d2\n"
         "\tmove.l\ta1,$F02200\t; A1_BASE\n"
         "\tmove.l\t#$4828,$F02204\t; A1_FLAGS: PITCH1, 32 bits, width 512, phrases\n"
         "\tsuba.l\ta0,a0\t; 0 for the blitter registers (no clr.l on $Fxxxxx: the 68000 reads first)\n"
         "\tmove.l\ta0,$F02208\n"
         "\tmove.l\ta0,$F0220C\n"
         "\tmove.l\ta0,$F02218\n"
         "\tmove.l\ta0,$F02268\t; B_PATD\n"
         "\tmove.l\ta0,$F0226C\n"
         "\tmove.l\td2,$F0223C\t; B_COUNT: one line\n"
         "\tmove.l\t#$10000,$F02238\t; B_CMD: PATDSEL\n"
         "\tlsl.l\t#2,d0\n"
         "\tadda.l\td0,a1\n"
         ".bw:\n"
         "\tmove.l\t$F02238,d0\n"
         "\tbtst\t#0,d0\n"
         "\tbeq.s\t.bw\n"
         "\tbra.s\tjc_bclear\n"
         ".br:\n"
         "\ttst.l\td1\n"
         "\tbeq.s\t.be\n"
         "\tclr.l\t(a1)\n"
         ".be:\n"
         "\trts\n"
         "jc_copyv:\n"
         "\tmovem.l\ta0-a1,-(sp)\n"
         "\tmove.l\td1,d2\n"
         ".c:\n"
         "\tmove.l\t(a0)+,(a1)+\n"
         "\tsubq.l\t#1,d2\n"
         "\tbne.s\t.c\n"
         "\tmovem.l\t(sp),a0-a1\n"
         "\tmove.l\td1,d2\n"
         ".v:\n"
         "\tcmpm.l\t(a0)+,(a1)+\n"
         "\tbne.s\t.again\n"
         "\tsubq.l\t#1,d2\n"
         "\tbne.s\t.v\n"
         "\taddq.l\t#8,sp\n"
         "\trts\n"
         ".again:\n"
         "\tmovem.l\t(sp),a0-a1\n"
         "\tmove.l\td1,d2\n"
         "\tbra.s\t.c\n\n";
    for (const Cpuinfo* ci : {&kGpu, &kDsp}) {
        const std::string T = ci->tag;
        const bool have = T == "gpu" ? has_gpu : has_dsp;
        if (!have) continue;
        s << "; jc_" << T << "_call(fn, a0..a7): fill the mailbox (verified), start, wait; result in d0\n"
          << "jc_" << T << "_call::\n_jc_" << T << "_call::\n"
          << "\tlea\t4(sp),a0\n\tbsr.s\tjc_" << T << "_go\n\tbra.s\tjc_" << T << "_wait\n"
          << "jc_" << T << "_start::\n_jc_" << T << "_start::\n"
          << "\tlea\t4(sp),a0\n"
          << "jc_" << T << "_go:\n"
          << "\tmove.l\td2,-(sp)\n"
          << "\tlea\t" << hx(ci->mbox) << ",a1\n\tmoveq\t#9,d1\n\tbsr\tjc_copyv\n"
          << "\tmove.l\t(sp)+,d2\n"
          << "\tmove.l\t#jc_entry_" << T << "," << hx(ci->pc) << "\n"
          << "\tmove.l\t#1," << hx(ci->ctrl) << "\t; GO\n"
          << "\trts\n"
          << "jc_" << T << "_wait::\n_jc_" << T << "_wait::\n"
          << "\tmove.l\t" << hx(ci->ctrl) << ",d0\n\tbtst\t#0,d0\n\tbne.s\tjc_" << T << "_wait\n"
          << "\tmove.l\t" << hx(ci->mbox + 36) << ",d0\n\trts\n\n";
    }
    s << va.handler << "\t.data\n" << va.data;
    for (const ExtData& d : dram.ext) {
        if (std::all_of(d.v.begin(), d.v.end(), [](uint32_t v) { return v == 0; })) continue;
        s << "\t.long\njc_dinit_" << d.name << ":\n";
        for (size_t k = 0; k < d.v.size(); k += 8) {
            s << "\tdc.l\t";
            for (size_t j = k; j < std::min(d.v.size(), k + 8); ++j) s << (j > k ? "," : "") << hx(d.v[j]);
            s << "\n";
        }
    }
    for (const Program& p : b.progs) {
        const std::string T = p.cpu == Cpu::Gpu ? "gpu" : "dsp";
        Program q = p;
        q.ext.clear();  // DRAM names are above
        s << "\n\t.long\njc_img_" << T << ":\n\t." << T << "\n\t.org\t" << hx(p.org) << "\n" << q.text(&u)
          << "\t.68000\n";
        for (const Overlay& v : p.ovls)
            s << "\t.phrase\njc_oimg_" << v.func << ":\t; overlay " << v.id << ", loaded before every call\n\t."
              << T << "\n\t.org\tjc_ovl_area" << p.ovl_sfx() << "\n" << p.ovl_text(&u, v.id) << "\t.68000\n";
    }
    s << "\n\t.bss\n" << va.bss << (u.uses_eeprom ? "\t.long\njc_eepc:\n\t.ds.w\t64\t; the words in the chip\njc_eepw:\n\t.ds.w\t1\t; a word is programming\n" : "")
      << "\t.long\njc_stack:\n\t.ds.b\t4096\njc_stack_top:\n";
    b.asm_text = s.str();

    // ---------------------------------------------------------------- C header and address list
    std::ostringstream h, m;
    h << "/* Generated by jagcc from " << src_name << ". Calls from 68000 C (gcc, cdecl). */\n"
      << "#ifndef JAGCC_PROGRAM_H\n#define JAGCC_PROGRAM_H\n#include <stdint.h>\n\n"
      << "void jc_init(void);\n";
    if (u.uses_eeprom)  // jc_init loads the EEPROM; a C main program writes back itself
        h << "/* EEPROM: jc_init loads it; call jc_eep_serve() at most every 10 ms (once per field) while it\n"
             "   returns 1, or jc_eep_flush() to write all changed words at once (11 ms each). */\n"
             "void jc_eep_load(void);\nint jc_eep_serve(void);\nvoid jc_eep_flush(void);\n";
    m << "Addresses by jagcc from " << src_name << "\n\nResult block " << hx(b.result)
      << ": 'JCOK' ($4A434F4B), r0 of main (Tom), r0 of dsp_main (Jerry), runs\n"
      << "  jagrun PROGRAM.cof --frames 10 --peek " << std::hex << std::uppercase << b.result << std::dec << ",16\n\n";
    for (const Program& p : b.progs) {
        const std::string T = p.cpu == Cpu::Gpu ? "GPU" : "DSP", t = p.cpu == Cpu::Gpu ? "gpu" : "dsp";
        h << "uint32_t jc_" << t << "_call(uint32_t fn, ...);\nvoid jc_" << t << "_start(uint32_t fn, ...);\nuint32_t jc_"
          << t << "_wait(void);\n";
        m << (p.cpu == Cpu::Gpu ? "Tom" : "Jerry") << ": image " << hx(p.org) << " to " << hx(p.end) << " ("
          << p.end - p.org << " bytes, " << ram_limit[p.cpu == Cpu::Dsp] - p.end << " free), mailbox " << hx(p.cpu == Cpu::Gpu ? kMboxGpu : kMboxDsp) << "\n";
        for (const Compiled& c : fs)
            if (c.src->cpu == p.cpu) {
                h << "#define JC_" << T << "_" << c.src->name << " 0x" << std::hex << std::uppercase
                  << p.labels.at(c.src->name) << "u" << std::dec << "\n";
                m << "  fn   " << c.src->name << "  " << hx(p.labels.at(c.src->name)) << "\n";
            }
        for (const Data& d : u.data)
            if (d.space == Space::Local && p.labels.count(d.name) && data_cpu(d) == p.cpu) {
                h << "#define JC_" << T << "_DATA_" << d.name << " 0x" << std::hex << std::uppercase
                  << p.labels.at(d.name) << "u" << std::dec << "\n";
                m << "  data " << d.name << "  " << hx(p.labels.at(d.name)) << "\n";
            }
    }
    for (const ExtData& d : dram.ext) {
        h << "#define JC_DRAM_" << d.name << " 0x" << std::hex << std::uppercase << d.addr << "u" << std::dec << "\n";
        m << "DRAM " << d.name << "  " << hx(d.addr) << "  " << 4 * d.v.size() << " bytes\n";
    }
    if (scr) {
        h << "#define JC_SCREEN_W " << scr->w << "\n#define JC_SCREEN_H " << scr->h << "\n";
        // C side of the screen: control words, wait for the frame change, joypads like pad(n) in jc
        h << "/* control words of the screen: [0] buffer wanted, [1] fields shown, [2] buffer shown, [4] pad 1, [5] pad 2"
             " */\n#define JC_CTL ((volatile uint32_t *)JC_DRAM_" << scr->name << "_ctl)\n"
          << "#define jc_fields() (JC_CTL[1])\n#define jc_pad(n) (JC_CTL[4 + (n)])\n"
          << "#define jc_wait_field() do { uint32_t jc_t_ = JC_CTL[1]; while (JC_CTL[1] == jc_t_) ; } while (0)\n";
        for (const auto& [n, v] : pad_constants())
            h << "#define JC_" << n << " 0x" << std::hex << std::uppercase << v << std::dec << "u\n";
        m << "Screen " << scr->name << ": " << scr->w << " x " << scr->h << ", object lists " << hx(b.olist) << " and "
          << hx(b.olist + scr->list_bytes()) << ", control " << scr->name << "_ctl\n";
        m << op_budget(u) << b.frame_report;
        if (!u.screens.empty()) b.list_warning = vbl_list_warning(u, u.screens[0], u.uses_pad || !o.start);
    }
    h << "#define JC_RESULT 0x" << std::hex << std::uppercase << b.result << "u\n#endif\n";
    b.header = h.str();
    b.map = m.str();
    return b;
}

}  // namespace jc
