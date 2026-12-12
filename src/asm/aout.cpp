// jagasm: BSD a.out object like rmac -fb (probes against rmac): header 0x107, text, data, text/data relocations,
// symbols (defined ones in definition order, then external), string table, then 4 zero bytes.
// Relocation entry: address, then (symbol number<<8) | flag bits: 0x80 pc-relative, length<<5, 0x10 extern,
// 0x04 OP data address, 0x01 MOVEI (words swapped). Symbol number without extern: 4 text, 6 data, 8 BSS.
#include <cstdint>
#include <algorithm>

#include "asm_impl.h"

namespace jasm {

static void be32(std::vector<uint8_t>& o, uint32_t v) {
  o.push_back((uint8_t)(v >> 24)); o.push_back((uint8_t)(v >> 16)); o.push_back((uint8_t)(v >> 8)); o.push_back((uint8_t)v);
}

std::vector<uint8_t> Assembler::write_aout() {
  // round section sizes to -r
  auto pad = [&](Section& s, bool bss) {
    uint32_t sz = bss ? s.size : (uint32_t)s.data.size();
    uint32_t n = (o_.seg_pad - sz % o_.seg_pad) % o_.seg_pad;
    if (bss) s.size += n;
    else s.data.insert(s.data.end(), n, 0);
  };
  pad(sections_[S_TEXT], false);
  pad(sections_[S_DATA], false);
  pad(sections_[S_BSS], true);
  uint32_t tsz = (uint32_t)sections_[S_TEXT].data.size();
  uint32_t dsz = (uint32_t)sections_[S_DATA].data.size();
  uint32_t bsz = sections_[S_BSS].size;
  auto base = [&](Sect s) -> uint32_t { return s == S_DATA ? tsz : s == S_BSS ? tsz + dsz : 0; };

  // symbols
  std::vector<Symbol*> def, ext, pu;
  for (Symbol* s : sym_list_) {
    if (s->is_reg || s->is_cc) continue;
    if (s->defined) def.push_back(s);
    else if (s->print_undef) pu.push_back(s);  // after the external ones, in order of mention
    else if (s->external && s->referenced) ext.push_back(s);  // rmac omits unused .extern (seen in a large C game's asm file)
  }
  std::stable_sort(def.begin(), def.end(), [](Symbol* a, Symbol* b) { return a->def_order < b->def_order; });
  std::stable_sort(ext.begin(), ext.end(), [](Symbol* a, Symbol* b) { return a->ref_order < b->ref_order; });
  std::stable_sort(pu.begin(), pu.end(), [](Symbol* a, Symbol* b) { return a->def_order < b->def_order; });
  std::unordered_map<Symbol*, uint32_t> idx;
  std::vector<uint8_t> syms, strs;
  uint32_t n = 0;
  auto add = [&](Symbol* s) {
    idx[s] = n++;
    be32(syms, 4 + (uint32_t)strs.size());
    strs.insert(strs.end(), s->name.begin(), s->name.end());
    strs.push_back(0);
    uint8_t type = 0;
    uint32_t val = 0;
    if (s->defined) {
      type = s->sect == S_ABS ? 2 : s->sect == S_TEXT ? 4 : s->sect == S_DATA ? 6 : 8;
      val = (uint32_t)s->value + base(s->sect);
    }
    if (s->global || (!s->defined && !s->print_undef)) type |= 1;
    syms.push_back(type); syms.push_back(0); syms.push_back(0); syms.push_back(0);
    be32(syms, val);
  };
  for (Symbol* s : def) add(s);
  for (Symbol* s : ext) add(s);
  for (Symbol* s : pu) add(s);

  // add the section base into relocatable values, write the relocations
  auto relocs = [&](Sect sec) {
    std::vector<uint8_t> out;
    for (auto& r : sections_[sec].relocs) {
      uint32_t b = r.ext ? 0 : base(r.target);
      auto& d = sections_[sec].data;
      if (b) {
        if (r.size == 4) {
          uint32_t v;
          if (r.movei) v = ((uint32_t)d[r.addr + 2] << 24) | ((uint32_t)d[r.addr + 3] << 16) | ((uint32_t)d[r.addr] << 8) | d[r.addr + 1];
          else v = ((uint32_t)d[r.addr] << 24) | ((uint32_t)d[r.addr + 1] << 16) | ((uint32_t)d[r.addr + 2] << 8) | d[r.addr + 3];
          v += r.opdata ? (b << 8) : b;
          if (r.movei) { put16(sec, r.addr, v); put16(sec, r.addr + 2, v >> 16); }
          else put32(sec, r.addr, v);
        } else if (r.size == 2) {
          uint32_t v = ((uint32_t)d[r.addr] << 8) | d[r.addr + 1];
          put16(sec, r.addr, v + b);
        }
      }
      be32(out, r.addr);
      uint32_t sym = r.ext ? idx.at(r.ext) : (r.target == S_TEXT ? 4u : r.target == S_DATA ? 6u : r.target == S_BSS ? 8u : 2u);
      uint32_t len = r.size == 1 ? 0 : r.size == 2 ? 1 : 2;
      uint32_t fl = (r.pcrel ? 0x80u : 0) | (len << 5) | (r.ext ? 0x10u : 0) | (r.opdata ? 0x04u : 0) | (r.movei ? 0x01u : 0);
      be32(out, (sym << 8) | fl);
    }
    return out;
  };
  std::vector<uint8_t> tr = relocs(S_TEXT), dr = relocs(S_DATA);

  std::vector<uint8_t> o;
  be32(o, 0x107);
  be32(o, tsz);
  be32(o, dsz);
  be32(o, bsz);
  be32(o, (uint32_t)syms.size());
  be32(o, 0);
  be32(o, (uint32_t)tr.size());
  be32(o, (uint32_t)dr.size());
  o.insert(o.end(), sections_[S_TEXT].data.begin(), sections_[S_TEXT].data.end());
  o.insert(o.end(), sections_[S_DATA].data.begin(), sections_[S_DATA].data.end());
  o.insert(o.end(), tr.begin(), tr.end());
  o.insert(o.end(), dr.begin(), dr.end());
  o.insert(o.end(), syms.begin(), syms.end());
  be32(o, 4 + (uint32_t)strs.size());
  o.insert(o.end(), strs.begin(), strs.end());
  be32(o, 0);
  return o;
}

}  // namespace jasm
