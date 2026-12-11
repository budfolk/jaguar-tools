// jagc: 68000 code generation. Unit -> rmac source.
#pragma once
#include <string>
#include <vector>

#include "ast.h"
#include "mir.h"

namespace jagc {

struct GenResult {
  bool ok = false;
  std::vector<std::string> errors;
  std::string text;              // rmac source
  std::vector<std::string> undef;  // used, undefined names (for -u in a partial link)
};

GenResult gen_unit(Unit& u, const std::vector<std::string>& files, const std::string& src_name);

// sub-stages (isel.cpp, ra.cpp, emit68.cpp)
struct GenCtx;
bool isel_function(GenCtx& g, Obj* fn, MFunc& f);
bool regalloc(MFunc& f, std::string& err);
void peephole(MFunc& f);
std::string emit_function(GenCtx& g, MFunc& f);

}  // namespace jagc
