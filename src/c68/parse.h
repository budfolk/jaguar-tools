// jagc: parser and type checking: token sequence of the preprocessor -> Unit (objects with types, function bodies as
// typed trees with inserted conversions, static initializers as bytes + address references).
#pragma once
#include <string>
#include <vector>

#include "ast.h"
#include "pp.h"

namespace jagc {

struct ParseResult {
  bool ok = false;
  std::vector<std::string> errors;
  std::vector<std::string> warnings;
};

ParseResult parse_unit(const std::vector<Token>& toks, const std::vector<std::string>& files, Unit& u);

// helpers for later stages
TypeP ty_int();
TypeP ty_uint();
TypeP ty_long();
TypeP ty_ulong();
TypeP ty_char();
TypeP ty_void();
TypeP ty_llong();
TypeP ty_ullong();
TypeP ty_short();
TypeP ty_ushort();
TypeP ty_uchar();
TypeP ty_schar();
TypeP ty_bool();

}  // namespace jagc
