// Read-only reader for Orca's desktop appearance settings.
// Sources (in order): %USERPROFILE%\.orca\settings.json, then the active
// profile's profile-state.db ("settings" and "ui" documents), which is a
// WAL-mode SQLite database. No SQLite library is linked; this file parses
// just enough of the file format (table b-trees, overflow pages, WAL) to
// locate the two small JSON documents.
#include "appearance.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace orca {

namespace {

// ---------------------------------------------------------------- files

std::wstring envStr(const wchar_t* name) {
  wchar_t buf[1024];
  DWORD n = GetEnvironmentVariableW(name, buf, 1024);
  if (n == 0 || n >= 1024) return std::wstring();
  return std::wstring(buf, n);
}

std::vector<uint8_t> readAllBytes(const std::wstring& path) {
  std::vector<uint8_t> out;
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (h == INVALID_HANDLE_VALUE) return out;
  LARGE_INTEGER sz{};
  if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart <= (64LL << 20)) {
    out.resize((size_t)sz.QuadPart);
    size_t got = 0;
    while (got < out.size()) {
      DWORD n = 0;
      DWORD want = (DWORD)std::min<size_t>(out.size() - got, 1 << 20);
      if (!ReadFile(h, out.data() + got, want, &n, nullptr) || n == 0) break;
      got += n;
    }
    out.resize(got);
  }
  CloseHandle(h);
  return out;
}

std::wstring stripBomToWide(const std::vector<uint8_t>& bytes) {
  size_t off = 0;
  if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) off = 3;
  return utf8ToWide(std::string((const char*)bytes.data() + off, bytes.size() - off));
}

// ---------------------------------------------------------------- sqlite

inline uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
inline uint32_t be32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

bool readVarint(const uint8_t* p, size_t n, size_t& off, uint64_t& out) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) {
    if (off >= n) return false;
    uint8_t b = p[off++];
    v = (v << 7) | (uint64_t)(b & 0x7F);
    if (!(b & 0x80)) {
      out = v;
      return true;
    }
  }
  if (off >= n) return false;
  v = (v << 8) | (uint64_t)p[off++];
  out = v;
  return true;
}

uint64_t serialLen(uint64_t t) {
  switch (t) {
    case 0: case 8: case 9: case 10: case 11: return 0;
    case 1: return 1;
    case 2: return 2;
    case 3: return 3;
    case 4: return 4;
    case 5: return 6;
    case 6: case 7: return 8;
    default: return (t % 2 == 0) ? (t - 12) / 2 : (t - 13) / 2;
  }
}

struct SqliteRow {
  std::vector<uint64_t> types;
  std::vector<uint8_t> body;  // record body, starting right after the header
};

class SqliteDb {
 public:
  bool open(const std::wstring& path) {
    db_ = readAllBytes(path);
    if (db_.size() < 100 || memcmp(db_.data(), "SQLite format 3\0", 16) != 0) return false;
    uint32_t ps = be16(db_.data() + 16);
    if (ps == 1) ps = 65536;
    if (ps < 512 || ps > 65536 || (ps & (ps - 1)) != 0) return false;
    pageSize_ = ps;
    reserved_ = db_[20];
    if ((uint32_t)reserved_ >= pageSize_) return false;
    usable_ = pageSize_ - reserved_;
    uint32_t enc = be32(db_.data() + 56);
    if (enc != 0 && enc != 1) return false;  // only UTF-8 records are expected
    parseWal(path + L"-wal");
    return true;
  }

  // Reads all rows of a rowid table b-tree into out.
  void scanTable(uint32_t root, std::vector<SqliteRow>& out) const { walk(root, 0, out); }

 private:
  std::vector<uint8_t> db_, wal_;
  uint32_t pageSize_ = 0;
  uint32_t usable_ = 0;
  int reserved_ = 0;
  std::map<uint32_t, size_t> walOff_;  // committed WAL frames: pgno -> offset in wal_

  void parseWal(const std::wstring& path) {
    wal_ = readAllBytes(path);
    if (wal_.size() < 32) return;
    uint32_t magic = be32(wal_.data());
    if (magic != 0x377F0682u && magic != 0x377F0683u) return;
    uint32_t wps = be32(wal_.data() + 8);
    if (wps == 0 || wps == 1) wps = 65536;
    if (wps != pageSize_) return;
    uint32_t salt1 = be32(wal_.data() + 16);
    uint32_t salt2 = be32(wal_.data() + 20);
    std::map<uint32_t, size_t> pending, committed;
    size_t off = 32;
    bool anyCommit = false;
    while (off + 24 + (size_t)pageSize_ <= wal_.size()) {
      const uint8_t* f = wal_.data() + off;
      uint32_t pgno = be32(f);
      uint32_t dbSize = be32(f + 4);
      uint32_t s1 = be32(f + 8);
      uint32_t s2 = be32(f + 12);
      if (s1 != salt1 || s2 != salt2) break;
      if (pgno == 0 || pgno > 10000000u) break;
      pending[pgno] = off + 24;
      if (dbSize != 0) {
        committed = pending;
        pending.clear();
        anyCommit = true;
      }
      off += 24 + (size_t)pageSize_;
    }
    if (anyCommit) walOff_ = std::move(committed);
  }

  bool pagePtr(uint32_t pgno, const uint8_t*& p, uint32_t& sz) const {
    if (pgno == 0) return false;
    auto it = walOff_.find(pgno);
    if (it != walOff_.end()) {
      size_t o = it->second;
      if (o + pageSize_ <= wal_.size()) {
        p = wal_.data() + o;
        sz = pageSize_;
        return true;
      }
    }
    uint64_t o = (uint64_t)(pgno - 1) * pageSize_;
    if (o + pageSize_ <= db_.size()) {
      p = db_.data() + o;
      sz = pageSize_;
      return true;
    }
    return false;
  }

  bool parseLeafCell(const uint8_t* page, uint32_t psz, size_t off, SqliteRow& row) const {
    if (off >= psz) return false;
    size_t p = off;
    uint64_t payloadSize = 0, rowid = 0;
    if (!readVarint(page, psz, p, payloadSize) || !readVarint(page, psz, p, rowid)) return false;
    if (payloadSize == 0 || payloadSize > (16u << 20)) return false;
    uint32_t P = (uint32_t)payloadSize;
    uint32_t X = usable_ - 35;
    uint32_t M = usable_ > 12 ? ((usable_ - 12) * 32 / 255) - 23 : 0;
    uint32_t local;
    if (P <= X) {
      local = P;
    } else {
      uint32_t K = M + ((P - M) % (usable_ - 4));
      local = (K <= X) ? K : M;
    }
    if (p + local > psz) return false;
    std::vector<uint8_t> payload;
    payload.reserve(P);
    payload.insert(payload.end(), page + p, page + p + local);
    if (P > local) {
      uint32_t next = be32(page + p + local);
      int guard = 0;
      while (payload.size() < P && next != 0 && guard++ < 65536) {
        const uint8_t* op = nullptr;
        uint32_t osz = 0;
        if (!pagePtr(next, op, osz)) break;
        uint32_t take = (uint32_t)std::min<uint64_t>((uint64_t)(usable_ - 4), (uint64_t)P - payload.size());
        if (4 + take > osz) break;
        payload.insert(payload.end(), op + 4, op + 4 + take);
        next = be32(op);
      }
    }
    if (payload.size() < P) return false;
    payload.resize(P);

    // Record header: header size varint, then one serial type varint per column.
    size_t q = 0;
    uint64_t hdrSize = 0;
    if (!readVarint(payload.data(), payload.size(), q, hdrSize)) return false;
    if (hdrSize < q || hdrSize > payload.size()) return false;
    while (q < hdrSize) {
      uint64_t t = 0;
      if (!readVarint(payload.data(), payload.size(), q, t)) return false;
      row.types.push_back(t);
    }
    row.body.assign(payload.begin() + (ptrdiff_t)hdrSize, payload.end());
    return true;
  }

  void walk(uint32_t pgno, int depth, std::vector<SqliteRow>& out) const {
    if (pgno == 0 || depth > 24) return;
    const uint8_t* page = nullptr;
    uint32_t psz = 0;
    if (!pagePtr(pgno, page, psz)) return;
    size_t hdr = (pgno == 1) ? 100 : 0;
    if (hdr + 12 > psz) return;
    uint8_t type = page[hdr];
    int nCells = be16(page + hdr + 3);
    if (type == 0x05) {  // interior table page
      size_t ptrBase = hdr + 12;
      for (int i = 0; i < nCells; i++) {
        if (ptrBase + (size_t)i * 2 + 2 > psz) break;
        uint16_t off = be16(page + ptrBase + (size_t)i * 2);
        if ((size_t)off + 4 > psz) continue;
        walk(be32(page + off), depth + 1, out);
      }
      walk(be32(page + hdr + 8), depth + 1, out);
    } else if (type == 0x0D) {  // leaf table page
      size_t ptrBase = hdr + 8;
      for (int i = 0; i < nCells; i++) {
        if (ptrBase + (size_t)i * 2 + 2 > psz) break;
        uint16_t off = be16(page + ptrBase + (size_t)i * 2);
        SqliteRow row;
        if (parseLeafCell(page, psz, off, row)) out.push_back(std::move(row));
      }
    }
  }
};

bool colText(const SqliteRow& r, size_t col, std::string& out) {
  if (col >= r.types.size()) return false;
  uint64_t t = r.types[col];
  if (t < 13 || (t % 2) == 0) return false;
  size_t off = 0;
  for (size_t i = 0; i < col; i++) off += (size_t)serialLen(r.types[i]);
  size_t len = (size_t)serialLen(t);
  if (off + len > r.body.size()) return false;
  out.assign((const char*)r.body.data() + off, len);
  return true;
}

bool colInt(const SqliteRow& r, size_t col, int64_t& out) {
  if (col >= r.types.size()) return false;
  uint64_t t = r.types[col];
  size_t off = 0;
  for (size_t i = 0; i < col; i++) off += (size_t)serialLen(r.types[i]);
  size_t len = (size_t)serialLen(t);
  if (off + len > r.body.size()) return false;
  if (t == 0) return false;
  if (t == 8) {
    out = 0;
    return true;
  }
  if (t == 9) {
    out = 1;
    return true;
  }
  if (t < 1 || t > 6 || len == 0) return false;
  uint64_t u = 0;
  for (size_t k = 0; k < len; k++) u = (u << 8) | (uint64_t)r.body[off + k];
  if (len < 8 && (u & (1ULL << (len * 8 - 1)))) u |= ~((1ULL << (len * 8)) - 1);
  out = (int64_t)u;
  return true;
}

// ---------------------------------------------------------------- appearance values

struct RawValues {
  bool hasTheme = false, hasFont = false, hasZoom = false;
  std::wstring theme, font;
  double zoom = 0.0;
};

std::wstring normalizeTheme(const std::wstring& s) {
  std::wstring t = toLower(trim(s));
  if (t == L"light" || t == L"dark" || t == L"system") return t;
  return L"system";
}

void takeStr(const JValue* v, std::wstring& dst, bool& has) {
  if (v && v->type == JValue::String) {
    dst = v->str;
    has = true;
  }
}

void takeNum(const JValue* v, double& dst, bool& has) {
  if (v && v->type == JValue::Number && std::isfinite(v->num)) {
    dst = v->num;
    has = true;
  }
}

const JValue* pick(const JValue& root, const wchar_t* flatKey, const wchar_t* section, const wchar_t* field) {
  if (root.type != JValue::Object) return nullptr;
  if (const JValue* v = root.get(flatKey)) return v;
  if (const JValue* s = root.get(section); s && s->type == JValue::Object) return s->get(field);
  return nullptr;
}

void extractSettingsDoc(const JValue& j, RawValues& r) {
  if (j.type != JValue::Object) return;
  takeStr(j.get(L"theme"), r.theme, r.hasTheme);
  if (!r.hasTheme) takeStr(pick(j, L"appearance.theme", L"appearance", L"theme"), r.theme, r.hasTheme);
  takeStr(j.get(L"appFontFamily"), r.font, r.hasFont);
  if (!r.hasFont) takeStr(pick(j, L"appearance.fontFamily", L"appearance", L"fontFamily"), r.font, r.hasFont);
  if (!r.hasZoom) takeNum(j.get(L"uiZoomLevel"), r.zoom, r.hasZoom);
}

void extractUiDoc(const JValue& j, RawValues& r) {
  if (j.type != JValue::Object) return;
  if (!r.hasZoom) takeNum(j.get(L"uiZoomLevel"), r.zoom, r.hasZoom);
  if (!r.hasZoom) takeNum(pick(j, L"ui.uiZoomLevel", L"ui", L"uiZoomLevel"), r.zoom, r.hasZoom);
}

void readSettingsFile(const std::wstring& path, RawValues& r, bool& parsed) {
  parsed = false;
  std::vector<uint8_t> bytes = readAllBytes(path);
  if (bytes.empty()) return;
  JValue root;
  if (!parseJson(stripBomToWide(bytes), root) || root.type != JValue::Object) return;
  parsed = true;
  takeStr(pick(root, L"appearance.theme", L"appearance", L"theme"), r.theme, r.hasTheme);
  takeStr(pick(root, L"appearance.fontFamily", L"appearance", L"fontFamily"), r.font, r.hasFont);
  if (const JValue* v = pick(root, L"appearance.uiZoomLevel", L"appearance", L"uiZoomLevel"))
    takeNum(v, r.zoom, r.hasZoom);
  if (!r.hasZoom) {
    if (const JValue* v = pick(root, L"ui.uiZoomLevel", L"ui", L"uiZoomLevel")) takeNum(v, r.zoom, r.hasZoom);
  }
  if (!r.hasZoom) takeNum(root.get(L"uiZoomLevel"), r.zoom, r.hasZoom);
}

bool readProfileDb(const std::wstring& dbPath, RawValues& r) {
  SqliteDb db;
  if (!db.open(dbPath)) return false;
  std::vector<SqliteRow> master;
  db.scanTable(1, master);
  int64_t docsRoot = 0;
  bool found = false;
  for (const auto& row : master) {
    std::string name;
    if (!colText(row, 1, name) || name != "profile_state_documents") continue;
    if (colInt(row, 3, docsRoot) && docsRoot > 0) found = true;
    break;
  }
  if (!found) return false;
  std::vector<SqliteRow> docs;
  db.scanTable((uint32_t)docsRoot, docs);
  bool any = false;
  for (const auto& row : docs) {
    std::string domain;
    if (!colText(row, 0, domain)) continue;
    if (domain != "settings" && domain != "ui") continue;
    std::string payload;
    if (!colText(row, 1, payload) || payload.empty()) continue;
    JValue j;
    if (!parseJson(utf8ToWide(payload), j)) continue;
    if (domain == "settings") extractSettingsDoc(j, r);
    else extractUiDoc(j, r);
    any = true;
  }
  return any;
}

std::wstring profileDbPath() {
  std::wstring appdata = envStr(L"APPDATA");
  if (appdata.empty()) return std::wstring();
  std::wstring base = appdata + L"\\orca";
  std::wstring profile = L"local-default";
  std::vector<uint8_t> idxBytes = readAllBytes(base + L"\\orca-profile-index.json");
  if (!idxBytes.empty()) {
    JValue idx;
    if (parseJson(stripBomToWide(idxBytes), idx)) {
      std::wstring id = idx.getStr(L"activeProfileId");
      if (!id.empty()) profile = id;
    }
  }
  return base + L"\\profiles\\" + profile + L"\\profile-state.db";
}

std::wstring settingsFilePath() {
  std::wstring home = envStr(L"USERPROFILE");
  if (home.empty()) return std::wstring();
  return home + L"\\.orca\\settings.json";
}

bool systemPrefersDark() {
  DWORD v = 1;
  DWORD sz = sizeof(v);
  LONG rc = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                         L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &sz);
  if (rc != ERROR_SUCCESS) return false;
  return v == 0;
}

uint64_t fileStamp(const std::wstring& path) {
  if (path.empty()) return 0;
  WIN32_FILE_ATTRIBUTE_DATA d{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return 0;
  uint64_t t = ((uint64_t)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
  uint64_t sz = ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
  return t * 1099511628211ULL ^ (sz + 0x9E3779B97F4A7C15ULL);
}

}  // namespace

bool readOrcaAppearance(Appearance& out) {
  RawValues fileVals, dbVals;
  bool gotFile = false;
  std::wstring sp = settingsFilePath();
  if (!sp.empty()) readSettingsFile(sp, fileVals, gotFile);

  bool gotDb = false;
  std::wstring dbPath = profileDbPath();
  if (!dbPath.empty()) gotDb = readProfileDb(dbPath, dbVals);

  Appearance a;
  if (gotFile) {
    a.theme = fileVals.hasTheme ? normalizeTheme(fileVals.theme) : L"system";
    if (fileVals.hasFont) a.fontFamily = trim(fileVals.font);
  } else if (dbVals.hasTheme) {
    a.theme = normalizeTheme(dbVals.theme);
  } else {
    a.theme = L"system";
  }
  if (!gotFile && dbVals.hasFont) a.fontFamily = trim(dbVals.font);

  if (fileVals.hasZoom) a.zoomLevel = fileVals.zoom;
  else if (dbVals.hasZoom) a.zoomLevel = dbVals.zoom;
  if (!std::isfinite(a.zoomLevel)) a.zoomLevel = 0.0;
  if (a.zoomLevel < -4.0) a.zoomLevel = -4.0;
  if (a.zoomLevel > 5.0) a.zoomLevel = 5.0;

  if (a.theme == L"dark") a.dark = true;
  else if (a.theme == L"light") a.dark = false;
  else a.dark = systemPrefersDark();

  a.valid = gotFile || gotDb;
  a.source = gotFile && gotDb ? L"file+db" : (gotFile ? L"file" : (gotDb ? L"db" : L"default"));
  out = a;
  return true;
}

uint64_t appearanceStamp() {
  uint64_t h = 1469598103934665603ULL;
  auto mix = [&h](uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
  };
  mix(fileStamp(settingsFilePath()));
  std::wstring db = profileDbPath();
  if (!db.empty()) {
    mix(fileStamp(db));
    mix(fileStamp(db + L"-wal"));
  }
  mix(fileStamp(envStr(L"APPDATA") + L"\\orca\\orca-profile-index.json"));
  return h;
}

}  // namespace orca
