// jagc: C preprocessor, see pp.h.
#include "pp.h"

#include <cctype>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <sstream>

namespace jagc {

namespace {

using HS = std::shared_ptr<const std::set<std::string>>;

HS hs_union(const HS& a, const std::set<std::string>& b) {
  if (b.empty()) return a;
  auto s = std::make_shared<std::set<std::string>>(b);
  if (a) s->insert(a->begin(), a->end());
  return s;
}

bool in_hs(const Token& t) { return t.hide && t.hide->count(t.s); }

const char* kPunct[] = {"%:%:", "...", "<<=", ">>=", "->", "++", "--", "<<", ">>", "<=", ">=", "==", "!=", "&&",
                        "||", "*=", "/=", "%=", "+=", "-=", "&=", "^=", "|=", "##", "<:", ":>", "<%", "%>", "%:"};

bool file_exists(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  return (bool)f;
}

std::string dir_of(const std::string& p) {
  size_t k = p.find_last_of("/\\");
  return k == std::string::npos ? "." : p.substr(0, k);
}

}  // namespace

std::string tok_spell(const Token& t) { return t.s; }

void Preprocessor::err(const Token& t, const std::string& m) {
  std::string f = t.file >= 0 && t.file < (int)files.size() ? files[t.file] : "?";
  errors.push_back(f + ":" + std::to_string(t.line) + ": " + m);
}

// ---- Lexer (translation phases 1 to 3)
bool Preprocessor::lex(const std::string& text0, int file, std::vector<Token>& out) {
  // remove line continuations, remember the line number of each character
  std::string text;
  std::vector<int> lines;
  text.reserve(text0.size());
  int line = 1;
  for (size_t i = 0; i < text0.size(); ++i) {
    char c = text0[i];
    if (c == '\\') {
      size_t j = i + 1;
      if (j < text0.size() && text0[j] == '\r') ++j;
      if (j < text0.size() && text0[j] == '\n') { i = j; ++line; continue; }
    }
    if (c == '\r') continue;
    text.push_back(c);
    lines.push_back(line);
    if (c == '\n') ++line;
  }
  size_t i = 0, n = text.size();
  bool bol = true, space = false;
  auto push = [&](TokKind k, size_t b, size_t e) {
    Token t;
    t.k = k;
    t.s = text.substr(b, e - b);
    t.bol = bol;
    t.space = space;
    t.file = file;
    t.line = b < lines.size() ? lines[b] : line;
    out.push_back(std::move(t));
    bol = false;
    space = false;
  };
  while (i < n) {
    char c = text[i];
    if (c == '\n') { bol = true; space = false; ++i; continue; }
    if (c == ' ' || c == '\t' || c == '\f' || c == '\v') { space = true; ++i; continue; }
    if (c == '/' && i + 1 < n && text[i + 1] == '/') {
      while (i < n && text[i] != '\n') ++i;
      space = true;
      continue;
    }
    if (c == '/' && i + 1 < n && text[i + 1] == '*') {
      size_t e = text.find("*/", i + 2);
      if (e == std::string::npos) { Token t; t.file = file; t.line = lines[i]; err(t, "unterminated comment"); return false; }
      i = e + 2;
      space = true;
      continue;
    }
    size_t b = i;
    // character and string literals with prefix
    size_t pre = 0;
    if (c == 'L' || c == 'U') pre = 1;
    else if (c == 'u') pre = (i + 1 < n && text[i + 1] == '8') ? 2 : 1;
    if ((pre && i + pre < n && (text[i + pre] == '"' || text[i + pre] == '\'')) || c == '"' || c == '\'') {
      size_t q = c == '"' || c == '\'' ? i : i + pre;
      char d = text[q];
      size_t j = q + 1;
      while (j < n && text[j] != d && text[j] != '\n') {
        if (text[j] == '\\') ++j;
        ++j;
      }
      if (j >= n || text[j] != d) {
        // a lone ' or " (e.g. in skipped text): treated as other
        push(T_OTHER, i, i + 1);
        i = i + 1;
        continue;
      }
      push(d == '"' ? T_STRING : T_CHAR, b, j + 1);
      i = j + 1;
      continue;
    }
    if (isalpha((unsigned char)c) || c == '_' || c == '$') {
      while (i < n && (isalnum((unsigned char)text[i]) || text[i] == '_' || text[i] == '$')) ++i;
      push(T_IDENT, b, i);
      continue;
    }
    if (isdigit((unsigned char)c) || (c == '.' && i + 1 < n && isdigit((unsigned char)text[i + 1]))) {
      ++i;
      while (i < n) {
        char d = text[i];
        if ((d == '+' || d == '-') && strchr("eEpP", text[i - 1])) { ++i; continue; }
        if (isalnum((unsigned char)d) || d == '_' || d == '.') { ++i; continue; }
        break;
      }
      push(T_NUMBER, b, i);
      continue;
    }
    bool done = false;
    for (const char* p : kPunct) {
      size_t L = strlen(p);
      if (text.compare(i, L, p) == 0) { push(T_PUNCT, b, i + L); i += L; done = true; break; }
    }
    if (done) continue;
    if (strchr("[](){}.&*+-~!/%<>^|?:;=,#", c)) { push(T_PUNCT, b, i + 1); ++i; continue; }
    push(T_OTHER, b, i + 1);
    ++i;
  }
  return true;
}

bool Preprocessor::lex_file(const std::string& path, std::vector<Token>& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::stringstream ss;
  ss << f.rdbuf();
  files.push_back(path);
  return lex(ss.str(), (int)files.size() - 1, out);
}

// ---- Macros
void Preprocessor::define(const std::string& name, const std::string& value) {
  std::string txt = "#define " + name + " " + value + "\n";
  size_t eq = name.find('=');
  if (eq != std::string::npos) txt = "#define " + name.substr(0, eq) + " " + name.substr(eq + 1) + "\n";
  std::vector<Token> t;
  files.push_back("<command-line>");
  lex(txt, (int)files.size() - 1, t);
  Src s;
  s.toks = std::move(t);
  s.pos = 1;
  directive(s);
}

void Preprocessor::undef(const std::string& name) { macros_.erase(name); }

void Preprocessor::predefine_m68k() {
  static const char* kPre =
#include "predef_m68k.inc"
      "#define __jagc__ 1\n";
  std::vector<Token> t;
  files.push_back("<built-in>");
  lex(kPre, (int)files.size() - 1, t);
  Src s;
  s.toks = std::move(t);
  while (s.pos < s.toks.size()) {
    ++s.pos;  // '#'
    directive(s);
  }
  for (const char* b : {"__FILE__", "__LINE__", "__COUNTER__", "__has_include", "__has_builtin",
                        "__has_attribute"}) {
    Macro m;
    m.builtin = true;
    macros_[b] = m;
  }
}

// ---- Reading the source
bool Preprocessor::cond_active() const { return conds_.empty() || conds_.back().active; }

std::vector<Token> Preprocessor::line_rest(Src& s) {
  std::vector<Token> r;
  while (s.pos < s.toks.size() && !s.toks[s.pos].bol) r.push_back(s.toks[s.pos++]);
  return r;
}

Token Preprocessor::next_raw() {
  if (!pending_.empty()) {
    Token t = pending_.front();
    pending_.pop_front();
    return t;
  }
  for (;;) {
    if (stack_.empty()) { Token e; e.k = T_EOF; return e; }
    Src& s = stack_.back();
    if (s.pos >= s.toks.size()) {
      stack_.pop_back();
      continue;
    }
    Token& t = s.toks[s.pos];
    if (t.bol && t.k == T_PUNCT && (t.s == "#" || t.s == "%:")) {
      ++s.pos;
      directive(s);
      continue;
    }
    if (!cond_active()) { ++s.pos; continue; }
    return s.toks[s.pos++];
  }
}

std::string Preprocessor::find_include(const std::string& name, bool quoted, const std::string& dir) {
  if (!name.empty() && (name[0] == '/' || (name.size() > 1 && name[1] == ':'))) return file_exists(name) ? name : "";
  if (quoted) {
    std::string p = dir + "/" + name;
    if (file_exists(p)) return p;
  }
  for (auto& d : include_paths)
    if (std::string p = d + "/" + name; file_exists(p)) return p;
  for (auto& d : system_paths)
    if (std::string p = d + "/" + name; file_exists(p)) return p;
  return "";
}

void Preprocessor::directive(Src& s) {
  if (s.pos >= s.toks.size() || s.toks[s.pos].bol) return;  // empty directive
  Token d = s.toks[s.pos++];
  std::string n = d.s;
  bool act = cond_active();
  if (n == "if" || n == "ifdef" || n == "ifndef") {
    auto rest = line_rest(s);
    if (!act) { conds_.push_back({false, true, false}); return; }
    bool v;
    if (n == "if") v = eval_if(rest) != 0;
    else {
      if (rest.empty() || rest[0].k != T_IDENT) { err(d, "no macro name given in #" + n + " directive"); v = false; }
      else v = macros_.count(rest[0].s) != 0;
      if (n == "ifndef") v = !v;
    }
    conds_.push_back({v, v, true});
    return;
  }
  if (n == "elif") {
    auto rest = line_rest(s);
    if (conds_.empty()) { err(d, "#elif without #if"); return; }
    Cond& c = conds_.back();
    if (c.parent && !c.taken) {
      bool v = eval_if(rest) != 0;
      c.active = v;
      c.taken = v;
    } else {
      c.active = false;
    }
    return;
  }
  if (n == "else") {
    line_rest(s);
    if (conds_.empty()) { err(d, "#else without #if"); return; }
    Cond& c = conds_.back();
    c.active = c.parent && !c.taken;
    c.taken = true;
    return;
  }
  if (n == "endif") {
    line_rest(s);
    if (conds_.empty()) { err(d, "#endif without #if"); return; }
    conds_.pop_back();
    return;
  }
  if (!act) { line_rest(s); return; }
  if (n == "define") {
    auto r = line_rest(s);
    if (r.empty() || r[0].k != T_IDENT) { err(d, "no macro name given in #define directive"); return; }
    Macro m;
    size_t i = 1;
    if (r.size() > 1 && r[1].s == "(" && !r[1].space) {
      m.func = true;
      i = 2;
      while (i < r.size() && r[i].s != ")") {
        if (r[i].s == "...") { m.variadic = true; m.params.push_back("__VA_ARGS__"); }
        else if (r[i].k == T_IDENT) {
          if (i + 1 < r.size() && r[i + 1].s == "...") { m.variadic = true; m.params.push_back(r[i].s); ++i; }
          else m.params.push_back(r[i].s);
        }
        ++i;
        if (i < r.size() && r[i].s == ",") ++i;
      }
      ++i;
    }
    m.body.assign(r.begin() + i, r.end());
    if (!m.body.empty()) m.body[0].space = false;
    for (auto& t : m.body) t.bol = false;
    macros_[r[0].s] = m;
    return;
  }
  if (n == "undef") {
    auto r = line_rest(s);
    if (!r.empty()) macros_.erase(r[0].s);
    return;
  }
  if (n == "include") {
    auto r = line_rest(s);
    if (!r.empty() && r[0].k != T_STRING && r[0].s != "<") r = expand_list(r);
    std::string name;
    bool quoted = false;
    if (!r.empty() && r[0].k == T_STRING) { name = r[0].s.substr(1, r[0].s.size() - 2); quoted = true; }
    else if (!r.empty() && r[0].s == "<") {
      for (size_t i = 1; i < r.size() && r[i].s != ">"; ++i) name += (r[i].space && i > 1 ? " " : "") + r[i].s;
    } else { err(d, "#include expects \"FILENAME\" or <FILENAME>"); return; }
    std::string p = find_include(name, quoted, dir_of(files[s.file]));
    if (p.empty()) { err(d, "file not found: " + name); return; }
    if (once_.count(p)) return;
    Src ns;
    if (!lex_file(p, ns.toks)) { err(d, "cannot read: " + p); return; }
    ns.file = (int)files.size() - 1;
    stack_.push_back(std::move(ns));  // Note: s is invalid afterwards
    return;
  }
  if (n == "pragma") {
    auto r = line_rest(s);
    if (!r.empty() && r[0].s == "once") { once_.insert(files[s.file]); return; }
    if (r.size() >= 4 && (r[0].s == "push_macro" || r[0].s == "pop_macro") && r[2].k == T_STRING) {
      std::string nm = r[2].s.substr(1, r[2].s.size() - 2);
      if (r[0].s == "push_macro") {
        auto it = macros_.find(nm);
        pushed_[nm].push_back(it == macros_.end() ? nullptr : std::make_unique<Macro>(it->second));
      } else if (!pushed_[nm].empty()) {
        auto m = std::move(pushed_[nm].back());
        pushed_[nm].pop_back();
        if (m) macros_[nm] = *m;
        else macros_.erase(nm);
      }
    }
    return;  // remaining #pragma (GCC optimize etc.) only concern GCC
  }
  if (n == "error") { err(d, "#error"); line_rest(s); return; }
  if (n == "warning" || n == "line" || n == "ident") { line_rest(s); return; }
  if (d.k == T_NUMBER) { line_rest(s); return; }  // # 12 "datei"
  err(d, "invalid preprocessing directive #" + n);
  line_rest(s);
}

// ---- #if expression
long long Preprocessor::eval_if(std::vector<Token> in) {
  // resolve defined X / defined(X) before substitution
  std::vector<Token> t;
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i].k == T_IDENT && (in[i].s == "defined" || in[i].s == "__has_include")) {
      bool inc = in[i].s == "__has_include";
      size_t j = i + 1;
      bool par = j < in.size() && in[j].s == "(";
      if (par) ++j;
      bool v = false;
      if (inc) {
        std::string name;
        bool q = false;
        if (j < in.size() && in[j].k == T_STRING) { name = in[j].s.substr(1, in[j].s.size() - 2); q = true; ++j; }
        else if (j < in.size() && in[j].s == "<") {
          ++j;
          while (j < in.size() && in[j].s != ">") name += in[j++].s;
          ++j;
        }
        v = !find_include(name, q, stack_.empty() ? "." : dir_of(files[stack_.back().file])).empty();
      } else if (j < in.size()) {
        v = macros_.count(in[j].s) != 0;
        ++j;
      }
      if (par && j < in.size() && in[j].s == ")") ++j;
      Token c = in[i];
      c.k = T_NUMBER;
      c.s = v ? "1" : "0";
      t.push_back(c);
      i = j - 1;
      continue;
    }
    t.push_back(in[i]);
  }
  t = expand_list(t);
  size_t p = 0;
  bool bad = false;
  auto peek = [&]() -> std::string { return p < t.size() ? t[p].s : ""; };
  std::function<long long(int)> expr;
  std::function<long long()> unary = [&]() -> long long {
    std::string s = peek();
    if (s == "(") { ++p; long long v = expr(0); if (peek() == ")") ++p; else bad = true; return v; }
    if (s == "!") { ++p; return !unary(); }
    if (s == "-") { ++p; return -unary(); }
    if (s == "+") { ++p; return unary(); }
    if (s == "~") { ++p; return ~unary(); }
    if (p >= t.size()) { bad = true; return 0; }
    Token k = t[p++];
    if (k.k == T_NUMBER) {
      std::string x = k.s;
      while (!x.empty() && strchr("uUlL", x.back())) x.pop_back();
      return (long long)std::stoull(x, nullptr, x.size() > 1 && x[0] == '0' && (x[1] == 'x' || x[1] == 'X') ? 16 : x[0] == '0' ? 8 : 10);
    }
    if (k.k == T_CHAR) {
      std::string x = k.s.substr(1, k.s.size() - 2);
      if (x.size() >= 2 && x[0] == '\\') {
        switch (x[1]) { case 'n': return 10; case 't': return 9; case '0': return 0; case '\\': return '\\'; case '\'': return '\''; default: return x[1]; }
      }
      return (unsigned char)x[0];
    }
    if (k.k == T_IDENT) {
      if (k.s == "__has_builtin" || k.s == "__has_attribute") {
        int depth = 0;
        do { if (peek() == "(") ++depth; else if (peek() == ")") --depth; ++p; } while (p < t.size() && depth > 0);
        return 0;
      }
      return 0;  // unknown name = 0
    }
    bad = true;
    return 0;
  };
  auto prec = [](const std::string& o) {
    if (o == "*" || o == "/" || o == "%") return 10;
    if (o == "+" || o == "-") return 9;
    if (o == "<<" || o == ">>") return 8;
    if (o == "<" || o == ">" || o == "<=" || o == ">=") return 7;
    if (o == "==" || o == "!=") return 6;
    if (o == "&") return 5;
    if (o == "^") return 4;
    if (o == "|") return 3;
    if (o == "&&") return 2;
    if (o == "||") return 1;
    return -1;
  };
  expr = [&](int minp) -> long long {
    long long a = unary();
    for (;;) {
      std::string o = peek();
      if (o == "?" && minp <= 0) {
        ++p;
        long long b = expr(0);
        if (peek() == ":") ++p; else bad = true;
        long long c = expr(0);
        a = a ? b : c;
        continue;
      }
      int pr = prec(o);
      if (pr < 0 || pr < minp || (minp > 0 && pr < minp)) return a;
      if (pr < minp) return a;
      ++p;
      long long b = expr(pr + 1);
      if (o == "*") a *= b;
      else if (o == "/") a = b ? a / b : 0;
      else if (o == "%") a = b ? a % b : 0;
      else if (o == "+") a += b;
      else if (o == "-") a -= b;
      else if (o == "<<") a <<= b;
      else if (o == ">>") a >>= b;
      else if (o == "<") a = a < b;
      else if (o == ">") a = a > b;
      else if (o == "<=") a = a <= b;
      else if (o == ">=") a = a >= b;
      else if (o == "==") a = a == b;
      else if (o == "!=") a = a != b;
      else if (o == "&") a &= b;
      else if (o == "^") a ^= b;
      else if (o == "|") a |= b;
      else if (o == "&&") a = a && b;
      else if (o == "||") a = a || b;
    }
  };
  long long v = expr(0);
  if (bad || p != t.size()) {
    Token e = in.empty() ? Token{} : in[0];
    err(e, "cannot evaluate #if expression");
  }
  return v;
}

// ---- Macro expansion
bool Preprocessor::read_args(const Macro& m, std::vector<std::vector<Token>>& args, Token& close) {
  // '(' has already been read
  int depth = 0;
  args.assign(1, {});
  for (;;) {
    Token t = next_raw();
    if (t.k == T_EOF) return false;
    if (t.s == "(" && t.k == T_PUNCT) ++depth;
    else if (t.s == ")" && t.k == T_PUNCT) {
      if (depth == 0) { close = t; break; }
      --depth;
    } else if (t.s == "," && t.k == T_PUNCT && depth == 0 &&
               !(m.variadic && args.size() == m.params.size())) {
      args.emplace_back();
      continue;
    }
    t.bol = false;
    args.back().push_back(t);
  }
  if (m.params.empty() && args.size() == 1 && args[0].empty()) args.clear();
  if (m.variadic && args.size() == m.params.size() - 1) args.emplace_back();
  return true;
}

static std::string stringize(const std::vector<Token>& a) {
  std::string s = "\"";
  for (size_t i = 0; i < a.size(); ++i) {
    if (i && a[i].space) s += ' ';
    if (a[i].k == T_STRING || a[i].k == T_CHAR) {
      for (char c : a[i].s) {
        if (c == '"' || c == '\\') s += '\\';
        s += c;
      }
    } else {
      s += a[i].s;
    }
  }
  return s + "\"";
}

std::vector<Token> Preprocessor::subst(const Macro& m, const std::vector<std::vector<Token>>& args,
                                       const std::set<std::string>& hs, const Token& at) {
  auto param = [&](const Token& t) -> int {
    if (t.k != T_IDENT) return -1;
    for (size_t i = 0; i < m.params.size(); ++i)
      if (m.params[i] == t.s) return (int)i;
    return -1;
  };
  std::vector<Token> out;
  const auto& b = m.body;
  for (size_t i = 0; i < b.size(); ++i) {
    const Token& t = b[i];
    // # param
    if (m.func && t.s == "#" && t.k == T_PUNCT && i + 1 < b.size() && param(b[i + 1]) >= 0) {
      Token s = t;
      s.k = T_STRING;
      s.s = stringize(args[param(b[i + 1])]);
      out.push_back(s);
      ++i;
      continue;
    }
    // GNU: , ## __VA_ARGS__ with an empty argument removes the comma
    if (t.s == "," && i + 2 < b.size() && b[i + 1].s == "##" && m.variadic && param(b[i + 2]) == (int)m.params.size() - 1) {
      const auto& va = args[m.params.size() - 1];
      if (va.empty()) { i += 2; continue; }
      out.push_back(t);
      for (size_t k = 0; k < va.size(); ++k) {
        Token x = va[k];
        if (k == 0) x.space = b[i + 2].space;
        out.push_back(x);
      }
      i += 2;
      continue;
    }
    if (t.s == "##" && t.k == T_PUNCT) {
      if (out.empty() || i + 1 >= b.size()) continue;
      ++i;
      std::vector<Token> rhs;
      int pi = param(b[i]);
      if (pi >= 0) rhs = args[pi];
      else rhs.push_back(b[i]);
      if (rhs.empty()) continue;
      Token& l = out.back();
      std::string joined = l.s + rhs[0].s;
      std::vector<Token> lx;
      lex(joined, at.file, lx);
      if (lx.size() != 1) { err(at, "pasting with ## does not give a valid token: " + joined); lx.resize(1); }
      Token nt = lx[0];
      nt.space = l.space;
      nt.bol = false;
      nt.file = at.file; nt.line = at.line;
      nt.hide = l.hide;
      l = nt;
      for (size_t k = 1; k < rhs.size(); ++k) out.push_back(rhs[k]);
      continue;
    }
    int pi = param(t);
    if (pi >= 0) {
      bool next_paste = i + 1 < b.size() && b[i + 1].s == "##";
      std::vector<Token> a = next_paste ? args[pi] : expand_list(args[pi]);
      for (size_t k = 0; k < a.size(); ++k) {
        Token x = a[k];
        if (k == 0) x.space = t.space;
        out.push_back(x);
      }
      continue;
    }
    out.push_back(t);
  }
  for (auto& t : out) {
    t.hide = hs_union(t.hide, hs);
    t.file = at.file;
    t.line = at.line;
    t.bol = false;
  }
  if (!out.empty()) out[0].space = at.space;
  return out;
}

bool Preprocessor::expand(Token t, std::vector<Token>& out) {
  if (t.k != T_IDENT || t.noexpand) return false;
  auto it = macros_.find(t.s);
  if (it == macros_.end()) return false;
  if (in_hs(t)) return false;
  const Macro& m = it->second;
  if (m.builtin) {
    Token r = t;
    r.k = T_NUMBER;
    if (t.s == "__LINE__") r.s = std::to_string(t.line);
    else if (t.s == "__COUNTER__") { static int c = 0; r.s = std::to_string(c++); }
    else if (t.s == "__FILE__") {
      r.k = T_STRING;
      std::string f = files[t.file];
      std::string e;
      for (char c : f) { if (c == '\\' || c == '"') e += '\\'; e += c; }
      r.s = "\"" + e + "\"";
    } else return false;
    out.push_back(r);
    return true;
  }
  std::set<std::string> hs;
  if (t.hide) hs = *t.hide;
  hs.insert(t.s);
  if (!m.func) {
    out = subst(m, {}, hs, t);
    return true;
  }
  // function-like: the next token must be '('
  Token p = next_raw();
  if (!(p.k == T_PUNCT && p.s == "(")) {
    if (p.k != T_EOF) pending_.insert(pending_.begin(), p);
    return false;
  }
  std::vector<std::vector<Token>> args;
  Token close;
  if (!read_args(m, args, close)) { err(t, "unterminated argument list invoking macro " + t.s); return true; }
  if (args.size() != m.params.size()) {
    err(t, "macro " + t.s + ": passed " + std::to_string(args.size()) + " arguments, takes " + std::to_string(m.params.size()));
    return true;
  }
  std::set<std::string> h2;
  if (t.hide && close.hide) {
    for (auto& x : *t.hide) if (close.hide->count(x)) h2.insert(x);
  }
  h2.insert(t.s);
  out = subst(m, args, h2, t);
  return true;
}

std::vector<Token> Preprocessor::expand_list(const std::vector<Token>& in) {
  // expand a list in isolation: temporarily swap pending_ and the source stack
  std::deque<Token> saved_pending = std::move(pending_);
  std::vector<Src> saved_stack = std::move(stack_);
  pending_.assign(in.begin(), in.end());
  stack_.clear();
  std::vector<Token> out;
  for (;;) {
    if (pending_.empty()) break;
    Token t = pending_.front();
    pending_.pop_front();
    std::vector<Token> r;
    if (expand(t, r)) {
      pending_.insert(pending_.begin(), r.begin(), r.end());
      continue;
    }
    // non-replaceable macro name (painted blue): stays blocked for good (6.10.3.4 p2)
    if (t.k == T_IDENT && macros_.count(t.s) && in_hs(t)) t.noexpand = true;
    out.push_back(t);
  }
  pending_ = std::move(saved_pending);
  stack_ = std::move(saved_stack);
  return out;
}

Token Preprocessor::next() {
  for (;;) {
    Token t = next_raw();
    std::vector<Token> r;
    if (expand(t, r)) {
      pending_.insert(pending_.begin(), r.begin(), r.end());
      continue;
    }
    if (t.k == T_IDENT && macros_.count(t.s) && in_hs(t)) t.noexpand = true;
    return t;
  }
}

bool Preprocessor::run(const std::string& path, std::vector<Token>& out) {
  Src s;
  if (!lex_file(path, s.toks)) { errors.push_back("cannot read: " + path); return false; }
  s.file = (int)files.size() - 1;
  stack_.push_back(std::move(s));
  for (;;) {
    Token t = next();
    if (t.k == T_EOF) break;
    out.push_back(std::move(t));
  }
  if (!conds_.empty()) errors.push_back(path + ": unterminated #if (missing #endif)");
  return errors.empty();
}

std::string Preprocessor::render(const std::vector<Token>& toks) {
  std::string o;
  int line = -1, file = -1;
  for (auto& t : toks) {
    if (t.file != file || t.line != line) {
      if (!o.empty()) o += '\n';
      file = t.file;
      line = t.line;
    } else if (t.space) {
      o += ' ';
    }
    o += t.s;
  }
  return o + "\n";
}

}  // namespace jagc
