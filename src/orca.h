#pragma once
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <string>
#include <vector>
#include <utility>

namespace orca {

// UI language: 0 = 中文, 1 = English (defined in main.cpp; read state.json / system UI language).
extern int g_lang;
inline const wchar_t* L10(const wchar_t* zh, const wchar_t* en) { return g_lang == 1 ? en : zh; }

std::wstring utf8ToWide(const std::string& s);
std::string wideToUtf8(const std::wstring& s);
std::wstring trim(const std::wstring& s);
std::wstring toLower(const std::wstring& s);
std::wstring firstLine(const std::wstring& s, size_t maxLen = 160);
bool containsCI(const std::wstring& hay, const std::wstring& lowerNeedle);
long long nowEpochMs();
std::wstring formatAgo(long long ms);
std::wstring clockString(long long ms);

// Log to %LOCALAPPDATA%\OrcaFocusPanel\panel.log
void logLine(const std::wstring& msg);
std::wstring logDir();

// ---- minimal JSON ----
struct JValue {
  enum Type { Null, Bool, Number, String, Array, Object } type = Null;
  bool b = false;
  double num = 0;
  std::wstring str;
  std::vector<JValue> arr;
  std::vector<std::pair<std::wstring, JValue>> obj;

  const JValue* get(const wchar_t* key) const;
  const std::wstring& getStr(const wchar_t* key) const;
  bool getBool(const wchar_t* key, bool def = false) const;
  double getNum(const wchar_t* key, double def = 0) const;
};

bool parseJson(const std::wstring& text, JValue& out);

struct CliResult {
  bool ok = false;
  std::wstring out;
  std::wstring err;
  DWORD exitCode = 0;
  bool timedOut = false;
};

// Runs the Orca CLI with a clean environment (all ORCA_* variables stripped),
// hidden console window, UTF-16 environment block, and captures combined stdout/stderr.
CliResult runOrca(const std::vector<std::wstring>& args, DWORD timeoutMs = 15000);

// Parses the {"ok":..,"result":..} envelope. On ok:false fills err from error.message.
bool parseCliEnvelope(const std::wstring& out, JValue& result, std::wstring& err);

bool openDeepLink(const std::wstring& url);
std::wstring botDeepLink(const std::wstring& botId, const std::wstring& number = L"");

} // namespace orca
