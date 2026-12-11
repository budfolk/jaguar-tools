// jagc: shared state of the code generation for one translation unit (isel, emit).
#pragma once
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "ast.h"
#include "gen68.h"

namespace jagc {

struct GenError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct GenCtx {
  Unit& U;
  const std::vector<std::string>& files;
  std::map<int, std::vector<std::string>> src_lines;  // file -> lines (for comments)
  std::map<std::string, std::string> str_label;       // parser literal label -> output name
  std::map<const Obj*, std::string> names;            // output names
  std::set<std::string> used_names;
  std::set<const Obj*> referenced;                    // used objects (for output and .extern)
  int label_counter = 0;
  std::set<std::string> asm_refs;                     // names from inline assembler (jsr getangle_r)
  std::set<const Obj*> noreturn;                      // functions of this unit that do not return (end unreachable)
  std::set<const Obj*> inl;                           // functions that are inlined at suitable call sites
  // mod/ref per function of this unit (transitive): written globals, types of pointer stores,
  // all = unknown (external call, function pointer, asm)
  struct ModRef { bool all = false; std::set<const Obj*> objs; std::map<std::string, TypeP> tys; };
  std::map<const Obj*, ModRef> modref;
  std::map<const Obj*, long long> ipcp;               // parameters that get the same constant at every call site
  const Obj* inline_target(Node* call) const;         // inlined function of this call site or nullptr
  std::vector<std::string> errors;
  GenCtx(Unit& u, const std::vector<std::string>& f) : U(u), files(f) {}
  const std::string& name_of(const Obj* o);
  std::string str_name(const std::string& parser_label);
  const std::string& line_text(int file, int line);
};

// sizes and properties of the types
int tsize(TypeP t);
bool tsigned(TypeP t);
bool t64(TypeP t);
inline char szc(int s) { return s == 1 ? 'b' : s == 2 ? 'w' : 'l'; }

}  // namespace jagc
