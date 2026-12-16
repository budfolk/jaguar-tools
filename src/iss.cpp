// Simulator: runs the generated program (lines after register allocation) with values and computes the clocks with the
// timing model (timing.h). Arithmetic rules as in the core (TRM: positive sh = right, normi 0 = -32, quotient
// unsigned). Reports emulated hardware errors that would hit on real silicon.
#include <cstdint>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include "program.h"

namespace jc {

namespace {
bool risky_first(const Ins& i) {
    const WClass c = i.in().wclass;
    return i.in().writes_rd && (c == WClass::Alu || c == WClass::Load || c == WClass::Div);
}
bool risky_second(const Ins& i) {
    return (i.op == Op::MOVE && i.rs != i.rd) || i.op == Op::MOVEQ || i.op == Op::MOVEPC || i.op == Op::MOVEFA;
}
std::string hx(uint32_t v) {
    char b[16];
    std::snprintf(b, sizeof b, "$%06X", v);
    return b;
}
}  // namespace

IssResult run_iss(const Program& p, const std::string& from, const std::string& to, const uint32_t* init,
                  int64_t max_steps, const IssOpts* opts) {
    IssResult res;
    const bool gpu = p.cpu == Cpu::Gpu;
    const uint32_t ram0 = gpu ? 0xF03000 : 0xF1B000, ram_n = gpu ? 0x1000 : 0x2000;
    std::vector<uint8_t> ram(ram_n, 0);
    std::map<uint32_t, size_t> at;
    std::map<std::pair<int, uint32_t>, size_t> ovl_at;  // (overlay, address) -> line
    for (size_t i = 0; i < p.lines.size(); ++i) {
        const Line& l = p.lines[i];
        if (l.ovl > 0) {
            if (l.k == Line::K::Ins) ovl_at[{l.ovl, l.addr}] = i;
            continue;
        }
        if (l.k == Line::K::Ins) at[l.addr] = i;
        if (l.k == Line::K::Long && l.addr >= ram0 && l.addr + 4 <= ram0 + ram_n)
            for (int b = 0; b < 4; ++b) ram[l.addr - ram0 + uint32_t(b)] = uint8_t(l.value >> (24 - 8 * b));
    }
    auto fail = [&](const std::string& m) {
        res.ok = false;
        res.err = m;
        return res;
    };
    if (!p.labels.count(from) || !p.labels.count(to)) return fail("label missing");
    uint32_t* r = res.r;
    for (int k = 0; k < 32; ++k) r[k] = init ? init[k] : 0;
    uint32_t alt[32] = {};  // other register bank (moveta/movefa)
    bool z = false, c = false, n = false;
    uint32_t pc = p.labels.at(from);
    const uint32_t stop = p.labels.at(to);
    TState st;
    st.dsp = !gpu;
    const int64_t t0 = st.next();
    int64_t next_vbl = t0 + kFieldCycles * kC;  // first field one field after the start (assumption)
    bool pending = false;
    uint32_t pend_target = 0;
    const Line* prev = nullptr;
    const Line* last_branch = nullptr;
    std::vector<bool> div_unread(32, false);  // TRM bug 25: quotient of a DIV not read yet
    int last_div = -1;  // destination of the last DIV: REMAIN belongs to it
    // Memory outside local RAM: longwords per address (DRAM data of the program preloaded).
    std::map<uint32_t, uint32_t> ext;
    for (const ExtData& d : p.ext)
        for (size_t k = 0; k < d.v.size(); ++k) ext[d.addr + 4u * uint32_t(k)] = d.v[k];
    if (opts && opts->ext) ext = *opts->ext;
    if (opts)
        for (const auto& [a, v] : opts->ram)
            if (a >= ram0 && a + 4 <= ram0 + ram_n)
                for (int b = 0; b < 4; ++b) ram[a - ram0 + uint32_t(b)] = uint8_t(v >> (24 - 8 * b));
    std::vector<IssJobWrite> jobw;  // Jerry's write accesses, absolute time (hundredths)
    bool stopped = false;
    bool mac_open = false;          // imultn/imacn without resmac
    int64_t mac_acc = 0;            // MAC accumulator (Tom 32 bit, Jerry 40 bit)
    uint32_t remain = 0;         // REMAIN after DIV
    const uint32_t remain_at = gpu ? 0xF0211C : 0xF1A11C;
    int64_t open_row = -1;  // open DRAM page (2 KB, MEMCON2 $35CC)
    // Blitter: registers $F02200-$F022FF, done at clock blit_done (hundredths)
    uint32_t breg[64] = {};
    int64_t blit_done = 0;
    int64_t ovl_ready = 0;         // overlay code fully loaded (hundredths)
    int64_t now = 0;               // issue clock of the running instruction (hundredths)
    std::string blit_err;          // blit that the simulator does not model
    constexpr uint32_t kBCmd = 0xF02238;
    // which overlay is in the overlay area (0 none, -1 destroyed); the blitter loads it from its image
    int resident = 0;
    uint32_t ovl_copied = 0;       // bytes Jerry has written into the area one after the other
    const uint32_t ovl_cur = p.labels.count("jc_ovl_cur_j") ? p.labels.at("jc_ovl_cur_j") : 0;
    const uint32_t ovl_lo = p.ovl_area, ovl_hi = p.ovls.empty() ? p.ovl_area : p.end;
    auto region = [&](uint32_t a) {
        a &= 0xFFFFFF;
        if (a >= ram0 && a < ram0 + ram_n) return Region::Local;
        if (gpu) {
            if (a >= 0xF02100 && a < 0xF02300) return Region::Local;  // GPU and blitter registers
            if (a >= 0xF0B000 && a < 0xF0C000) return Region::Local;  // 32-bit mirror of GPU RAM
        } else {
            if (a >= 0xF1A100 && a < 0xF1A200) return Region::Local;  // DSP registers (measured: 1.50)
        }
        if (a < 0x400000) return Region::Dram;
        if (a >= 0x800000 && a < 0xE00000) return Region::Rom;
        if (a >= 0xF03000 && a < 0xF04000) return Region::OtherRam;
        if (a >= 0xF1B000 && a < 0xF1D000) return Region::OtherRam;
        if (a >= 0xF00000 && a < 0xF10000) return Region::TomIo;
        if (a >= 0xF1A000 && a < 0xF20000) return gpu ? Region::OtherRam : Region::Local;
        if (a >= 0xF10000 && a < 0xF1A000) return Region::JerryIo;
        return Region::TomIo;
    };
    auto rd32 = [&](uint32_t a, uint32_t& v) {
        if (a & 3) return false;
        for (auto it = jobw.begin(); it != jobw.end();)
            if (it->after <= now) {
                ext[it->addr] = it->value;
                it = jobw.erase(it);
            } else {
                ++it;
            }
        if (a >= ram0 && a + 4 <= ram0 + ram_n) {
            const uint32_t o = a - ram0;
            v = uint32_t(ram[o]) << 24 | uint32_t(ram[o + 1]) << 16 | uint32_t(ram[o + 2]) << 8 | ram[o + 3];
            return true;
        }
        if (a == remain_at) {
            v = remain;
            return true;
        }
        if (gpu && a >= 0xF0B000 && a + 4 <= 0xF0C000) a -= 0x8000;  // 32-bit mirror of GPU RAM
        if (a >= ram0 && a + 4 <= ram0 + ram_n) {
            const uint32_t o = a - ram0;
            v = uint32_t(ram[o]) << 24 | uint32_t(ram[o + 1]) << 16 | uint32_t(ram[o + 2]) << 8 | ram[o + 3];
            return true;
        }
        if (a == kBCmd) {
            v = now >= blit_done ? 1u : 0u;  // bit 0: blitter idle
            return true;
        }
        auto f = ext.find(a);
        v = f == ext.end() ? 0 : f->second;
        return true;
    };
    auto mem_w = [&](uint32_t a, uint32_t v) {  // write without blitter effect (also for the blitter itself)
        a &= 0xFFFFFF;
        if (gpu && a >= 0xF0B000 && a + 4 <= 0xF0C000) a -= 0x8000;
        if (a >= ram0 && a + 4 <= ram0 + ram_n) {
            const uint32_t o = a - ram0;
            for (int b = 0; b < 4; ++b) ram[o + uint32_t(b)] = uint8_t(v >> (24 - 8 * b));
            return;
        }
        ext[a] = v;
    };
    auto mem_r = [&](uint32_t a) {
        a &= 0xFFFFFF;
        if (gpu && a >= 0xF0B000 && a + 4 <= 0xF0C000) a -= 0x8000;
        if (a >= ram0 && a + 4 <= ram0 + ram_n) {
            const uint32_t o = a - ram0;
            return uint32_t(ram[o]) << 24 | uint32_t(ram[o + 1]) << 16 | uint32_t(ram[o + 2]) << 8 | ram[o + 3];
        }
        auto f = ext.find(a);
        return f == ext.end() ? 0u : f->second;
    };
    // Spans on images. Pixel (x, y) of a pointer: bytes from BASE by WIDTH, depth and PITCH;
    // Z phrase ZOFFS phrases behind the pixel phrase.
    struct Ptr {
        uint32_t base, flags;
        int bits() const { return 1 << ((flags >> 3) & 7); }
        int width() const {
            const int m = (flags >> 9) & 3, e = (flags >> 11) & 15;
            return ((4 | m) << e) >> 2;
        }
        int stride() const {
            static const int st[4] = {1, 2, 4, 3};
            return st[flags & 3];
        }
        int xadd() const { return (flags >> 16) & 3; }
        uint32_t addr(int32_t x, int32_t y) const {
            const int64_t P = int64_t(y) * width() + x;
            const int64_t off = P * bits() / 8;
            return uint32_t((base & ~7u) + (off / 8) * 8 * stride() + off % 8);
        }
    };
    auto rd_px = [&](uint32_t a, int bits) {
        const uint32_t w = mem_r(a & ~3u);
        if (bits == 32) return w;
        if (bits == 16) return (a & 2) ? (w & 0xFFFF) : (w >> 16);
        return (w >> (24 - 8 * (a & 3))) & 0xFF;
    };
    auto wr_px = [&](uint32_t a, int bits, uint32_t v) {
        if (bits == 32) return mem_w(a, v);
        uint32_t w = mem_r(a & ~3u);
        if (bits == 16) w = (a & 2) ? (w & 0xFFFF0000u) | (v & 0xFFFF) : (w & 0xFFFF) | (v << 16);
        else {
            const int sh = 24 - 8 * int(a & 3);
            w = (w & ~(0xFFu << sh)) | ((v & 0xFF) << sh);
        }
        mem_w(a & ~3u, w);
    };
    // Paths that lose data on the silicon. CLUT + $8000 writes nothing; the line buffer is no blit destination and
    // no source while the display runs (in the frame part): writes into the buffer the video is putting out are lost,
    // reads return wrong data.
    auto blit_lost = [&](uint32_t src, uint32_t dst, bool reads) -> bool {
        const BlitMem s = blit_mem(src), d = blit_mem(dst);
        if (d == BlitMem::ClutMirror) {
            blit_err = "blit into CLUT + $8000 (" + hx(dst) + "): no write path on the silicon, the blit runs but the CLUT keeps "
                       "its old contents (measured on the Jaguar); write the CLUT at $F00400 (palette() or a blit there)";
            return true;
        }
        const bool lb = d == BlitMem::LineBuf || d == BlitMem::LineBufMirror ||
                        (reads && (s == BlitMem::LineBuf || s == BlitMem::LineBufMirror));
        if (lb && !res.frame_begin.empty()) {
            blit_err = std::string("blit ") + (d == BlitMem::LineBuf || d == BlitMem::LineBufMirror ? "into" : "out of") +
                       " the line buffer in the frame part, while the display runs: writes into the buffer the video puts out "
                       "are lost, reads return wrong data (measured on the Jaguar)";
            return true;
        }
        return false;
    };
    auto span_blit = [&](uint32_t cmd) {
        constexpr uint32_t SRCEN = 1, DSTEN = 8, DSTENZ = 0x10, DSTWRZ = 0x20, DSTA2 = 0x800, GOURD = 0x1000,
                           GOURZ = 0x2000, PATDSEL = 0x10000, ZMODEGT = 0x100000, LFU_REPL = 0x01800000,
                           DCOMPEN = 0x08000000;
        const bool a2d = cmd & DSTA2;
        const Ptr A1{breg[0], breg[1]}, A2{breg[9], breg[10]};
        const Ptr& D = a2d ? A2 : A1;
        const Ptr& S = a2d ? A1 : A2;
        const uint32_t cnt = breg[15];
        const int n = int(cnt & 0xFFFF);
        if ((cnt >> 16) != 1) return blit_err = "span with more than one line not emulated", void();
        const uint32_t dpix = a2d ? breg[12] : breg[3];
        const int32_t dx = int16_t(dpix & 0xFFFF), dy = int16_t(dpix >> 16);
        const int bits = D.bits();
        if (bits < 8) return blit_err = "pixel depth below 8 bits: phrase mode hangs the blitter", void();
        SpanMode m;
        const uint32_t base_cmd = cmd & ~DSTA2;
        if (base_cmd == PATDSEL) m = SpanMode::Fill;
        else if (base_cmd == (PATDSEL | GOURD)) m = SpanMode::Gouraud;
        else if (base_cmd == (PATDSEL | GOURD | GOURZ | DSTEN | DSTENZ | DSTWRZ | ZMODEGT)) m = SpanMode::ZGouraud;
        else if (base_cmd == (SRCEN | LFU_REPL) && S.xadd() == 3) m = SpanMode::Texture;
        else if (base_cmd == (SRCEN | LFU_REPL)) m = SpanMode::Copy;
        else if (base_cmd == (SRCEN | DSTEN | LFU_REPL | DCOMPEN)) m = SpanMode::CopyKey;
        else if (base_cmd == (SRCEN | LFU_REPL | DCOMPEN))
            return blit_err = "DCOMPEN without DSTEN: in phrase mode inhibited pixels get B_DSTD", void();
        else return blit_err = "B_CMD " + hx(cmd) + " not emulated", void();
        const bool phrase = D.xadd() == 0;
        if (m == SpanMode::Texture ? D.xadd() != 1 : !phrase)
            return blit_err = std::string("span ") + (m == SpanMode::Texture ? "texture only in pixel mode (XADDPIX)" : "only measured in phrase mode"), void();
        if ((m == SpanMode::Copy || m == SpanMode::CopyKey || m == SpanMode::Texture) && S.bits() != bits)
            return blit_err = "source and destination with different pixel depth", void();
        int64_t pp = 0, fx = 0;
        const char* note = "";
        const BlitMem sm = (m == SpanMode::Texture || m == SpanMode::Copy || m == SpanMode::CopyKey) ? blit_mem(S.base) : BlitMem::Other;
        if (blit_lost(S.base, D.base, sm != BlitMem::Other)) return;
        const BlitMem dm = blit_mem(D.base);
        if (dm != BlitMem::Dram && dm != BlitMem::LineBuf && dm != BlitMem::LineBufMirror && dm != BlitMem::Clut)
            return blit_err = "span destination not in DRAM, the line buffer or the CLUT (not measured)", void();
        if (!span_cost(m, bits, sm, a2d, pp, fx, note, dm))
            return blit_err = "span type not measured (depth " + std::to_string(bits) + ", destination " +
                              (a2d ? "A2" : "A1") + ", source " + blit_mem_name(sm) + ")", void();
        const int ppp = 64 / bits;  // pixels per phrase
        const uint32_t pmask = bits == 32 ? 0xFFFFFFFFu : (1u << bits) - 1;
        auto lane_i = [&](int lane, int64_t k) {  // intensity (16.16, 24 bit signed) of a lane after k phrases
            auto sx24 = [](uint32_t v) { return int64_t(int32_t(v << 8) >> 8); };
            // start lane unsigned (intensity 0..255), B_IINC signed
            const int64_t v = int64_t(breg[34 - lane] & 0xFFFFFF) + k * sx24(breg[28]);
            return std::clamp<int64_t>(v >> 16, 0, 255);
        };
        const int32_t px0 = dx - (dx % ppp + ppp) % ppp;  // phrase of the first lane
        // source (copy): A1 at the same position in the phrase as the destination, otherwise SRCENX would be needed
        const uint32_t spix = a2d ? breg[3] : breg[12];
        const int32_t sx0 = int16_t(spix & 0xFFFF), sy0 = int16_t(spix >> 16);
        if ((m == SpanMode::Copy || m == SpanMode::CopyKey) && ((sx0 - dx) % ppp + ppp) % ppp)
            return blit_err = "source and destination not equally aligned within the phrase (SRCENX not measured)", void();
        // texture: A1 with XADDINC, whole and fractional parts
        int64_t ux = (int64_t(int16_t(breg[3] & 0xFFFF)) << 16) | (breg[6] & 0xFFFF);
        int64_t uy = (int64_t(int16_t(breg[3] >> 16)) << 16) | (breg[6] >> 16);
        const int64_t dux = (int64_t(int16_t(breg[7] & 0xFFFF)) << 16) | (breg[8] & 0xFFFF);
        const int64_t duy = (int64_t(int16_t(breg[7] >> 16)) << 16) | (breg[8] >> 16);
        for (int k = 0; k < n; ++k) {
            const int32_t x = dx + k;
            const uint32_t da = D.addr(x, dy);
            const int lane = ((x - px0) % ppp + ppp) % ppp;
            const int64_t ph = (x - px0) / ppp;
            // E153: pattern per lane from the 64-bit B_PATD (lane 0 = highest bits of $F02268, big endian). Before E153
            // every pixel used the topmost one, so a half-set pattern (every second pixel) went unnoticed.
            const uint32_t pat = (breg[26 + lane * bits / 32] >> (32 - bits - lane * bits % 32)) & pmask;
            uint32_t v = 0;
            bool write = true;
            switch (m) {
                case SpanMode::Fill: v = pat; break;
                case SpanMode::Gouraud: v = (pat & 0xFF00) | uint32_t(lane_i(lane, ph)); break;
                case SpanMode::ZGouraud: {
                    v = (pat & 0xFF00) | uint32_t(lane_i(lane, ph));
                    const uint32_t zl = breg[38 - lane] + uint32_t(ph) * breg[29];
                    const uint32_t znew = zl >> 16;
                    const uint32_t za = da + 8u * uint32_t((D.flags >> 6) & 7);
                    const uint32_t zold = rd_px(za, 16);
                    write = !(znew > zold);  // ZMODEGT holds back the farther pixel
                    if (write) wr_px(za, 16, znew);
                    break;
                }
                case SpanMode::Texture: {
                    const int32_t tx = int32_t(ux >> 16), ty = int32_t(uy >> 16);
                    v = rd_px(S.addr(tx, ty), bits);
                    ux += dux;
                    uy += duy;
                    break;
                }
                case SpanMode::Copy:
                case SpanMode::CopyKey:
                    v = rd_px(S.addr(sx0 + k, sy0), bits);
                    if (m == SpanMode::CopyKey && v == pat) write = false;  // DCOMPEN: equal to B_PATD stays
                    break;
            }
            if (write) wr_px(da, bits, v);
        }
        // The blitter runs unsynchronized with Tom's polling loop (load B_CMD, btst, jr, nop: 9 clocks), and the
        // measurement averages over 256 iterations. The simulator is rigid and would always see the end at the same point of the
        // round; so it spreads it evenly from blit to blit over -4..+4 clocks (mean 0, sequence 0 4 8 3 7 2 6 1 5)
        const int64_t spread = blit_span_spread ? (int64_t(res.st.blits * 4 % 9) - 4) * 100 : 0;
        blit_done = now + fx + int64_t(n) * pp + spread;
        res.st.blit_cycles += double(blit_done - now) / kC;
        res.st.blits++;
        (void)note;
    };
    // Start a blit: one line, 32-bit pixels, phrase mode; copy (SRCEN|DSTA2|LFU_REPLACE) or fill (PATDSEL).
    auto blit_start = [&](uint32_t cmd) {
        const uint32_t a1 = breg[0], a1f = breg[1], a2 = breg[9], a2f = breg[10], cnt = breg[15];
        const uint32_t n = (cnt & 0xFFFF) * (cnt >> 16);
        const bool copy = cmd == 0x01800801u, fill = cmd == 0x00010000u;
        if (!(copy || fill) || a1f != 0x4828u || (copy && a2f != 0x4828u) || breg[3] || breg[12]) return span_blit(cmd);  // blit
        if (!copy && !fill) return blit_err = "B_CMD " + hx(cmd) + " not emulated", void();
        if ((a1f != 0x4828u) || (copy && a2f != 0x4828u))
            return blit_err = "A1/A2_FLAGS not PITCH1|PIXEL32|WID512|XADDPHR", void();
        const uint32_t src = a1, dst = copy ? a2 : a1;
        if ((src & 7) || (dst & 7)) return blit_err = "blit address not on a phrase boundary (8 bytes)", void();
        if (n & 1) return blit_err = "odd number of longwords in phrase mode (not measured)", void();
        if (blit_lost(src, dst, copy)) return;
        int64_t pl = 0, fx = 0;
        const char* note = "";
        // same DRAM page (2 KB): start and end of source and destination within one page
        const bool same = copy && (src >> 11) == (dst >> 11) && ((src + 4 * n - 1) >> 11) == (dst >> 11) &&
                          ((dst + 4 * n - 1) >> 11) == (dst >> 11);
        if (!blit_cost(blit_mem(src), blit_mem(dst), fill, pl, fx, note, same))
            return blit_err = std::string("blitter path ") + (fill ? "fill" : blit_mem_name(blit_mem(src))) +
                              " -> " + blit_mem_name(blit_mem(dst)) + " not measured",
                   void();
        for (uint32_t k = 0; k < n; ++k)
            mem_w(dst + 4 * k, fill ? (k & 1 ? breg[27] : breg[26]) : mem_r(src + 4 * k));
        bool ovl_hit = false;
        if (!p.ovls.empty()) {  // blit into the overlay area
            uint32_t d = dst & 0xFFFFFF;
            if (gpu && d >= 0xF0B000 && d < 0xF0C000) d -= 0x8000;
            if (d < ovl_hi && d + 4 * n > ovl_lo) {
                ovl_hit = true;
                resident = -1;
                for (const Overlay& o : p.ovls)
                    if (copy && d == ovl_lo && src == o.img && 4 * n >= o.bytes) resident = o.id;
                if (resident > 0)  // longwords (slots) of the overlay into RAM
                    for (const Line& l : p.lines)
                        if (l.ovl == resident && l.k == Line::K::Long) mem_w(l.addr, l.value);
            }
        }
        blit_done = now + fx + int64_t(n) * pl;
        if (ovl_hit) ovl_ready = blit_done;  // only a blit into the overlay area loads code
        res.st.blit_cycles += double(blit_done - now) / kC;
        res.st.blits++;
    };
    auto wr32 = [&](uint32_t a, uint32_t v) {
        if (a & 3) return false;
        if (opts && opts->stop_store && (a & 0xFFFFFF) == opts->stop_store) stopped = true;
        if (gpu && opts && opts->on_dsp_int && (a & 0xFFFFFF) == 0xF1A114 && (v & 4)) {  // DSPGO | DSPINT0
            for (IssJobWrite w : opts->on_dsp_int(ext)) {
                w.after += now;
                jobw.push_back(w);
            }
            res.jobs++;
        }
        if (gpu && a >= 0xF02200 && a < 0xF02300) {
            if (now < blit_done)
                res.hw.push_back("blitter register " + hx(a) + " written while the blitter is running");
            breg[(a - 0xF02200) / 4] = v;
            if (a == kBCmd) blit_start(v);
            return true;
        }
        if (gpu && a >= 0xF0B000 && a + 4 <= 0xF0C000) a -= 0x8000;
        if (a >= ram0 && a + 4 <= ram0 + ram_n) {
            const uint32_t o = a - ram0;
            for (int b = 0; b < 4; ++b) ram[o + uint32_t(b)] = uint8_t(v >> (24 - 8 * b));
            if (!gpu && !p.ovls.empty()) {  // Jerry loads his overlays with STORE and then enters the number
                if (a >= ovl_lo && a < ovl_hi && (pc < ovl_lo || pc >= ovl_hi)) {
                    ovl_copied = a == ovl_lo ? 4 : a == ovl_lo + ovl_copied ? ovl_copied + 4 : 0;
                    resident = -1;
                } else if (a == ovl_cur && v) {
                    resident = -1;
                    for (const Overlay& ov : p.ovls)
                        if (uint32_t(ov.id) == v && ovl_copied >= ov.bytes) resident = ov.id;
                    if (resident > 0)  // long words (spill slots) of the overlay into the RAM
                        for (const Line& l : p.lines)
                            if (l.ovl == resident && l.k == Line::K::Long)
                                for (uint32_t b = 0; b < 4; ++b) ram[l.addr - ram0 + b] = uint8_t(uint32_t(l.value) >> (24 - 8 * b));
                }
            }
            return true;
        }
        ext[a] = v;
        return true;
    };
    bool jerry_store_open = false;  // Jerry's STORE to the outside waits for a load
    // Jerry's external loads that nothing waits for (no reader of the value, no STORE); from 384 in a
    // row the console hung depending on the code, 64 and 256 ran
    uint32_t jerry_ext_pending = 0;  // register with an unread external load value
    int jerry_ext_unwaited = 0;
    bool jerry_ext_reported = false;
    for (int64_t step = 0; pc != stop && !stopped; ++step) {
        if (step >= max_steps) return fail("too many steps (endless loop?)");
        size_t li;
        if (pc >= ovl_lo && pc < ovl_hi) {
            if (resident <= 0)
                return fail("overlay area at " + hx(pc) + (resident ? " overwritten" : " without a loaded overlay"));
            if (now < ovl_ready) return fail("overlay at " + hx(pc) + " runs before the blitter has finished loading it");
            auto o = ovl_at.find({resident, pc});
            if (o == ovl_at.end()) return fail("PC " + hx(pc) + " outside the loaded overlay");
            li = o->second;
        } else {
            auto it = at.find(pc);
            if (it == at.end()) return fail("PC " + hx(pc) + " outside the program");
            li = it->second;
        }
        const Line& L = p.lines[li];
        const Ins& in = L.ins;
        // condition at issue time (the flags of the instruction before)
        bool taken = false;
        uint32_t target = 0;
        if (in.is_branch()) {
            bool ok = true;
            const int cc = in.cc;
            if ((cc & 1) && z) ok = false;
            if ((cc & 2) && !z) ok = false;
            const bool fl = (cc & 16) ? n : c;
            if ((cc & 4) && fl) ok = false;
            if ((cc & 8) && !fl) ok = false;
            taken = ok;
            if (in.op == Op::JUMP) target = r[in.rs] & 0xFFFFFE;
            else target = p.labels.at(in.sym);
        }
        // check hardware errors
        if (prev && risky_first(prev->ins) && risky_second(in) && in.rd == prev->ins.rd && !in.reads(in.rd))
            res.hw.push_back("TRM-BUG 13 at " + hx(L.addr) + " (" + L.func + " line " + std::to_string(in.line) + ")");
        if (in.op == Op::DIV && (div_unread[size_t(in.rs)] || div_unread[size_t(in.rd)]))
            res.hw.push_back("TRM-BUG 25 at " + hx(L.addr) + " (" + L.func + " line " + std::to_string(in.line) + ")");
        {
            int rr[3];
            const int nr = in.nreads(rr);
            for (int k = 0; k < nr; ++k) div_unread[size_t(rr[k])] = false;
        }
        // Writing to the destination of a DIV before the quotient was read: the later value is lost, the divider
        // writes last (measured on hardware, 0 to 3 instructions in between).
        if (in.op != Op::DIV && in.in().writes_rd && in.rd >= 0 && div_unread[size_t(in.rd)])
            res.hw.push_back("write to the DIV destination r" + std::to_string(in.rd) + " before the quotient is lost at " +
                             hx(L.addr) + " (" + L.func + " line " + std::to_string(in.line) + ")");
        // MAC chain unbroken (TRM): only imacn between imultn and resmac
        if (mac_open && in.op != Op::IMACN && in.op != Op::RESMAC)
            res.hw.push_back("MAC chain interrupted at " + hx(L.addr) + " (" + L.func + " line " +
                             std::to_string(in.line) + ")");
        if (in.op == Op::IMULTN || in.op == Op::IMACN) mac_open = true;
        if (in.op == Op::RESMAC) mac_open = false;
        // target of a memory access (area, page change) for the timing model
        MemAcc acc;
        const bool memop = in.op == Op::LOAD || in.op == Op::LOADW || in.op == Op::STORE;
        if (memop) {
            const uint32_t a = ((in.rs >= 0 ? r[in.rs] : 0) + 4u * uint32_t(in.idx)) & 0xFFFFFF;
            acc.region = region(a);
            if (acc.region == Region::Rom && !gpu)
                return fail("Jerry reads the cartridge at " + hx(pc) + ": not allowed (a precaution; let the blitter copy the data to DRAM first)");
            if (acc.region == Region::Dram) {
                const int64_t row = a >> 11;
                acc.miss = open_row >= 0 && row != open_row;
                res.st.page_misses += acc.miss;
                open_row = row;
            }
            if (acc.region != Region::Local) (in.op == Op::STORE ? res.st.ext_stores : res.st.ext_loads)++;
            // REMAIN is valid when the quotient of the last DIV has been read; an older DIV with an
            // unread quotient does not matter, a later one makes REMAIN its own
            if (a == remain_at && in.op != Op::STORE && last_div >= 0 && div_unread[size_t(last_div)])
                res.hw.push_back("REMAIN read before the quotient was read, at " + hx(L.addr) + " (" + L.func +
                                 " line " + std::to_string(in.line) + ")");
        }
        // a load from his own RAM does not protect reliably, it has to go over the bus
        if (jerry_store_open && !((in.op == Op::LOAD || in.op == Op::LOADW) && acc.region != Region::Local))
            res.hw.push_back("Jerry STORE without a following load over the bus at " + hx(L.addr) + " (" + L.func + " line " +
                             std::to_string(in.line) + ")");
        if (!gpu) {
            int rr[4];
            const int nr = in.nreads(rr);
            bool waits = in.op == Op::STORE;
            for (int j = 0; j < nr; ++j) waits |= rr[j] >= 0 && ((jerry_ext_pending >> rr[j]) & 1);
            if (waits) jerry_ext_pending = 0, jerry_ext_unwaited = 0;
            if (in.in().writes_rd && in.rd >= 0) jerry_ext_pending &= ~(1u << in.rd);
            if ((in.op == Op::LOAD || in.op == Op::LOADW) && acc.region != Region::Local && in.rd >= 0) {
                jerry_ext_pending |= 1u << in.rd;
                if (++jerry_ext_unwaited > 256 && !jerry_ext_reported) {
                    jerry_ext_reported = true;
                    res.hw.push_back("Jerry: more than 256 external loads without a reader or STORE up to " + hx(L.addr) + " (" +
                                     L.func + " line " + std::to_string(in.line) +
                                     "): can hang the console, measured from 384 on");
                }
            }
        }
        jerry_store_open = !gpu && in.op == Op::STORE && in.width != 2 &&
                           (acc.region == Region::Dram || acc.region == Region::OtherRam);
        const IssueInfo is = st.commit(in, taken, memop ? &acc : nullptr);
        now = is.at;
        // Debug aid: JC_TLDBG=1 prints issue clock, distance and wait time per executed instruction (compare with jagrun --gpu-trace)
        if (static const bool dbg = std::getenv("JC_TLDBG") != nullptr; dbg) {
            static int64_t last = 0;
            std::fprintf(stderr, "TL %-10s line %3d op %3d at %9.2f (+%.2f) stall %.2f cause %d\n", L.func.c_str(), in.line, int(in.op), is.at / 100.0, (is.at - last) / 100.0, is.stall / 100.0, int(is.cause));
            last = is.at;
        }
        // Access over the bus while the blitter runs: bus competition is not in the model
        if (memop && acc.region != Region::Local && now < blit_done) res.st.blit_overlap++;
        const double stall = double(is.stall) / kC, jw = double(st.last_jump_wait()) / kC;
        res.st.instrs++;
        res.st.stall[size_t(is.cause)] += stall;
        if (is.cause == Stall::RegExt || is.cause == Stall::Bus) res.st.bus += stall;
        // Field boundaries. Start = first statement of the iteration, end = entry into the wait
        if (p.frame_begin_line && (in.line == p.frame_begin_line || in.line == p.frame_wait_line)) {
            const bool begin = in.line == p.frame_begin_line;
            auto& v = begin ? res.frame_begin : res.frame_end;
            if (res.frame_begin.size() == res.frame_end.size() + (begin ? 0 : 1)) {
                v.push_back(res.st);
                v.back().cycles = double(is.at - t0) / kC;
                if (!begin && int(v.size()) == kIssFrames) break;
            }
        }
        // Field counter like the 68000's VBL: [1] counts, [2] takes the wanted buffer from [0]
        while (p.vbl_ctl && is.at >= next_vbl) {
            ext[p.vbl_ctl + 4]++;
            ext[p.vbl_ctl + 8] = p.vbl_dbl ? ext[p.vbl_ctl] & 1 : 0;
            next_vbl += kFieldCycles * kC;
        }
        const auto key = std::make_pair(L.func, in.line);
        res.st.by_line[key] += stall + in.in().words;
        if (is.stall) {
            res.st.stall_line[key] += stall;
            res.st.stall_cause[key] = is.cause;
        }
        if (jw > 0 && last_branch) {
            const auto bk = std::make_pair(last_branch->func, last_branch->ins.line);
            res.st.stall[size_t(Stall::Jump)] += jw;
            res.st.by_line[bk] += jw;
        }
        // Execute
        const uint32_t Rs = in.rs >= 0 && in.op != Op::MOVEFA ? r[in.rs] : 0;
        uint32_t& Rd = r[in.rd >= 0 ? in.rd : 0];
        auto zn = [&](uint32_t v) {
            z = v == 0;
            n = v >> 31;
        };
        auto addf = [&](uint32_t a, uint32_t b) {
            const uint64_t s = uint64_t(a) + b;
            c = s >> 32;
            return uint32_t(s);
        };
        auto subf = [&](uint32_t a, uint32_t b) {
            const uint64_t s = uint64_t(a) - b;
            c = (s >> 32) & 1;
            return uint32_t(s);
        };
        uint32_t next_pc = pc + 2u * uint32_t(in.in().words);
        switch (in.op) {
            case Op::ADD: Rd = addf(Rd, Rs); zn(Rd); break;
            case Op::ADDQ: Rd = addf(Rd, uint32_t(in.imm)); zn(Rd); break;
            case Op::ADDQT: Rd += uint32_t(in.imm); break;
            case Op::SUB: Rd = subf(Rd, Rs); zn(Rd); break;
            case Op::SUBQ: Rd = subf(Rd, uint32_t(in.imm)); zn(Rd); break;
            case Op::SUBQT: Rd -= uint32_t(in.imm); break;
            case Op::NEG: Rd = subf(0, Rd); zn(Rd); break;
            // C after logic, bit and multiplication instructions as on silicon: and/or/xor
            // carry of Rs + Rd, btst/bset Rd + (1 << n), bclr Rd + NOT (1 << n), not 1 except for Rd = 0, mult bit 0
            // and imult bit 31 of the old Rd
            case Op::AND: c = (uint64_t(Rd) + Rs) >> 32; Rd &= Rs; zn(Rd); break;
            case Op::OR: c = (uint64_t(Rd) + Rs) >> 32; Rd |= Rs; zn(Rd); break;
            case Op::XOR: c = (uint64_t(Rd) + Rs) >> 32; Rd ^= Rs; zn(Rd); break;
            case Op::NOT: c = Rd != 0; Rd = ~Rd; zn(Rd); break;
            case Op::BTST: c = (uint64_t(Rd) + (1u << in.imm)) >> 32; z = !((Rd >> in.imm) & 1); break;
            case Op::BSET: c = (uint64_t(Rd) + (1u << in.imm)) >> 32; Rd |= 1u << in.imm; zn(Rd); break;
            case Op::BCLR: c = (uint64_t(Rd) + ~(1u << in.imm)) >> 32; Rd &= ~(1u << in.imm); zn(Rd); break;
            case Op::MULT: c = Rd & 1; Rd = (Rd & 0xFFFF) * (Rs & 0xFFFF); zn(Rd); break;
            case Op::IMULT: c = Rd >> 31; Rd = uint32_t(int32_t(int16_t(Rd)) * int32_t(int16_t(Rs))); zn(Rd); break;
            case Op::DIV:
                // DIVCTRL bit 0 = 1: dividend 16.16, true 48/32 division (measured: $00100000 / $1000
                // = $01000000); otherwise 32/32. /0: quotient $FFFFFFFF, REMAIN = dividend
                if (ext.count(gpu ? 0xF0211Cu : 0xF1A11Cu) && (ext[gpu ? 0xF0211Cu : 0xF1A11Cu] & 1)) {
                    const uint64_t n = uint64_t(Rd) << 16;
                    // Quotient over 32 bits: on silicon quotient and REMAIN are unusable (measured:
                    // 1000000/7 gives $FFFFFFF7 / REMAIN $4240003F)
                    if (Rs && n / Rs > 0xFFFFFFFFull)
                        res.hw.push_back("16.16 division overflows 32 bits at " + hx(L.addr) + " (" + L.func + " line " +
                                         std::to_string(in.line) + ": result unusable)");
                    remain = Rs ? uint32_t(n % Rs) : Rd;
                    Rd = Rs ? uint32_t(n / Rs) : 0xFFFFFFFFu;
                } else {
                    remain = Rs ? Rd % Rs : Rd;
                    Rd = Rs ? Rd / Rs : 0xFFFFFFFFu;
                }
                // Silicon: the divider is non-restoring; if it ends with quotient bit 0, REMAIN holds the
                // remainder minus divisor (measured: 8 of 16 remainders off by -10, 1000000/7
                // with an odd quotient gives 1). jagcc adds the divisor back when REMAIN is negative.
                if (Rs && !(Rd & 1)) remain -= Rs;
                div_unread[size_t(in.rd)] = true;
                last_div = in.rd;
                break;
            case Op::ABS: {
                const uint32_t v = Rd;
                c = v >> 31;
                Rd = int32_t(v) < 0 ? uint32_t(-int64_t(int32_t(v))) : v;
                zn(Rd);
                break;
            }
            case Op::SH: case Op::SHA: {
                const int32_t cnt = int32_t(Rs);
                uint32_t v = Rd;
                // C: count >= 1 bit 0, count 0 and -1..-31 bit 31, from -32 bit 0
                c = (cnt >= 1 || cnt <= -32) ? (v & 1) : (v >> 31);
                if (cnt >= 0) {
                    const int s = std::min(cnt, 32);
                    if (in.op == Op::SH) v = s >= 32 ? 0 : v >> s;
                    else v = uint32_t(int32_t(v) >> std::min(s, 31));
                } else {
                    const int s = std::min(-cnt, 32);
                    v = s >= 32 ? 0 : v << s;
                }
                Rd = v;
                zn(Rd);
                break;
            }
            case Op::SHLQ: c = Rd >> 31; Rd = in.imm >= 32 ? 0 : Rd << in.imm; zn(Rd); break;
            case Op::SHRQ: c = Rd & 1; Rd = in.imm >= 32 ? 0 : Rd >> in.imm; zn(Rd); break;
            case Op::SHARQ: c = Rd & 1; Rd = uint32_t(int32_t(Rd) >> std::min(in.imm, 31)); zn(Rd); break;
            case Op::ROR: c = Rd >> 31; Rd = std::rotr(Rd, int(Rs & 31)); zn(Rd); break;
            case Op::RORQ: c = Rd >> 31; Rd = std::rotr(Rd, in.imm); zn(Rd); break;
            case Op::CMP: zn(subf(Rd, Rs)); break;
            case Op::CMPQ: zn(subf(Rd, uint32_t(in.imm))); break;
            // sat8 overlooks bits 16..23 on silicon: $00010000 gives 0, $00010080 gives $80; C = 0
            case Op::SAT8:
                if (int32_t(Rd) >= 0 && (Rd & 0x00FF0000u) && !(Rd & 0x7F00FF00u))
                    res.hw.push_back("sat8 with bits 16..23 at " + hx(L.addr) + " (" + L.func + " line " + std::to_string(in.line) +
                                     ".12: not clamped to 255)");
                Rd = int32_t(Rd) < 0 ? 0u : (Rd & 0x7F00FF00u) ? 255u : (Rd & 0xFFu);
                c = 0; zn(Rd); break;
            case Op::SAT16: Rd = uint32_t(std::clamp(int32_t(Rd), 0, 65535)); c = 0; zn(Rd); break;
            case Op::SAT24: Rd = uint32_t(std::clamp(int32_t(Rd), 0, 0xFFFFFF)); c = 0; zn(Rd); break;
            case Op::SAT16S: Rd = uint32_t(std::clamp(int32_t(Rd), -32768, 32767)); c = 0; zn(Rd); break;
            case Op::SAT32S: zn(Rd); break;  // without a MAC chain: accumulator 0, value stays
            case Op::MIRROR: {
                uint32_t v = Rd;
                c = v >> 31;
                v = ((v >> 1) & 0x55555555u) | ((v & 0x55555555u) << 1);
                v = ((v >> 2) & 0x33333333u) | ((v & 0x33333333u) << 2);
                v = ((v >> 4) & 0x0F0F0F0Fu) | ((v & 0x0F0F0F0Fu) << 4);
                v = ((v >> 8) & 0x00FF00FFu) | ((v & 0x00FF00FFu) << 8);
                Rd = (v >> 16) | (v << 16);
                zn(Rd);
                break;
            }
            case Op::NORMI: c = Rd & 1; Rd = Rs ? uint32_t((31 - std::countl_zero(Rs)) - 23) : uint32_t(-32); zn(Rd); break;
            // imultn sets Z/N from the product and C from bit 31 of the old Rd, imacn/resmac leave the flags
            case Op::IMULTN:
                mac_acc = int64_t(int32_t(int16_t(Rd)) * int32_t(int16_t(Rs)));
                c = Rd >> 31; zn(uint32_t(mac_acc)); break;
            case Op::IMACN: mac_acc += int64_t(int32_t(int16_t(Rd)) * int32_t(int16_t(Rs))); break;
            case Op::RESMAC:
                mac_acc = gpu ? int64_t(int32_t(uint32_t(mac_acc))) : (mac_acc << 24) >> 24;
                Rd = uint32_t(mac_acc);
                break;
            case Op::MOVE: Rd = Rs; break;
            case Op::MOVETA: alt[in.rd & 31] = Rs; break;
            case Op::MOVEFA: Rd = alt[in.rs & 31]; break;
            case Op::MOVEQ: Rd = uint32_t(in.imm); break;
            case Op::MOVEI: Rd = in.sym.empty() ? uint32_t(in.imm) : p.labels.at(in.sym); break;
            case Op::MOVEPC: Rd = pc; break;
            case Op::LOAD: {
                uint32_t v;
                if (in.idx && in.rs != 14 && in.rs != 15) return fail("indexed access without r14/r15 at " + hx(pc));
                if (in.width < 4) {   // loadb/loadw, address aligned to the width, unsigned
                    const uint32_t a = Rs & 0xFFFFFF;
                    if (in.idx || (a & (in.width - 1))) return fail("narrow load " + hx(Rs) + " misaligned at " + hx(pc));
                    rd32(a & ~3u, v);
                    const bool local = (a & ~3u) >= ram0 && (a & ~3u) < ram0 + ram_n;
                    const int sh = int(3 - (a & 3) - (in.width - 1)) * 8;
                    // local RAM returns the whole longword
                    Rd = local ? v : (v >> sh) & (in.width == 2 ? 0xFFFFu : 0xFFu);
                    break;
                }
                if (!rd32((Rs + 4u * uint32_t(in.idx)) & 0xFFFFFF, v)) return fail("load " + hx(Rs) + " not on a longword boundary at " + hx(pc));
                Rd = v;
                break;
            }
            case Op::STORE:
                if (in.idx && in.rs != 14 && in.rs != 15) return fail("indexed access without r14/r15 at " + hx(pc));
                if (in.width < 4) {   // storeb/storew
                    const uint32_t a = Rs & 0xFFFFFF, la = a & ~3u;
                    if (in.idx || (a & (in.width - 1))) return fail("narrow store " + hx(Rs) + " misaligned at " + hx(pc));
                    const uint32_t m = in.width == 2 ? 0xFFFFu : 0xFFu;
                    if (la >= ram0 && la < ram0 + ram_n) {   // local RAM: whole longword, unsigned
                        res.hw.push_back("narrow store into local RAM writes the whole long at " + hx(pc));
                        wr32(la, Rd & m);
                        break;
                    }
                    uint32_t old = 0;
                    rd32(la, old);
                    const int sh = int(3 - (a & 3) - (in.width - 1)) * 8;
                    wr32(la, (old & ~(m << sh)) | ((Rd & m) << sh));
                    break;
                }
                if (!wr32((Rs + 4u * uint32_t(in.idx)) & 0xFFFFFF, Rd)) return fail("store " + hx(Rs) + " not on a longword boundary at " + hx(pc));
                break;
            case Op::LOADW: {
                uint32_t v;
                const uint32_t la = (Rs & 0xFFFFFF) & ~3u;
                rd32(la, v);
                // loadw from local RAM returns the whole longword
                if (la >= ram0 && la < ram0 + ram_n) Rd = v;
                else Rd = (Rs & 2) ? (v & 0xFFFF) : (v >> 16);
                break;
            }
            case Op::JUMP: case Op::JR: case Op::NOP: break;
            case Op::Count: break;
        }
        if (!blit_err.empty()) return fail(blit_err + " at " + hx(pc) + " (" + L.func + " line " + std::to_string(in.line) + ")");
        if (in.is_branch()) last_branch = &L;
        // Jump: to the target after the slot
        if (pending) {
            pending = false;
            next_pc = pend_target;
        }
        if (in.is_branch() && taken) {
            pending = true;
            pend_target = target;
        }
        prev = &L;
        pc = next_pc;
    }
    res.st.cycles = double(st.next() - t0) / kC;
    if (opts) res.ext_out = ext;
    return res;
}

}  // namespace jc
