// jagver: --version and --check-update for jagasm, jaglink, jagcart, jagcc, jagc.
// Version and commit come from CMake (-DJAG_VERSION=20261210-0052 -DJAG_COMMIT=467a575; "dev" without the option).
// --check-update fetches a text file only on request (default https://atari-jaguar.com/beta/downloads/version.txt,
// override with JAG_UPDATE_URL): line 1 "version X", line 2 "url ...". Output "up to date (X)", "newer version Y: URL",
// "dev build (latest Y: URL)" or "cannot reach URL"; exit 0 (current or dev), 1 (newer one exists), 2 (unreachable).
// file://PATH is read directly (for tests); http(s) uses WinHTTP on Windows (system library), otherwise curl.
#pragma once
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#ifndef JAG_VERSION
#define JAG_VERSION "dev"
#endif
#ifndef JAG_COMMIT
#define JAG_COMMIT ""
#endif

namespace jagver {

inline const char* kDefaultUrl = "https://atari-jaguar.com/beta/downloads/version.txt";

inline std::string version_line(const char* tool) {
  std::string s = std::string(tool) + " " + JAG_VERSION;
  if (*JAG_COMMIT) s += std::string(" (") + JAG_COMMIT + ")";
  return s;
}

// http(s) GET (jagver_net.cpp: WinHTTP on Windows, otherwise curl); reply 200 and its content in body
bool http_get(const std::string& url, std::string& body);

inline bool fetch(const std::string& url, std::string& body) {
  if (url.rfind("file://", 0) == 0) {
    std::string p = url.substr(7);
    if (p.size() > 2 && p[0] == '/' && p[2] == ':') p = p.substr(1);   // file:///C:/...
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream o;
    o << f.rdbuf();
    body = o.str();
    return true;
  }
  if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return false;
  return http_get(url, body);
}

// Newer version? Same format (YYYYMMDD-hhmm): compared as a string
inline bool newer(const std::string& remote, const std::string& local) {
  return remote.size() != local.size() ? remote.size() > local.size() : remote > local;
}

inline int check_update() {
  const char* e = getenv("JAG_UPDATE_URL");
  std::string url = e && *e ? e : kDefaultUrl, body;
  if (!fetch(url, body)) { printf("cannot reach %s\n", url.c_str()); return 2; }
  std::istringstream in(body);
  std::string l, ver, dl;
  while (std::getline(in, l)) {
    while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
    if (l.rfind("version ", 0) == 0) ver = l.substr(8);
    else if (l.rfind("url ", 0) == 0) dl = l.substr(4);
  }
  if (ver.empty()) { printf("cannot reach %s (no version line)\n", url.c_str()); return 2; }
  const std::string me = JAG_VERSION;
  if (me == "dev") { printf("dev build (latest %s: %s)\n", ver.c_str(), dl.c_str()); return 0; }
  if (newer(ver, me)) { printf("newer version %s: %s\n", ver.c_str(), dl.c_str()); return 1; }
  printf("up to date (%s)\n", me.c_str());
  return 0;
}

// Before the other switches are parsed: -1 = neither of the two, otherwise the exit code
inline int handle(const char* tool, int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--version")) { printf("%s\n", version_line(tool).c_str()); return 0; }
    if (!strcmp(argv[i], "--check-update")) return check_update();
  }
  return -1;
}

}  // namespace jagver
