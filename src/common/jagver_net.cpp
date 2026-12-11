// jagver_net.cpp: network fetch for --check-update, kept apart from jagver.h so that windows.h does not leak into the
// tools (macros far/near/min/max).
#include <cstdio>
#include <string>
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#endif

namespace jagver {

#ifdef _WIN32
bool http_get(const std::string& url, std::string& body) {
  std::wstring w(url.begin(), url.end());
  URL_COMPONENTS uc{};
  uc.dwStructSize = sizeof uc;
  wchar_t host[256], path[2048];
  uc.lpszHostName = host;
  uc.dwHostNameLength = 256;
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = 2048;
  if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc)) return false;
  bool ok = false;
  HINTERNET s = WinHttpOpen(L"jagcc-update-check", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                            WINHTTP_NO_PROXY_BYPASS, 0);
  if (!s) return false;
  WinHttpSetTimeouts(s, 10000, 10000, 10000, 10000);
  HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
  HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                  : nullptr;
  if (r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(r, nullptr)) {
    DWORD st = 0, sl = sizeof st;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sl,
                        WINHTTP_NO_HEADER_INDEX);
    if (st == 200) {
      ok = true;
      for (;;) {
        char buf[4096];
        DWORD n = 0;
        if (!WinHttpReadData(r, buf, sizeof buf, &n)) { ok = false; break; }
        if (!n) break;
        body.append(buf, n);
        if (body.size() > 65536) break;
      }
    }
  }
  if (r) WinHttpCloseHandle(r);
  if (c) WinHttpCloseHandle(c);
  WinHttpCloseHandle(s);
  return ok;
}
#else
bool http_get(const std::string& url, std::string& body) {
  for (char ch : url)
    if (ch == '\'' || ch == '\\') return false;
  FILE* p = popen(("curl -fsSL --max-time 10 '" + url + "' 2>/dev/null").c_str(), "r");
  if (!p) return false;
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, p)) > 0) body.append(buf, n);
  return pclose(p) == 0;
}
#endif

}  // namespace jagver
