// Front end of the jc language: lexer, syntax tree, parser (docs/language.md).
#pragma once
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <map>
#include <set>
#include <utility>
#include <vector>
#include "mir.h"

namespace jc {

struct CompileError : std::runtime_error {
    int line;
    std::string at;  // "file:line" if the place is not in the main file (import)
    CompileError(int l, const std::string& m) : std::runtime_error(m), line(l) {}
    CompileError(const std::string& where, const std::string& m) : std::runtime_error(m), line(0), at(where) {}
};
// image of a core too large: by this many bytes
struct TooBig : CompileError {
    bool dsp;
    uint32_t over;
    TooBig(bool d, uint32_t o, const std::string& m) : CompileError(0, m), dsp(d), over(o) {}
};

enum class Space : uint8_t { Local, Dram, Io };
const char* space_name(Space s);

struct Type {
    enum K : uint8_t { Void, U32, I32, Bool, Ptr } k = Void;
    Space space = Space::Local;  // Ptr only
    K elem = U32;                // Ptr only: U32 or I32
    std::string rec;             // Ptr only: name of the structure, empty = longwords
    bool is_int() const { return k == U32 || k == I32; }
    bool is_signed() const { return k == I32; }
    std::string str() const;
};

struct Expr {
    enum K : uint8_t { Num, Var, Unary, Binary, Call, Index, Deref, AddrOf } k = Num;
    int line = 0;
    int64_t num = 0;
    std::string name, op;
    // as = type of the structure field (index from NAME.field), rec = the index means a whole structure (only before .field)
    Type::K as = Type::Void;
    std::string rec;
    // root of a read access to a packed field: width, position and the longword (index) below it
    int bf_bits = 0, bf_shift = 0;
    Expr* bf_word = nullptr;
    // &NAME[i] on a structure element: the structure the address points to (let p = &t[i] carries it)
    std::string ptr_rec;
    // index b already counts longwords (field of a structure that is itself a structure or an array); arr_n > 0:
    // array field that still needs [k] (elements arr_rec or longwords of type arr_as)
    bool words = false;
    int arr_n = 0;
    std::string arr_rec;
    Type::K arr_as = Type::Void;
    // whole local structure variable (name = path like v or v.pos), only as source or destination of whole copies
    std::string lrec;
    std::unique_ptr<Expr> a, b;
    std::vector<std::unique_ptr<Expr>> args;
};
using ExprP = std::unique_ptr<Expr>;

struct Stmt {
    enum K : uint8_t { Var, Assign, If, While, For, Return, ExprS, Break, Continue } k = ExprS;
    int line = 0;
    std::string name, op;
    Type ty;
    bool has_type = false;
    ExprP e, lhs, from, to;
    uint32_t bf_mask = 0;  // assignment to packed fields, written bits of the longword
    std::vector<std::unique_ptr<Stmt>> body, els;
};
using StmtP = std::unique_ptr<Stmt>;

struct Param {
    std::string name;
    Type ty;
};

struct Func {
    Cpu cpu = Cpu::Gpu;
    std::string name;
    std::vector<Param> params;
    Type ret;
    std::vector<Type> rets;   // further results (return (a, b), structure as result), embedded only
    std::vector<StmtP> body;
    int line = 0, end_line = 0;
    // Interrupt handler: number of the source (vector), -1 = normal function; period: cycles between
    // two timer interrupts or sample rate in Hz for i2s (0 = no setting)
    int irq = -1;
    uint32_t period = 0;
    bool overlay = false;  // `overlay fn`: code in DRAM, loaded before the call (Tom: by the blitter, Jerry himself)
    bool call = false;  // `gpu call fn`: really called instead of embedded
};

// interrupt sources per processor (vector = number, TRM)
int irq_number(Cpu cpu, const std::string& name);

struct Data {
    std::string name;
    Type elem;  // U32 or I32
    Space space = Space::Local;
    std::string rec;  // structure of the elements, count then counts longwords
    int count = 0;
    std::vector<int64_t> init;
    int line = 0;
    bool scalar = false;  // `data n: local u32 [= v];` one value, written without [0] in the source
    int n_el = 0;         // number of elements for ew < 4
    bool ext = false;     // `data x: extern dram u16;` symbol comes from outside (assembler program), no space, no values
    int ew = 4;           // element width in bytes (u16/i16 2, u8/i8 1, DRAM only); count counts longwords
};

// Screen (display output): screen NAME: B x H rgb16|cry16 [double];
// Creates NAME (frame buffer in DRAM, 16 bit per pixel, two in a row for double) and NAME_ctl (dram u32[4]:
// [0] buffer to display, [1] number of frame changes (VBL), [2] buffer in the running list, [3] free).
// Structure: longword fields only (u32, i32); fields lie in source order, offset in longwords
// Packed fields: u8/i8/u16/i16 and uN/iN (N = 1..31 bits) share longwords, the first field lies in
// the high bits (like a 68000 structure: u8, u8, u16 are bytes 0, 1 and 2..3). No field crosses a
// longword boundary. Reading and writing use shifts and a mask on the longword (byte instructions to local
// RAM write the whole longword, in DRAM they cost as much as a longword).
struct Field {
    std::string first;   // name
    Type::K second;      // U32 or I32 (signed)
    int word = 0;        // longword in the structure
    int shift = 0;       // bits below the field
    int bits = 32;
    std::string sub;     // field is itself a structure (whole longwords)
    int count = 0;       // array field with count elements (u32/i32 or structure sub), 0 = single
    int words = 1;       // occupied longwords for sub/count
};
struct Rec {
    std::string name;
    std::vector<Field> fields;
    int line = 0;
    int words = 0;
    bool nested = false;   // has structure or array fields
    int size() const { return words; }   // longwords
    bool packed() const {
        for (const Field& f : fields)
            if (f.bits != 32) return true;
        return false;
    }
};

struct Screen {
    std::string name;
    int w = 0, h = 0;
    bool rgb = true;
    bool dbl = false;
    int sprites = 0;   // number of OP sprites above the frame buffer (NAME_spr, sprite(), sprite_off())
    bool scaled = false;  // `sprites N scaled`: 32-byte slots (scaled bitmap: 3 phrases, 32-byte alignment)
    bool sorted = false;  // `sprites N sorted`: the VBL puts the sprites into the list in the order of NAME_ord
    int layers = 0;       // background layers (layer, tilemap), four slots each before the sprites
    int line = 0;
    uint32_t slot() const { return scaled ? 32u : 16u; }
    int slots() const { return sprites + 4 * layers; }   // slots in NAME_spr: layer pieces, then sprites
    uint32_t list_bytes() const { return slot() * uint32_t(slots() + 2); }   // per list: image, slots, STOP
    uint32_t buf_longs() const { return uint32_t(w) * uint32_t(h) / 2; }
};

// Background layer through the OP. `layer NAME: W x H [depth D] [trans];` an image W x H that wraps in x and y (up
// to four objects); `tilemap NAME: tiles TW x TH [depth D] [trans];` a ring buffer of tiles that are redrawn from a
// map while scrolling. Drawn in the order of declaration above the frame buffer.
struct Layer {
    std::string name;
    bool tiles = false;
    int w = 0, h = 0;      // image (layer) or tile (tilemap) in pixels
    int bits = 16;
    bool trans = false;
    int index = 0;         // number of the layer, slots 4 * index .. 4 * index + 3
    int bw = 0, bh = 0;    // tilemap: ring buffer in pixels
    int line = 0;
    int dc() const { return bits == 16 ? 4 : bits == 8 ? 3 : bits == 4 ? 2 : bits == 2 ? 1 : 0; }
    int ppp() const { return 64 / bits; }   // pixels per phrase
};

// `camera NAME: focal F [near N] [faces M] [vertices V] [objects K] [textures W] [ahead];` 3D basics (lib/jc/camera.jc)
struct Camera {
    std::string name;
    int focal = 0, near = 16, faces = 512, verts = 1024, objects = 64, tex = 0;   // tex: texture width, 0 = none
    bool ahead = false;   // Jerry computes the next picture while Tom draws
    int line = 0;
};

// `sound NAME: RATE voices N [block B];` mixer on Jerry (I2S interrupt, double buffer in Jerry's RAM)
struct Sound {
    std::string name;
    int rate = 0, voices = 0, block = 64, line = 0;
    int music = 0;   // `music M`: voices 0..M-1 belong to the music player on Jerry
    int log_block() const { int l = 0; while ((1 << l) < block) ++l; return l; }
};

struct Test {
    std::string func;
    std::vector<ExprP> args;
    bool has_expect = false;
    int64_t expect = 0;
    int line = 0;
    std::string text;
    int passes = 256;   // `test f() passes N;` (the measurement default is 256 passes; long calls would not fit into a field otherwise)
};

// buttons of pad(n) (PAD_UP ...), also for the C header
const std::vector<std::pair<std::string, int64_t>>& pad_constants();

struct Unit {
    // `frame [N] { }` in main: line numbers of the two helper statements (read the counter, wait for the
    // field; appended behind the source text), fields per iteration. 0 = no frame
    int frame_begin_line = 0, frame_wait_line = 0, frame_fields = 0;
    bool frame_meter = false;  // measurement version: Tom stamps HC/VC per iteration, sum in NAME_ctl[6], count in [7]
    std::vector<Func> lib;   // functions of the compiler in jc (sprite ...), embedded only, never an image of their own
    bool uses_eeprom = false;  // lib/jc/eeprom.jc is in: the 68000 reads and writes the EEPROM
    bool uses_pad = false;   // pad(n) occurs, the VBL reads the joypads
    std::string file;
    std::vector<std::string> lines;  // source text per line (for comments, report, annotate)
    std::vector<Func> funcs;
    std::vector<Data> data;
    std::vector<Test> tests;
    std::vector<Screen> screens;
    std::vector<Layer> layers;
    std::vector<Camera> cameras;
    std::vector<Sound> sounds;
    bool dsp_forever = false;  // dsp_main from the compiler (mixes, jobs, no end), the start does not wait for Jerry
    std::vector<std::string> jobs;  // functions that Tom has Jerry compute with start/finish
    std::vector<std::string> job_auto, job_all;  // of these, those without a processor (the compiler chooses); all with start
    std::vector<Rec> recs;
    // accesses to fields of named structure data, per field (source order of the structure) in loops and outside
    struct FieldUse {
        int loop = 0, flat = 0;
    };
    std::map<std::string, std::vector<FieldUse>> field_use;
    // import: origin per line of the assembled text; empty without import
    std::vector<std::string> files;              // files[0] is the main file
    std::vector<std::pair<int, int>> origin;     // per line (from 0): file number, line in the file
    // "file.jc:line" for a line of the assembled text (without import: only the line)
    std::string where(int line) const;
};

// hot fields. hot[DATA] = field names: these fields of the structure table DATA (dram) are placed as a table of their own
// DATA__hot in local RAM, the rest stay as a smaller table in DRAM. DATA may then be used only through
// DATA[i].field and DATA.field, not as a pointer.
using HotMap = std::map<std::string, std::vector<std::string>>;
Unit parse(const std::string& file, const std::string& text, const HotMap& hot = {});

// Source text with the `import "file.jc";` lines resolved. Each file occurs once, at the place of the first
// import; paths are relative to the including file. read returns false if the file is missing.
struct Source {
    std::string text;
    std::vector<std::string> files;
    std::vector<std::pair<int, int>> origin;
};
using ReadFn = bool (*)(const std::string& path, std::string& out);
Source load_source(const std::string& file, const std::string& text, ReadFn read);
// parse of the assembled text; tests from included files are dropped (they belong to the file's own run)
Unit parse(const std::string& file, const Source& src, const HotMap& hot = {});

}  // namespace jc
