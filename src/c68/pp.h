// jagc: C preprocessor. Own code following ISO C11 6.10 (macro expansion with hide sets after
// Prosser), plus the GCC forms used by real projects: __VA_ARGS__, ##__VA_ARGS__, #pragma
// push_macro/pop_macro, __has_include, not #include_next. Test: token-identical to gcc -E.
#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace jagc {

enum TokKind : uint8_t { T_EOF, T_IDENT, T_NUMBER, T_CHAR, T_STRING, T_PUNCT, T_OTHER, T_NEWLINE };

struct Token {
  TokKind k = T_EOF;
  std::string s;          // spelling
  bool space = false;     // whitespace before
  bool bol = false;       // start of line
  bool noexpand = false;  // blocked (name of a macro inside its own expansion, 6.10.3.4)
  int file = 0, line = 0; // origin
  std::shared_ptr<const std::set<std::string>> hide;  // hide set
};

struct Macro {
  bool func = false, variadic = false;
  std::vector<std::string> params;
  std::vector<Token> body;
  bool builtin = false;
};

class Preprocessor {
 public:
  std::vector<std::string> include_paths;   // -I
  std::vector<std::string> system_paths;    // -isystem
  std::vector<std::string> files;           // file names by number
  std::vector<std::string> errors;

  void define(const std::string& name, const std::string& value);  // -D name=value
  void undef(const std::string& name);
  void predefine_m68k();                    // target macros as GCC 13 m68k-elf -m68000
  bool run(const std::string& path, std::vector<Token>& out);      // whole translation unit, without T_NEWLINE

  // for comparison with gcc -E: output as text, one line per source line with tokens
  static std::string render(const std::vector<Token>& toks);
  bool lex_text(const std::string& text, std::vector<Token>& out) { files.push_back("<text>"); return lex(text, (int)files.size() - 1, out); }

 private:
  struct Src {
    std::vector<Token> toks;
    size_t pos = 0;
    int file = 0;
    std::string dir;
  };
  std::vector<Src> stack_;
  std::map<std::string, Macro> macros_;
  std::map<std::string, std::vector<std::unique_ptr<Macro>>> pushed_;
  struct Cond { bool active, taken, parent; };
  std::vector<Cond> conds_;
  std::set<std::string> once_;
  std::deque<Token> pending_;  // pending tokens (macro expansion), read before the source

  bool lex_file(const std::string& path, std::vector<Token>& out);
  bool lex(const std::string& text, int file, std::vector<Token>& out);
  Token next_raw();                 // next token from pending_ or the source, without expansion
  Token next();                     // with macro expansion, directives are executed
  void directive(Src& s);
  std::vector<Token> line_rest(Src& s);
  bool cond_active() const;
  long long eval_if(std::vector<Token> toks);
  bool expand(Token t, std::vector<Token>& out);   // true: t was a macro, expansion in out
  bool read_args(const Macro& m, std::vector<std::vector<Token>>& args, Token& close);
  std::vector<Token> subst(const Macro& m, const std::vector<std::vector<Token>>& args,
                           const std::set<std::string>& hs, const Token& at);
  std::vector<Token> expand_list(const std::vector<Token>& in);  // fully expand an argument
  std::string find_include(const std::string& name, bool quoted, const std::string& dir);
  void err(const Token& t, const std::string& m);
};

std::string tok_spell(const Token& t);
}  // namespace jagc
