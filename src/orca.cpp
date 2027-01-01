#include "orca.h"
#include <shellapi.h>
#include <cwchar>
#include <cstdlib>
#include <ctime>
#include <cstdio>

namespace orca {

// ---------- strings ----------

std::wstring utf8ToWide(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  if (n <= 0) return std::wstring();
  std::wstring out((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n);
  return out;
}

std::string wideToUtf8(const std::wstring& s) {
  if (s.empty()) return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string out((size_t)n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
  return out;
}

static bool isSpace(wchar_t c) {
  return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == L'\f' || c == L'\v' || c == 0x3000;
}

std::wstring trim(const std::wstring& s) {
  size_t a = 0, b = s.size();
  while (a < b && isSpace(s[a])) a++;
  while (b > a && isSpace(s[b - 1])) b--;
  return s.substr(a, b - a);
}

std::wstring toLower(const std::wstring& s) {
  std::wstring out = s;
  if (!out.empty()) CharLowerBuffW(out.data(), (DWORD)out.size());
  return out;
}

std::wstring firstLine(const std::wstring& s, size_t maxLen) {
  std::wstring t = trim(s);
  size_t nl = t.find_first_of(L"\r\n");
  if (nl != std::wstring::npos) t.resize(nl);
  // collapse tabs / repeated spaces
  std::wstring out;
  out.reserve(t.size());
  bool prevSpace = false;
  for (wchar_t c : t) {
    bool sp = (c == L'\t' || c == L' ');
    if (sp) {
      if (!prevSpace) out.push_back(L' ');
      prevSpace = true;
    } else {
      out.push_back(c);
      prevSpace = false;
    }
  }
  t = trim(out);
  if (t.size() > maxLen) {
    t.resize(maxLen);
    t += L"\x2026";
  }
  return t;
}

bool containsCI(const std::wstring& hay, const std::wstring& lowerNeedle) {
  if (lowerNeedle.empty()) return true;
  return toLower(hay).find(lowerNeedle) != std::wstring::npos;
}

long long nowEpochMs() {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER ui;
  ui.LowPart = ft.dwLowDateTime;
  ui.HighPart = ft.dwHighDateTime;
  return (long long)((ui.QuadPart - 116444736000000000ULL) / 10000ULL);
}

std::wstring formatAgo(long long ms) {
  if (ms <= 0) return std::wstring();
  long long now = nowEpochMs();
  long long d = now - ms;
  if (d < 0) d = 0;
  long long sec = d / 1000;
  if (sec < 60) return L10(L"\u521a\u521a", L"just now"); // 刚刚
  if (sec < 3600) {
    return g_lang == 1 ? (std::to_wstring(sec / 60) + L"m ago")
                       : (std::to_wstring(sec / 60) + L"\u5206\u949f\u524d"); // N分钟前
  }
  if (sec < 86400) {
    return g_lang == 1 ? (std::to_wstring(sec / 3600) + L"h ago")
                       : (std::to_wstring(sec / 3600) + L"\u5c0f\u65f6\u524d"); // N小时前
  }
  return g_lang == 1 ? (std::to_wstring(sec / 86400) + L"d ago")
                     : (std::to_wstring(sec / 86400) + L"\u5929\u524d"); // N天前
}

std::wstring clockString(long long ms) {
  if (ms <= 0) return std::wstring();
  time_t t = (time_t)(ms / 1000);
  struct tm lt;
  if (localtime_s(&lt, &t) != 0) return std::wstring();
  wchar_t buf[16];
  swprintf(buf, 16, L"%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
  return buf;
}

// ---------- logging ----------

static SRWLOCK g_logLock = SRWLOCK_INIT;

std::wstring logDir() {
  wchar_t buf[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
  std::wstring dir = (n > 0 && n < MAX_PATH) ? std::wstring(buf) : std::wstring(L".");
  dir += L"\\OrcaFocusPanel";
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

void logLine(const std::wstring& msg) {
  static std::wstring path = logDir() + L"\\panel.log";
  SYSTEMTIME st;
  GetLocalTime(&st);
  wchar_t head[40];
  swprintf(head, 40, L"[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
  std::wstring line = std::wstring(head) + msg + L"\r\n";
  std::string bytes = wideToUtf8(line);
  AcquireSRWLockExclusive(&g_logLock);
  HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    WriteFile(h, bytes.data(), (DWORD)bytes.size(), &written, nullptr);
    CloseHandle(h);
  }
  ReleaseSRWLockExclusive(&g_logLock);
}

// ---------- JSON ----------

const JValue* JValue::get(const wchar_t* key) const {
  if (type != Object) return nullptr;
  for (const auto& kv : obj) {
    if (kv.first == key) return &kv.second;
  }
  return nullptr;
}

const std::wstring& JValue::getStr(const wchar_t* key) const {
  static const std::wstring empty;
  const JValue* v = get(key);
  if (v && v->type == String) return v->str;
  return empty;
}

bool JValue::getBool(const wchar_t* key, bool def) const {
  const JValue* v = get(key);
  if (v && v->type == Bool) return v->b;
  return def;
}

double JValue::getNum(const wchar_t* key, double def) const {
  const JValue* v = get(key);
  if (v && v->type == Number) return v->num;
  return def;
}

namespace {
struct JParser {
  const std::wstring& s;
  size_t i = 0;
  int depth = 0;
  explicit JParser(const std::wstring& text) : s(text) {}

  void ws() {
    while (i < s.size()) {
      wchar_t c = s[i];
      if (c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == 0xFEFF) i++;
      else break;
    }
  }
  bool lit(const wchar_t* t) {
    size_t n = wcslen(t);
    if (s.compare(i, n, t) != 0) return false;
    i += n;
    return true;
  }
  static int hexVal(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return c - L'a' + 10;
    if (c >= L'A' && c <= L'F') return c - L'A' + 10;
    return -1;
  }
  bool parseHex4(unsigned& out) {
    if (i + 4 > s.size()) return false;
    unsigned v = 0;
    for (int k = 0; k < 4; k++) {
      int h = hexVal(s[i + k]);
      if (h < 0) return false;
      v = (v << 4) | (unsigned)h;
    }
    i += 4;
    out = v;
    return true;
  }
  bool str(std::wstring& out) {
    if (i >= s.size() || s[i] != L'"') return false;
    i++;
    out.clear();
    while (i < s.size()) {
      wchar_t c = s[i++];
      if (c == L'"') return true;
      if (c == L'\\') {
        if (i >= s.size()) return false;
        wchar_t e = s[i++];
        switch (e) {
          case L'"': out.push_back(L'"'); break;
          case L'\\': out.push_back(L'\\'); break;
          case L'/': out.push_back(L'/'); break;
          case L'b': out.push_back(L'\b'); break;
          case L'f': out.push_back(L'\f'); break;
          case L'n': out.push_back(L'\n'); break;
          case L'r': out.push_back(L'\r'); break;
          case L't': out.push_back(L'\t'); break;
          case L'u': {
            unsigned cp = 0;
            if (!parseHex4(cp)) return false;
            if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == L'\\' && s[i + 1] == L'u') {
              size_t save = i;
              i += 2;
              unsigned lo = 0;
              if (parseHex4(lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              } else {
                i = save;
              }
            }
            if (cp >= 0x10000) {
              cp -= 0x10000;
              out.push_back((wchar_t)(0xD800 + (cp >> 10)));
              out.push_back((wchar_t)(0xDC00 + (cp & 0x3FF)));
            } else {
              out.push_back((wchar_t)cp);
            }
            break;
          }
          default: return false;
        }
      } else {
        out.push_back(c);
      }
    }
    return false;
  }
  bool value(JValue& v) {
    if (++depth > 200) return false;
    bool r = valueInner(v);
    depth--;
    return r;
  }
  bool valueInner(JValue& v) {
    ws();
    if (i >= s.size()) return false;
    wchar_t c = s[i];
    if (c == L'{') {
      i++;
      v.type = JValue::Object;
      v.obj.clear();
      ws();
      if (i < s.size() && s[i] == L'}') { i++; return true; }
      for (;;) {
        ws();
        std::wstring key;
        if (!str(key)) return false;
        ws();
        if (i >= s.size() || s[i] != L':') return false;
        i++;
        JValue child;
        if (!value(child)) return false;
        v.obj.emplace_back(std::move(key), std::move(child));
        ws();
        if (i >= s.size()) return false;
        if (s[i] == L',') { i++; continue; }
        if (s[i] == L'}') { i++; return true; }
        return false;
      }
    }
    if (c == L'[') {
      i++;
      v.type = JValue::Array;
      v.arr.clear();
      ws();
      if (i < s.size() && s[i] == L']') { i++; return true; }
      for (;;) {
        JValue child;
        if (!value(child)) return false;
        v.arr.push_back(std::move(child));
        ws();
        if (i >= s.size()) return false;
        if (s[i] == L',') { i++; continue; }
        if (s[i] == L']') { i++; return true; }
        return false;
      }
    }
    if (c == L'"') {
      v.type = JValue::String;
      return str(v.str);
    }
    if (c == L't') { if (!lit(L"true")) return false; v.type = JValue::Bool; v.b = true; return true; }
    if (c == L'f') { if (!lit(L"false")) return false; v.type = JValue::Bool; v.b = false; return true; }
    if (c == L'n') { if (!lit(L"null")) return false; v.type = JValue::Null; return true; }
    size_t start = i;
    if (s[i] == L'-') i++;
    bool digits = false;
    while (i < s.size() && s[i] >= L'0' && s[i] <= L'9') { i++; digits = true; }
    if (i < s.size() && s[i] == L'.') {
      i++;
      while (i < s.size() && s[i] >= L'0' && s[i] <= L'9') { i++; digits = true; }
    }
    if (!digits) return false;
    if (i < s.size() && (s[i] == L'e' || s[i] == L'E')) {
      i++;
      if (i < s.size() && (s[i] == L'+' || s[i] == L'-')) i++;
      while (i < s.size() && s[i] >= L'0' && s[i] <= L'9') i++;
    }
    v.type = JValue::Number;
    v.num = wcstod(s.substr(start, i - start).c_str(), nullptr);
    return true;
  }
};
} // namespace

bool parseJson(const std::wstring& text, JValue& out) {
  JParser p(text);
  JValue v;
  if (!p.value(v)) return false;
  out = std::move(v);
  return true;
}

bool parseCliEnvelope(const std::wstring& out, JValue& result, std::wstring& err) {
  JValue root;
  if (!parseJson(out, root) || root.type != JValue::Object) {
    err = L10(L"\u65e0\u6cd5\u89e3\u6790 orca \u8f93\u51fa", L"Failed to parse orca output"); // 无法解析 orca 输出
    return false;
  }
  const JValue* okv = root.get(L"ok");
  if (okv && okv->type == JValue::Bool && !okv->b) {
    err = L10(L"orca \u8fd4\u56de\u9519\u8bef", L"orca returned an error"); // orca 返回错误
    const JValue* e = root.get(L"error");
    if (e) {
      const JValue* m = e->get(L"message");
      if (m && m->type == JValue::String && !m->str.empty()) err = m->str;
    }
    return false;
  }
  const JValue* r = root.get(L"result");
  if (r) {
    result = *r;
    return true;
  }
  result = std::move(root);
  return true;
}

// ---------- orca CLI ----------

static std::wstring orcaExePath() {
  wchar_t buf[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    std::wstring p = std::wstring(buf) + L"\\Programs\\orca\\resources\\bin\\orca.exe";
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
  }
  return L"orca.exe";
}

static std::wstring quoteArg(const std::wstring& a) {
  if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
  std::wstring r;
  r.push_back(L'"');
  size_t bs = 0;
  for (wchar_t c : a) {
    if (c == L'\\') {
      bs++;
    } else if (c == L'"') {
      r.append(bs * 2 + 1, L'\\');
      r.push_back(L'"');
      bs = 0;
    } else {
      r.append(bs, L'\\');
      bs = 0;
      r.push_back(c);
    }
  }
  r.append(bs * 2, L'\\');
  r.push_back(L'"');
  return r;
}

static const std::vector<wchar_t>& cleanEnv() {
  static std::vector<wchar_t> block = [] {
    std::vector<wchar_t> out;
    LPWCH env = GetEnvironmentStringsW();
    if (env) {
      for (LPWCH p = env; *p;) {
        std::wstring entry(p);
        p += entry.size() + 1;
        if (entry.size() >= 5 && _wcsnicmp(entry.c_str(), L"ORCA_", 5) == 0) continue;
        out.insert(out.end(), entry.begin(), entry.end());
        out.push_back(L'\0');
      }
      FreeEnvironmentStringsW(env);
    }
    out.push_back(L'\0');
    return out;
  }();
  return block;
}

static HANDLE nulInput() {
  static HANDLE h = [] {
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    return CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
  }();
  return h;
}

CliResult runOrca(const std::vector<std::wstring>& args, DWORD timeoutMs) {
  CliResult res;
  std::wstring exe = orcaExePath();
  std::wstring cmd = quoteArg(exe);
  for (const auto& a : args) {
    cmd += L" ";
    cmd += quoteArg(a);
  }

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE outR = nullptr, outW = nullptr;
  if (!CreatePipe(&outR, &outW, &sa, 64 * 1024)) {
    res.err = L"CreatePipe \u5931\u8d25";
    return res;
  }
  SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = nulInput();
  si.hStdOutput = outW;
  si.hStdError = outW;

  PROCESS_INFORMATION pi{};
  std::wstring cm = cmd;
  BOOL ok = CreateProcessW(nullptr, cm.data(), nullptr, nullptr, TRUE,
                           CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                           (LPVOID)cleanEnv().data(), nullptr, &si, &pi);
  CloseHandle(outW);
  if (!ok) {
    CloseHandle(outR);
    res.err = L"\u65e0\u6cd5\u542f\u52a8 orca (" + std::to_wstring(GetLastError()) + L")";
    return res;
  }
  CloseHandle(pi.hThread);

  std::string data;
  ULONGLONG start = GetTickCount64();
  char buf[8192];
  for (;;) {
    DWORD avail = 0;
    if (PeekNamedPipe(outR, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
      DWORD got = 0;
      if (!ReadFile(outR, buf, sizeof(buf), &got, nullptr) || got == 0) break;
      data.append(buf, got);
      continue;
    }
    if (WaitForSingleObject(pi.hProcess, 4) == WAIT_OBJECT_0) {
      while (PeekNamedPipe(outR, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
        DWORD got = 0;
        if (!ReadFile(outR, buf, sizeof(buf), &got, nullptr) || got == 0) break;
        data.append(buf, got);
      }
      break;
    }
    if (GetTickCount64() - start > timeoutMs) {
      res.timedOut = true;
      TerminateProcess(pi.hProcess, 1);
      break;
    }
  }
  if (!res.timedOut) WaitForSingleObject(pi.hProcess, 2000);
  GetExitCodeProcess(pi.hProcess, &res.exitCode);
  CloseHandle(pi.hProcess);
  CloseHandle(outR);
  res.out = utf8ToWide(data);
  res.ok = true;
  return res;
}

// ---------- deep link ----------

std::wstring botDeepLink(const std::wstring& botId, const std::wstring& number) {
  std::wstring url = L"orca://bot/" + botId;
  if (!number.empty()) url += L"?botItem=" + number;
  return url;
}

bool openDeepLink(const std::wstring& url) {
  HINSTANCE hi = ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  if ((INT_PTR)hi > 32) return true;
  // Fallback: hand the URL directly to the Orca executable.
  wchar_t buf[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    std::wstring exe = std::wstring(buf) + L"\\Programs\\orca\\Orca.exe";
    if (GetFileAttributesW(exe.c_str()) != INVALID_FILE_ATTRIBUTES) {
      std::wstring cmd = L"\"" + exe + L"\" \"" + url + L"\"";
      std::wstring cm = cmd;
      STARTUPINFOW si{};
      si.cb = sizeof(si);
      PROCESS_INFORMATION pi{};
      if (CreateProcessW(exe.c_str(), cm.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
      }
    }
  }
  return false;
}

} // namespace orca
