// jagasm: object processor lists (.objproc). Field layout as documented for the blitter and OP, checked against
// rmac output: link = address of the next object (after .org), YPOS field = 2*y (half lines),
// relocatable data address: upper longword = address<<8, relocation with flag bit 4 (0x44).
#include <cstdint>
#include <cctype>

#include "asm_impl.h"

namespace jasm {

static std::string op_keywords(const std::string& in) {
  static const std::pair<const char*, const char*> kw[] = {
      {"reflect", "1"}, {"rmw", "2"}, {"trans", "4"}, {"release", "8"},
      {"notrans", "0"}, {"noreflect", "0"}, {"normw", "0"}, {"norelease", "0"}};
  // several flags separated only by white space ("TRANS RELEASE") are ORed together (rmac: 12)
  std::string out;
  size_t i = 0;
  size_t last_kw_end = std::string::npos;  // end of the last replaced flag in out
  while (i < in.size()) {
    if (isalpha((unsigned char)in[i]) || in[i] == '_') {
      size_t j = i;
      while (j < in.size() && (isalnum((unsigned char)in[j]) || in[j] == '_')) ++j;
      std::string w = in.substr(i, j - i);
      std::string lw = lower(w);
      const char* rep = nullptr;
      for (auto& k : kw)
        if (lw == k.first) { rep = k.second; break; }
      if (rep) {
        bool gap = last_kw_end != std::string::npos;
        for (size_t q = last_kw_end; gap && q < out.size(); ++q)
          if (!isspace((unsigned char)out[q])) gap = false;
        if (gap) out += '|';
        out += rep;
        last_kw_end = out.size();
      } else {
        out += w;
        last_kw_end = std::string::npos;
      }
      i = j;
    } else {
      out += in[i++];
    }
  }
  return out;
}

bool Assembler::objproc(const std::string& mn, Cur& c0) {
  std::string text = op_keywords(std::string(c0.p, c0.end));
  Cur c{text.c_str(), text.c_str() + text.size()};
  auto vals = [&](int max, std::vector<Expr>& es) {
    while (!c.at_end() && (int)es.size() < max) {
      es.push_back(parse_expr(c));
      if (!c.eat(',')) break;
    }
    if (!c.at_end()) fail("objproc: unexpected text");
  };
  auto absv = [&](Expr& e) {
    Value v = eval(e, false);
    if (!v.ok || v.s != S_ABS) fail("objproc: absolute value expected");
    return (uint64_t)v.v;
  };
  auto emit64 = [&](uint64_t v) { emit32((uint32_t)(v >> 32)); emit32((uint32_t)v); };
  // E156: object with a link address; a forward reference is filled in at the end as in rmac (FU_OBJLINK)
  auto emit_linked = [&](Expr& e, uint64_t rest) {
    const uint32_t off = loc();
    Value v = eval(e, false);
    if (!v.ok) {
      emit64(rest);
      add_fixup(F_OPLINK, off, e, 0);
      return;
    }
    if (v.s != S_ABS) fail("objproc: absolute value expected");
    emit64((((uint64_t)v.v >> 3) & 0x7FFFF) << 24 | rest);
  };
  // NOP like rmac: branch "YPOS $7FF < VC" (never taken) to the next object (matches rmac output)
  auto nop64 = [&]() { return (uint64_t)((pc_value() + 8) >> 3) << 24 | 2u << 14 | 0x7FFu << 3 | 3; };

  if (mn == "stop") {
    flush_label();
    if (!c.at_end()) fail("stop takes no operands");
    emit64(4);
    return true;
  }
  if (mn == "bitmap" || mn == "scbitmap") {
    bool sc = mn == "scbitmap";
    // E156: alignment like rmac op.c (HandleBitmap/HandleScaledBitmap). Previously a loop filled with NOPs up to
    // the boundary; if the object was not on 8 bytes, the boundary was never reached (endless loop, bad_alloc).
    const int64_t pc0 = pc_value();
    if (!sc && (pc0 & 0x0F)) {
      warn("bitmap not on double phrase boundary");
      emit64(nop64());  // rmac: exactly one NOP
    } else if (sc && (pc0 & 0x1F)) {
      warn("scaled bitmap not on quad phrase boundary");
      // a bitmap before it links past the filler NOPs to this object (rmac FU_OBJLINK)
      if (last_obj_ == 0) put_oplink(last_obj_sect_, last_obj_off_, (uint64_t)((pc0 + 0x18) & ~int64_t(0x1F)));
      for (int n = (pc0 & 0x1F) == 0x08 ? 3 : (pc0 & 0x1F) == 0x10 ? 2 : (pc0 & 0x1F) == 0x18 ? 1 : 0; n > 0; --n)
        emit64(nop64());
    }
    if ((pc_value() & 7) != 0) fail(std::string(sc ? "scbitmap" : "bitmap") + ": object not on a phrase boundary "
                                    "(8 bytes); align the object list, for example with .phrase or .qphrase");
    flush_label();
    std::vector<Expr> es;
    // scbitmap: fields 6..8 (HSCALE, VSCALE, REMAINDER) are factors in 3.5 format as in rmac: value*32, also as a
    // decimal number ("1.0", "2.25"); matches rmac output
    uint64_t scale[3] = {0, 0, 0};
    bool scale_lit[3] = {false, false, false};
    if (sc) {
      while (!c.at_end() && es.size() < 14) {
        size_t n = es.size();
        c.ws();
        const char* q = c.p;
        while (q < c.end && isdigit((unsigned char)*q)) ++q;
        if (n >= 6 && n <= 8 && q > c.p && q < c.end && *q == '.') {
          std::string lit(c.p, q + 1);
          ++q;
          while (q < c.end && isdigit((unsigned char)*q)) lit += *q++;
          scale[n - 6] = (uint64_t)(std::stod(lit) * 32.0);
          scale_lit[n - 6] = true;
          c.p = q;
          es.push_back(Expr{});
        } else {
          es.push_back(parse_expr(c));
        }
        if (!c.eat(',')) break;
      }
      if (!c.at_end()) fail("objproc: unexpected text");
    } else {
      vals(11, es);
    }
    if (es.empty()) fail("bitmap: missing data address");
    auto get = [&](size_t i, uint64_t def) { return i < es.size() ? absv(es[i]) : def; };
    size_t k = 1;
    uint64_t x = get(k++, 0), y = get(k++, 0), dw = get(k++, 0), iw = get(k++, 0), ih = get(k++, 0);
    uint64_t xs = 0, ys = 0, rem = 0;
    if (sc) {
      uint64_t* dst[3] = {&xs, &ys, &rem};
      for (int j = 0; j < 3; ++j, ++k)
        *dst[j] = scale_lit[j] ? scale[j] : k < es.size() ? absv(es[k]) * 32 : 0;
    }
    uint64_t depth = get(k++, 0), idx = get(k++, 0), flags = get(k++, 0), fp = get(k++, 0), pitch = get(k++, 1);
    uint64_t link = (uint64_t)(pc_value() + (sc ? 32 : 16));
    uint64_t p0 = ((link >> 3) & 0x7FFFF) << 24 | (ih & 0x3FF) << 14 | ((y * 2) & 0x7FF) << 3 | (sc ? 1 : 0);
    uint64_t p1 = (fp & 0x3F) << 49 | (flags & 0xF) << 45 | (idx & 0x7F) << 38 | (iw & 0x3FF) << 28 |
                  (dw & 0x3FF) << 18 | (pitch & 7) << 15 | (depth & 7) << 12 | (x & 0xFFF);
    uint32_t off = loc();
    last_obj_ = sc ? 1 : 0;
    last_obj_sect_ = cur_;
    last_obj_off_ = off;
    Value dv = eval(es[0], false);
    if (dv.ok && dv.s == S_ABS) p0 |= ((uint64_t)dv.v >> 3) << 43;
    emit64(p0);
    emit64(p1);
    if (sc) emit64((rem & 0xFF) << 16 | (ys & 0xFF) << 8 | (xs & 0xFF));
    if (sc) emit64(0);
    if (!dv.ok) add_fixup(F_OPBITMAP_DATA, off, es[0], 0);
    else if (dv.s != S_ABS) apply_fix(F_OPBITMAP_DATA, cur_, off, dv, 0, pc_sect(), 0, false, where());
    return true;
  }
  if (mn == "nop") {
    flush_label();
    last_obj_ = 3;  // rmac HandleNOP
    emit64(nop64());
    return true;
  }
  if (mn == "branch") {
    // branch VC < n,target | VC > n,target | VC = n,target | OPFLAG,target | SECHALF,target (CC encoding as in rmac:
    // < 1, > 2, = 0, OPFLAG 3, SECHALF 4; YPOS = 2*n in half lines as for bitmap)
    flush_label();
    c.ws();
    const char* w = c.p;
    while (c.p < c.end && (isalnum((unsigned char)*c.p) || *c.p == '_')) ++c.p;
    std::string cond = lower(std::string(w, c.p));
    uint64_t cc = 0, yp = 0;
    if (cond == "vc") {
      c.ws();
      if (c.eat('<')) cc = 1;
      else if (c.eat('>')) cc = 2;
      else if (c.eat('=')) { c.eat('='); cc = 0; }
      else fail("branch: '<', '>' or '=' expected after VC");
      Expr e = parse_expr(c);
      yp = absv(e) * 2;
    } else if (cond == "opflag") {
      cc = 3;
    } else if (cond == "sechalf") {
      cc = 4;
    } else {
      fail("branch: VC, OPFLAG or SECHALF expected");
    }
    if (!c.eat(',')) fail("branch: missing link address");
    std::vector<Expr> es;
    vals(1, es);
    last_obj_ = 3;
    emit_linked(es[0], (cc & 7) << 14 | (yp & 0x7FF) << 3 | 3);
    return true;
  }
  if (mn == "jump") {
    flush_label();
    std::vector<Expr> es;
    vals(1, es);
    last_obj_ = 3;
    // E156: like rmac "branch VC < 2047" (practically always taken); previously CC 0 with YPOS 0, so only at VC = 0
    emit_linked(es[0], 1u << 14 | 0x7FFu << 3 | 3);
    return true;
  }
  if (mn == "gpuobj") {
    flush_label();
    std::vector<Expr> es;
    vals(2, es);
    uint64_t y = es.size() > 0 ? absv(es[0]) : 0, d = es.size() > 1 ? absv(es[1]) : 0;
    last_obj_ = 2;
    emit64(d << 14 | ((y * 2) & 0x7FF) << 3 | 2);
    return true;
  }
  return false;
}

}  // namespace jasm
