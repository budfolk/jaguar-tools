// jagcart: assemble a cartridge image. General: size, fill byte, files at cartridge addresses.
//   jagcart --size 0x200000 [--fill 0xFF] --put ADR FILE [MAX] ... -o out.j64 [-o out.rom ...]
// ADR is a cartridge address ($800000 = start) or an offset; MAX limits the file size (room in the cartridge).
// --header FILE: boot block of a burned cartridge (e.g. the Atari Universal Header UNIV.BIN, not included)
// from $800000 to $802000; $800400 = MEMCON1 four times (default $04 = 32 bit, --bus 16: $02), $800404 = start address
// (default $802000, --entry). UNIV.BIN is 656 bytes long: $400 and $404
// lie beyond the file. If a file covers them they are overwritten (a note is printed if the content differs).
// --boot [nocheck]: own signed boot block (rt/boot/jagboot.s, src/cart/jagboot_blk.h) instead of an
// Atari file. Header $800000..$802000 filled with $FF, the block at 0, $400 MEMCON1, $404 entry, $408 0, $410 start of
// the check, $414 number of longwords, $418 (sum + $03D0DEAD) mod 2^32. Default: check $802000 up to the image end (after
// all --put); nocheck: one $FFFFFFFF longword at $800420 with $03D0DEAC (always passes).
#include "common/jagver.h"
#include "jagboot_blk.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

static unsigned long num(const std::string& s) {
  if (!s.empty() && s[0] == '$') return std::stoul(s.substr(1), nullptr, 16);
  return std::stoul(s, nullptr, 0);
}

static const char* kHelp =
    "jagcart - build an Atari Jaguar cartridge image from files placed at cartridge addresses\n"
    "\n"
    "Usage: jagcart --size N [--fill B] [--boot [nocheck] | --header FILE] [--bus 16|32] [--entry ADDR]\n"
    "               --put ADDR FILE [MAX] ...\n"
    "               -o OUT [-o OUT2 ...]\n"
    "\n"
    "  --size N               image size in bytes (e.g. 0x200000 for 2 MB)\n"
    "  --fill B               byte for unused space (default 0xFF)\n"
    "  --put ADDR FILE [MAX]  copy FILE to ADDR, a cartridge address ($800000 = start) or an offset; MAX limits the\n"
    "                         file size (room up to the next part); overlapping parts are an error\n"
    "  --boot                 our own signed boot block (no Atari file needed): the image starts on a real\n"
    "                         console as a burned cartridge; the boot checks a sum over $802000 to the end\n"
    "  --boot nocheck         the same without the sum check (faster start; a bad read is not detected)\n"
    "  --header FILE          someone else's boot block at $800000 (up to $802000, larger is an error);\n"
    "                         sets MEMCON1 at $800400 and the start address at $800404 (written without --header\n"
    "                         too, unless a --put file covers them)\n"
    "  --bus 16|32            cartridge bus width for MEMCON1: 32 = $04040404 (default), 16 = $02020202\n"
    "  --entry ADDR           start address written to $800404 (default $802000)\n"
    "  -o FILE                output; repeat for several names with the same bytes (.j64, .rom, .bin)\n"
    "  -h, --help, -?         this help\n"
    "  --version              print the version: tool, version, commit\n"
    "  --check-update         ask the jagcc website for a newer version (only when asked; exit 0 up to date,\n"
    "                         1 newer version, 2 not reachable; JAG_UPDATE_URL overrides the address)\n"
    "Numbers: decimal, 0x... or $....\n"
    "\n"
    "The boot block: a real Jaguar only starts a burned cartridge whose first 8 KB carry a boot block signed with\n"
    "Atari's key. --boot writes jagcc's own block (our code, rt/boot/jagboot.s, signed with the Atari key published\n"
    "in 2003); no Atari file is needed. --header takes another block instead (e.g. UNIV.BIN from the developer kit).\n"
    "Without either, jagcart still writes MEMCON1 and the start address, so the image starts in emulators (jagemu,\n"
    "jagrun, BigPEmu) and on the Skunkboard through jcp; GameDrive and burned cartridges need --boot.\n"
    "\n"
    "Example: jagcart --size 0x200000 --put 0x802000 game.abs -o game.j64\n"
    "         jagcart --size 0x200000 --boot --put 0x802000 game.abs -o game_burn.rom\n";

int main(int argc, char** argv) {
  if (int v = jagver::handle("jagcart", argc, argv); v >= 0) return v;
  for (int i = 1; i < argc; ++i)
    if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help") || !strcmp(argv[i], "-?")) { fputs(kHelp, stdout); return 0; }
  unsigned long size = 0, fill = 0xFF, bus = 32, entry = 0x802000;
  std::string header;
  int boot = 0;   // 1 = --boot (with checksum), 2 = --boot nocheck
  bool bus_set = false, entry_set = false;
  struct Put { unsigned long adr; std::string file; unsigned long max; };
  std::vector<Put> puts;
  std::vector<std::string> outs;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--size" && i + 1 < argc) size = num(argv[++i]);
    else if (a == "--fill" && i + 1 < argc) fill = num(argv[++i]);
    else if (a == "--header" && i + 1 < argc) header = argv[++i];
    else if (a == "--boot") {
      boot = 1;
      if (i + 1 < argc && !strcmp(argv[i + 1], "nocheck")) { boot = 2; ++i; }
    }
    else if (a == "--bus" && i + 1 < argc) { bus = num(argv[++i]); bus_set = true; }
    else if (a == "--entry" && i + 1 < argc) { entry = num(argv[++i]); entry_set = true; }
    else if (a == "--put" && i + 2 < argc) {
      Put p{num(argv[i + 1]), argv[i + 2], 0};
      i += 2;
      if (i + 1 < argc && argv[i + 1][0] != '-') p.max = num(argv[++i]);
      puts.push_back(p);
    } else if (a == "-o" && i + 1 < argc) outs.push_back(argv[++i]);
    else { fprintf(stderr, "jagcart: unknown argument: %s\n", a.c_str()); return 2; }
  }
  if (!size || outs.empty()) { fprintf(stderr, "usage: jagcart --size N --put ADDR FILE [MAX] ... -o out (--help)\n"); return 2; }
  if (bus != 16 && bus != 32) { fprintf(stderr, "jagcart: --bus must be 16 or 32\n"); return 2; }
  if (boot && !header.empty()) { fprintf(stderr, "jagcart: --boot and --header exclude each other\n"); return 2; }
  if ((boot || !header.empty()) && size < 0x2000) { fprintf(stderr, "jagcart: --size too small for a boot block\n"); return 2; }
  std::vector<unsigned char> rom(size, (unsigned char)fill);
  std::vector<std::pair<unsigned long, unsigned long>> used;
  if (boot) {
    std::fill(rom.begin(), rom.begin() + 0x2000, (unsigned char)0xFF);
    std::copy(kJagBoot, kJagBoot + sizeof kJagBoot, rom.begin());
    const unsigned char mc = bus == 32 ? 0x04 : 0x02;
    const unsigned char w[12] = {mc, mc, mc, mc, (unsigned char)(entry >> 24), (unsigned char)(entry >> 16),
                                 (unsigned char)(entry >> 8), (unsigned char)entry, 0, 0, 0, 0};
    std::copy(w, w + 12, rom.begin() + 0x400);
    used.push_back({0, 0x2000});
  } else if (!header.empty()) {
    std::ifstream f(header, std::ios::binary);
    if (!f) { fprintf(stderr, "jagcart: file not found: %s\n", header.c_str()); return 1; }
    std::vector<unsigned char> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() > 0x2000) {
      fprintf(stderr, "jagcart: header %s (%zu bytes) is larger than $2000 ($800000 to $802000)\n", header.c_str(), d.size());
      return 1;
    }
    std::copy(d.begin(), d.end(), rom.begin());
    const unsigned char mc = bus == 32 ? 0x04 : 0x02;
    const unsigned char want[8] = {mc, mc, mc, mc, (unsigned char)(entry >> 24), (unsigned char)(entry >> 16),
                                   (unsigned char)(entry >> 8), (unsigned char)entry};
    if (d.size() > 0x400) {
      bool same = true;
      for (size_t k = 0; k < 8 && 0x400 + k < d.size(); ++k) same &= d[0x400 + k] == want[k];
      if (!same) fprintf(stderr, "jagcart: note: header covers $800400..$800407, overwritten with MEMCON1 and start address\n");
    }
    std::copy(want, want + 8, rom.begin() + 0x400);
    used.push_back({0, 0x2000});
  } else {
    // Without a header still set MEMCON1 ($800400) and the entry ($800404) when no part lies there: emulators
    // (jagrun, jagemu, BigPEmu) and jcp read the entry from $800404. A GameDrive needs the boot block (red
    // screen without --boot).
    bool cov = false;
    for (auto& p : puts) {
      unsigned long off = p.adr >= 0x800000 ? p.adr - 0x800000 : p.adr;
      std::ifstream f(p.file, std::ios::binary | std::ios::ate);
      unsigned long n = f ? (unsigned long)f.tellg() : 0;
      cov |= off < 0x408 && 0x400 < off + n;
    }
    if (!cov && size >= 0x408) {
      const unsigned char mc = bus == 32 ? 0x04 : 0x02;
      const unsigned char want[8] = {mc, mc, mc, mc, (unsigned char)(entry >> 24), (unsigned char)(entry >> 16),
                                     (unsigned char)(entry >> 8), (unsigned char)entry};
      std::copy(want, want + 8, rom.begin() + 0x400);
      used.push_back({0x400, 0x408});
      fprintf(stderr, "jagcart: note: no --boot/--header: MEMCON1 and start address $%06lX written at $800400; the "
                      "image starts in emulators and on Skunkboard (jcp); GameDrive and burned cartridges need --boot\n", entry);
    } else if (bus_set || entry_set) {
      fprintf(stderr, "jagcart: --bus/--entry: $800400..$800407 is covered by a --put file\n");
      return 1;
    }
  }
  for (auto& p : puts) {
    unsigned long off = p.adr >= 0x800000 ? p.adr - 0x800000 : p.adr;
    std::ifstream f(p.file, std::ios::binary);
    if (!f) { fprintf(stderr, "jagcart: file not found: %s\n", p.file.c_str()); return 1; }
    std::vector<unsigned char> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (p.max && d.size() > p.max) { fprintf(stderr, "jagcart: %s (%zu bytes) exceeds available space of %lu bytes\n", p.file.c_str(), d.size(), p.max); return 1; }
    if (off + d.size() > size) { fprintf(stderr, "jagcart: %s extends past the end of the cartridge\n", p.file.c_str()); return 1; }
    for (auto& u : used)
      if (off < u.second && u.first < off + d.size()) { fprintf(stderr, "jagcart: %s overlaps at $%lX%s\n", p.file.c_str(), 0x800000 + off,
                                                       !header.empty() && u.first == 0 ? " (header area)" : ""); return 1; }
    used.push_back({off, off + (unsigned long)d.size()});
    std::copy(d.begin(), d.end(), rom.begin() + off);
  }
  if (boot) {   // The checked range is determined only after all --put
    auto put32 = [&](size_t o, uint32_t v) {
      for (int k = 0; k < 4; ++k) rom[o + k] = (unsigned char)(v >> (24 - 8 * k));
    };
    uint32_t a0 = 0x800420, n = 1, sum = 0x03D0DEAC;
    if (boot == 1) {
      a0 = 0x802000;
      n = (uint32_t)((size - 0x2000) / 4);
      sum = 0x03D0DEAD;
      for (size_t o = 0x2000; o + 4 <= 0x2000 + 4 * (size_t)n; o += 4)
        sum += (uint32_t)rom[o] << 24 | (uint32_t)rom[o + 1] << 16 | (uint32_t)rom[o + 2] << 8 | rom[o + 3];
    }
    put32(0x410, a0);
    put32(0x414, n);
    put32(0x418, sum);
  }
  for (auto& o : outs) {
    std::ofstream f(o, std::ios::binary);
    f.write((const char*)rom.data(), (std::streamsize)rom.size());
    if (!f) { fprintf(stderr, "jagcart: cannot write %s\n", o.c_str()); return 1; }
  }
  return 0;
}
