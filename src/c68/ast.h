// jagc: types, expressions, statements, objects. Sizes and alignment as GCC m68k-elf -m68000:
// int/long/pointer 4 bytes, short 2, char 1 with sign, alignment at most 2 (BIGGEST_ALIGNMENT 16 bits),
// more only through __attribute__((aligned(n))).
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace jagc {

struct Type;
struct Node;
struct Obj;
using TypeP = Type*;

enum TK : uint8_t {
  TY_VOID, TY_BOOL, TY_CHAR, TY_SCHAR, TY_UCHAR, TY_SHORT, TY_USHORT, TY_INT, TY_UINT, TY_LONG, TY_ULONG,
  TY_LLONG, TY_ULLONG, TY_FLOAT, TY_DOUBLE, TY_LDOUBLE, TY_ENUM, TY_PTR, TY_ARRAY, TY_FUNC, TY_STRUCT, TY_UNION,
  TY_VALIST
};

struct Member {
  std::string name;
  TypeP ty = nullptr;
  int offset = 0;
  int bit_width = -1;   // bit-field: width, otherwise -1
  int bit_offset = 0;   // bit-field: bit number counted from the most significant bit of the storage unit (big endian)
  int unit_size = 0;    // bit-field: size of the storage unit in bytes
};

struct Param { std::string name; TypeP ty; };

struct Type {
  TK k = TY_INT;
  int size = 4, align = 2;
  bool is_const = false, is_volatile = false;
  TypeP base = nullptr;        // pointer, array, function (result)
  long long len = -1;          // array: element count, -1 incomplete
  // function
  std::vector<Param> params;
  bool variadic = false, oldstyle = false;
  // struct/union/enumeration
  std::string tag;
  std::vector<Member> members;
  bool complete = true;
  bool packed = false;
  TypeP origin = nullptr;      // unqualified origin type (for comparisons)
};

bool is_integer(TypeP t);
bool is_float(TypeP t);   // float, double, long double (E155: no arithmetic)
bool is_unsigned(TypeP t);
bool is_arith(TypeP t);
bool is_scalar(TypeP t);
bool is_ptr(TypeP t);      // pointer (after decay)
bool is_record(TypeP t);
TypeP unqual(TypeP t);
std::string type_str(TypeP t);

enum NK : uint8_t {
  // expressions
  N_NUM, N_STR, N_VAR, N_FUNCREF, N_ADD, N_SUB, N_MUL, N_DIV, N_MOD, N_SHL, N_SHR, N_AND, N_OR, N_XOR,
  N_EQ, N_NE, N_LT, N_LE, N_GT, N_GE, N_LOGAND, N_LOGOR, N_NOT, N_BITNOT, N_NEG, N_ASSIGN, N_COND, N_COMMA,
  N_ADDR, N_DEREF, N_MEMBER, N_CAST, N_CALL, N_PREINC, N_PREDEC, N_POSTINC, N_POSTDEC, N_OPASSIGN, N_STMTEXPR,
  N_VA_START, N_VA_ARG, N_VA_END, N_VA_COPY, N_RETADDR, N_INIT_LIST, N_COMPOUND_LIT,
  // statements
  N_BLOCK, N_EXPR, N_IF, N_WHILE, N_DO, N_FOR, N_RETURN, N_BREAK, N_CONTINUE, N_GOTO, N_LABEL, N_SWITCH,
  N_CASE, N_DEFAULT, N_DECL, N_ASM, N_NOP, N_COMPUTED_GOTO, N_LABEL_ADDR
};

struct AsmOperand { std::string constraint; Node* e; };

struct Node {
  NK k;
  TypeP ty = nullptr;
  int file = 0, line = 0;
  Node *a = nullptr, *b = nullptr, *c = nullptr, *d = nullptr;  // operands / cond, then, else, init/step
  std::vector<Node*> list;     // block, arguments, initializers
  long long val = 0;           // number, case value, OPASSIGN: operator (NK), array index
  long long val2 = 0;          // case range (GNU case a ... b)
  Obj* obj = nullptr;          // variable, function, declaration
  Member* mem = nullptr;       // N_MEMBER
  std::string name;            // label, string contents (raw, without quotes, escapes resolved)
  // __asm__
  std::string asm_text;
  std::vector<AsmOperand> asm_out, asm_in;
  std::vector<std::string> asm_clobber;
  bool asm_volatile = false;
  // switch
  std::vector<Node*> cases;
  Node* default_case = nullptr;
};

// initializer of static objects: bytes and address references
struct Reloc { int offset; Obj* target; std::string label; long long addend; };

struct Obj {
  std::string name;            // name in the source
  std::string asm_name;        // name in the assembler (static locals: name.N)
  TypeP ty = nullptr;
  bool is_local = false, is_static = false, is_extern = false, is_func = false, is_def = false;
  bool is_inline = false, noinline = false, always_inline = false, used = false, is_tentative = false;
  int align = 0;               // __attribute__((aligned)), 0 = type alignment
  int file = 0, line = 0;
  // static data
  std::vector<uint8_t> data;   // empty = BSS
  std::vector<Reloc> relocs;
  bool has_init = false;
  // local variable
  Node* init = nullptr;        // local initializer (prepared as assignments)
  int frame_off = 0;           // position in the stack frame (code generation)
  bool addr_taken = false;
  bool is_param = false;
  int param_index = -1;
  // function
  Node* body = nullptr;
  std::vector<Obj*> params;
  std::vector<Obj*> locals;
  std::string opt;             // __attribute__((optimize("Os"))) / #pragma GCC optimize (only noted)
  std::string asm_reg;         // register ... __asm__("a5"): fixed register (global or local)
};

struct Unit {
  std::vector<Obj*> globals;   // in order of first mention
  std::vector<std::pair<std::string, std::string>> strings;  // literal label, contents
  std::vector<std::unique_ptr<Type>> types;
  std::vector<std::unique_ptr<Node>> nodes;
  std::vector<std::unique_ptr<Obj>> objs;
  std::vector<std::string> toplevel_asm;  // top-level asm (gas syntax, will be translated)
};

}  // namespace jagc
