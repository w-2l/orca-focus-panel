// Orca 指挥台 — native Win32 panel (C++ / GDI, no runtime dependencies)
#include "appearance.h"
#include "orca.h"

#include <windowsx.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace orca;

// Current app version. Keep in sync with app.rc VERSIONINFO and the GitHub release tag (v1.2.0).
static const wchar_t* kAppVersion = L"1.2.0";

namespace orca {
int g_lang = 0;  // 0 = 中文, 1 = English
}

#ifndef FW_SEMIBOLD
#define FW_SEMIBOLD 600
#endif

#define HEXC(v) RGB((BYTE)(((v) >> 16) & 0xFF), (BYTE)(((v) >> 8) & 0xFF), (BYTE)((v) & 0xFF))

// =====================================================================
// Data model
// =====================================================================

struct Bot {
  std::wstring id;
  std::wstring name;
  std::wstring agent;
  std::wstring env;  // L"local" or remote server name (e.g. "ldcsh")
  bool paused = false;
  bool self = false;
  bool unread = false;
  std::wstring status;       // working | waiting | idle | paused
  std::wstring statusLabel;  // 干活中 | 等你回应 | 卡住了，等你 | 空闲 | 已暂停
  long long lastActivityAt = 0;
  bool hasNeeds = false;
};

struct NeedItem {
  bool isAgent = false;
  std::wstring key;     // unique across item/agent
  std::wstring uid;
  std::wstring botId;
  std::wstring bot;
  std::wstring env;
  std::wstring title;
  std::wstring question;
  std::wstring number;  // item number (digits) or empty
  std::wstring state;   // agent state for agent rows
  std::wstring worktreeId;
  std::wstring workspaceKind;
  std::wstring sessionId;
  long long updatedAt = 0;
};

struct ArchiveItem {
  std::wstring key;  // "ar:" + env|uid (distinct from live item keys)
  std::wstring uid;
  std::wstring botId;
  std::wstring bot;
  std::wstring env;
  std::wstring number;
  std::wstring title;
  std::wstring question;
  std::wstring closeNote;
  std::wstring status;  // needs_you | in_progress | waiting | planned | done | canceled
  long long createdAt = 0;
  long long updatedAt = 0;
  long long closedAt = 0;
  // needs_you rows sourced from live data (9s needs-you poll / blocked-waiting agents) keep their jump target.
  bool isAgent = false;
  std::wstring agentState;  // agent rows: blocked | waiting
  std::wstring sessionId;
  std::wstring worktreeId;
  std::wstring workspaceKind;
};

struct UnreadRow {
  std::wstring key;  // env|worktreeId
  std::wstring botId;
  std::wstring bot;
  std::wstring env;
  std::wstring title;          // card title: hit agent's title, else workspace name
  std::wstring workspaceName;  // workspace display name (search, logs, notifications)
  std::wstring repo;
  std::wstring preview;
  std::wstring status;
  std::wstring worktreeId;
  std::wstring workspaceKind;
  std::wstring sessionId;
  std::wstring pickBasis;      // diagnostic: which rule picked the agent
  long long lastActivityAt = 0;
};

struct BotBase {
  std::wstring id, name, agent, env;
  bool paused = false, self = false;
};

struct PsActivity {
  bool hasListed = false, listed = false;
  bool hasUnread = false, unread = false;
  bool hasClearable = false, clearable = false;
  std::wstring status, title;
  long long sortAt = 0;
};

struct PsAgent {
  std::wstring state;
  long long updatedAt = 0;
  long long stateStartedAt = 0;
  std::wstring taskTitle, prompt, lastAssistantMessage, botLatestRequestText, paneKey;
  std::wstring orcaSessionId, agentType, conversationName, displayName;
  std::wstring outcome;  // mainAgent.outcome for finished agents: success | cancellation | failure
  PsActivity activity;
};

struct PsRow {
  std::wstring env;
  std::wstring worktreeId, displayName, repo, branch, workspaceKind, bot;
  bool botHome = false, unread = false, isArchived = false;
  std::wstring sidebarStatus, status, preview, addressLine;
  long long lastActivityAt = 0;
  std::vector<PsAgent> agents;
};

// One card = one Orca tab (chat session). Working cards and finished cards share this shape.
struct TabCard {
  std::wstring key;             // env|sessionId (paneKey fallback), unique per tab
  std::wstring env, worktreeId, workspaceKind;
  std::wstring bot, botId;      // bot name; empty when the workspace has no bot
  std::wstring workspaceTitle;  // footer fallback when there is no bot, and search
  std::wstring title;           // Orca tab title (conversationName)
  std::wstring agentType;
  std::wstring sessionId;
  std::wstring state;
  std::wstring outcome;         // finished cards: success | failure | cancellation
  std::wstring body;            // last assistant message (cleaned) or fallback text
  std::wstring prompt;          // last user message (cleaned), used as body fallback
  long long startedAt = 0;
  long long updatedAt = 0;
  bool working = false;
  // Filled on the UI side by RebuildLayout for display:
  std::wstring bodyShow;        // body wrapped to at most 2 lines with an ellipsis when cut
  int lines = 1;                // body lines actually shown (1..2)
};

// =====================================================================
// Shared state between poll threads and the UI thread
// =====================================================================

static const UINT WM_APP_REFRESH = WM_APP + 1;
static const UINT WM_APP_TOAST = WM_APP + 2;
static const UINT WM_APP_OPEN_DONE = WM_APP + 3;
static const UINT WM_APP_APPBAR = WM_APP + 4;
static const UINT WM_APP_DOCKFIX = WM_APP + 5;
static const UINT WM_APP_UPDATE = WM_APP + 6;
static HWND g_hwnd = nullptr;

struct SharedState {
  std::vector<Bot> bots;
  std::vector<NeedItem> itemNeeds;
  std::vector<NeedItem> agentNeeds;
  std::vector<UnreadRow> unread;
  std::vector<TabCard> workingTabs;  // one per working tab
  std::vector<TabCard> doneTabs;     // one per finished tab (unfiltered by age; UI filters by archiveDays)
  std::map<std::wstring, std::wstring> chatPreview;  // env|bot -> preview
  std::vector<ArchiveItem> archive;
  bool archiveLoaded = false;
  std::vector<std::pair<std::wstring, bool>> envHealth;  // env -> poll ok
  std::wstring fastError, slowError, archiveError;
  long long updatedFast = 0, updatedSlow = 0, updatedArchive = 0;
};

static SRWLOCK g_stateLock = SRWLOCK_INIT;
static SharedState G;

static SRWLOCK g_wakeLock = SRWLOCK_INIT;
static CONDITION_VARIABLE g_wakeCv = CONDITION_VARIABLE_INIT;
static bool g_wakeFast = false, g_wakeSlow = false, g_wakeArchive = false, g_stop = false;

// kind: 0 = fast, 1 = slow, 2 = archive
static void waitCycle(int kind, DWORD ms) {
  AcquireSRWLockExclusive(&g_wakeLock);
  ULONGLONG start = GetTickCount64();
  for (;;) {
    if (g_stop) break;
    bool woken = kind == 0 ? g_wakeFast : (kind == 1 ? g_wakeSlow : g_wakeArchive);
    if (woken) {
      if (kind == 0) g_wakeFast = false;
      else if (kind == 1) g_wakeSlow = false;
      else g_wakeArchive = false;
      break;
    }
    ULONGLONG elapsed = GetTickCount64() - start;
    if (elapsed >= ms) break;
    SleepConditionVariableSRW(&g_wakeCv, &g_wakeLock, (DWORD)(ms - elapsed), 0);
  }
  ReleaseSRWLockExclusive(&g_wakeLock);
}

static void wakeAll() {
  AcquireSRWLockExclusive(&g_wakeLock);
  g_wakeFast = true;
  g_wakeSlow = true;
  g_wakeArchive = true;
  ReleaseSRWLockExclusive(&g_wakeLock);
  WakeAllConditionVariable(&g_wakeCv);
}

struct TaskCall {
  void (*run)(void*, int);
  void* ctx;
  int index;
};

static DWORD WINAPI taskThunk(LPVOID p) {
  TaskCall* c = (TaskCall*)p;
  c->run(c->ctx, c->index);
  return 0;
}

template <typename F>
static void runParallel(int n, F fn) {
  if (n <= 0) return;
  struct Holder { F fn; };
  Holder holder{fn};
  auto runner = [](void* ctx, int i) { (*(Holder*)ctx).fn(i); };
  int done = 0;
  while (done < n) {
    int batch = n - done;
    if (batch > 48) batch = 48;
    std::vector<TaskCall> calls((size_t)batch);
    std::vector<HANDLE> hs((size_t)batch, nullptr);
    for (int k = 0; k < batch; k++) {
      calls[(size_t)k] = {runner, &holder, done + k};
      hs[(size_t)k] = CreateThread(nullptr, 0, taskThunk, &calls[(size_t)k], 0, nullptr);
    }
    for (int k = 0; k < batch; k++) {
      if (hs[(size_t)k]) {
        WaitForSingleObject(hs[(size_t)k], INFINITE);
        CloseHandle(hs[(size_t)k]);
      } else {
        holder.fn(done + k);
      }
    }
    done += batch;
  }
}

// =====================================================================
// JSON parsing into data model
// =====================================================================

static bool parseBotList(const std::wstring& out, std::vector<BotBase>& bots, std::wstring& err) {
  JValue res;
  if (!parseCliEnvelope(out, res, err)) return false;
  bots.clear();
  const JValue* arr = res.get(L"bots");
  if (arr && arr->type == JValue::Array) {
    for (const auto& jb : arr->arr) {
      if (jb.type != JValue::Object) continue;
      BotBase b;
      b.id = jb.getStr(L"id");
      b.name = jb.getStr(L"name");
      b.agent = jb.getStr(L"agent");
      b.paused = jb.getBool(L"paused");
      b.self = jb.getBool(L"self");
      b.env = L"local";
      if (const JValue* srv = jb.get(L"server")) {
        const std::wstring& on = srv->getStr(L"on");
        if (!on.empty()) b.env = on;
      }
      if (b.name.empty()) continue;
      bots.push_back(std::move(b));
    }
  }
  return true;
}

static bool parseWorktreesJson(const std::wstring& out, const std::wstring& env, std::vector<PsRow>& rows, std::wstring& err) {
  JValue res;
  if (!parseCliEnvelope(out, res, err)) return false;
  rows.clear();
  const JValue* arr = res.get(L"worktrees");
  if (!arr || arr->type != JValue::Array) return true;
  for (const auto& jw : arr->arr) {
    if (jw.type != JValue::Object) continue;
    PsRow w;
    w.env = env;
    w.worktreeId = jw.getStr(L"worktreeId");
    w.displayName = jw.getStr(L"displayName");
    w.repo = jw.getStr(L"repo");
    w.branch = jw.getStr(L"branch");
    w.workspaceKind = jw.getStr(L"workspaceKind");
    w.bot = jw.getStr(L"bot");
    w.botHome = jw.getBool(L"botHome");
    w.unread = jw.getBool(L"unread");
    w.isArchived = jw.getBool(L"isArchived");
    w.sidebarStatus = jw.getStr(L"sidebarStatus");
    w.status = jw.getStr(L"status");
    w.preview = jw.getStr(L"preview");
    w.lastActivityAt = (long long)jw.getNum(L"lastActivityAt", 0);
    if (const JValue* addr = jw.get(L"address")) w.addressLine = addr->getStr(L"line");
    if (const JValue* ags = jw.get(L"agents"); ags && ags->type == JValue::Array) {
      for (const auto& ja : ags->arr) {
        if (ja.type != JValue::Object) continue;
        PsAgent a;
        a.state = ja.getStr(L"state");
        a.updatedAt = (long long)ja.getNum(L"updatedAt", 0);
        a.stateStartedAt = (long long)ja.getNum(L"stateStartedAt", 0);
        a.taskTitle = ja.getStr(L"taskTitle");
        a.prompt = ja.getStr(L"prompt");
        a.lastAssistantMessage = ja.getStr(L"lastAssistantMessage");
        if (const JValue* br = ja.get(L"botLatestRequest")) a.botLatestRequestText = br->getStr(L"text");
        a.paneKey = ja.getStr(L"paneKey");
        a.orcaSessionId = ja.getStr(L"orcaSessionId");
        a.agentType = ja.getStr(L"agentType");
        a.conversationName = ja.getStr(L"conversationName");
        a.displayName = ja.getStr(L"displayName");
        if (const JValue* ma = ja.get(L"mainAgent")) a.outcome = ma->getStr(L"outcome");
        if (const JValue* ac = ja.get(L"activity"); ac && ac->type == JValue::Object) {
          if (const JValue* v = ac->get(L"listed"); v && v->type == JValue::Bool) {
            a.activity.hasListed = true;
            a.activity.listed = v->b;
          }
          if (const JValue* v = ac->get(L"unread"); v && v->type == JValue::Bool) {
            a.activity.hasUnread = true;
            a.activity.unread = v->b;
          }
          if (const JValue* v = ac->get(L"clearable"); v && v->type == JValue::Bool) {
            a.activity.hasClearable = true;
            a.activity.clearable = v->b;
          }
          a.activity.status = ac->getStr(L"status");
          a.activity.title = ac->getStr(L"title");
          a.activity.sortAt = (long long)ac->getNum(L"sortAt", 0);
        }
        w.agents.push_back(std::move(a));
      }
    }
    rows.push_back(std::move(w));
  }
  return true;
}

static bool parseNeedsItems(const std::wstring& out, const Bot& bot, std::vector<NeedItem>& outItems, std::wstring& err) {
  JValue res;
  if (!parseCliEnvelope(out, res, err)) return false;
  const JValue* arr = res.get(L"items");
  if (!arr || arr->type != JValue::Array) return true;
  for (const auto& ji : arr->arr) {
    if (ji.type != JValue::Object) continue;
    if (ji.getStr(L"status") != L"needs_you") continue;
    NeedItem it;
    it.isAgent = false;
    it.env = bot.env;
    it.bot = bot.name;
    it.botId = bot.id;
    it.uid = ji.getStr(L"uid");
    double num = ji.getNum(L"number", 0);
    if (num > 0) it.number = std::to_wstring((long long)num);
    it.title = trim(ji.getStr(L"title"));
    if (it.title.empty()) it.title = L10(L"未命名条目", L"Untitled item");
    if (const JValue* q = ji.get(L"question"); q && q->type == JValue::Object) {
      it.question = firstLine(q->getStr(L"gist"));
      if (it.question.empty()) it.question = firstLine(q->getStr(L"text"));
    }
    it.updatedAt = (long long)ji.getNum(L"updatedAt", ji.getNum(L"lastActivityAt", ji.getNum(L"createdAt", 0)));
    if (it.uid.empty()) it.uid = std::to_wstring((long long)num);
    it.key = bot.env + L"|item|" + it.uid;
    outItems.push_back(std::move(it));
  }
  return true;
}

static bool parseArchiveItems(const std::wstring& out, const Bot& bot, std::vector<ArchiveItem>& outItems,
                              std::wstring& err) {
  JValue res;
  if (!parseCliEnvelope(out, res, err)) return false;
  const JValue* arr = res.get(L"items");
  if (!arr || arr->type != JValue::Array) return true;
  for (const auto& ji : arr->arr) {
    if (ji.type != JValue::Object) continue;
    ArchiveItem it;
    it.status = ji.getStr(L"status");
    if (it.status.empty()) continue;
    it.env = bot.env;
    it.bot = bot.name;
    it.botId = bot.id;
    it.uid = ji.getStr(L"uid");
    double num = ji.getNum(L"number", 0);
    if (num > 0) it.number = std::to_wstring((long long)num);
    it.title = trim(ji.getStr(L"title"));
    if (it.title.empty()) it.title = L10(L"未命名条目", L"Untitled item");
    it.closeNote = firstLine(ji.getStr(L"closeNote"));
    if (const JValue* q = ji.get(L"question"); q && q->type == JValue::Object) {
      it.question = firstLine(q->getStr(L"gist"));
      if (it.question.empty()) it.question = firstLine(q->getStr(L"text"));
    }
    it.updatedAt = (long long)ji.getNum(L"updatedAt", ji.getNum(L"lastActivityAt", ji.getNum(L"createdAt", 0)));
    it.closedAt = (long long)ji.getNum(L"closedAt", 0);
    it.createdAt = (long long)ji.getNum(L"createdAt", 0);
    if (it.uid.empty()) it.uid = std::to_wstring((long long)num);
    it.key = bot.env + L"|" + it.uid;
    outItems.push_back(std::move(it));
  }
  return true;
}

static bool parseChatPreview(const std::wstring& out, std::wstring& preview) {
  JValue res;
  std::wstring err;
  if (!parseCliEnvelope(out, res, err)) return false;
  const JValue* arr = res.get(L"chats");
  if (!arr || arr->type != JValue::Array) return true;
  const JValue* bestOpen = nullptr;
  const JValue* bestAny = nullptr;
  double bestOpenT = -1, bestAnyT = -1;
  for (const auto& jc : arr->arr) {
    if (jc.type != JValue::Object) continue;
    bool closed = jc.getBool(L"closed");
    double t = jc.getNum(L"lastActivityAt", 0);
    bool open = false;
    if (const JValue* lt = jc.get(L"lastTurn")) open = (lt->getStr(L"state") == L"open");
    if (!closed && t > bestAnyT) { bestAnyT = t; bestAny = &jc; }
    if (!closed && open && t > bestOpenT) { bestOpenT = t; bestOpen = &jc; }
  }
  const JValue* pick = bestOpen ? bestOpen : bestAny;
  if (!pick) return true;
  std::wstring s = firstLine(pick->getStr(L"lastSaid"));
  if (s.empty()) s = firstLine(pick->getStr(L"lastAsked"));
  if (s.empty()) s = firstLine(pick->getStr(L"title"));
  preview = s;
  return true;
}

// Newest assistant message text from `orca agent read <id> --json`.
static bool parseLatestAssistant(const std::wstring& out, std::wstring& text) {
  JValue res;
  std::wstring err;
  if (!parseCliEnvelope(out, res, err)) return false;
  const JValue* arr = res.get(L"entries");
  if (!arr || arr->type != JValue::Array) return false;
  for (size_t i = arr->arr.size(); i-- > 0;) {
    const JValue& e = arr->arr[i];
    if (e.type != JValue::Object) continue;
    if (e.getStr(L"kind") != L"message" || e.getStr(L"role") != L"assistant") continue;
    const std::wstring& t = e.getStr(L"text");
    if (trim(t).empty()) continue;
    text = t;
    return true;
  }
  return false;
}

// One-line snippet for card bodies: collapse whitespace, drop markdown backticks and bold markers.
static std::wstring cleanBody(const std::wstring& raw) {
  std::wstring out;
  out.reserve(raw.size());
  bool pendingSpace = false;
  for (size_t i = 0; i < raw.size(); i++) {
    wchar_t c = raw[i];
    if (c == L'\r' || c == L'\n' || c == L'\t' || c == 0x00A0 || c == 0x3000) c = L' ';
    if (c == L'`') continue;
    if (c == L'*' && i + 1 < raw.size() && raw[i + 1] == L'*') {
      i++;
      continue;
    }
    if (c == L' ') {
      if (!out.empty()) pendingSpace = true;
      continue;
    }
    if (pendingSpace) {
      out += L' ';
      pendingSpace = false;
    }
    out += c;
  }
  return out;
}

static long long nowMs() { return nowEpochMs(); }

// ---- Unread attribution: which agent session inside a workspace owns the unread state ----

static std::wstring stripSpacesLower(const std::wstring& s) {
  std::wstring out;
  out.reserve(s.size());
  for (wchar_t c : s) {
    if (c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == L'\f' || c == L'\v' || c == 0x3000 ||
        c == 0x00A0)
      continue;
    out.push_back(c);
  }
  return toLower(out);
}

// Whitespace-insensitive prefix match (either direction) between a preview and an agent text field.
static bool previewMatches(const std::wstring& preview, const std::wstring& field) {
  std::wstring p = stripSpacesLower(preview);
  std::wstring f = stripSpacesLower(field);
  if (p.empty() || f.empty()) return false;
  if (f.size() >= p.size()) return f.compare(0, p.size(), p) == 0;
  return p.compare(0, f.size(), f) == 0;
}

struct UnreadPick {
  const PsAgent* agent = nullptr;
  std::wstring basis;
};

static UnreadPick pickUnreadAgent(const PsRow& w) {
  UnreadPick pick;
  auto recency = [](const PsAgent& a) { return a.activity.sortAt > 0 ? a.activity.sortAt : a.updatedAt; };
  const PsAgent* best = nullptr;
  long long bestT = -1;
  // 1. Explicit activity.unread from Orca; newest sortAt (fallback updatedAt) wins.
  for (const auto& a : w.agents) {
    if (!(a.activity.hasUnread && a.activity.unread)) continue;
    long long t = recency(a);
    if (!best || t > bestT) {
      best = &a;
      bestT = t;
    }
  }
  if (best) {
    pick.agent = best;
    pick.basis = L"activity.unread";
    return pick;
  }
  // 2. No explicit unread flag: match w.preview against the agent's texts.
  if (!trim(w.preview).empty()) {
    for (const auto& a : w.agents) {
      bool hit = previewMatches(w.preview, a.lastAssistantMessage) ||
                 previewMatches(w.preview, a.botLatestRequestText) || previewMatches(w.preview, a.prompt);
      if (!hit) continue;
      long long t = recency(a);
      if (!best || t > bestT) {
        best = &a;
        bestT = t;
      }
    }
    if (best) {
      pick.agent = best;
      pick.basis = L"preview";
      return pick;
    }
  }
  // 3. Fall back to the most recently updated non-working agent (done/waiting/blocked).
  for (const auto& a : w.agents) {
    if (a.state == L"working") continue;
    long long t = recency(a);
    if (!best || t > bestT) {
      best = &a;
      bestT = t;
    }
  }
  if (best) {
    pick.agent = best;
    pick.basis = L"recent-nonworking";
    return pick;
  }
  // 4. Last resort: the most recently updated agent regardless of state.
  for (const auto& a : w.agents) {
    long long t = recency(a);
    if (!best || t > bestT) {
      best = &a;
      bestT = t;
    }
  }
  if (best) {
    pick.agent = best;
    pick.basis = L"recent-any";
  }
  return pick;
}

// =====================================================================
// Poll threads
// =====================================================================

static DWORD WINAPI fastPollThread(LPVOID) {
  for (;;) {
    {
      AcquireSRWLockExclusive(&g_wakeLock);
      bool stop = g_stop;
      ReleaseSRWLockExclusive(&g_wakeLock);
      if (stop) break;
    }

    std::vector<BotBase> base;
    std::wstring err;
    CliResult r = runOrca({L"bot", L"list", L"--json"}, 10000);
    bool ok = false;
    if (!r.ok) err = r.err.empty() ? L10(L"无法运行 orca", L"Cannot run orca") : r.err;
    else ok = parseBotList(r.out, base, err);

    if (!ok) {
      AcquireSRWLockExclusive(&g_stateLock);
      G.bots.clear();
      G.agentNeeds.clear();
      G.unread.clear();
      G.workingTabs.clear();
      G.doneTabs.clear();
      if (G.envHealth.empty()) G.envHealth.emplace_back(L"local", false);
      for (auto& h : G.envHealth) h.second = false;
      G.fastError = L10(L"无法连接 Orca", L"Cannot connect to Orca");
      G.updatedFast = nowMs();
      ReleaseSRWLockExclusive(&g_stateLock);
      if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
      waitCycle(0, 3000);
      continue;
    }

    std::vector<std::wstring> envs;
    for (const auto& b : base) {
      if (b.env == L"local") continue;
      if (std::find(envs.begin(), envs.end(), b.env) == envs.end()) envs.push_back(b.env);
    }

    int n = 1 + (int)envs.size();
    std::vector<std::vector<PsRow>> envRows((size_t)n);
    std::vector<bool> envOk((size_t)n, false);
    std::vector<std::wstring> envErr((size_t)n);

    runParallel(n, [&](int idx) {
      std::vector<std::wstring> args;
      std::wstring env;
      if (idx == 0) {
        env = L"local";
        args = {L"worktree", L"ps", L"--limit", L"200", L"--json"};
      } else {
        env = envs[(size_t)(idx - 1)];
        args = {L"worktree", L"ps", L"--limit", L"200", L"--environment", env, L"--json"};
      }
      std::wstring e;
      CliResult rr = runOrca(args, 12000);
      if (!rr.ok) {
        envErr[(size_t)idx] = rr.err.empty() ? L10(L"无法运行 orca", L"Cannot run orca") : rr.err;
        return;
      }
      if (!parseWorktreesJson(rr.out, env, envRows[(size_t)idx], e)) {
        envErr[(size_t)idx] = e;
        return;
      }
      envOk[(size_t)idx] = true;
    });

    std::map<std::wstring, std::wstring> botIdByKey;  // env|name -> id
    for (const auto& b : base) botIdByKey[b.env + L"|" + b.name] = b.id;

    auto envIndex = [&](const std::wstring& env) -> int {
      if (env == L"local") return 0;
      for (size_t i = 0; i < envs.size(); i++) {
        if (envs[i] == env) return (int)i + 1;
      }
      return -1;
    };

    // Build bots
    std::vector<Bot> bots;
    bots.reserve(base.size());
    for (const auto& bb : base) {
      Bot b;
      b.id = bb.id;
      b.name = bb.name;
      b.agent = bb.agent;
      b.env = bb.env;
      b.paused = bb.paused;
      b.self = bb.self;
      b.status = b.paused ? L"paused" : L"idle";
      b.statusLabel = b.paused ? L10(L"已暂停", L"Paused") : L10(L"空闲", L"Idle");
      int ei = envIndex(bb.env);
      if (ei >= 0 && envOk[(size_t)ei]) {
        const PsRow* match = nullptr;
        for (const auto& w : envRows[(size_t)ei]) {
          if (w.isArchived) continue;
          if (w.bot == bb.name) { match = &w; break; }
        }
        if (!match) {
          for (const auto& w : envRows[(size_t)ei]) {
            if (w.isArchived) continue;
            if (w.botHome && toLower(w.displayName) == toLower(bb.name)) { match = &w; break; }
          }
        }
        if (match) {
          bool hasWorking = false, hasWaiting = false, hasBlocked = false;
          for (const auto& a : match->agents) {
            if (a.state == L"working") hasWorking = true;
            else if (a.state == L"blocked") { hasWaiting = true; hasBlocked = true; }
            else if (a.state == L"waiting") hasWaiting = true;
          }
          if (b.paused) {
            b.status = L"paused";
            b.statusLabel = L10(L"已暂停", L"Paused");
          } else if (hasWorking || match->status == L"working") {
            b.status = L"working";
            b.statusLabel = L10(L"干活中", L"Working");
          } else if (hasWaiting) {
            b.status = L"waiting";
            b.statusLabel = hasBlocked ? L10(L"卡住了，等你", L"Blocked, needs you") : L10(L"等你回应", L"Waiting for you");
          } else {
            b.status = L"idle";
            b.statusLabel = L10(L"空闲", L"Idle");
          }
          b.unread = match->unread;
          b.lastActivityAt = match->lastActivityAt;
        }
      }
      bots.push_back(std::move(b));
    }

    // Agent needs, unread rows and one card per tab (working / finished) across environments
    std::vector<NeedItem> agentNeeds;
    std::vector<UnreadRow> unread;
    std::vector<TabCard> workingTabs;
    std::vector<TabCard> doneTabs;
    std::set<std::wstring> seenWork, seenDone;
    for (int ei = 0; ei < n; ei++) {
      if (!envOk[(size_t)ei]) continue;
      const std::wstring env = (ei == 0) ? L"local" : envs[(size_t)(ei - 1)];
      for (const auto& w : envRows[(size_t)ei]) {
        if (w.isArchived) continue;
        std::wstring botName = w.bot;
        std::wstring botId;
        if (!botName.empty()) {
          auto it = botIdByKey.find(env + L"|" + botName);
          if (it != botIdByKey.end()) botId = it->second;
        }
        if (botName.empty() && w.botHome) {
          for (const auto& bb : base) {
            if (bb.env == env && toLower(bb.name) == toLower(w.displayName)) {
              botName = bb.name;
              botId = bb.id;
              break;
            }
          }
        }
        std::wstring workspaceTitle = w.displayName;
        if (workspaceTitle.empty()) {
          workspaceTitle = (!w.branch.empty() && w.branch != L"HEAD") ? w.branch : (w.repo.empty() ? L10(L"工作区", L"Workspace") : w.repo);
        }
        // Best chat session that owns this workspace's unread state.
        UnreadPick up = pickUnreadAgent(w);
        const PsAgent* hit = up.agent;

        for (size_t j = 0; j < w.agents.size(); j++) {
          const auto& a = w.agents[j];
          if (a.state != L"blocked" && a.state != L"waiting") continue;
          NeedItem it;
          it.isAgent = true;
          it.env = env;
          it.bot = botName;
          it.botId = botId;
          it.state = a.state;
          it.title = workspaceTitle;
          it.question = firstLine(a.taskTitle);
          if (it.question.empty()) it.question = firstLine(a.prompt);
          if (it.question.empty()) it.question = firstLine(a.lastAssistantMessage);
          it.uid = w.worktreeId + L"#agent#" + std::to_wstring(j);
          it.key = env + L"|agent|" + it.uid;
          it.worktreeId = w.worktreeId;
          it.workspaceKind = w.workspaceKind;
          it.sessionId = a.orcaSessionId;
          it.updatedAt = a.updatedAt ? a.updatedAt : (a.stateStartedAt ? a.stateStartedAt : w.lastActivityAt);
          agentNeeds.push_back(std::move(it));
        }
        if (w.unread) {
          UnreadRow u;
          u.key = env + L"|" + (w.worktreeId.empty() ? workspaceTitle : w.worktreeId);
          u.botId = botId;
          u.bot = botName;
          u.env = env;
          u.workspaceName = workspaceTitle;
          u.repo = w.repo;
          std::wstring title;
          if (hit) {
            const std::wstring* cands[] = {&hit->activity.title, &hit->taskTitle, &hit->conversationName,
                                           &hit->displayName};
            for (const std::wstring* c : cands) {
              if (!trim(*c).empty()) {
                title = firstLine(*c, 80);
                break;
              }
            }
          }
          if (title.empty()) title = firstLine(workspaceTitle, 80);
          u.title = title;
          std::wstring preview = firstLine(w.preview);
          if (preview.empty() && hit) preview = firstLine(hit->lastAssistantMessage);
          if (preview.empty() && hit) preview = firstLine(hit->botLatestRequestText);
          u.preview = preview;
          u.status = !w.sidebarStatus.empty() ? w.sidebarStatus : w.status;
          u.worktreeId = w.worktreeId;
          u.workspaceKind = w.workspaceKind;
          u.sessionId = hit ? hit->orcaSessionId : L"";
          u.pickBasis = up.basis.empty() ? L"workspace" : up.basis;
          u.lastActivityAt = w.lastActivityAt;
          unread.push_back(std::move(u));
        }
        // One card per tab: working agents go to 工作中, finished agents (not working and not waiting on
        // the user — blocked/waiting stay in 需要我) go to 已完成. Age filtering by archiveDays happens on
        // the UI side so changing the range does not need a new poll.
        for (size_t j = 0; j < w.agents.size(); j++) {
          const auto& a = w.agents[j];
          bool isWorking = (a.state == L"working");
          bool isDone = (a.state != L"working" && a.state != L"blocked" && a.state != L"waiting");
          if (!isWorking && !isDone) continue;
          TabCard c;
          c.working = isWorking;
          c.env = env;
          c.worktreeId = w.worktreeId;
          c.workspaceKind = w.workspaceKind;
          c.workspaceTitle = workspaceTitle;
          c.bot = botName;
          c.botId = botId;
          c.sessionId = a.orcaSessionId;
          std::wstring idPart = !a.orcaSessionId.empty()
                                    ? a.orcaSessionId
                                    : (!a.paneKey.empty() ? a.paneKey
                                                          : (w.worktreeId + L"#agent#" + std::to_wstring(j)));
          c.key = env + L"|" + idPart;
          c.title = firstLine(a.conversationName, 80);
          if (c.title.empty()) c.title = firstLine(a.taskTitle, 80);
          if (c.title.empty()) c.title = firstLine(a.prompt, 80);
          if (c.title.empty()) c.title = firstLine(a.displayName, 80);
          if (c.title.empty()) c.title = firstLine(a.lastAssistantMessage, 80);
          if (c.title.empty()) c.title = isWorking ? L10(L"工作中", L"Working") : L10(L"已结束", L"Finished");
          c.agentType = a.agentType;
          c.state = a.state;
          c.outcome = isWorking ? L"" : a.outcome;
          c.startedAt = a.stateStartedAt ? a.stateStartedAt : a.updatedAt;
          c.updatedAt = a.updatedAt ? a.updatedAt : a.stateStartedAt;
          c.prompt = cleanBody(a.prompt);
          c.body = cleanBody(a.lastAssistantMessage);
          if (isWorking) {
            if (!seenWork.insert(c.key).second) continue;
            workingTabs.push_back(std::move(c));
          } else {
            if (!seenDone.insert(c.key).second) continue;
            doneTabs.push_back(std::move(c));
          }
        }
      }
    }

    // Working tab bodies: worktree ps leaves lastAssistantMessage null while an agent is still working,
    // so read the conversation's newest assistant reply (cached briefly per session).
    {
      static std::map<std::wstring, std::pair<std::wstring, ULONGLONG>> replyCache;  // env|sid -> text, tick
      ULONGLONG nowTick = GetTickCount64();
      std::vector<size_t> needFetch;
      for (size_t i = 0; i < workingTabs.size(); i++) {
        TabCard& c = workingTabs[i];
        if (!c.body.empty() || c.sessionId.empty()) continue;
        auto it = replyCache.find(c.env + L"|" + c.sessionId);
        if (it != replyCache.end() && nowTick - it->second.second < 4000) {
          c.body = it->second.first;
          continue;
        }
        needFetch.push_back(i);
      }
      if (!needFetch.empty()) {
        std::vector<std::wstring> replies(needFetch.size());
        runParallel((int)needFetch.size(), [&](int k) {
          const TabCard& c = workingTabs[needFetch[(size_t)k]];
          std::vector<std::wstring> args = {L"agent", L"read", c.sessionId};
          if (c.env != L"local") {
            args.push_back(L"--environment");
            args.push_back(c.env);
          }
          args.push_back(L"--limit");
          args.push_back(L"100");
          args.push_back(L"--json");
          CliResult rr = runOrca(args, 8000);
          std::wstring text;
          if (rr.ok && !rr.timedOut && parseLatestAssistant(rr.out, text)) replies[(size_t)k] = cleanBody(text);
        });
        for (size_t k = 0; k < needFetch.size(); k++) {
          TabCard& c = workingTabs[needFetch[k]];
          c.body = replies[k];
          replyCache[c.env + L"|" + c.sessionId] = {c.body, nowTick};
        }
      }
      for (auto& c : workingTabs) {
        if (c.body.empty()) c.body = !c.prompt.empty() ? c.prompt : L10(L"正在回复…", L"Replying…");
      }
      for (auto& c : doneTabs) {
        if (c.body.empty()) c.body = !c.prompt.empty() ? c.prompt : L10(L"（暂无回复）", L"(no reply yet)");
      }
    }

    std::sort(unread.begin(), unread.end(), [](const UnreadRow& a, const UnreadRow& b) {
      return a.lastActivityAt > b.lastActivityAt;
    });
    // Diagnostic: log unread attribution only when the unread set/pick changes (no per-poll spam).
    {
      static std::wstring lastUnreadSig;
      static bool unreadSigInit = false;
      std::wstring sig;
      for (const auto& u : unread) {
        sig += u.key + L"|" + u.sessionId + L"|" + u.title + L"|" + u.pickBasis + L"\n";
      }
      if (!unreadSigInit || sig != lastUnreadSig) {
        unreadSigInit = true;
        lastUnreadSig = sig;
        if (unread.empty()) {
          logLine(L"unread pick none");
        } else {
          for (const auto& u : unread) {
            std::wstring sid = u.sessionId.size() > 8 ? u.sessionId.substr(0, 8) : u.sessionId;
            logLine(L"unread pick ws=" + firstLine(u.workspaceName, 40) + L" sid=" + (sid.empty() ? L"-" : sid) +
                    L" title=" + firstLine(u.title, 60) + L" basis=" + u.pickBasis);
          }
        }
      }
    }
    std::stable_sort(bots.begin(), bots.end(), [](const Bot& a, const Bot& b) {
      bool al = a.env == L"local", bl = b.env == L"local";
      if (al != bl) return al;
      return a.lastActivityAt > b.lastActivityAt;
    });
    auto byLocalThenRecent = [](const TabCard& a, const TabCard& b) {
      bool al = a.env == L"local", bl = b.env == L"local";
      if (al != bl) return al;
      return a.updatedAt > b.updatedAt;
    };
    std::stable_sort(workingTabs.begin(), workingTabs.end(), byLocalThenRecent);
    std::stable_sort(doneTabs.begin(), doneTabs.end(), byLocalThenRecent);

    std::wstring fastError;
    for (int i = 0; i < n; i++) {
      if (!envOk[(size_t)i]) {
        fastError = L10(L"部分数据不可用（环境连接失败）", L"Some data unavailable (environment connection failed)");
        break;
      }
    }
    std::vector<std::pair<std::wstring, bool>> health;
    health.emplace_back(L"local", envOk[0]);
    for (size_t i = 0; i < envs.size(); i++) health.emplace_back(envs[i], envOk[i + 1]);

    {
      AcquireSRWLockExclusive(&g_stateLock);
      G.bots = std::move(bots);
      G.agentNeeds = std::move(agentNeeds);
      G.unread = std::move(unread);
      G.workingTabs = std::move(workingTabs);
      G.doneTabs = std::move(doneTabs);
      G.envHealth = std::move(health);
      G.fastError = fastError;
      G.updatedFast = nowMs();
      ReleaseSRWLockExclusive(&g_stateLock);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
    waitCycle(0, 3000);
  }
  return 0;
}

// Runs a bot item-list call with one retry. Stale bots ("No bot named") and paused bots are logged to
// panel.log but never raise the red error strip.
template <typename ParseFn>
static bool runItemListWithRetry(const std::vector<std::wstring>& args, const Bot& b, const wchar_t* tag,
                                 std::wstring& errOut, ParseFn parse) {
  std::wstring e;
  for (int attempt = 0; attempt < 2; attempt++) {
    if (attempt > 0) Sleep(400);
    CliResult rr = runOrca(args, 12000);
    if (!rr.ok) {
      e = rr.err.empty() ? L10(L"无法运行 orca", L"Cannot run orca") : rr.err;
      continue;
    }
    if (rr.timedOut) {
      e = L10(L"Orca 响应超时", L"Orca timed out");
      continue;
    }
    e.clear();
    if (parse(rr.out, e)) return true;
    if (e.empty()) e = L10(L"orca 返回错误", L"orca returned an error");
  }
  if (containsCI(e, L"no bot named")) {
    logLine(std::wstring(tag) + L" skip stale bot " + b.name + L": " + firstLine(e, 100));
    return false;
  }
  logLine(std::wstring(tag) + L" fail " + b.name + L": " + firstLine(e, 100));
  if (!b.paused) errOut = e;
  return false;
}

static DWORD WINAPI slowPollThread(LPVOID) {
  for (;;) {
    {
      AcquireSRWLockExclusive(&g_wakeLock);
      bool stop = g_stop;
      ReleaseSRWLockExclusive(&g_wakeLock);
      if (stop) break;
    }

    std::vector<Bot> botsSnap;
    std::vector<std::pair<std::wstring, std::wstring>> chatTargets;
    {
      AcquireSRWLockExclusive(&g_stateLock);
      botsSnap = G.bots;
      std::set<std::wstring> seen;
      for (const auto& u : G.unread) {
        if (u.bot.empty()) continue;
        std::wstring k = u.env + L"|" + u.bot;
        if (seen.insert(k).second) chatTargets.emplace_back(u.env, u.bot);
      }
      ReleaseSRWLockExclusive(&g_stateLock);
    }
    if (botsSnap.empty()) {
      waitCycle(1, 1500);
      continue;
    }

    int nb = (int)botsSnap.size();
    int nc = (int)chatTargets.size();
    std::vector<std::vector<NeedItem>> perItems((size_t)nb);
    std::vector<std::map<std::wstring, std::wstring>> perChat((size_t)nc);
    std::vector<std::wstring> botErrs((size_t)nb);

    runParallel(nb + nc, [&](int idx) {
      if (idx < nb) {
        const Bot& b = botsSnap[(size_t)idx];
        std::vector<std::wstring> args = {L"bot", L"item", L"list", L"--bot", b.name};
        if (b.env != L"local") {
          args.push_back(L"--environment");
          args.push_back(b.env);
        }
        args.push_back(L"--status");
        args.push_back(L"needs-you");
        args.push_back(L"--limit");
        args.push_back(L"100");
        args.push_back(L"--json");
        runItemListWithRetry(args, b, L"slow", botErrs[(size_t)idx], [&](const std::wstring& out, std::wstring& e) {
          perItems[(size_t)idx].clear();
          return parseNeedsItems(out, b, perItems[(size_t)idx], e);
        });
      } else {
        int ci = idx - nb;
        const std::wstring& env = chatTargets[(size_t)ci].first;
        const std::wstring& name = chatTargets[(size_t)ci].second;
        std::vector<std::wstring> args = {L"bot", L"chats", L"--bot", name};
        if (env != L"local") {
          args.push_back(L"--environment");
          args.push_back(env);
        }
        args.push_back(L"--json");
        CliResult rr = runOrca(args, 12000);
        std::wstring preview;
        if (rr.ok && parseChatPreview(rr.out, preview) && !preview.empty()) {
          perChat[(size_t)ci][env + L"|" + name] = preview;
        }
      }
    });

    std::vector<NeedItem> items;
    for (auto& v : perItems) {
      for (auto& it : v) items.push_back(std::move(it));
    }
    std::sort(items.begin(), items.end(), [](const NeedItem& a, const NeedItem& b) {
      return a.updatedAt > b.updatedAt;
    });
    std::map<std::wstring, std::wstring> previews;
    for (auto& m : perChat) {
      for (auto& kv : m) previews[kv.first] = kv.second;
    }
    bool anyErr = false;
    for (auto& e : botErrs) {
      if (!e.empty()) { anyErr = true; break; }
    }

    {
      AcquireSRWLockExclusive(&g_stateLock);
      G.itemNeeds = std::move(items);
      G.chatPreview = std::move(previews);
      G.slowError = anyErr ? L10(L"部分待办读取失败", L"Some items failed to load") : L"";
      G.updatedSlow = nowMs();
      ReleaseSRWLockExclusive(&g_stateLock);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
    waitCycle(1, 9000);
  }
  return 0;
}

// Archive poll: every 60s, fetch every bot's full item list (--all --limit 100).
static DWORD WINAPI archivePollThread(LPVOID) {
  for (;;) {
    {
      AcquireSRWLockExclusive(&g_wakeLock);
      bool stop = g_stop;
      ReleaseSRWLockExclusive(&g_wakeLock);
      if (stop) break;
    }
    std::vector<Bot> botsSnap;
    {
      AcquireSRWLockExclusive(&g_stateLock);
      botsSnap = G.bots;
      ReleaseSRWLockExclusive(&g_stateLock);
    }
    if (botsSnap.empty()) {
      waitCycle(2, 1500);
      continue;
    }
    int nb = (int)botsSnap.size();
    std::vector<std::vector<ArchiveItem>> per((size_t)nb);
    std::vector<std::wstring> errs((size_t)nb);
    runParallel(nb, [&](int idx) {
      const Bot& b = botsSnap[(size_t)idx];
      std::vector<std::wstring> args = {L"bot", L"item", L"list", L"--bot", b.name};
      if (b.env != L"local") {
        args.push_back(L"--environment");
        args.push_back(b.env);
      }
      args.push_back(L"--all");
      args.push_back(L"--limit");
      args.push_back(L"100");
      args.push_back(L"--json");
      runItemListWithRetry(args, b, L"archive", errs[(size_t)idx], [&](const std::wstring& out, std::wstring& e) {
        per[(size_t)idx].clear();
        return parseArchiveItems(out, b, per[(size_t)idx], e);
      });
    });
    std::vector<ArchiveItem> all;
    for (auto& v : per) {
      for (auto& x : v) all.push_back(std::move(x));
    }
    std::sort(all.begin(), all.end(), [](const ArchiveItem& a, const ArchiveItem& b) {
      long long ta = a.closedAt > 0 ? a.closedAt : a.updatedAt;
      long long tb = b.closedAt > 0 ? b.closedAt : b.updatedAt;
      return ta > tb;
    });
    if (all.size() > 200) all.resize(200);
    bool anyErr = false;
    for (const auto& e : errs) {
      if (!e.empty()) {
        anyErr = true;
        break;
      }
    }
    {
      AcquireSRWLockExclusive(&g_stateLock);
      G.archive = std::move(all);
      G.archiveError = anyErr ? L10(L"部分已归档条目读取失败", L"Some archived items failed to load") : L"";
      G.archiveLoaded = true;
      G.updatedArchive = nowMs();
      ReleaseSRWLockExclusive(&g_stateLock);
    }
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
    waitCycle(2, 60000);
  }
  return 0;
}

// =====================================================================
// UI state, theme, fonts
// =====================================================================

enum PageId { PAGE_OVERVIEW = 0, PAGE_NEEDS = 1, PAGE_WORKING = 2, PAGE_BOTS = 3, PAGE_COUNT = 4 };

struct UiState {
  bool loaded = false;
  bool fastOk = true;
  std::vector<Bot> bots;
  std::vector<NeedItem> items;
  std::vector<NeedItem> agents;
  std::vector<UnreadRow> unread;
  std::vector<TabCard> workingTabs;
  std::vector<TabCard> doneTabs;  // finished tabs, unfiltered by age
  std::vector<ArchiveItem> archive;
  bool archiveLoaded = false;
  std::vector<std::pair<std::wstring, bool>> envHealth;
  std::map<std::wstring, std::wstring> chatPreview;
  std::wstring error;
  long long updatedAt = 0;
};

static UiState g_ui;

struct UiRow {
  enum Kind { Tiles, Updated, Sec, More, Need, Archive, Seg, Chips, Unread, WorkSeg, TabCard, ArcHeader, BotRow, Quiet, QuietCard, EmptyState, Skeleton, KindCount } kind = EmptyState;
  std::wstring key;
  int index = -1;
  int sub = 0;
  int y = 0;
  int h = 0;
};

static std::vector<UiRow> g_rows;
static std::vector<NeedItem> g_needsVisible;
static std::vector<ArchiveItem> g_archiveVisible;
static std::vector<UnreadRow> g_unreadVisible;
static std::vector<Bot> g_botsVisible;
static std::vector<TabCard> g_workTabsVisible;   // working tab cards (query-filtered)
static std::vector<TabCard> g_doneTabsVisible;   // finished tab cards (age- and query-filtered)
static int g_workSeg = 0;                        // 工作中 page capsule: 0 = 工作中, 1 = 已完成
static int g_archiveDays = 7;                    // 已完成 range: finished tabs active within N days
static int g_countNeeds = 0, g_countUnread = 0, g_countWorking = 0, g_countBots = 0, g_countArchive = 0, g_countPending = 0;
static int g_countArchiveTotal = 0;  // done + canceled total (unfiltered; used for empty-state wording)
static int g_countDoneTabs = 0;
static int g_todayDone = 0;
static int g_contentH = 0, g_maxScroll = 0, g_scrollY = 0;
static int g_clientW = 0, g_clientH = 0;
static int g_dpi = 96;
static int g_page = PAGE_OVERVIEW;
static int g_overviewExpanded = 0;  // bitmask of overview sections expanded inline (in-memory only)
static int overviewSectionBit(int section) { return (section >= 1 && section <= 4) ? (1 << (section - 1)) : 0; }
static bool overviewSectionExpanded(int section) { return (g_overviewExpanded & overviewSectionBit(section)) != 0; }
static int g_needsSeg = 0;       // 0 = 待处理 (four status sections), 1 = 已归档
static int g_archiveFilter = 0;  // 0 all, 1 done, 2 canceled
static std::vector<std::pair<int, int>> g_chipRanges;
static bool g_collapsed = false;
static bool g_dnd = false;
static bool g_soundOn = false;
static bool g_autoStart = false;   // 随 Orca 启动（Run 值带 --follow 的隐藏守护）
static bool g_followStateLoaded = false;
static HWND g_orcaHwnd = nullptr;
static bool g_orcaSeen = false;
static bool g_appBarRegistered = false;
static bool g_inAppBarPos = false;
static RECT g_lastAppBarRc{0, 0, 0, 0};
static UINT g_msgTaskbarCreated = 0;

static std::wstring g_query;
static std::wstring g_hoverKey;
static std::wstring g_selectedKey;
static int g_hoverBtn = 0;   // 1 close, 2 pin, 3 refresh, 4 fold
static int g_hoverTab = -1;
static bool g_topmost = true;
static bool g_dragThumb = false;
static int g_dragStartY = 0, g_dragStartScroll = 0;
static bool g_mouseTracked = false;
static std::map<std::wstring, ULONGLONG> g_hideUnread;  // key -> expiry tick
static std::wstring g_toast;
static ULONGLONG g_toastUntil = 0;
static std::wstring g_notify;
static ULONGLONG g_notifyUntil = 0;
static int g_notifyTargetPage = -1;
static bool g_notifyOpenUnread = false;  // banner targets overview with the unread section expanded
static RECT g_notifyRect{0, 0, 0, 0};
static RECT g_arcPillRect{0, 0, 0, 0};
static int g_tickCount = 0;

// Auto-update state (UI thread owns g_updateNextAuto; busy/pending are shared with the update worker).
static volatile LONG g_updateBusy = 0;
static volatile LONG g_updateManualPending = 0;
static ULONGLONG g_updateNextAuto = 0;
static const ULONGLONG kUpdateFirstDelayMs = 12000;                    // first automatic check ~12s after start
static const ULONGLONG kUpdateIntervalMs = 6ULL * 3600ULL * 1000ULL;   // then every 6 hours

static HWND g_searchEdit = nullptr;
static WNDPROC g_oldEditProc = nullptr;
static bool g_placeholderActive = true;
static bool g_editFocused = false;
static const wchar_t* placeholderText() { return L10(L"搜索全部页面", L"Search all pages"); }

static Appearance g_app;
static bool g_themeReady = false;
static uint64_t g_appStamp = 0;
static double g_zoom = 1.0;
static std::wstring g_face = L"Microsoft YaHei UI";

struct Theme {
  COLORREF bg, card, cardHover, cardSel, inputBg;
  COLORREF border, borderHover, borderSel;
  COLORREF text, textSoft, muted, dim, section;
  COLORREF primary, primaryFg;
  COLORREF green, amber, blue, red, purple;
  COLORREF errFg, scrollThumb;
  COLORREF toastBg, toastFg;
  COLORREF logoBg, logoFg;
};
static Theme g_th{};

static HFONT g_fTitle = nullptr, g_fTab = nullptr, g_fTabActive = nullptr;
static HFONT g_fStatNum = nullptr, g_fStatLabel = nullptr, g_fSection = nullptr;
static HFONT g_fItemTitle = nullptr, g_fItemSub = nullptr, g_fMeta = nullptr;
static HFONT g_fBotName = nullptr, g_fBotStatus = nullptr;
static HFONT g_fEmptyTitle = nullptr, g_fEmptyHint = nullptr, g_fToast = nullptr, g_fBadge = nullptr;
static HFONT g_fIcons = nullptr, g_fIconsMini = nullptr, g_fEdit = nullptr;
static HBRUSH g_bgBrush = nullptr, g_editBrush = nullptr;

static const int TIMER_TICK = 1;
static const int TIMER_RECONCILE = 2;
static const int TIMER_ORCAWATCH = 3;
static const int TIMER_ORCAFIT = 4;
static const int TIMER_UPDATEQUIT = 5;
static const int ID_EDIT = 101;

static void applyAppBarPos();
static HWND findOrcaMainWindow();

static inline int S(int v) { return (int)llround((double)v * g_dpi * g_zoom / 96.0); }

static std::wstring envLabel(const std::wstring& env) {
  return env == L"local" ? L10(L"本机", L"Local") : env;
}

static void buildTheme(bool dark) {
  Theme t{};
  if (dark) {
    t.bg = HEXC(0x0a0a0a);
    t.card = HEXC(0x171717);
    t.cardHover = HEXC(0x1f1f1f);
    t.cardSel = HEXC(0x262626);
    t.inputBg = HEXC(0x111111);
    t.border = HEXC(0x262626);
    t.borderHover = HEXC(0x3a3a3a);
    t.borderSel = HEXC(0x525252);
    t.text = HEXC(0xf0f0f0);
    t.textSoft = HEXC(0xd6d6d6);
    t.muted = HEXC(0xacacac);
    t.dim = HEXC(0x8c8c8c);
    t.section = HEXC(0x9a9a9a);
    t.primary = HEXC(0xe5e5e5);
    t.primaryFg = HEXC(0x171717);
    t.green = HEXC(0x5fd08a);
    t.amber = HEXC(0xe6b25c);
    t.blue = HEXC(0x74a5f7);
    t.red = HEXC(0xf27b72);
    t.purple = HEXC(0xb392f0);
    t.errFg = HEXC(0xf27b72);
    t.scrollThumb = HEXC(0x3a3a3a);
    t.logoBg = HEXC(0xf0f0f0);
    t.logoFg = HEXC(0x171717);
  } else {
    t.bg = HEXC(0xffffff);
    t.card = HEXC(0xffffff);
    t.cardHover = HEXC(0xf7f7f7);
    t.cardSel = HEXC(0xf0f0f0);
    t.inputBg = HEXC(0xffffff);
    t.border = HEXC(0xe5e5e5);
    t.borderHover = HEXC(0xd4d4d4);
    t.borderSel = HEXC(0xa1a1a1);
    t.text = HEXC(0x0a0a0a);
    t.textSoft = HEXC(0x262626);
    t.muted = HEXC(0x5c5c5c);
    t.dim = HEXC(0x737373);
    t.section = HEXC(0x525252);
    t.primary = HEXC(0x171717);
    t.primaryFg = HEXC(0xfafafa);
    t.green = HEXC(0x17794a);
    t.amber = HEXC(0xa55f0a);
    t.blue = HEXC(0x2f62d0);
    t.red = HEXC(0xc0392b);
    t.purple = HEXC(0x7048c8);
    t.errFg = HEXC(0xb42318);
    t.scrollThumb = HEXC(0xc8c8c8);
    t.logoBg = HEXC(0x171717);
    t.logoFg = HEXC(0xfafafa);
  }
  t.toastBg = t.primary;
  t.toastFg = t.primaryFg;
  g_th = t;
}

static UINT queryDpiForWindow(HWND h) {
  typedef UINT(WINAPI * GetDpiForWindowFn)(HWND);
  static GetDpiForWindowFn fn = (GetDpiForWindowFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
  if (fn && h) {
    UINT d = fn(h);
    if (d) return d;
  }
  HDC dc = GetDC(nullptr);
  UINT d = dc ? (UINT)GetDeviceCaps(dc, LOGPIXELSX) : 96;
  if (dc) ReleaseDC(nullptr, dc);
  return d ? d : 96;
}

static int CALLBACK enumFontCb(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) {
  *(bool*)lp = true;
  return 0;
}

static bool fontExists(const std::wstring& face) {
  if (face.empty()) return false;
  HDC dc = GetDC(nullptr);
  if (!dc) return false;
  LOGFONTW lf{};
  wcsncpy(lf.lfFaceName, face.c_str(), LF_FACESIZE - 1);
  lf.lfCharSet = DEFAULT_CHARSET;
  bool found = false;
  EnumFontFamiliesExW(dc, &lf, enumFontCb, (LPARAM)&found, 0);
  ReleaseDC(nullptr, dc);
  return found;
}

static std::wstring resolveFace(const std::wstring& requested) {
  if (!requested.empty() && fontExists(requested)) return requested;
  if (fontExists(L"Microsoft YaHei UI")) return L"Microsoft YaHei UI";
  if (fontExists(L"Segoe UI")) return L"Segoe UI";
  return L"Microsoft YaHei UI";
}

static HFONT makeFontFace(const wchar_t* face, int px, int weight) {
  return CreateFontW(-S(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

static HFONT makeFont(int px, int weight) {
  return makeFontFace(g_face.c_str(), px, weight);
}

static void createFonts() {
  HFONT* fonts[] = {&g_fTitle, &g_fTab, &g_fTabActive, &g_fStatNum, &g_fStatLabel, &g_fSection,
                    &g_fItemTitle, &g_fItemSub, &g_fMeta, &g_fBotName, &g_fBotStatus, &g_fEmptyTitle,
                    &g_fEmptyHint, &g_fToast, &g_fBadge, &g_fIcons, &g_fIconsMini, &g_fEdit};
  for (HFONT* f : fonts) {
    if (*f) {
      DeleteObject(*f);
      *f = nullptr;
    }
  }
  g_fTitle = makeFont(13, FW_SEMIBOLD);
  g_fTab = makeFont(12, FW_NORMAL);
  g_fTabActive = makeFont(12, FW_SEMIBOLD);
  g_fStatNum = makeFont(21, FW_SEMIBOLD);
  g_fStatLabel = makeFont(11, FW_NORMAL);
  g_fSection = makeFont(11, FW_SEMIBOLD);
  g_fItemTitle = makeFont(13, FW_SEMIBOLD);
  g_fItemSub = makeFont(12, FW_NORMAL);
  g_fMeta = makeFont(11, FW_NORMAL);
  g_fBotName = makeFont(13, FW_NORMAL);
  g_fBotStatus = makeFont(11, FW_NORMAL);
  g_fEmptyTitle = makeFont(13, FW_SEMIBOLD);
  g_fEmptyHint = makeFont(11, FW_NORMAL);
  g_fToast = makeFont(12, FW_NORMAL);
  g_fBadge = makeFont(10, FW_NORMAL);
  g_fIcons = makeFontFace(L"Segoe MDL2 Assets", 13, FW_NORMAL);
  g_fIconsMini = makeFontFace(L"Segoe MDL2 Assets", 15, FW_NORMAL);
  g_fEdit = makeFont(13, FW_NORMAL);
}

// =====================================================================
// Painting helpers
// =====================================================================

static void drawText(HDC dc, const std::wstring& s, RECT r, HFONT f, COLORREF color, UINT flags) {
  if (s.empty() || !f) return;
  HGDIOBJ of = SelectObject(dc, f);
  SetTextColor(dc, color);
  SetBkMode(dc, TRANSPARENT);
  DrawTextW(dc, s.c_str(), (int)s.size(), &r, flags | DT_NOPREFIX);
  SelectObject(dc, of);
}

static void drawGlyphFont(HDC dc, HFONT font, const wchar_t* glyph, RECT r, COLORREF color) {
  if (!font) return;
  HGDIOBJ of = SelectObject(dc, font);
  SetTextColor(dc, color);
  SetBkMode(dc, TRANSPARENT);
  DrawTextW(dc, glyph, -1, &r, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_NOPREFIX);
  SelectObject(dc, of);
}

static void drawGlyph(HDC dc, const wchar_t* glyph, RECT r, COLORREF color) {
  drawGlyphFont(dc, g_fIcons, glyph, r, color);
}

static int textW(HDC dc, const std::wstring& s, HFONT f) {
  if (s.empty() || !f) return 0;
  HGDIOBJ of = SelectObject(dc, f);
  SIZE sz{};
  GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz);
  SelectObject(dc, of);
  return sz.cx;
}

static void fillColor(HDC dc, RECT r, COLORREF c) {
  HBRUSH br = CreateSolidBrush(c);
  FillRect(dc, &r, br);
  DeleteObject(br);
}

static void drawRoundRect(HDC dc, RECT r, int radius, COLORREF fill, COLORREF border, bool hasBorder) {
  if (r.right <= r.left || r.bottom <= r.top) return;
  HBRUSH br = CreateSolidBrush(fill);
  HPEN pen = hasBorder ? CreatePen(PS_SOLID, 1, border) : nullptr;
  HGDIOBJ ob = SelectObject(dc, br);
  HGDIOBJ op = SelectObject(dc, hasBorder ? pen : GetStockObject(NULL_PEN));
  RoundRect(dc, r.left, r.top, r.right, r.bottom, radius * 2, radius * 2);
  SelectObject(dc, ob);
  SelectObject(dc, op);
  DeleteObject(br);
  if (hasBorder && pen) DeleteObject(pen);
}

static void drawDot(HDC dc, int cx, int cy, int r, COLORREF c) {
  if (r < 1) r = 1;
  HBRUSH br = CreateSolidBrush(c);
  HGDIOBJ ob = SelectObject(dc, br);
  HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
  Ellipse(dc, cx - r, cy - r, cx + r + 1, cy + r + 1);
  SelectObject(dc, ob);
  SelectObject(dc, op);
  DeleteObject(br);
}

// Minimal mark: rounded square with three dotted lines (matches app.ico).
static void drawLogoVector(HDC dc, RECT box, COLORREF bg, COLORREF fg) {
  int size = box.right - box.left;
  if (size <= 0) return;
  int radius = (int)llround(size * 0.225);
  drawRoundRect(dc, box, radius, bg, 0, false);
  int t = (int)llround(size * 0.075);
  if (t < 2) t = 2;
  int dotR = (int)llround(size * 0.058);
  if (dotR < 1) dotR = 1;
  int dotX = box.left + (int)llround(size * 0.30);
  int x0 = box.left + (int)llround(size * 0.435);
  int x1 = box.left + (int)llround(size * 0.75);
  HBRUSH br = CreateSolidBrush(fg);
  HGDIOBJ ob = SelectObject(dc, br);
  HGDIOBJ op = SelectObject(dc, GetStockObject(NULL_PEN));
  const double rows[3] = {0.32, 0.5, 0.68};
  for (double f : rows) {
    int cy = box.top + (int)llround(size * f);
    Ellipse(dc, dotX - dotR, cy - dotR, dotX + dotR + 1, cy + dotR + 1);
    RECT bar{x0, cy - t / 2, x1, cy - t / 2 + t};
    if (bar.bottom <= bar.top) bar.bottom = bar.top + 1;
    RoundRect(dc, bar.left, bar.top, bar.right, bar.bottom, t, t);
  }
  SelectObject(dc, ob);
  SelectObject(dc, op);
  DeleteObject(br);
}

// ---- Agent icons: PNGs embedded as RCDATA (see app.rc), drawn via GDI+ ----
static ULONG_PTR g_gdiplusToken = 0;
static bool g_gdiplusReady = false;

static void initGdiplus() {
  if (g_gdiplusReady) return;
  Gdiplus::GdiplusStartupInput in;
  if (Gdiplus::GdiplusStartup(&g_gdiplusToken, &in, nullptr) == Gdiplus::Ok) g_gdiplusReady = true;
}

// Maps an agent type to its embedded icon resource. Mirrors Orca's AgentIcon.tsx: inline glyphs for the
// main CLIs, colour favicons for the rest (dsb → dsh, qoder-cn → qoder). tint = recolour a white glyph
// with the theme's text colour.
// Resource ids for the PNGs embedded as RCDATA (see app.rc; numeric ids because windres rejects
// string-named RCDATA entries). Keep in sync with app.rc.
static int agentIconResId(const std::wstring& name) {
  static const wchar_t* const kNames[] = {
      L"amp", L"ante", L"antigravity", L"aug", L"autohand", L"cline", L"codebuddy", L"codebuff",
      L"command-code", L"continue", L"copilot", L"crush", L"cursor", L"devin", L"droid", L"dsh",
      L"freebuff", L"gemini", L"glyph-aider", L"glyph-claude", L"glyph-codex", L"glyph-copilot",
      L"glyph-droid", L"glyph-grok", L"glyph-kilo", L"glyph-omp", L"glyph-opencode", L"glyph-pi",
      L"goose", L"grok", L"hermes", L"jcode", L"kilo", L"kimi", L"kiro", L"mimo-code",
      L"minimax-code", L"mistral-vibe", L"muse", L"openclaude", L"openclaw", L"opencode",
      L"prime-agent", L"qoder-cn", L"qoder", L"qwen-code", L"reasonix", L"rovo", L"trae", L"zcode",
  };
  const int n = (int)(sizeof(kNames) / sizeof(kNames[0]));
  for (int i = 0; i < n; i++) {
    if (name == kNames[i]) return 101 + i;
  }
  return 0;
}

static bool resolveAgentIcon(const std::wstring& agentType, std::wstring& resName, bool& tint) {
  std::wstring a = toLower(trim(agentType));
  if (a.empty()) return false;
  tint = false;
  auto glyph = [&](const wchar_t* name, bool t) {
    resName = name;
    tint = t;
    return true;
  };
  if (a == L"claude" || a == L"claude-agent-teams") return glyph(L"glyph-claude", false);
  if (a == L"codex") return glyph(L"glyph-codex", true);
  if (a == L"droid") return glyph(L"glyph-droid", false);
  if (a == L"pi") return glyph(L"glyph-pi", true);
  if (a == L"omp") return glyph(L"glyph-omp", false);
  if (a == L"aider") return glyph(L"glyph-aider", true);
  if (a == L"kilo") return glyph(L"glyph-kilo", false);
  if (a == L"copilot") return glyph(L"glyph-copilot", true);
  if (a == L"grok") return glyph(L"glyph-grok", true);
  if (a == L"opencode" || a == L"opencode2") return glyph(L"glyph-opencode", true);
  std::wstring fav = a;
  if (fav == L"dsb") fav = L"dsh";
  if (fav == L"qoder-cn") fav = L"qoder";
  if (agentIconResId(fav) != 0) {
    resName = fav;
    return true;
  }
  return false;
}

static Gdiplus::Bitmap* loadAgentIconBitmap(const std::wstring& resName) {
  static std::map<std::wstring, Gdiplus::Bitmap*> cache;
  auto it = cache.find(resName);
  if (it != cache.end()) return it->second;
  Gdiplus::Bitmap* bmp = nullptr;
  HMODULE mod = GetModuleHandleW(nullptr);
  int rid = agentIconResId(resName);
  HRSRC hr = rid ? FindResourceW(mod, MAKEINTRESOURCEW(rid), RT_RCDATA) : nullptr;
  if (hr) {
    DWORD size = SizeofResource(mod, hr);
    HGLOBAL hg = LoadResource(mod, hr);
    const void* data = hg ? LockResource(hg) : nullptr;
    if (data && size > 0) {
      HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, size);
      if (mem) {
        void* p = GlobalLock(mem);
        if (p) {
          memcpy(p, data, size);
          GlobalUnlock(mem);
          IStream* stream = nullptr;
          if (SUCCEEDED(CreateStreamOnHGlobal(mem, TRUE, &stream)) && stream) {
            initGdiplus();
            if (g_gdiplusReady) {
              bmp = new Gdiplus::Bitmap(stream, FALSE);
              if (bmp->GetLastStatus() != Gdiplus::Ok) {
                delete bmp;
                bmp = nullptr;
              }
            }
            stream->Release();  // also frees mem
          } else {
            GlobalFree(mem);
          }
        } else {
          GlobalFree(mem);
        }
      }
    }
  }
  cache[resName] = bmp;
  return bmp;
}

static void drawAgentIcon(HDC dc, const std::wstring& agentType, RECT box, COLORREF fallbackText, COLORREF badgeBg) {
  int w = box.right - box.left, h = box.bottom - box.top;
  if (w <= 0 || h <= 0) return;
  std::wstring resName;
  bool tint = false;
  Gdiplus::Bitmap* bmp = resolveAgentIcon(agentType, resName, tint) ? loadAgentIconBitmap(resName) : nullptr;
  if (bmp) {
    Gdiplus::Graphics g(dc);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
    if (tint) {
      Gdiplus::Color c(GetRValue(g_th.textSoft), GetGValue(g_th.textSoft), GetBValue(g_th.textSoft));
      Gdiplus::ColorMatrix m = {};
      m.m[0][0] = c.GetR() / 255.0f;
      m.m[1][1] = c.GetG() / 255.0f;
      m.m[2][2] = c.GetB() / 255.0f;
      m.m[3][3] = 1.0f;
      m.m[4][4] = 1.0f;
      Gdiplus::ImageAttributes ia;
      ia.SetColorMatrix(&m, Gdiplus::ColorMatrixFlagsDefault, Gdiplus::ColorAdjustTypeBitmap);
      g.DrawImage(bmp, Gdiplus::Rect(box.left, box.top, w, h), 0, 0, (int)bmp->GetWidth(), (int)bmp->GetHeight(),
                  Gdiplus::UnitPixel, &ia);
    } else {
      g.DrawImage(bmp, Gdiplus::Rect(box.left, box.top, w, h), 0, 0, (int)bmp->GetWidth(), (int)bmp->GetHeight(),
                  Gdiplus::UnitPixel);
    }
    return;
  }
  // Letter badge fallback (Orca's AgentLetterIcon).
  drawRoundRect(dc, box, S(3), badgeBg, 0, false);
  std::wstring letter = agentType.empty() ? L"?" : agentType.substr(0, 1);
  if (letter[0] >= L'a' && letter[0] <= L'z') letter[0] = (wchar_t)(letter[0] - L'a' + L'A');
  drawText(dc, letter, box, g_fBadge, fallbackText, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
}

// =====================================================================
// Layout
// =====================================================================

struct Metrics {
  int W = 0, H = 0;
  int pad = 0;
  int headerH = 0;
  int tabTop = 0, tabH = 0, tabPillH = 0;
  int searchLeft = 0, searchTop = 0, searchH = 0, searchW = 0;
  int errTop = 0, errH = 0;
  int listTop = 0, listBottom = 0;
  int statusTop = 0, statusH = 0;
};

static Metrics calcMetrics(int W, int H) {
  Metrics m;
  m.W = W;
  m.H = H;
  m.pad = S(12);
  m.headerH = S(34);
  m.tabTop = m.headerH;
  m.tabH = S(36);
  m.tabPillH = S(28);
  m.searchLeft = m.pad;
  m.searchTop = m.tabTop + m.tabH + S(2);
  m.searchH = S(30);
  m.searchW = W - 2 * m.pad;
  m.errTop = m.searchTop + m.searchH + S(4);
  // The red strip reports 待办/留档 read problems; it is only meaningful on pages that show that data.
  bool showErr = !g_ui.error.empty() && (g_page == PAGE_OVERVIEW || g_page == PAGE_NEEDS || g_page == PAGE_BOTS);
  m.errH = showErr ? S(20) : 0;
  m.listTop = m.searchTop + m.searchH + S(8) + m.errH;
  m.statusH = S(22);
  m.statusTop = H - m.statusH;
  m.listBottom = m.statusTop - S(2);
  return m;
}

static std::wstring archiveStatusLabel(const std::wstring& st) {
  if (st == L"needs_you") return L10(L"需要我", L"Needs you");
  if (st == L"in_progress") return L10(L"进行中", L"In progress");
  if (st == L"waiting") return L10(L"等待中", L"Waiting");
  if (st == L"done") return L10(L"已完成", L"Done");
  if (st == L"canceled") return L10(L"已取消", L"Cancelled");
  if (st == L"planned") return L10(L"已计划", L"Planned");
  return st;
}

static COLORREF archiveStatusColor(const std::wstring& st) {
  if (st == L"needs_you") return g_th.amber;
  if (st == L"in_progress") return g_th.blue;
  if (st == L"waiting") return g_th.purple;
  if (st == L"done") return g_th.green;
  if (st == L"canceled") return g_th.muted;
  return g_th.dim;
}

static bool isTodayLocal(long long ms) {
  if (ms <= 0) return false;
  time_t t = (time_t)(ms / 1000);
  time_t n = time(nullptr);
  struct tm a {}, b {};
  struct tm* pa = localtime(&t);
  if (!pa) return false;
  a = *pa;
  struct tm* pb = localtime(&n);
  if (!pb) return false;
  b = *pb;
  return a.tm_year == b.tm_year && a.tm_yday == b.tm_yday;
}

static int segAt(int x, const Metrics& m) {
  int l = m.pad + S(3), r = m.W - m.pad - S(3);
  if (x < l || x >= r) return -1;
  int mid = (l + r) / 2;
  return x < mid ? 0 : 1;
}

static const wchar_t* archiveChipLabel(int i) {
  static const wchar_t* zh[3] = {L"全部", L"已完成", L"已取消"};
  static const wchar_t* en[3] = {L"All", L"Done", L"Cancelled"};
  return g_lang == 1 ? en[i] : zh[i];
}
static const wchar_t* chipLabel(int i) { return archiveChipLabel(i); }
static const wchar_t* kArchiveStatusByChip[3] = {L"", L"done", L"canceled"};
// 待处理 segment sections, top to bottom: 需要你 → 进行中 → 已计划 → 等待中.
static const wchar_t* kPendingSectionStatus[4] = {L"needs_you", L"in_progress", L"planned", L"waiting"};

static std::wstring archiveRangeText() {
  return g_lang == 1 ? (L"Last " + std::to_wstring(g_archiveDays) + L" days")
                     : (L"近 " + std::to_wstring(g_archiveDays) + L" 天");
}
static int archiveRangePillW(HDC dc) {
  int tw = (dc && g_fMeta) ? textW(dc, archiveRangeText(), g_fMeta) : S(42);
  return S(10) + tw + S(3) + S(14) + S(8);
}

static void rebuildChipRanges(const Metrics& m) {
  g_chipRanges.clear();
  if (g_needsSeg != 1) return;  // chips exist only on the 已归档 segment
  HDC dc = g_hwnd ? GetDC(g_hwnd) : nullptr;
  int x = m.pad;
  int right = m.W - m.pad - archiveRangePillW(dc) - S(6);  // leave room for the range pill
  for (int i = 0; i < 3; i++) {
    int tw = (dc && g_fMeta) ? textW(dc, chipLabel(i), g_fMeta) : S(22);
    int w = tw + S(10);
    if (x + w > right) w = std::max(0, right - x);
    g_chipRanges.emplace_back(x, x + w);
    x += w + S(3);
  }
  if (dc) ReleaseDC(g_hwnd, dc);
}

static int chipAt(int x) {
  for (int i = 0; i < (int)g_chipRanges.size(); i++) {
    if (x >= g_chipRanges[(size_t)i].first && x < g_chipRanges[(size_t)i].second) return i;
  }
  return -1;
}

static int workSegAt(int x, const Metrics& m) {
  int right = m.W - m.pad;
  if (g_workSeg == 1 && g_arcPillRect.right > g_arcPillRect.left) right = g_arcPillRect.left - S(8);
  int l = m.pad + S(3), r = right - S(3);
  if (x < l || x >= r) return -1;
  int mid = (l + r) / 2;
  return x < mid ? 0 : 1;
}

// Flat tab card geometry (logical px): top pad 10, line 1 20, gap 4, body lines × 18, gap 8, footer 16, bottom pad 9.
static int tabCardLineH() { return S(18); }
static int tabCardHeight(int bodyLines) {
  return S(10) + S(20) + S(4) + bodyLines * tabCardLineH() + S(8) + S(16) + S(9);
}
static int tabCardContentW(const Metrics& m) {
  return (m.W - 2 * m.pad) - S(29) - S(12);
}

// Wraps a card body into at most maxLines lines; when it does not fit, cuts it at a character boundary and
// appends an ellipsis. Fills c.bodyShow and c.lines for the given content width.
static void layoutTabCardBody(HDC dc, TabCard& c, int contentW, int maxLines) {
  c.lines = 1;
  c.bodyShow = c.body;
  if (!dc || !g_fItemSub || c.body.empty() || contentW <= 0) return;
  HGDIOBJ of = SelectObject(dc, g_fItemSub);
  TEXTMETRICW tm{};
  GetTextMetricsW(dc, &tm);
  int lh = tm.tmHeight > 0 ? tm.tmHeight : S(16);
  auto measure = [&](const std::wstring& t) -> int {
    RECT r{0, 0, contentW, 0};
    DrawTextW(dc, t.c_str(), (int)t.size(), &r, DT_CALCRECT | DT_WORDBREAK | DT_EDITCONTROL | DT_NOPREFIX);
    return r.bottom - r.top;
  };
  int full = measure(c.body);
  if (full <= maxLines * lh + 1) {
    int lines = (full + lh - 1) / lh;
    if (lines < 1) lines = 1;
    if (lines > maxLines) lines = maxLines;
    c.lines = lines;
  } else {
    std::wstring ell = L"…";
    size_t lo = 0, hi = c.body.size();
    while (lo < hi) {
      size_t mid = (lo + hi + 1) / 2;
      std::wstring t = c.body.substr(0, mid) + ell;
      if (measure(t) <= maxLines * lh + 1) lo = mid;
      else hi = mid - 1;
    }
    if (lo > 0 && lo < c.body.size() && c.body[lo - 1] >= 0xD800 && c.body[lo - 1] <= 0xDBFF) lo--;
    std::wstring head = c.body.substr(0, lo);
    while (!head.empty() && head.back() == L' ') head.pop_back();
    c.bodyShow = head + ell;
    c.lines = maxLines;
  }
  SelectObject(dc, of);
}

static void headerButtons(int W, int headerH, RECT* closeR, RECT* pinR, RECT* refreshR, RECT* foldR = nullptr) {
  int bsz = S(24);
  int by = (headerH - bsz) / 2;
  RECT c{W - S(12) - bsz, by, W - S(12), by + bsz};
  RECT p{W - S(12) - bsz * 2 - S(2), by, W - S(12) - bsz - S(2), by + bsz};
  RECT r{W - S(12) - bsz * 3 - S(4), by, W - S(12) - bsz * 2 - S(4), by + bsz};
  RECT f{W - S(12) - bsz * 4 - S(6), by, W - S(12) - bsz * 3 - S(6), by + bsz};
  if (closeR) *closeR = c;
  if (pinR) *pinR = p;
  if (refreshR) *refreshR = r;
  if (foldR) *foldR = f;
}

static bool ptIn(const RECT& r, int x, int y) {
  return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

static int buttonAt(int x, int y, int W, int headerH) {
  RECT c, p, r, f;
  headerButtons(W, headerH, &c, &p, &r, &f);
  if (ptIn(c, x, y)) return 1;
  if (ptIn(p, x, y)) return 2;
  if (ptIn(r, x, y)) return 3;
  if (ptIn(f, x, y)) return 4;
  return 0;
}

struct ScrollInfo {
  bool visible = false;
  RECT track{};
  RECT thumb{};
};

static ScrollInfo scrollInfo(const Metrics& m, int H) {
  (void)H;
  ScrollInfo si;
  int listH = m.listBottom - m.listTop;
  if (g_maxScroll <= 0 || listH <= 0) return si;
  si.visible = true;
  si.track = {m.W - S(8), m.listTop + S(2), m.W - S(3), m.listBottom - S(2)};
  int trackH = si.track.bottom - si.track.top;
  int thumbH = (int)((long long)trackH * listH / (g_contentH > 0 ? g_contentH : 1));
  int minH = S(26);
  if (thumbH < minH) thumbH = minH;
  if (thumbH > trackH) thumbH = trackH;
  int scrollable = trackH - thumbH;
  int ty = si.track.top;
  if (g_maxScroll > 0 && scrollable > 0) {
    ty += (int)((long long)scrollable * g_scrollY / g_maxScroll);
  }
  si.thumb = {si.track.left, ty, si.track.right, ty + thumbH};
  return si;
}

static int rowAt(int x, int y) {
  if (!g_hwnd) return -1;
  RECT rc;
  GetClientRect(g_hwnd, &rc);
  Metrics m = calcMetrics(rc.right, rc.bottom);
  if (y < m.listTop || y >= m.listBottom) return -1;
  if (x < 0 || x >= rc.right) return -1;
  int cy = y - m.listTop + g_scrollY;
  for (size_t i = 0; i < g_rows.size(); i++) {
    const UiRow& r = g_rows[i];
    if (cy >= r.y && cy < r.y + r.h) return (int)i;
  }
  return -1;
}

static void positionControls() {
  if (!g_searchEdit) return;
  Metrics m = calcMetrics(g_clientW, g_clientH);
  int ex = m.searchLeft + S(29);
  int ey = m.searchTop + (m.searchH - S(22)) / 2;
  int ew = m.searchLeft + m.searchW - S(10) - ex;
  if (ew < S(20)) ew = S(20);
  MoveWindow(g_searchEdit, ex, ey, ew, S(22), TRUE);
}

static void clampScroll() {
  if (g_scrollY > g_maxScroll) g_scrollY = g_maxScroll;
  if (g_scrollY < 0) g_scrollY = 0;
}

static void showToast(const std::wstring& s, ULONGLONG ms = 2200) {
  g_toast = s;
  g_toastUntil = GetTickCount64() + ms;
  if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

static ArchiveItem archiveFromNeed(const NeedItem& n) {
  ArchiveItem a;
  a.status = L"needs_you";
  a.env = n.env;
  a.bot = n.bot;
  a.botId = n.botId;
  a.uid = n.uid;
  a.number = n.number;
  a.title = n.title;
  a.question = n.question;
  a.updatedAt = n.updatedAt;
  a.key = n.env + L"|" + n.uid;
  a.isAgent = n.isAgent;
  if (n.isAgent) {
    a.agentState = n.state;
    a.sessionId = n.sessionId;
    a.worktreeId = n.worktreeId;
    a.workspaceKind = n.workspaceKind;
  }
  return a;
}

static void RebuildLayout() {
  if (!g_hwnd) return;
  RECT rc;
  GetClientRect(g_hwnd, &rc);
  int W = rc.right, H = rc.bottom;
  Metrics m = calcMetrics(W, H);
  rebuildChipRanges(m);

  ULONGLONG now = GetTickCount64();
  for (auto it = g_hideUnread.begin(); it != g_hideUnread.end();) {
    if (now >= it->second) it = g_hideUnread.erase(it);
    else ++it;
  }

  // Combined, unfiltered sets (for totals)
  std::vector<NeedItem> needsAll;
  needsAll.reserve(g_ui.items.size() + g_ui.agents.size());
  for (const auto& it : g_ui.items) needsAll.push_back(it);
  for (const auto& it : g_ui.agents) needsAll.push_back(it);
  std::sort(needsAll.begin(), needsAll.end(), [](const NeedItem& a, const NeedItem& b) {
    return a.updatedAt > b.updatedAt;
  });

  std::vector<UnreadRow> unreadAll;
  for (const auto& u : g_ui.unread) {
    if (g_hideUnread.count(u.key)) continue;
    UnreadRow c = u;
    if (c.preview.empty()) {
      auto pit = g_ui.chatPreview.find(c.env + L"|" + c.bot);
      if (pit != g_ui.chatPreview.end()) c.preview = pit->second;
    }
    unreadAll.push_back(std::move(c));
  }

  std::set<std::wstring> needsBotKey;
  for (const auto& it : needsAll) {
    if (!it.bot.empty()) needsBotKey.insert(it.env + L"|" + it.bot);
  }
  std::vector<Bot> botsAll = g_ui.bots;
  for (auto& b : botsAll) b.hasNeeds = needsBotKey.count(b.env + L"|" + b.name) > 0;

  // needs_you display set: the 9s needs-you poll (items + blocked/waiting agents) is freshest;
  // archive items with status needs_you fill in anything the 9s poll has not caught yet (deduped).
  std::vector<ArchiveItem> needsYou;
  {
    std::set<std::wstring> seen;
    for (const auto& n : needsAll) {
      needsYou.push_back(archiveFromNeed(n));
      if (!n.isAgent) seen.insert(n.env + L"|" + n.uid);
    }
    for (const auto& a : g_ui.archive) {
      if (a.status != L"needs_you") continue;
      if (!seen.insert(a.env + L"|" + a.uid).second) continue;
      needsYou.push_back(a);
    }
    std::sort(needsYou.begin(), needsYou.end(), [](const ArchiveItem& a, const ArchiveItem& b) {
      return a.updatedAt > b.updatedAt;
    });
  }

  int archDone = 0, archCanceled = 0;
  for (const auto& a : g_ui.archive) {
    if (a.status == L"done") archDone++;
    else if (a.status == L"canceled") archCanceled++;
  }
  g_countNeeds = (int)needsAll.size();  // tab badge / overview tile / notifications: needs-you only
  g_countUnread = (int)unreadAll.size();
  g_countWorking = (int)g_ui.workingTabs.size();
  g_countBots = (int)botsAll.size();
  long long nowVal = nowMs();
  long long maxAge = (long long)g_archiveDays * 86400000LL;
  // Capsule counts on the needs page: 待处理 = total of the four pending statuses; 已归档 = list
  // size for the currently selected archived chip with the 近 N 天 range applied.
  int pendingInProgress = 0, pendingPlanned = 0, pendingWaiting = 0;
  for (const auto& a : g_ui.archive) {
    if (a.status == L"in_progress") pendingInProgress++;
    else if (a.status == L"planned") pendingPlanned++;
    else if (a.status == L"waiting") pendingWaiting++;
  }
  g_countPending = (int)needsYou.size() + pendingInProgress + pendingPlanned + pendingWaiting;
  g_countArchive = 0;
  {
    const std::wstring want = kArchiveStatusByChip[g_archiveFilter];
    for (const auto& a : g_ui.archive) {
      if (a.status != L"done" && a.status != L"canceled") continue;
      if (!want.empty() && a.status != want) continue;
      long long t = a.closedAt > 0 ? a.closedAt : a.updatedAt;
      if (t > 0 && nowVal - t > maxAge) continue;
      g_countArchive++;
    }
  }
  g_countArchiveTotal = archDone + archCanceled;
  g_countDoneTabs = 0;
  for (const auto& c : g_ui.doneTabs) {
    if (c.updatedAt <= 0) continue;
    if (nowVal - c.updatedAt > maxAge) continue;
    g_countDoneTabs++;
  }
  g_todayDone = 0;
  for (const auto& a : g_ui.archive) {
    if (a.status == L"done" && isTodayLocal(a.closedAt ? a.closedAt : a.updatedAt)) g_todayDone++;
  }

  // Filter by query (global search across all pages). Multiple whitespace-separated keywords must
  // all match (each keyword may match any field).
  std::wstring q = toLower(trim(g_query));
  bool hasQuery = !q.empty();
  std::vector<std::wstring> tokens;
  if (hasQuery) {
    size_t i = 0;
    while (i < q.size()) {
      while (i < q.size() && iswspace(q[i])) i++;
      size_t j = i;
      while (j < q.size() && !iswspace(q[j])) j++;
      if (j > i) tokens.push_back(q.substr(i, j - i));
      i = j;
    }
  }
  auto matches = [&](std::initializer_list<const std::wstring*> fields) -> bool {
    if (tokens.empty()) return true;
    for (const std::wstring& tok : tokens) {
      bool hit = false;
      for (const std::wstring* f : fields) {
        if (containsCI(*f, tok)) {
          hit = true;
          break;
        }
      }
      if (!hit) return false;
    }
    return true;
  };

  std::vector<NeedItem> needs;
  for (const auto& it : needsAll) {
    if (matches({&it.title, &it.question, &it.bot, &it.env, &it.number})) needs.push_back(it);
  }
  std::vector<UnreadRow> unread;
  for (const auto& u : unreadAll) {
    if (matches({&u.title, &u.workspaceName, &u.preview, &u.repo, &u.bot, &u.env})) unread.push_back(u);
  }
  std::vector<Bot> bots;
  for (const auto& b : botsAll) {
    if (matches({&b.name, &b.agent, &b.env, &b.statusLabel})) bots.push_back(b);
  }
  std::vector<TabCard> workTabs;
  for (const auto& c : g_ui.workingTabs) {
    if (matches({&c.title, &c.body, &c.prompt, &c.bot, &c.env, &c.workspaceTitle, &c.agentType})) workTabs.push_back(c);
  }
  // 已完成：不在工作中（已结束/空闲）且最后活动在近 g_archiveDays 天内的 tab；
  // 搜索时不受日期范围限制，可以搜到更早的历史会话。
  std::vector<TabCard> doneTabs;
  for (const auto& c : g_ui.doneTabs) {
    if (c.updatedAt <= 0) continue;
    if (!hasQuery && nowVal - c.updatedAt > maxAge) continue;
    if (matches({&c.title, &c.body, &c.prompt, &c.bot, &c.env, &c.workspaceTitle, &c.agentType})) doneTabs.push_back(c);
  }
  // Wrap card bodies to at most 2 lines once per layout pass.
  {
    HDC dc = GetDC(g_hwnd);
    if (dc) {
      int cw = tabCardContentW(m);
      for (auto& c : workTabs) layoutTabCardBody(dc, c, cw, 2);
      for (auto& c : doneTabs) layoutTabCardBody(dc, c, cw, 2);
      ReleaseDC(g_hwnd, dc);
    }
  }
  std::vector<ArchiveItem> archive;
  if (hasQuery) {
    // Global search ignores segment / chip / range filters: one mixed list across all six statuses.
    std::vector<ArchiveItem> all;
    all.reserve(needsYou.size() + g_ui.archive.size());
    for (const auto& a : needsYou) all.push_back(a);
    for (const auto& a : g_ui.archive) {
      if (a.status == L"needs_you") continue;  // already covered by needsYou (deduped)
      all.push_back(a);
    }
    for (const auto& a : all) {
      if (matches({&a.title, &a.question, &a.closeNote, &a.bot, &a.env, &a.number})) archive.push_back(a);
    }
    std::sort(archive.begin(), archive.end(), [](const ArchiveItem& a, const ArchiveItem& b) {
      long long ta = (a.status == L"done" || a.status == L"canceled") && a.closedAt > 0 ? a.closedAt : a.updatedAt;
      long long tb = (b.status == L"done" || b.status == L"canceled") && b.closedAt > 0 ? b.closedAt : b.updatedAt;
      return ta > tb;
    });
  } else if (g_page == PAGE_NEEDS) {
    if (g_needsSeg == 0) {
      // 待处理: four status sections, in fixed order 需要你 → 进行中 → 已计划 → 等待中.
      archive = needsYou;
      for (int s = 1; s < 4; s++) {
        std::vector<ArchiveItem> group;
        for (const auto& a : g_ui.archive) {
          if (a.status == kPendingSectionStatus[s]) group.push_back(a);
        }
        std::sort(group.begin(), group.end(), [](const ArchiveItem& a, const ArchiveItem& b) {
          return a.updatedAt > b.updatedAt;
        });
        for (auto& a : group) archive.push_back(std::move(a));
      }
    } else {
      const std::wstring want = kArchiveStatusByChip[g_archiveFilter];
      for (const auto& a : g_ui.archive) {
        if (a.status != L"done" && a.status != L"canceled") continue;  // archived = done + canceled
        if (!want.empty() && a.status != want) continue;
        long long t = a.closedAt > 0 ? a.closedAt : a.updatedAt;
        if (t > 0 && nowVal - t > maxAge) continue;
        archive.push_back(a);
      }
    }
  }

  g_needsVisible = std::move(needs);
  g_unreadVisible = std::move(unread);
  g_botsVisible = std::move(bots);
  g_workTabsVisible = std::move(workTabs);
  g_doneTabsVisible = std::move(doneTabs);
  g_archiveVisible = std::move(archive);
  g_rows.clear();

  int y = 0;
  auto push = [&](UiRow::Kind k, const std::wstring& key, int idx, int sub, int h) {
    UiRow r;
    r.kind = k;
    r.key = key;
    r.index = idx;
    r.sub = sub;
    r.y = y;
    r.h = h;
    g_rows.push_back(r);
    y += h;
  };

  const int needH = S(62);
  const int unreadH = S(54);
  const int cardGap = S(6);

  if (!g_ui.loaded) {
    push(UiRow::Quiet, L"q:loading", -1, 0, S(34));
    for (int i = 0; i < 3; i++) push(UiRow::Skeleton, L"sk:" + std::to_wstring(i), i, 0, S(54) + S(8));
  } else if (hasQuery) {
    // Global search: grouped results across all pages, replacing the current page.
    bool any = false;
    if (!g_archiveVisible.empty()) {
      push(UiRow::Sec, L"sec:6", 6, (int)g_archiveVisible.size(), S(34));
      for (int i = 0; i < (int)g_archiveVisible.size(); i++) {
        push(UiRow::Archive, L"ar:" + g_archiveVisible[(size_t)i].key, i, 0, needH + cardGap);
      }
      any = true;
    }
    if (!g_unreadVisible.empty()) {
      push(UiRow::Sec, L"sec:2", 2, (int)g_unreadVisible.size(), S(34));
      for (int i = 0; i < (int)g_unreadVisible.size(); i++) {
        push(UiRow::Unread, g_unreadVisible[(size_t)i].key, i, 0, unreadH + cardGap);
      }
      any = true;
    }
    if (!g_workTabsVisible.empty()) {
      push(UiRow::Sec, L"sec:3", 3, (int)g_workTabsVisible.size(), S(34));
      for (int i = 0; i < (int)g_workTabsVisible.size(); i++) {
        const TabCard& c = g_workTabsVisible[(size_t)i];
        push(UiRow::TabCard, L"wc:" + c.key, i, 0, tabCardHeight(c.lines) + S(8));
      }
      any = true;
    }
    if (!g_doneTabsVisible.empty()) {
      push(UiRow::ArcHeader, L"arc:search-hdr", 0, (int)g_doneTabsVisible.size(), S(34));
      for (int i = 0; i < (int)g_doneTabsVisible.size(); i++) {
        const TabCard& c = g_doneTabsVisible[(size_t)i];
        push(UiRow::TabCard, L"dc:" + c.key, i, 1, tabCardHeight(c.lines) + S(8));
      }
      any = true;
    }
    if (!g_botsVisible.empty()) {
      push(UiRow::Sec, L"sec:4", 4, (int)g_botsVisible.size(), S(34));
      for (int i = 0; i < (int)g_botsVisible.size(); i++) {
        push(UiRow::BotRow, L"bot:" + g_botsVisible[(size_t)i].env + L"|" + g_botsVisible[(size_t)i].id, i, 0, S(34));
      }
      any = true;
    }
    if (!any) push(UiRow::EmptyState, L"empty:search", -1, -1, S(180));
  } else if (g_page == PAGE_OVERVIEW) {
    push(UiRow::Tiles, L"tiles", -1, 0, S(54) + S(10));
    bool busy = g_countNeeds > 0 || g_countUnread > 0 || g_countWorking > 0;
    if (!busy) {
      push(UiRow::QuietCard, L"quietcard", -1, 0, S(70) + S(10));
    }

    auto pushMore = [&](int section, size_t count) {
      push(UiRow::More, L"more:" + std::to_wstring(section), section, (int)count, S(30));
    };

    if (busy) {
      // --- needs (preview 2, or all when expanded) ---
      push(UiRow::Sec, L"sec:1", 1, (int)g_needsVisible.size(), S(34));
      bool expNeeds = overviewSectionExpanded(1);
      size_t limit = expNeeds ? g_needsVisible.size() : 2;
      for (size_t i = 0; i < g_needsVisible.size() && i < limit; i++) {
        push(UiRow::Need, g_needsVisible[i].key, (int)i, 0, needH + cardGap);
      }
      if (g_needsVisible.empty()) push(UiRow::Quiet, L"q:1", -1, 1, S(30));
      else pushMore(1, g_needsVisible.size());

      // --- unread (preview 2, or all when expanded) ---
      push(UiRow::Sec, L"sec:2", 2, (int)g_unreadVisible.size(), S(34));
      bool expUnread = overviewSectionExpanded(2);
      limit = expUnread ? g_unreadVisible.size() : 2;
      for (size_t i = 0; i < g_unreadVisible.size() && i < limit; i++) {
        push(UiRow::Unread, g_unreadVisible[i].key, (int)i, 0, unreadH + cardGap);
      }
      if (g_unreadVisible.empty()) push(UiRow::Quiet, L"q:2", -1, 2, S(30));
      else pushMore(2, g_unreadVisible.size());

      // --- working (preview 2, or all when expanded) ---
      int workingTabs = (int)g_workTabsVisible.size();
      push(UiRow::Sec, L"sec:3", 3, workingTabs, S(34));
      bool expWorking = overviewSectionExpanded(3);
      limit = expWorking ? g_workTabsVisible.size() : 2;
      for (size_t i = 0; i < g_workTabsVisible.size() && i < limit; i++) {
        const TabCard& c = g_workTabsVisible[i];
        push(UiRow::TabCard, L"wc:" + c.key, (int)i, 0, tabCardHeight(c.lines) + S(8));
      }
      if (g_workTabsVisible.empty()) push(UiRow::Quiet, L"q:3", -1, 3, S(30));
      else pushMore(3, g_workTabsVisible.size());
    }

    // --- bots preview (always; preview 3, or all when expanded) ---
    push(UiRow::Sec, L"sec:4", 4, (int)g_botsVisible.size(), S(34));
    bool expBots = overviewSectionExpanded(4);
    size_t botLimit = expBots ? g_botsVisible.size() : 3;
    for (size_t i = 0; i < g_botsVisible.size() && i < botLimit; i++) {
      push(UiRow::BotRow, L"bot:" + g_botsVisible[i].env + L"|" + g_botsVisible[i].id, (int)i, 0, S(34));
    }
    if (g_botsVisible.empty()) push(UiRow::Quiet, L"q:5", -1, 5, S(30));
    else pushMore(4, g_botsVisible.size());
  } else if (g_page == PAGE_NEEDS) {
    push(UiRow::Seg, L"seg", g_needsSeg, 0, S(30) + S(10));
    if (g_needsSeg == 0) {
      // g_archiveVisible is grouped in section order (needs_you, in_progress, planned, waiting).
      size_t base = 0;
      for (int s = 0; s < 4; s++) {
        int cnt = 0;
        for (const auto& a : g_archiveVisible) {
          if (a.status == kPendingSectionStatus[s]) cnt++;
        }
        push(UiRow::Sec, L"sec:p" + std::to_wstring(s), 7 + s, cnt, S(34));
        for (int k = 0; k < cnt; k++) {
          int idx = (int)base + k;
          push(UiRow::Archive, L"ar:" + g_archiveVisible[(size_t)idx].key, idx, 0, needH + cardGap);
        }
        base += (size_t)cnt;
      }
    } else {
      push(UiRow::Chips, L"chips", g_archiveFilter, 0, S(30) + S(8));
      for (int i = 0; i < (int)g_archiveVisible.size(); i++) {
        push(UiRow::Archive, L"ar:" + g_archiveVisible[(size_t)i].key, i, 0, needH + cardGap);
      }
      if (g_archiveVisible.empty()) {
        if (!g_ui.archiveLoaded) push(UiRow::Quiet, L"q:arch-loading", -1, 7, S(34));
        else if (g_countArchiveTotal == 0) push(UiRow::EmptyState, L"empty:5", -1, 5, S(180));
        else push(UiRow::EmptyState, L"empty:6", -1, 6, S(180));
      }
    }
  } else if (g_page == PAGE_WORKING) {
    push(UiRow::WorkSeg, L"workseg", g_workSeg, 0, S(30) + S(10));
    if (g_workSeg == 0) {
      for (int i = 0; i < (int)g_workTabsVisible.size(); i++) {
        const TabCard& c = g_workTabsVisible[(size_t)i];
        push(UiRow::TabCard, L"wc:" + c.key, i, 0, tabCardHeight(c.lines) + S(8));
      }
      if (g_workTabsVisible.empty()) push(UiRow::EmptyState, L"empty:3", -1, 3, S(180));
    } else {
      for (int i = 0; i < (int)g_doneTabsVisible.size(); i++) {
        const TabCard& c = g_doneTabsVisible[(size_t)i];
        push(UiRow::TabCard, L"dc:" + c.key, i, 1, tabCardHeight(c.lines) + S(8));
      }
      if (g_doneTabsVisible.empty()) {
        if (g_ui.doneTabs.empty()) push(UiRow::EmptyState, L"empty:8", -1, 8, S(180));
        else push(UiRow::EmptyState, L"empty:9", -1, 9, S(180));
      }
    }
  } else if (g_page == PAGE_BOTS) {
    for (int i = 0; i < (int)g_botsVisible.size(); i++) {
      push(UiRow::BotRow, L"bot:" + g_botsVisible[(size_t)i].env + L"|" + g_botsVisible[(size_t)i].id, i, 0, S(34));
    }
    if (g_botsVisible.empty()) push(UiRow::EmptyState, L"empty:4", -1, 4, S(180));
  }

  // ruled-out empty messages for pages where total exists but filter yields nothing
  if (g_page != PAGE_OVERVIEW && !g_rows.empty() && g_rows.size() == 1 && g_rows[0].kind == UiRow::EmptyState) {
    // kind EmptyState already handles hasQuery internally in paint
  }

  g_contentH = y;
  int listH = m.listBottom - m.listTop;
  if (listH < 0) listH = 0;
  g_maxScroll = g_contentH > listH ? g_contentH - listH : 0;
  if (g_scrollY > g_maxScroll) g_scrollY = g_maxScroll;
  if (g_scrollY < 0) g_scrollY = 0;

  auto keyExists = [&](const std::wstring& k) -> bool {
    if (k.empty()) return false;
    if (k.rfind(L"tile:", 0) == 0) {
      for (const auto& r : g_rows) {
        if (r.kind == UiRow::Tiles) return true;
      }
      return false;
    }
    for (const auto& r : g_rows) {
      if (r.key == k) return true;
    }
    return false;
  };
  if (!g_selectedKey.empty() && !keyExists(g_selectedKey)) g_selectedKey.clear();
  if (!g_hoverKey.empty() && !keyExists(g_hoverKey)) g_hoverKey.clear();
}

static int listPageStep() {
  if (!g_hwnd) return S(60);
  RECT rc;
  GetClientRect(g_hwnd, &rc);
  Metrics m = calcMetrics(rc.right, rc.bottom);
  int p = (m.listBottom - m.listTop) * 3 / 4;
  if (p < 1) p = S(60);
  return p;
}

// =====================================================================
// Row painting
// =====================================================================

static const wchar_t* tabLabel(int i) {
  static const wchar_t* zh[PAGE_COUNT] = {L"总览", L"需要我", L"工作中", L"Bots"};
  static const wchar_t* en[PAGE_COUNT] = {L"Overview", L"Needs", L"Working", L"Bots"};
  return g_lang == 1 ? en[i] : zh[i];
}

static RECT tabRectReal(const Metrics& m, int i) {
  int x0 = S(8);
  int avail = m.W - S(16);
  int colW = avail / PAGE_COUNT;
  int l = x0 + colW * i + S(1);
  int r = (i == PAGE_COUNT - 1) ? (m.W - S(8) - S(1)) : (x0 + colW * (i + 1) - S(1));
  int t = m.tabTop + (m.tabH - m.tabPillH) / 2;
  return RECT{l, t, r, t + m.tabPillH};
}

static int tabAt(int x, int y, const Metrics& m) {
  if (y < m.tabTop || y >= m.tabTop + m.tabH) return -1;
  for (int i = 0; i < PAGE_COUNT; i++) {
    if (ptIn(tabRectReal(m, i), x, y)) return i;
  }
  return -1;
}

static int tabCount(int page) {
  switch (page) {
    case PAGE_NEEDS: return g_countNeeds;
    case PAGE_WORKING: return g_countWorking;
    case PAGE_BOTS: return g_countBots;
    default: return -1;
  }
}

static COLORREF tabAccent(int page) {
  switch (page) {
    case PAGE_NEEDS: return g_th.amber;
    case PAGE_WORKING: return g_th.green;
    default: return g_th.muted;
  }
}

static int tileW(const Metrics& m) {
  int gap = S(8);
  return (m.W - 2 * m.pad - 2 * gap) / 3;
}

static int tileAt(int x, const Metrics& m) {
  int gap = S(8);
  int tw = tileW(m);
  for (int i = 0; i < 3; i++) {
    int lx = m.pad + i * (tw + gap);
    if (x >= lx && x < lx + tw) return i;
  }
  return -1;
}

static void paintTiles(HDC dc, int y, const Metrics& m) {
  int gap = S(8);
  int tw = tileW(m);
  const wchar_t* labels[3] = {L10(L"需要我", L"Needs You"), L10(L"未读", L"Unread"), L10(L"工作中", L"Working")};
  int counts[3] = {g_countNeeds, g_countUnread, g_countWorking};
  COLORREF colors[3] = {g_th.amber, g_th.blue, g_th.green};
  for (int i = 0; i < 3; i++) {
    int lx = m.pad + i * (tw + gap);
    RECT tr{lx, y, lx + tw, y + S(54)};
    bool hover = g_hoverKey == L"tile:" + std::to_wstring(i);
    drawRoundRect(dc, tr, S(9), hover ? g_th.cardHover : g_th.card, hover ? g_th.borderHover : g_th.border, true);
    RECT rl{lx + S(10), y + S(7), tr.right - S(8), y + S(23)};
    drawText(dc, labels[i], rl, g_fStatLabel, g_th.muted, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
    RECT rn{lx + S(10), y + S(22), tr.right - S(8), y + S(49)};
    drawText(dc, std::to_wstring(counts[i]), rn, g_fStatNum, counts[i] > 0 ? colors[i] : g_th.dim,
             DT_SINGLELINE | DT_VCENTER | DT_LEFT);
  }
}

// Flat tab card: status mark in a left gutter; title, 2-line body and footer (agent icon + bot name)
// share the indented content column.
static void paintTabCard(HDC dc, const UiRow& r, int y, const Metrics& m) {
  const std::vector<TabCard>& vec = (r.sub == 1) ? g_doneTabsVisible : g_workTabsVisible;
  if (r.index < 0 || r.index >= (int)vec.size()) return;
  const TabCard& c = vec[(size_t)r.index];
  int W = m.W;
  int cardH = tabCardHeight(c.lines);
  RECT card{m.pad, y, W - m.pad, y + cardH};
  bool hover = r.key == g_hoverKey;
  bool sel = r.key == g_selectedKey;
  drawRoundRect(dc, card, S(9), sel ? g_th.cardSel : (hover ? g_th.cardHover : g_th.card),
                sel ? g_th.borderSel : (hover ? g_th.borderHover : g_th.border), true);

  int gutterL = card.left + S(11);
  int contentL = card.left + S(29);
  int contentR = card.right - S(12);
  int l1Top = card.top + S(10);
  int l1H = S(20);
  int l1Mid = l1Top + l1H / 2;

  if (c.working) {
    drawDot(dc, gutterL + S(5), l1Mid, S(3), g_th.green);
  } else {
    const wchar_t* glyph = nullptr;
    COLORREF gc = g_th.dim;
    if (c.outcome == L"success") {
      glyph = L"\uE73E";
      gc = g_th.green;
    } else if (c.outcome == L"failure") {
      glyph = L"\uE7BA";
      gc = g_th.red;
    } else if (c.outcome == L"cancellation") {
      glyph = L"\uE711";
      gc = g_th.dim;
    }
    if (glyph) {
      RECT mr{gutterL - S(1), l1Top, gutterL + S(13), l1Top + l1H};
      drawGlyphFont(dc, g_fIcons, glyph, mr, gc);
    } else {
      drawDot(dc, gutterL + S(5), l1Mid, S(3), g_th.dim);
    }
  }

  // right-aligned time: working tabs say 现在 within the first minute, finished tabs use relative time
  std::wstring ago;
  if (c.working) {
    if (c.updatedAt <= 0 || nowMs() - c.updatedAt < 60000) ago = L10(L"现在", L"now");
    else ago = formatAgo(c.updatedAt);
  } else {
    ago = formatAgo(c.updatedAt);
  }
  int aw = ago.empty() ? 0 : textW(dc, ago, g_fMeta);
  RECT rt{contentL, l1Top, contentR - (aw > 0 ? aw + S(8) : 0), l1Top + l1H};
  drawText(dc, c.title, rt, g_fItemTitle, g_th.text, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
  if (!ago.empty()) {
    RECT ra{contentR - aw - S(2), l1Top, contentR, l1Top + l1H};
    drawText(dc, ago, ra, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
  }

  // body: last message, wrapped to at most 2 lines (truncated with an ellipsis in layout)
  int bodyTop = l1Top + l1H + S(4);
  if (!c.bodyShow.empty()) {
    RECT rb{contentL, bodyTop, contentR, bodyTop + c.lines * tabCardLineH()};
    drawText(dc, c.bodyShow, rb, g_fItemSub, g_th.muted, DT_WORDBREAK | DT_EDITCONTROL | DT_LEFT | DT_TOP);
  }

  // footer: agent icon + bot name (workspace name when the workspace has no bot)
  int footTop = bodyTop + c.lines * tabCardLineH() + S(8);
  int icoSz = S(14);
  RECT ir{contentL, footTop, contentL + icoSz, footTop + icoSz};
  drawAgentIcon(dc, c.agentType, ir, g_th.muted, g_th.cardHover);
  std::wstring foot = c.bot.empty() ? c.workspaceTitle : c.bot;
  RECT rf{ir.right + S(6), footTop - S(2), contentR, footTop + icoSz + S(2)};
  drawText(dc, foot, rf, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
}

static std::wstring numberedTitle(const std::wstring& number, const std::wstring& title) {
  if (number.empty()) return title;
  return L"#" + number + L" " + title;
}

static void paintRow(HDC dc, const UiRow& r, int y, const Metrics& m) {
  int W = m.W;
  switch (r.kind) {
    case UiRow::Tiles:
      paintTiles(dc, y, m);
      break;
    case UiRow::Updated: {
      if (g_ui.updatedAt > 0) {
        RECT tr{m.pad + S(2), y, W - m.pad, y + S(18)};
        drawText(dc, L10(L"更新于 ", L"Updated ") + clockString(g_ui.updatedAt), tr, g_fMeta, g_th.dim,
                 DT_SINGLELINE | DT_VCENTER | DT_LEFT);
      }
      break;
    }
    case UiRow::Sec: {
      std::wstring label;
      switch (r.index) {
        case 1: label = L10(L"需要我 · ", L"Needs You · ") + std::to_wstring(r.sub); break;
        case 2: label = L10(L"未读 · ", L"Unread · ") + std::to_wstring(r.sub); break;
        case 3: label = L10(L"工作中 · ", L"Working · ") + std::to_wstring(r.sub); break;
        case 5: label = L10(L"已归档 · ", L"Archived · ") + std::to_wstring(r.sub); break;
        case 6: label = L10(L"条目 · ", L"Items · ") + std::to_wstring(r.sub); break;
        case 7: case 8: case 9: case 10: {
          std::wstring base;
          switch (r.index) {
            case 7: base = L10(L"需要你", L"Needs you"); break;
            case 8: base = L10(L"进行中", L"In progress"); break;
            case 9: base = L10(L"已计划", L"Planned"); break;
            default: base = L10(L"等待中", L"Waiting"); break;
          }
          label = base + L" (" + std::to_wstring(r.sub) + L")";
          break;
        }
        default: label = L"Bots · " + std::to_wstring(r.sub); break;
      }
      RECT tr{m.pad + S(2), y + S(6), W - m.pad, y + S(30)};
      drawText(dc, label, tr, g_fSection, g_th.section, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
      break;
    }
    case UiRow::More: {
      bool hover = r.key == g_hoverKey;
      bool exp = overviewSectionExpanded(r.index);
      std::wstring label = exp ? L10(L"收起", L"Collapse")
                               : (L10(L"查看全部 ", L"View all ") + std::to_wstring(r.sub));
      int tw = textW(dc, label, g_fItemSub);
      RECT tr{m.pad + S(2), y, m.pad + S(2) + tw + S(4), y + S(28)};
      drawText(dc, label, tr, g_fItemSub, hover ? g_th.text : g_th.muted, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
      RECT gr{m.pad + S(2) + tw + S(6), y, m.pad + S(2) + tw + S(24), y + S(28)};
      drawGlyph(dc, exp ? L"\uE70D" : L"\uE76C", gr, hover ? g_th.text : g_th.muted);
      break;
    }
    case UiRow::Need: {
      if (r.index < 0 || r.index >= (int)g_needsVisible.size()) break;
      const NeedItem& it = g_needsVisible[(size_t)r.index];
      int cardH = S(62);
      RECT card{m.pad, y, W - m.pad, y + cardH};
      bool hover = r.key == g_hoverKey;
      bool sel = r.key == g_selectedKey;
      drawRoundRect(dc, card, S(9), sel ? g_th.cardSel : (hover ? g_th.cardHover : g_th.card),
                    sel ? g_th.borderSel : (hover ? g_th.borderHover : g_th.border), true);
      COLORREF dotc = g_th.amber;
      if (it.isAgent && it.state == L"blocked") dotc = g_th.red;
      drawDot(dc, card.left + S(15), card.top + S(16), S(4), dotc);

      RECT rt{card.left + S(26), card.top + S(6), card.right - S(12), card.top + S(26)};
      drawText(dc, numberedTitle(it.number, it.title), rt, g_fItemTitle, g_th.text, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
      RECT rq{card.left + S(26), card.top + S(25), card.right - S(12), card.top + S(43)};
      drawText(dc, it.question, rq, g_fItemSub, g_th.muted, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);

      std::wstring meta = (it.bot.empty() ? L10(L"工作区", L"Workspace") : it.bot) + L" · " + envLabel(it.env);
      if (it.isAgent) meta += it.state == L"blocked" ? L10(L" · 卡住了", L" · blocked") : L10(L" · 等你回应", L" · waiting for you");
      std::wstring ago = formatAgo(it.updatedAt);
      RECT rm{card.left + S(26), card.top + S(42), card.right - S(12), card.top + S(58)};
      if (!ago.empty()) {
        int aw = textW(dc, ago, g_fMeta);
        rm.right = card.right - S(12) - aw - S(8);
        RECT ra{card.right - S(12) - aw - S(2), rm.top, card.right - S(12), rm.bottom};
        drawText(dc, ago, ra, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
      }
      drawText(dc, meta, rm, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
      break;
    }
    case UiRow::Seg: {
      RECT box{m.pad, y + S(2), W - m.pad, y + S(30)};
      drawRoundRect(dc, box, S(9), g_th.card, g_th.border, true);
      int mid = (box.left + box.right) / 2;
      for (int i = 0; i < 2; i++) {
        RECT seg = (i == 0) ? RECT{box.left, box.top, mid, box.bottom} : RECT{mid, box.top, box.right, box.bottom};
        bool active = (g_needsSeg == i);
        bool hover = (g_hoverKey == L"seg:" + std::to_wstring(i));
        RECT inner{seg.left + S(2), seg.top + S(2), seg.right - S(2), seg.bottom - S(2)};
        if (active) drawRoundRect(dc, inner, S(7), g_th.cardSel, g_th.borderSel, true);
        else if (hover) drawRoundRect(dc, inner, S(7), g_th.cardHover, 0, false);
        std::wstring label = (i == 0 ? L10(L"待处理 ", L"Pending ") : L10(L"已归档 ", L"Archived ")) + std::to_wstring(i == 0 ? g_countPending : g_countArchive);
        HFONT f = active ? g_fTabActive : g_fTab;
        COLORREF tc = active ? g_th.text : (hover ? g_th.textSoft : g_th.muted);
        drawText(dc, label, seg, f, tc, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
      }
      break;
    }
    case UiRow::Chips: {
      if (g_needsSeg == 1) {
        // range pill: "近 N 天 ▾" on the right of the chip row (已归档 only)
        std::wstring txt = archiveRangeText();
        int tw = textW(dc, txt, g_fMeta);
        int pw = S(10) + tw + S(3) + S(14) + S(8);
        int ph = S(22);
        int right = W - m.pad;
        RECT pill{right - pw, y + (r.h - ph) / 2, right, y + (r.h - ph) / 2 + ph};
        bool hv = g_hoverKey == L"arcrange";
        drawRoundRect(dc, pill, ph / 2, hv ? g_th.cardHover : g_th.card, hv ? g_th.borderHover : g_th.border, true);
        RECT ptx{pill.left + S(10), pill.top, pill.left + S(10) + tw, pill.bottom};
        drawText(dc, txt, ptx, g_fMeta, hv ? g_th.text : g_th.muted, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
        RECT pgx{pill.right - S(8) - S(14), pill.top, pill.right - S(8), pill.bottom};
        drawGlyph(dc, L"\uE70D", pgx, hv ? g_th.text : g_th.muted);
        g_arcPillRect = pill;
      }
      int activeIdx = g_archiveFilter;
      int n = 3;
      for (int i = 0; i < (int)g_chipRanges.size() && i < n; i++) {
        RECT cr{g_chipRanges[(size_t)i].first, y + S(3), g_chipRanges[(size_t)i].second, y + S(27)};
        bool active = (activeIdx == i);
        bool hover = (g_hoverKey == L"chip:" + std::to_wstring(i));
        COLORREF fill = active ? g_th.cardSel : (hover ? g_th.cardHover : g_th.card);
        COLORREF border = active ? g_th.borderSel : (hover ? g_th.borderHover : g_th.border);
        COLORREF tc = active ? g_th.text : (hover ? g_th.textSoft : g_th.muted);
        drawRoundRect(dc, cr, S(12), fill, border, true);
        drawText(dc, chipLabel(i), cr, g_fMeta, tc, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
      }
      break;
    }
    case UiRow::Archive: {
      if (r.index < 0 || r.index >= (int)g_archiveVisible.size()) break;
      const ArchiveItem& it = g_archiveVisible[(size_t)r.index];
      int cardH = S(62);
      RECT card{m.pad, y, W - m.pad, y + cardH};
      bool hover = r.key == g_hoverKey;
      bool sel = r.key == g_selectedKey;
      drawRoundRect(dc, card, S(9), sel ? g_th.cardSel : (hover ? g_th.cardHover : g_th.card),
                    sel ? g_th.borderSel : (hover ? g_th.borderHover : g_th.border), true);
      COLORREF bc = archiveStatusColor(it.status);
      if (it.isAgent && it.agentState == L"blocked") bc = g_th.red;
      drawDot(dc, card.left + S(15), card.top + S(16), S(4), bc);

      std::wstring badge = archiveStatusLabel(it.status);
      int bw = textW(dc, badge, g_fBadge) + S(12);
      int bh = S(17);
      RECT br{card.right - S(10) - bw, card.top + S(8), card.right - S(10), card.top + S(8) + bh};
      drawRoundRect(dc, br, S(5), g_th.cardHover, g_th.border, true);
      drawText(dc, badge, br, g_fBadge, bc, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);

      RECT rt{card.left + S(26), card.top + S(6), br.left - S(6), card.top + S(26)};
      drawText(dc, numberedTitle(it.number, it.title), rt, g_fItemTitle, g_th.text, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
      std::wstring sub = !it.closeNote.empty() ? it.closeNote : it.question;
      RECT rs{card.left + S(26), card.top + S(25), card.right - S(12), card.top + S(43)};
      drawText(dc, sub, rs, g_fItemSub, g_th.muted, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);

      std::wstring meta = (it.bot.empty() ? L10(L"工作区", L"Workspace") : it.bot) + L" · " + envLabel(it.env);
      if (it.isAgent) meta += it.agentState == L"blocked" ? L10(L" · 卡住了", L" · blocked") : L10(L" · 等你回应", L" · waiting for you");
      std::wstring ago = formatAgo(it.status == L"done" || it.status == L"canceled" ? (it.closedAt ? it.closedAt : it.updatedAt) : it.updatedAt);
      RECT rm{card.left + S(26), card.top + S(42), card.right - S(12), card.top + S(58)};
      if (!ago.empty()) {
        int aw = textW(dc, ago, g_fMeta);
        rm.right = card.right - S(12) - aw - S(8);
        RECT ra{card.right - S(12) - aw - S(2), rm.top, card.right - S(12), rm.bottom};
        drawText(dc, ago, ra, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
      }
      drawText(dc, meta, rm, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
      break;
    }
    case UiRow::Unread: {
      if (r.index < 0 || r.index >= (int)g_unreadVisible.size()) break;
      const UnreadRow& u = g_unreadVisible[(size_t)r.index];
      int cardH = S(54);
      RECT card{m.pad, y, W - m.pad, y + cardH};
      bool hover = r.key == g_hoverKey;
      bool sel = r.key == g_selectedKey;
      drawRoundRect(dc, card, S(9), sel ? g_th.cardSel : (hover ? g_th.cardHover : g_th.card),
                    sel ? g_th.borderSel : (hover ? g_th.borderHover : g_th.border), true);
      drawDot(dc, card.left + S(15), card.top + S(17), S(4), g_th.blue);

      std::wstring ago = formatAgo(u.lastActivityAt);
      int aw = textW(dc, ago, g_fMeta);
      RECT rt{card.left + S(26), card.top + S(6), card.right - S(12) - (aw > 0 ? aw + S(8) : 0), card.top + S(26)};
      drawText(dc, u.title, rt, g_fItemTitle, g_th.text, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
      if (!ago.empty()) {
        RECT ra{card.right - S(12) - aw - S(2), card.top + S(6), card.right - S(12), card.top + S(26)};
        drawText(dc, ago, ra, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
      }

      std::wstring sub;
      if (u.env != L"local") sub = u.env;
      auto appendPart = [&](const std::wstring& part) {
        if (part.empty()) return;
        if (!sub.empty()) sub += L" · ";
        sub += part;
      };
      appendPart(u.preview);
      if (sub.empty() || u.preview.empty()) appendPart(u.repo);
      if (sub.empty()) sub = L10(L"（暂无消息摘要）", L"(no preview)");
      RECT rs{card.left + S(26), card.top + S(25), card.right - S(12), card.top + S(45)};
      drawText(dc, sub, rs, g_fItemSub, g_th.muted, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
      break;
    }
    case UiRow::WorkSeg: {
      int right = W - m.pad;
      if (g_workSeg == 1) {
        // range pill: "近 N 天 ▾" on the right of the capsule row (已完成 only)
        std::wstring txt = g_lang == 1 ? (L"Last " + std::to_wstring(g_archiveDays) + L" days")
                                       : (L"近 " + std::to_wstring(g_archiveDays) + L" 天");
        int tw = textW(dc, txt, g_fMeta);
        int pw = S(10) + tw + S(3) + S(14) + S(8);
        int ph = S(22);
        RECT pill{right - pw, y + (r.h - ph) / 2, right, y + (r.h - ph) / 2 + ph};
        bool hv = g_hoverKey == L"arcrange";
        drawRoundRect(dc, pill, ph / 2, hv ? g_th.cardHover : g_th.card, hv ? g_th.borderHover : g_th.border, true);
        RECT ptx{pill.left + S(10), pill.top, pill.left + S(10) + tw, pill.bottom};
        drawText(dc, txt, ptx, g_fMeta, hv ? g_th.text : g_th.muted, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
        RECT pgx{pill.right - S(8) - S(14), pill.top, pill.right - S(8), pill.bottom};
        drawGlyph(dc, L"\uE70D", pgx, hv ? g_th.text : g_th.muted);
        g_arcPillRect = pill;
        right = pill.left - S(8);
      }
      RECT box{m.pad, y + S(2), right, y + S(30)};
      drawRoundRect(dc, box, S(9), g_th.card, g_th.border, true);
      int mid = (box.left + box.right) / 2;
      for (int i = 0; i < 2; i++) {
        RECT seg = (i == 0) ? RECT{box.left, box.top, mid, box.bottom} : RECT{mid, box.top, box.right, box.bottom};
        bool active = (g_workSeg == i);
        bool hover = (g_hoverKey == L"wseg:" + std::to_wstring(i));
        RECT inner{seg.left + S(2), seg.top + S(2), seg.right - S(2), seg.bottom - S(2)};
        if (active) drawRoundRect(dc, inner, S(7), g_th.cardSel, g_th.borderSel, true);
        else if (hover) drawRoundRect(dc, inner, S(7), g_th.cardHover, 0, false);
        std::wstring label =
            (i == 0 ? L10(L"工作中 ", L"Working ") : L10(L"已完成 ", L"Done ")) + std::to_wstring(i == 0 ? g_countWorking : g_countDoneTabs);
        HFONT f = active ? g_fTabActive : g_fTab;
        COLORREF tc = active ? g_th.text : (hover ? g_th.textSoft : g_th.muted);
        drawText(dc, label, seg, f, tc, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
      }
      break;
    }
    case UiRow::TabCard:
      paintTabCard(dc, r, y, m);
      break;
    case UiRow::ArcHeader: {
      std::wstring label = L10(L"已完成 · ", L"Done · ") + std::to_wstring(r.sub);
      RECT tr{m.pad + S(2), y + S(6), W - m.pad, y + S(30)};
      drawText(dc, label, tr, g_fSection, g_th.section, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
      break;
    }
    case UiRow::BotRow: {
      if (r.index < 0 || r.index >= (int)g_botsVisible.size()) break;
      const Bot& b = g_botsVisible[(size_t)r.index];
      RECT rr{m.pad, y + S(1), W - m.pad, y + S(33)};
      bool hover = r.key == g_hoverKey;
      bool sel = r.key == g_selectedKey;
      if (hover || sel) {
        drawRoundRect(dc, rr, S(8), sel ? g_th.cardSel : g_th.cardHover, sel ? g_th.borderSel : g_th.borderHover, true);
      }
      COLORREF dotc = g_th.dim;
      if (b.paused) dotc = g_th.dim;
      else if (b.status == L"working") dotc = g_th.green;
      else if (b.status == L"waiting" || b.hasNeeds) dotc = g_th.amber;
      else if (b.unread) dotc = g_th.blue;
      int cy = (rr.top + rr.bottom) / 2;
      drawDot(dc, rr.left + S(15), cy, S(4), dotc);

      RECT rn{rr.left + S(27), rr.top, rr.right - S(100), rr.bottom};
      drawText(dc, b.name, rn, g_fBotName, b.paused ? g_th.muted : g_th.text,
               DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);

      std::wstring right;
      COLORREF rc = g_th.dim;
      if (b.paused) { right = L10(L"已暂停", L"Paused"); rc = g_th.dim; }
      else if (b.status == L"working") { right = L10(L"工作中", L"Working"); rc = g_th.green; }
      else if (b.status == L"waiting") { right = b.statusLabel; rc = g_th.amber; }
      else if (b.hasNeeds) { right = L10(L"等你拍板", L"Needs you"); rc = g_th.amber; }
      else if (b.unread) { right = L10(L"新回复", L"New reply"); rc = g_th.blue; }
      else { right = formatAgo(b.lastActivityAt); rc = g_th.dim; }
      RECT rstat{rr.right - S(104), rr.top, rr.right - S(10), rr.bottom};
      drawText(dc, right, rstat, g_fBotStatus, rc, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_END_ELLIPSIS);
      break;
    }
    case UiRow::Quiet: {
      std::wstring msg;
      switch (r.sub) {
        case 0: msg = L10(L"正在读取 Orca…", L"Reading Orca…"); break;
        case 1: msg = L10(L"没有需要你决定的事", L"Nothing needs your decision"); break;
        case 2: msg = L10(L"没有未读消息", L"No unread messages"); break;
        case 3: msg = L10(L"现在没有正在工作的 Agent", L"No agents working right now"); break;
        case 4: msg = L10(L"没有匹配的结果", L"No matching results"); break;
        case 7: msg = L10(L"正在读取已归档条目…", L"Loading archived items…"); break;
        default: msg = L10(L"还没有 Bot", L"No Bots yet"); break;
      }
      RECT tr{m.pad + S(2), y + S(2), W - m.pad, y + S(28)};
      drawText(dc, msg, tr, g_fItemSub, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
      break;
    }
    case UiRow::QuietCard: {
      RECT card{m.pad, y, W - m.pad, y + S(70)};
      drawRoundRect(dc, card, S(10), g_th.card, g_th.border, true);
      RECT r1{card.left + S(14), card.top + S(12), card.right - S(14), card.top + S(32)};
      drawText(dc, L10(L"一切安静 · 没有待办", L"All quiet · nothing to do"), r1, g_fItemTitle, g_th.textSoft, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
      RECT r2{card.left + S(14), card.top + S(35), card.right - S(14), card.top + S(53)};
      drawText(dc, L10(L"Orca 有新动态时会自动出现在这里", L"New Orca activity will show up here automatically"), r2, g_fMeta, g_th.dim,
               DT_SINGLELINE | DT_VCENTER | DT_LEFT);
      break;
    }
    case UiRow::EmptyState: {
      bool hasQuery = !trim(g_query).empty();
      std::wstring title, hint;
      if (hasQuery) {
        title = L10(L"没有匹配的结果", L"No matching results");
        hint = L10(L"试试别的关键词，或按 Esc 清空搜索", L"Try another keyword, or press Esc to clear the search");
      } else {
        switch (r.sub) {
          case 1: title = L10(L"没有需要你决定的事", L"Nothing needs your decision"); hint = L10(L"Orca 里有等你确认的条目时会出现在这里", L"Items waiting for you in Orca show up here"); break;
          case 3: title = L10(L"现在没有正在工作的 Agent", L"No agents working right now"); hint = L10(L"Agent 开始工作后，可从卡片直接跳到对应标签页", L"Once an agent starts working, click its card to jump to the tab"); break;
          case 5: title = L10(L"已归档还是空的", L"No archived items yet"); hint = L10(L"Bot 的已完成、已取消条目会归档到这里", L"Done and cancelled items from Bots will be archived here"); break;
          case 6: title = L10(L"没有符合条件的已归档条目", L"No archived items match"); hint = L10(L"换个状态或时间范围试试", L"Try another status or time range"); break;
          case 8: title = L10(L"还没有已完成的会话", L"No finished sessions yet"); hint = L10(L"Agent 结束工作后会出现在这里", L"Sessions appear here after their agent finishes"); break;
          case 9:
            title = g_lang == 1 ? (L"No finished sessions in the last " + std::to_wstring(g_archiveDays) + L" days")
                                : (L"近 " + std::to_wstring(g_archiveDays) + L" 天内没有已完成的会话");
            hint = L10(L"点上方的时间范围可查看更早的", L"Use the range above to see earlier sessions");
            break;
          default: title = L10(L"还没有 Bot", L"No Bots yet"); hint = L10(L"在 Orca 里创建 Bot 后会出现在这里", L"Bots created in Orca will show up here"); break;
        }
      }
      RECT rt{m.pad, y + S(44), W - m.pad, y + S(68)};
      drawText(dc, title, rt, g_fEmptyTitle, g_th.textSoft, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
      RECT rh{m.pad, y + S(70), W - m.pad, y + S(90)};
      drawText(dc, hint, rh, g_fEmptyHint, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
      break;
    }
    case UiRow::Skeleton: {
      RECT card{m.pad, y, W - m.pad, y + S(54)};
      drawRoundRect(dc, card, S(9), g_th.card, g_th.border, true);
      int iw = card.right - card.left;
      RECT b1{card.left + S(14), card.top + S(14), card.left + S(14) + iw * 55 / 100, card.top + S(22)};
      RECT b2{card.left + S(14), card.top + S(30), card.left + S(14) + iw * 80 / 100, card.top + S(38)};
      drawRoundRect(dc, b1, S(4), g_th.cardHover, 0, false);
      drawRoundRect(dc, b2, S(4), g_th.cardHover, 0, false);
      break;
    }
    default:
      break;
  }
}

// Mini strip (collapsed) counter blocks: 需要我 = bell, 未读 = envelope, 工作中 = gears.
static const wchar_t* kMiniIcon[3] = {L"\uEA8F", L"\uE715", L"\uE9F5"};
static const int kMiniBlockTop = 48, kMiniBlockH = 52, kMiniBlockGap = 6;

static int miniBlockAt(int x, int y, int W) {
  if (x < S(6) || x > W - S(6)) return -1;
  for (int i = 0; i < 3; i++) {
    int t = S(kMiniBlockTop) + i * (S(kMiniBlockH) + S(kMiniBlockGap));
    if (y >= t && y < t + S(kMiniBlockH)) return i;
  }
  return -1;
}

static void paintCollapsed(HDC dc, int W, int H) {
  int bs = S(20);
  RECT logo{(W - bs) / 2, S(10), (W - bs) / 2 + bs, S(10) + bs};
  drawLogoVector(dc, logo, g_th.logoBg, g_th.logoFg);
  int counts[3] = {g_countNeeds, g_countUnread, g_countWorking};
  COLORREF colors[3] = {g_th.amber, g_th.blue, g_th.green};
  int y = S(kMiniBlockTop);
  int boxH = S(kMiniBlockH), gap = S(kMiniBlockGap);
  for (int i = 0; i < 3; i++) {
    RECT box{S(6), y, W - S(6), y + boxH};
    drawRoundRect(dc, box, S(9), g_th.card, g_th.border, true);
    COLORREF ic = counts[i] > 0 ? colors[i] : g_th.dim;
    std::wstring s = std::to_wstring(counts[i]);
    RECT rn{box.left, box.top + S(4), box.right, box.top + S(31)};
    drawText(dc, s, rn, g_fTitle, ic, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    RECT ri{box.left, box.top + S(31), box.right, box.bottom - S(2)};
    drawGlyphFont(dc, g_fIconsMini, kMiniIcon[i], ri, ic);
    y += boxH + gap;
  }
  if (g_dnd) {
    RECT rd{S(6), H - S(66), W - S(6), H - S(38)};
    drawGlyphFont(dc, g_fIconsMini, L"\uE7ED", rd, g_th.muted);
  }
  RECT ch{S(6), H - S(34), W - S(6), H - S(10)};
  drawGlyph(dc, L"\uE76C", ch, g_th.muted);
}

static void paintAll(HDC dc, int W, int H) {
  Metrics m = calcMetrics(W, H);

  RECT full{0, 0, W, H};
  FillRect(dc, &full, g_bgBrush);
  RECT rb{W - 1, 0, W, H};
  fillColor(dc, rb, g_th.border);
  if (g_collapsed) {
    g_notifyRect = {0, 0, 0, 0};
    g_arcPillRect = {0, 0, 0, 0};
    paintCollapsed(dc, W, H);
    return;
  }
  g_arcPillRect = {0, 0, 0, 0};

  // ----- header -----
  {
    int bs = S(18);
    int top = (m.headerH - bs) / 2;
    RECT logo{m.pad, top, m.pad + bs, top + bs};
    drawLogoVector(dc, logo, g_th.logoBg, g_th.logoFg);

    RECT tr{m.pad + bs + S(8), 0, W - S(122), m.headerH};
    drawText(dc, L10(L"Orca 指挥台", L"Orca Panel"), tr, g_fTitle, g_th.text, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);

    RECT closeR, pinR, refreshR, foldR;
    headerButtons(W, m.headerH, &closeR, &pinR, &refreshR, &foldR);
    struct Btn { int id; RECT r; const wchar_t* glyph; };
    Btn btns[4] = {
        {1, closeR, L"\uE8BB"},
        {2, pinR, L"\uE718"},
        {3, refreshR, L"\uE72C"},
        {4, foldR, L"\uE76B"},
    };
    for (const auto& b : btns) {
      bool hv = (g_hoverBtn == b.id);
      if (hv) drawRoundRect(dc, b.r, S(6), b.id == 1 ? g_th.cardSel : g_th.cardHover, 0, false);
      COLORREF ic = g_th.muted;
      if (b.id == 1) ic = hv ? g_th.red : g_th.muted;
      else if (b.id == 2) ic = g_topmost ? g_th.primary : g_th.muted;
      else if (b.id == 3) ic = hv ? g_th.text : g_th.muted;
      else if (b.id == 4) ic = hv ? g_th.text : g_th.muted;
      drawGlyph(dc, b.glyph, b.r, ic);
    }
    RECT hl{0, m.headerH - 1, W, m.headerH};
    fillColor(dc, hl, g_th.border);
  }

  // ----- tab bar -----
  for (int i = 0; i < PAGE_COUNT; i++) {
    RECT tab = tabRectReal(m, i);
    bool active = (i == g_page);
    bool hover = (g_hoverTab == i);
    COLORREF fill = active ? g_th.cardSel : (hover ? g_th.cardHover : g_th.bg);
    if (active || hover) drawRoundRect(dc, tab, S(8), fill, active ? g_th.border : 0, active);
    std::wstring label = tabLabel(i);
    int count = tabCount(i);
    HFONT f = active ? g_fTabActive : g_fTab;
    COLORREF lc = active ? g_th.text : g_th.muted;
    int lw = textW(dc, label, f);
    std::wstring cs;
    int cw = 0, gap = S(3);
    if (count >= 0) {
      cs = std::to_wstring(count);
      cw = textW(dc, cs, f);
    }
    int total = lw + (cw > 0 ? gap + cw : 0);
    int startX = tab.left + ((tab.right - tab.left) - total) / 2;
    if (startX < tab.left + S(1)) startX = tab.left + S(1);
    int saved = SaveDC(dc);
    IntersectClipRect(dc, tab.left + S(1), tab.top, tab.right - S(1), tab.bottom);
    RECT rl{startX, tab.top, startX + lw + S(2), tab.bottom};
    drawText(dc, label, rl, f, lc, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
    if (cw > 0) {
      COLORREF cc = count > 0 ? tabAccent(i) : g_th.dim;
      if (count > 0 && active && i == PAGE_BOTS) cc = g_th.muted;
      RECT rc{startX + lw + gap, tab.top, startX + lw + gap + cw + S(2), tab.bottom};
      drawText(dc, cs, rc, f, cc, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
    }
    RestoreDC(dc, saved);
  }

  // ----- search box frame -----
  {
    RECT sb{m.searchLeft, m.searchTop, m.searchLeft + m.searchW, m.searchTop + m.searchH};
    COLORREF border = (g_editFocused || !g_query.empty()) ? g_th.borderHover : g_th.border;
    drawRoundRect(dc, sb, S(8), g_th.inputBg, border, true);
    RECT gr{sb.left + S(8), sb.top, sb.left + S(27), sb.bottom};
    drawGlyph(dc, L"\uE721", gr, g_th.muted);
  }

  // ----- error strip -----
  if (m.errH > 0 && !g_ui.error.empty()) {
    RECT er{m.pad + S(2), m.errTop, W - m.pad, m.errTop + m.errH};
    drawText(dc, g_ui.error, er, g_fMeta, g_th.errFg, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
  }

  // ----- list -----
  int saved = SaveDC(dc);
  IntersectClipRect(dc, 0, m.listTop, W, m.listBottom);
  for (const auto& r : g_rows) {
    int y = m.listTop + r.y - g_scrollY;
    if (y + r.h < m.listTop || y > m.listBottom) continue;
    paintRow(dc, r, y, m);
  }
  ScrollInfo si = scrollInfo(m, H);
  if (si.visible) {
    drawRoundRect(dc, si.thumb, (si.thumb.right - si.thumb.left) / 2 + 1, g_th.scrollThumb, 0, false);
  }
  RestoreDC(dc, saved);

  // ----- notification banner (top of list, overlay) -----
  g_notifyRect = {0, 0, 0, 0};
  if (!g_notify.empty() && GetTickCount64() < g_notifyUntil) {
    int th = S(30);
    int maxW = W - 2 * m.pad;
    int tw = textW(dc, g_notify, g_fToast);
    int w = tw + S(24);
    if (w > maxW) w = maxW;
    RECT nr{m.pad, m.listTop + S(2), m.pad + w, m.listTop + S(2) + th};
    drawRoundRect(dc, nr, S(8), g_th.primary, 0, false);
    drawText(dc, g_notify, nr, g_fToast, g_th.primaryFg, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
    g_notifyRect = nr;
  }

  // ----- status bar -----
  {
    int stop = m.statusTop;
    RECT tl{0, stop, W, stop + 1};
    fillColor(dc, tl, g_th.border);
    int cy = stop + 1 + (m.statusH - 1) / 2;
    int x = m.pad;
    std::wstring up = g_ui.updatedAt > 0 ? (std::wstring(L10(L"更新于 ", L"Updated ")) + clockString(g_ui.updatedAt)) : L10(L"更新中…", L"Updating…");
    int uw = textW(dc, up, g_fMeta);
    RECT ru{x, stop + 1, x + uw + S(2), stop + m.statusH};
    drawText(dc, up, ru, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
    x += uw + S(10);
    for (const auto& e : g_ui.envHealth) {
      if (x > W - S(110)) break;
      std::wstring lab = envLabel(e.first);
      int lw = textW(dc, lab, g_fMeta);
      RECT rl{x, stop + 1, x + lw + S(2), stop + m.statusH};
      drawText(dc, lab, rl, g_fMeta, g_th.muted, DT_SINGLELINE | DT_VCENTER | DT_LEFT);
      x += lw + S(4);
      drawDot(dc, x + S(3), cy, S(3), e.second ? g_th.green : g_th.red);
      x += S(10);
    }
    std::wstring right = L10(L"今日完成 ", L"Done today ") + std::to_wstring(g_todayDone);
    if (g_dnd) right += L10(L" · 静音", L" · muted");
    int rw = textW(dc, right, g_fMeta);
    RECT rr{W - m.pad - rw - S(2), stop + 1, W - m.pad, stop + m.statusH};
    drawText(dc, right, rr, g_fMeta, g_th.dim, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
  }

  // ----- toast -----
  if (!g_toast.empty() && GetTickCount64() < g_toastUntil) {
    int tw = textW(dc, g_toast, g_fToast);
    int th = S(28);
    int w = tw + S(26);
    if (w > W - S(16)) w = W - S(16);
    RECT tr{(W - w) / 2, m.listBottom - th - S(4), (W - w) / 2 + w, m.listBottom - S(4)};
    drawRoundRect(dc, tr, th / 2, g_th.toastBg, 0, false);
    drawText(dc, g_toast, tr, g_fToast, g_th.toastFg, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
  }
}

// =====================================================================
// Actions: page switching, async jumps, appearance
// =====================================================================

// =====================================================================
// Orca window detection + AppBar docking
// =====================================================================

static bool processExeIsOrca(DWORD pid) {
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!h) return false;
  wchar_t buf[MAX_PATH];
  DWORD n = MAX_PATH;
  bool ok = QueryFullProcessImageNameW(h, 0, buf, &n) != 0;
  CloseHandle(h);
  if (!ok) return false;
  const wchar_t* base = wcsrchr(buf, L'\\');
  base = base ? base + 1 : buf;
  return _wcsicmp(base, L"Orca.exe") == 0;
}

struct OrcaWinSearch {
  HWND best = nullptr;
  long long bestArea = 0;
};

static BOOL CALLBACK orcaWinEnumProc(HWND h, LPARAM lp) {
  OrcaWinSearch* s = (OrcaWinSearch*)lp;
  if (!IsWindowVisible(h)) return TRUE;
  if (GetWindowLongPtrW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
  wchar_t cls[64];
  if (!GetClassNameW(h, cls, 64) || wcscmp(cls, L"Chrome_WidgetWin_1") != 0) return TRUE;
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (!pid || pid == GetCurrentProcessId()) return TRUE;
  if (!processExeIsOrca(pid)) return TRUE;
  WINDOWPLACEMENT wp{};
  wp.length = sizeof(wp);
  RECT r{};
  if (!GetWindowPlacement(h, &wp) || !GetWindowRect(h, &r)) return TRUE;
  // Use the restored rect so a minimized main window still counts; overlays like "Orca Pet" are tiny.
  RECT nr = wp.rcNormalPosition;
  long long area = (long long)(nr.right - nr.left) * (nr.bottom - nr.top);
  if (area > s->bestArea) {
    s->bestArea = area;
    s->best = h;
  }
  return TRUE;
}

static HWND findOrcaMainWindow() {
  OrcaWinSearch s;
  EnumWindows(orcaWinEnumProc, (LPARAM)&s);
  return s.best;
}

// The CLI jump commands (`orca bot chats open ... --focus`, `orca worktree activate`) only switch
// the active tab inside Orca; when the Orca window is minimized (its close button minimizes to the
// taskbar) they leave it minimized. Bring the main window back to the foreground after a jump.
static bool wakeOrcaWindow() {
  HWND ow = g_orcaHwnd;
  if (!ow || !IsWindow(ow)) ow = findOrcaMainWindow();
  if (!ow) return false;
  bool restored = false;
  if (IsIconic(ow)) {
    ShowWindow(ow, SW_RESTORE);
    restored = true;
  } else if (!IsWindowVisible(ow)) {
    ShowWindow(ow, SW_SHOW);
    restored = true;
  }
  SetForegroundWindow(ow);
  if (GetForegroundWindow() != ow) {
    // Foreground lock: attach to the current foreground thread's input queue, then retry.
    HWND fg = GetForegroundWindow();
    DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD cur = GetCurrentThreadId();
    bool attached = fgTid && fgTid != cur && AttachThreadInput(cur, fgTid, TRUE);
    BringWindowToTop(ow);
    SetForegroundWindow(ow);
    if (attached) AttachThreadInput(cur, fgTid, FALSE);
  }
  bool fgOk = GetForegroundWindow() == ow;
  if (restored || !fgOk) {
    logLine(std::wstring(L"wake orca restore=") + (restored ? L"1" : L"0") + L" fg=" + (fgOk ? L"1" : L"0"));
  }
  return true;
}

// Orca is a frameless Electron (Chromium) window: when maximized, Chromium forces it to cover
// the whole monitor and ignores both the AppBar work area and SetWindowPos. So a maximize is
// turned into a normal window that fills the work area left beside the panel; we keep tracking
// that window and follow work-area changes (collapse/expand) until the user moves/resizes it.
static bool g_fittingOrca = false;
static bool g_orcaFitted = false;
static int g_refitTries = 0;
static RECT g_fittedRect{0, 0, 0, 0};

static bool rectNear(const RECT& a, const RECT& b) {
  return abs(a.left - b.left) <= 1 && abs(a.top - b.top) <= 1 && abs(a.right - b.right) <= 1 &&
         abs(a.bottom - b.bottom) <= 1;
}

static void fitMaximizedOrca() {
  if (!g_hwnd || g_fittingOrca || !g_appBarRegistered) return;
  HWND ow = g_orcaHwnd;
  if (!ow || !IsWindow(ow)) {
    ow = findOrcaMainWindow();
    g_orcaHwnd = ow;
    if (ow) g_orcaSeen = true;
  }
  if (!ow || IsIconic(ow)) return;
  HMONITOR hm = MonitorFromWindow(ow, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!hm || !GetMonitorInfoW(hm, &mi)) return;
  RECT t = mi.rcWork;
  if (t.right - t.left < 200 || t.bottom - t.top < 200) return;
  RECT r{};
  if (!GetWindowRect(ow, &r)) return;
  if (IsZoomed(ow)) {
    g_fittingOrca = true;
    ShowWindow(ow, SW_RESTORE);
    SetWindowPos(ow, nullptr, t.left, t.top, t.right - t.left, t.bottom - t.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    g_fittingOrca = false;
    g_orcaFitted = true;
    g_fittedRect = t;
    g_refitTries = 0;
    logLine(L"fit orca rc=" + std::to_wstring(t.left) + L"," + std::to_wstring(t.top) + L"," + std::to_wstring(t.right) +
            L"," + std::to_wstring(t.bottom));
    return;
  }
  if (!g_orcaFitted) return;
  if (rectNear(r, t)) {
    g_fittedRect = t;
    g_refitTries = 0;
    return;
  }
  if (rectNear(r, g_fittedRect)) {
    // Work area changed (panel collapsed/expanded, zoom, taskbar): keep Orca beside the panel.
    // A refit issued right after ABM_SETPOS can be undone by Chromium while it handles the work-area
    // change, so retry on later ticks (g_fittedRect only advances once the move is confirmed).
    if (g_refitTries >= 12) {
      logLine(L"untrack orca");
      g_orcaFitted = false;
      g_refitTries = 0;
      return;
    }
    g_fittingOrca = true;
    SetWindowPos(ow, nullptr, t.left, t.top, t.right - t.left, t.bottom - t.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    g_fittingOrca = false;
    g_refitTries++;
    logLine(L"refit orca rc=" + std::to_wstring(t.left) + L"," + std::to_wstring(t.top) + L"," + std::to_wstring(t.right) +
            L"," + std::to_wstring(t.bottom) + L" try=" + std::to_wstring(g_refitTries));
    return;
  }
  // User moved or resized the window: stop tracking it.
  logLine(L"untrack orca");
  g_orcaFitted = false;
  g_refitTries = 0;
}

static bool g_inPlace = false;

// Places the window at the rectangle reserved by our AppBar (monitor top .. taskbar top).
// The shell may move AppBar windows into the new work area right after ABM_SETPOS; the
// WM_WINDOWPOSCHANGED handler posts WM_APP_DOCKFIX to snap the window back.
static void placePanelWindow() {
  if (!g_hwnd || g_inPlace || !g_appBarRegistered) return;
  if (g_lastAppBarRc.right <= g_lastAppBarRc.left) return;
  g_inPlace = true;
  int top = 0, bottom = 0;
  HMONITOR hm = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (hm && GetMonitorInfoW(hm, &mi)) {
    top = mi.rcMonitor.top;
    bottom = mi.rcWork.bottom > top ? mi.rcWork.bottom : mi.rcMonitor.bottom;
  } else {
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    top = wa.top;
    bottom = wa.bottom;
  }
  int left = g_lastAppBarRc.left;
  int width = g_lastAppBarRc.right - g_lastAppBarRc.left;
  int height = bottom - top;
  RECT wr{};
  GetWindowRect(g_hwnd, &wr);
  if (wr.left != left || wr.top != top || wr.right - wr.left != width || wr.bottom - wr.top != height) {
    SetWindowPos(g_hwnd, nullptr, left, top, width, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
  }
  g_inPlace = false;
}

static void applyAppBarPos() {
  if (!g_hwnd || g_inAppBarPos) return;
  g_inAppBarPos = true;
  APPBARDATA abd{};
  abd.cbSize = sizeof(abd);
  abd.hWnd = g_hwnd;
  if (!g_appBarRegistered && SHAppBarMessage(ABM_NEW, &abd)) g_appBarRegistered = true;
  HMONITOR hm = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!hm || !GetMonitorInfoW(hm, &mi)) {
    RECT wa{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    mi.rcMonitor = wa;
    mi.rcWork = wa;
  }
  int w = S(g_collapsed ? 48 : 320);
  abd.uEdge = ABE_LEFT;
  abd.rc.left = mi.rcMonitor.left;
  abd.rc.top = mi.rcMonitor.top;
  abd.rc.right = mi.rcMonitor.left + w;
  abd.rc.bottom = mi.rcMonitor.bottom;
  SHAppBarMessage(ABM_QUERYPOS, &abd);
  abd.rc.right = abd.rc.left + w;
  bool changed = !EqualRect(&abd.rc, &g_lastAppBarRc);
  if (changed) {
    SHAppBarMessage(ABM_SETPOS, &abd);
    g_lastAppBarRc = abd.rc;
  }
  placePanelWindow();
  fitMaximizedOrca();
  if (changed) {
    logLine(L"dock rc=" + std::to_wstring(abd.rc.left) + L"," + std::to_wstring(abd.rc.top) + L"," +
            std::to_wstring(abd.rc.right) + L"," + std::to_wstring(abd.rc.bottom));
  }
  g_inAppBarPos = false;
}

static void removeAppBar() {
  if (!g_appBarRegistered || !g_hwnd) return;
  APPBARDATA abd{};
  abd.cbSize = sizeof(abd);
  abd.hWnd = g_hwnd;
  SHAppBarMessage(ABM_REMOVE, &abd);
  g_appBarRegistered = false;
  g_lastAppBarRc = {0, 0, 0, 0};
  // Panel is exiting: undo our pseudo-maximize (bring Orca back to a real maximized window).
  if (g_orcaHwnd && IsWindow(g_orcaHwnd) && !IsIconic(g_orcaHwnd)) {
    if (g_orcaFitted && !IsZoomed(g_orcaHwnd)) {
      ShowWindow(g_orcaHwnd, SW_MAXIMIZE);
      logLine(L"restore orca maximize");
    } else if (IsZoomed(g_orcaHwnd)) {
      HMONITOR hm = MonitorFromWindow(g_orcaHwnd, MONITOR_DEFAULTTOPRIMARY);
      MONITORINFO mi{};
      mi.cbSize = sizeof(mi);
      if (hm && GetMonitorInfoW(hm, &mi)) {
        RECT t = mi.rcMonitor;
        SetWindowPos(g_orcaHwnd, nullptr, t.left, t.top, t.right - t.left, t.bottom - t.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      }
    }
  }
  g_orcaFitted = false;
}

static void savePageState() {
  std::string s = "{\"page\":" + std::to_string(g_page) +
                  ",\"collapsed\":" + (g_collapsed ? "1" : "0") +
                  ",\"dnd\":" + (g_dnd ? "1" : "0") +
                  ",\"sound\":" + (g_soundOn ? "1" : "0") +
                  ",\"follow\":" + (g_autoStart ? "1" : "0") +
                  ",\"archiveDays\":" + std::to_string(g_archiveDays) +
                  ",\"lang\":\"" + (g_lang == 1 ? "en" : "zh") + "\"}\n";
  std::wstring path = logDir() + L"\\state.json";
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                         nullptr);
  if (h != INVALID_HANDLE_VALUE) {
    DWORD w = 0;
    WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
    CloseHandle(h);
  }
}

// Default UI language follows the Windows display language (Chinese → 中文, anything else → English).
static int systemLang() { return (GetUserDefaultUILanguage() & 0x3FF) == 0x04 ? 0 : 1; }

static void loadPageState() {
  g_lang = systemLang();
  std::wstring path = logDir() + L"\\state.json";
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  char buf[512];
  DWORD n = 0;
  if (ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr)) {
    buf[n] = 0;
    JValue j;
    if (parseJson(utf8ToWide(std::string(buf, n)), j)) {
      int p = (int)j.getNum(L"page", 0);
      // Migrate old 5-tab indexes: 2 (Unread, removed) -> Overview; 3 (Working) -> 2; 4 (Bots) -> 3.
      if (p == 2) p = PAGE_OVERVIEW;
      else if (p == 3) p = PAGE_WORKING;
      else if (p == 4) p = PAGE_BOTS;
      if (p < 0 || p >= PAGE_COUNT) p = PAGE_OVERVIEW;
      g_page = p;
      g_collapsed = j.getNum(L"collapsed", 0) != 0;
      g_dnd = j.getNum(L"dnd", 0) != 0;
      g_soundOn = j.getNum(L"sound", 0) != 0;
      if (j.get(L"follow")) {
        g_autoStart = j.getNum(L"follow", 0) != 0;
        g_followStateLoaded = true;
      }
      if (j.get(L"archiveDays")) {
        int d = (int)j.getNum(L"archiveDays", 7);
        if (d < 1) d = 1;
        if (d > 365) d = 365;
        g_archiveDays = d;
      }
      if (const JValue* lv = j.get(L"lang")) {
        if (lv->type == JValue::String) {
          if (lv->str == L"en") g_lang = 1;
          else if (lv->str == L"zh") g_lang = 0;
        }
      }
    }
  }
  CloseHandle(h);
}

static void clearSearch() {
  g_query.clear();
  g_selectedKey.clear();
  g_scrollY = 0;
  g_hoverKey.clear();
  if (g_searchEdit) {
    g_placeholderActive = true;
    SetWindowTextW(g_searchEdit, placeholderText());
  }
}

static void switchPage(int p) {
  if (p < 0 || p >= PAGE_COUNT) return;
  bool changed = (p != g_page);
  bool hadQuery = !g_query.empty();
  if (!changed && !hadQuery) return;
  g_page = p;
  g_overviewExpanded = 0;  // overview sections collapse back to previews on page switch
  if (changed && p == PAGE_WORKING) g_workSeg = 0;
  if (hadQuery) {
    clearSearch();
    if (g_editFocused) SetFocus(g_hwnd);
  }
  g_scrollY = 0;
  g_hoverKey.clear();
  g_hoverTab = -1;
  savePageState();
  RebuildLayout();
  if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
  logLine(L"page " + std::to_wstring(p));
}

// Overview "Unread N" tile / mini-strip envelope / unread notification: stay on or return to
// Overview and expand the unread section inline when there is something unread.
static void openOverviewUnread() {
  if (g_page != PAGE_OVERVIEW || !g_query.empty()) switchPage(PAGE_OVERVIEW);
  if (g_countUnread > 0) g_overviewExpanded |= overviewSectionBit(2);
  RebuildLayout();
  if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

static std::wstring findBotId(const std::wstring& env, const std::wstring& bot) {
  for (const auto& b : g_ui.bots) {
    if (b.env == env && b.name == bot) return b.id;
  }
  return L"";
}

struct OpenStep {
  bool isLink = false;
  std::vector<std::wstring> args;
  std::wstring url;
};

struct OpenJob {
  std::wstring label;
  std::vector<OpenStep> steps;
  HWND hwnd;
};

struct JumpTarget {
  std::wstring env, bot, botId, sessionId, worktreeId, workspaceKind;
  bool preferWorkspace = false;
};

static OpenStep makeLinkStep(const std::wstring& url) {
  OpenStep s;
  s.isLink = true;
  s.url = url;
  return s;
}

static std::vector<OpenStep> buildJumpSteps(const JumpTarget& t) {
  std::vector<OpenStep> steps;
  bool local = t.env.empty() || t.env == L"local";
  bool isGit = t.workspaceKind == L"git";
  bool hasBotChat = local && !t.bot.empty() && !t.sessionId.empty();
  bool hasActivate = isGit && !t.worktreeId.empty();
  bool hasLink = !t.botId.empty();

  auto addBotChat = [&]() {
    OpenStep s;
    s.args = {L"bot", L"chats", L"open", t.sessionId, L"--bot", t.bot, L"--focus", L"--json"};
    steps.push_back(std::move(s));
  };
  auto addActivate = [&]() {
    OpenStep s;
    s.args = {L"worktree", L"activate", L"--worktree", L"id:" + t.worktreeId};
    if (!local) {
      s.args.push_back(L"--environment");
      s.args.push_back(t.env);
    }
    s.args.push_back(L"--json");
    steps.push_back(std::move(s));
  };
  auto addLink = [&]() {
    if (!hasLink) return;
    steps.push_back(makeLinkStep(botDeepLink(t.botId)));
  };

  if (t.preferWorkspace) {
    if (hasActivate) addActivate();
    if (hasBotChat) addBotChat();
    addLink();
  } else {
    if (hasBotChat) addBotChat();
    if (hasActivate) addActivate();
    addLink();
  }
  return steps;
}

static std::wstring joinArgs(const std::vector<std::wstring>& args) {
  std::wstring out;
  for (const auto& a : args) {
    if (!out.empty()) out += L" ";
    out += a;
  }
  return out;
}

static DWORD WINAPI openJobThread(LPVOID p) {
  OpenJob* job = (OpenJob*)p;
  std::wstring lastErr = L10(L"缺少跳转信息", L"Missing jump target");
  bool done = false;
  for (const auto& s : job->steps) {
    ULONGLONG t0 = GetTickCount64();
    if (s.isLink) {
      bool ok = openDeepLink(s.url);
      ULONGLONG dt = GetTickCount64() - t0;
      logLine(L"open " + job->label + L" link=" + s.url + L" ok=" + (ok ? L"1" : L"0") +
              L" ms=" + std::to_wstring(dt));
      if (ok) {
        wakeOrcaWindow();
        done = true;
        break;
      }
      lastErr = L10(L"无法唤起 Orca", L"Cannot wake Orca");
    } else {
      CliResult r = runOrca(s.args, 8000);
      JValue res;
      std::wstring err;
      bool ok = r.ok && !r.timedOut && r.exitCode == 0 && parseCliEnvelope(r.out, res, err);
      if (r.timedOut) err = L10(L"Orca 响应超时", L"Orca timed out");
      else if (!r.ok) err = r.err.empty() ? L10(L"无法运行 orca", L"Cannot run orca") : r.err;
      ULONGLONG dt = GetTickCount64() - t0;
      logLine(L"open " + job->label + L" cli=" + joinArgs(s.args) + L" ok=" + (ok ? L"1" : L"0") +
              L" ms=" + std::to_wstring(dt) + (ok ? L"" : L" err=" + firstLine(err, 80)));
      if (ok) {
        wakeOrcaWindow();
        done = true;
        break;
      }
      if (!err.empty()) lastErr = err;
    }
  }
  if (!done && job->hwnd) {
    std::wstring* msg = new std::wstring(L10(L"无法跳转：", L"Cannot jump: ") + firstLine(lastErr, 40));
    if (!PostMessageW(job->hwnd, WM_APP_TOAST, 0, (LPARAM)msg)) delete msg;
  }
  if (job->hwnd) PostMessageW(job->hwnd, WM_APP_OPEN_DONE, 0, 0);
  delete job;
  return 0;
}

static void scheduleReconcile() {
  if (g_hwnd) SetTimer(g_hwnd, TIMER_RECONCILE, 1100, nullptr);
}

static bool startOpenJob(const std::wstring& label, std::vector<OpenStep> steps) {
  if (steps.empty()) {
    showToast(L10(L"缺少跳转信息，无法打开", L"Missing jump target, cannot open"));
    return false;
  }
  OpenJob* job = new OpenJob{label, std::move(steps), g_hwnd};
  HANDLE t = CreateThread(nullptr, 0, openJobThread, job, 0, nullptr);
  if (t) {
    CloseHandle(t);
    scheduleReconcile();
    return true;
  }
  delete job;
  showToast(L10(L"无法启动跳转", L"Cannot start jump"));
  return false;
}

static void jumpTo(const std::wstring& key, const std::wstring& label, JumpTarget t) {
  std::vector<OpenStep> steps = buildJumpSteps(t);
  if (steps.empty()) {
    showToast(L10(L"缺少跳转信息，无法打开", L"Missing jump target, cannot open"));
    return;
  }
  if (!key.empty()) {
    g_selectedKey = key;
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
  }
  startOpenJob(label, std::move(steps));
}

static void handleRowClick(const UiRow& r, int x, int y, const Metrics& m) {
  (void)y;
  switch (r.kind) {
    case UiRow::Tiles: {
      int ti = tileAt(x, m);
      if (ti == 0) switchPage(PAGE_NEEDS);
      else if (ti == 1) openOverviewUnread();
      else if (ti == 2) switchPage(PAGE_WORKING);
      break;
    }
    case UiRow::More: {
      int bit = overviewSectionBit(r.index);
      if (!bit) return;
      g_overviewExpanded ^= bit;
      RebuildLayout();
      if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
      break;
    }
    case UiRow::Need: {
      if (r.index < 0 || r.index >= (int)g_needsVisible.size()) return;
      const NeedItem& it = g_needsVisible[(size_t)r.index];
      std::wstring botId = it.botId.empty() ? findBotId(it.env, it.bot) : it.botId;
      if (it.isAgent) {
        JumpTarget t;
        t.env = it.env;
        t.bot = it.bot;
        t.botId = botId;
        t.sessionId = it.sessionId;
        t.worktreeId = it.worktreeId;
        t.workspaceKind = it.workspaceKind;
        t.preferWorkspace = false;
        jumpTo(r.key, L"need " + it.bot + L" agent", t);
      } else {
        if (botId.empty()) {
          showToast(L10(L"缺少 Bot 信息，无法打开", L"Missing Bot info, cannot open"));
          return;
        }
        g_selectedKey = r.key;
        InvalidateRect(g_hwnd, nullptr, FALSE);
        startOpenJob(L"need " + it.bot + (it.number.empty() ? L"" : L" #" + it.number),
                     {makeLinkStep(botDeepLink(botId, it.number))});
      }
      break;
    }
    case UiRow::Archive: {
      if (r.index < 0 || r.index >= (int)g_archiveVisible.size()) return;
      ArchiveItem it = g_archiveVisible[(size_t)r.index];
      std::wstring botId = it.botId.empty() ? findBotId(it.env, it.bot) : it.botId;
      if (it.isAgent) {
        JumpTarget t;
        t.env = it.env;
        t.bot = it.bot;
        t.botId = botId;
        t.sessionId = it.sessionId;
        t.worktreeId = it.worktreeId;
        t.workspaceKind = it.workspaceKind;
        t.preferWorkspace = false;
        jumpTo(r.key, L"need " + it.bot + L" agent", t);
        break;
      }
      if (botId.empty()) {
        showToast(L10(L"缺少 Bot 信息，无法打开", L"Missing Bot info, cannot open"));
        return;
      }
      g_selectedKey = r.key;
      InvalidateRect(g_hwnd, nullptr, FALSE);
      startOpenJob(L"archive " + it.bot + (it.number.empty() ? L"" : L" #" + it.number),
                   {makeLinkStep(botDeepLink(botId, it.number))});
      break;
    }
    case UiRow::Seg: {
      int si = segAt(x, m);
      if (si < 0 || si == g_needsSeg) return;
      g_needsSeg = si;
      g_scrollY = 0;
      g_hoverKey.clear();
      g_selectedKey.clear();
      g_arcPillRect = {0, 0, 0, 0};
      RebuildLayout();
      InvalidateRect(g_hwnd, nullptr, FALSE);
      logLine(L"needs seg " + std::to_wstring(si));
      break;
    }
    case UiRow::Chips: {
      int ci = chipAt(x);
      if (ci < 0 || ci == g_archiveFilter) return;
      g_archiveFilter = ci;
      g_scrollY = 0;
      g_hoverKey.clear();
      g_selectedKey.clear();
      RebuildLayout();
      InvalidateRect(g_hwnd, nullptr, FALSE);
      logLine(L"needs chip " + std::to_wstring(ci));
      break;
    }
    case UiRow::Unread: {
      if (r.index < 0 || r.index >= (int)g_unreadVisible.size()) return;
      const UnreadRow& u = g_unreadVisible[(size_t)r.index];
      std::wstring botId = u.botId.empty() ? findBotId(u.env, u.bot) : u.botId;
      JumpTarget t;
      t.env = u.env;
      t.bot = u.bot;
      t.botId = botId;
      t.sessionId = u.sessionId;
      t.worktreeId = u.worktreeId;
      t.workspaceKind = u.workspaceKind;
      t.preferWorkspace = false;
      std::vector<OpenStep> steps = buildJumpSteps(t);
      if (steps.empty()) {
        showToast(L10(L"缺少 Bot 信息，无法打开", L"Missing Bot info, cannot open"));
        return;
      }
      // Keep the card in place (highlighted) until the next poll confirms it was read, so the list
      // does not disappear/reflow right under the pointer after a click.
      g_selectedKey = r.key;
      InvalidateRect(g_hwnd, nullptr, FALSE);
      startOpenJob(L"unread " + (!u.title.empty() ? u.title : u.workspaceName), std::move(steps));
      break;
    }
    case UiRow::BotRow: {
      if (r.index < 0 || r.index >= (int)g_botsVisible.size()) return;
      const Bot& b = g_botsVisible[(size_t)r.index];
      if (b.id.empty()) {
        showToast(L10(L"缺少 Bot ID，无法打开", L"Missing Bot ID, cannot open"));
        return;
      }
      g_selectedKey = r.key;
      InvalidateRect(g_hwnd, nullptr, FALSE);
      startOpenJob(L"bot " + b.name, {makeLinkStep(botDeepLink(b.id))});
      break;
    }
    case UiRow::WorkSeg: {
      int si = workSegAt(x, m);
      if (si < 0 || si == g_workSeg) return;
      g_workSeg = si;
      g_scrollY = 0;
      g_hoverKey.clear();
      g_selectedKey.clear();
      RebuildLayout();
      InvalidateRect(g_hwnd, nullptr, FALSE);
      logLine(L"work seg " + std::to_wstring(si));
      break;
    }
    case UiRow::TabCard: {
      const std::vector<TabCard>& vec = (r.sub == 1) ? g_doneTabsVisible : g_workTabsVisible;
      if (r.index < 0 || r.index >= (int)vec.size()) return;
      const TabCard& c = vec[(size_t)r.index];
      JumpTarget t;
      t.env = c.env;
      t.bot = c.bot;
      t.botId = c.botId.empty() ? findBotId(c.env, c.bot) : c.botId;
      t.sessionId = c.sessionId;
      t.worktreeId = c.worktreeId;
      t.workspaceKind = c.workspaceKind;
      t.preferWorkspace = false;
      jumpTo(r.key, L"tab " + firstLine(c.title, 24), t);
      break;
    }
    default:
      break;
  }
}

static void toggleTopmost() {
  g_topmost = !g_topmost;
  if (g_hwnd) {
    SetWindowPos(g_hwnd, g_topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    InvalidateRect(g_hwnd, nullptr, FALSE);
  }
  logLine(g_topmost ? L"pin on" : L"pin off");
}

static void resizeWindowForScale();
static void manualRefresh();

static void stopFlash() {
  if (!g_hwnd) return;
  FLASHWINFO fwi{};
  fwi.cbSize = sizeof(fwi);
  fwi.hwnd = g_hwnd;
  fwi.dwFlags = FLASHW_STOP;
  FlashWindowEx(&fwi);
}

static void dismissNotify() {
  g_notify.clear();
  g_notifyUntil = 0;
  g_notifyTargetPage = -1;
  g_notifyOpenUnread = false;
  g_notifyRect = {0, 0, 0, 0};
  stopFlash();
}

static void toggleCollapsed() {
  g_collapsed = !g_collapsed;
  if (g_collapsed) {
    if (g_searchEdit && GetFocus() == g_searchEdit) SetFocus(g_hwnd);
    if (g_searchEdit) ShowWindow(g_searchEdit, SW_HIDE);
    g_hoverKey.clear();
    g_hoverBtn = 0;
    g_hoverTab = -1;
    g_selectedKey.clear();
  } else {
    if (g_searchEdit) {
      ShowWindow(g_searchEdit, SW_SHOW);
      positionControls();
    }
  }
  savePageState();
  resizeWindowForScale();
  RebuildLayout();
  if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
  logLine(g_collapsed ? L"collapse" : L"expand");
}

static void toggleDnd() {
  g_dnd = !g_dnd;
  if (g_dnd) dismissNotify();
  savePageState();
  showToast(g_dnd ? L10(L"免打扰已开启", L"Do Not Disturb on") : L10(L"免打扰已关闭", L"Do Not Disturb off"));
  logLine(g_dnd ? L"dnd on" : L"dnd off");
}

static void toggleSound() {
  g_soundOn = !g_soundOn;
  savePageState();
  showToast(g_soundOn ? L10(L"提示音已开启", L"Sound on") : L10(L"提示音已关闭", L"Sound off"));
  if (g_soundOn) MessageBeep(MB_ICONASTERISK);
  logLine(g_soundOn ? L"sound on" : L"sound off");
}

static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kRunName = L"OrcaFocusPanel";
static const wchar_t* kFollowFlag = L"--follow";
static const wchar_t* kFollowMutex = L"Local\\OrcaFocusPanelFollow";
static const wchar_t* kPanelMutex = L"Local\\OrcaFocusPanelSingleInstance";

static bool followWantValue(std::wstring& out) {
  wchar_t exe[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return false;
  out = L"\"" + std::wstring(exe) + L"\" " + kFollowFlag;
  return true;
}

static bool readAutoStart() {
  HKEY k = nullptr;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return false;
  wchar_t buf[1024];
  DWORD sz = sizeof(buf);
  LONG r = RegQueryValueExW(k, kRunName, nullptr, nullptr, (LPBYTE)buf, &sz);
  RegCloseKey(k);
  if (r != ERROR_SUCCESS) return false;
  std::wstring want;
  if (!followWantValue(want)) return false;
  return _wcsicmp(buf, want.c_str()) == 0;
}

static bool setAutoStart(bool on) {
  HKEY k = nullptr;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
    return false;
  LONG r;
  if (on) {
    std::wstring v;
    if (!followWantValue(v)) {
      RegCloseKey(k);
      return false;
    }
    r = RegSetValueExW(k, kRunName, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
  } else {
    r = RegDeleteValueW(k, kRunName);
    if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
  }
  RegCloseKey(k);
  return r == ERROR_SUCCESS;
}

static bool namedMutexExists(const wchar_t* name) {
  HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, name);
  if (!m) return false;
  CloseHandle(m);
  return true;
}

static bool followDaemonRunning() { return namedMutexExists(kFollowMutex); }
static bool panelInstanceRunning() { return namedMutexExists(kPanelMutex); }

static bool spawnSelf(const wchar_t* extraArg) {
  wchar_t exe[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) return false;
  std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
  if (extraArg && *extraArg) cmd += L" ";
  if (extraArg) cmd += extraArg;
  std::vector<wchar_t> buf(cmd.begin(), cmd.end());
  buf.push_back(0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(exe, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return false;
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return true;
}

static void startFollowDaemon() {
  if (followDaemonRunning()) return;
  if (spawnSelf(kFollowFlag)) logLine(L"follow daemon started");
}

// Hidden daemon started at login ("<exe>" --follow). Waits for the Orca main window to
// appear (or reappear) and launches the panel; exits when the Run value is removed.
static int followMain() {
  HANDLE m = CreateMutexW(nullptr, FALSE, kFollowMutex);
  if (m && GetLastError() == ERROR_ALREADY_EXISTS) return 0;
  logLine(L"follow start");
  bool present = false;
  HWND last = nullptr;
  for (;;) {
    if (!readAutoStart()) break;
    HWND ow = findOrcaMainWindow();
    if (ow) {
      if (!present || ow != last) {
        present = true;
        last = ow;
        if (!panelInstanceRunning()) {
          if (spawnSelf(nullptr)) logLine(L"follow launch panel");
        }
      }
    } else {
      present = false;
      last = nullptr;
    }
    Sleep(700);
  }
  logLine(L"follow exit");
  return 0;
}

static void toggleAutoStart() {
  bool nv = !g_autoStart;
  if (!setAutoStart(nv)) {
    showToast(L10(L"设置随 Orca 启动失败", L"Failed to change Start with Orca"));
    return;
  }
  g_autoStart = nv;
  savePageState();
  if (nv) startFollowDaemon();
  showToast(g_autoStart ? L10(L"已开启随 Orca 启动", L"Start with Orca on") : L10(L"已关闭随 Orca 启动", L"Start with Orca off"));
  logLine(g_autoStart ? L"follow on" : L"follow off");
}

// =====================================================================
// Auto-update: GitHub release check (WinHTTP) + CNG SHA-256 + PowerShell replacer
// =====================================================================

static const wchar_t* kUpdateApiDefault = L"https://api.github.com/repos/w-2l/orca-focus-panel/releases/latest";

// Test-only overrides: used only when the environment variable is set and non-empty.
static std::wstring envOverride(const wchar_t* name) {
  wchar_t buf[2048];
  DWORD n = GetEnvironmentVariableW(name, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
  if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return std::wstring();
  return std::wstring(buf, n);
}

static std::wstring updateDir() {
  std::wstring dir = logDir() + L"\\update";
  CreateDirectoryW(dir.c_str(), nullptr);
  return dir;
}

static std::wstring currentExePath() {
  wchar_t exe[MAX_PATH * 4];
  DWORD n = GetModuleFileNameW(nullptr, exe, (DWORD)(sizeof(exe) / sizeof(exe[0])));
  if (n == 0) return std::wstring();
  if (n >= sizeof(exe) / sizeof(exe[0])) exe[sizeof(exe) / sizeof(exe[0]) - 1] = 0;
  wchar_t full[MAX_PATH * 4];
  DWORD m = GetFullPathNameW(exe, (DWORD)(sizeof(full) / sizeof(full[0])), full, nullptr);
  if (m > 0 && m < sizeof(full) / sizeof(full[0])) return std::wstring(full, m);
  return std::wstring(exe, n);
}

static std::wstring exeDirOf(const std::wstring& exe) {
  size_t p = exe.find_last_of(L"\\/");
  return p == std::wstring::npos ? std::wstring(L".") : exe.substr(0, p);
}

static std::wstring updateReasonText(const std::wstring& key, DWORD code) {
  if (key == L"http") return L"HTTP " + std::to_wstring(code);
  if (key == L"timeout") return L10(L"请求超时", L"request timed out");
  if (key == L"net") return std::wstring(L10(L"网络错误", L"network error")) + L" " + std::to_wstring(code);
  if (key == L"parse") return L10(L"返回数据无效", L"invalid response");
  if (key == L"no_asset") return L10(L"发布资源缺少安装包", L"release asset missing");
  if (key == L"bad_size") return L10(L"安装包大小无效", L"invalid asset size");
  if (key == L"not_writable") return L10(L"安装目录不可写，请手动下载", L"install folder is not writable, download manually");
  if (key == L"digest_missing") return L10(L"发布资源缺少校验值", L"release asset has no digest");
  if (key == L"digest_bad") return L10(L"校验值格式无效", L"invalid checksum format");
  if (key == L"mismatch") return L10(L"文件校验失败", L"checksum mismatch");
  if (key == L"size_mismatch") return L10(L"下载文件大小不符", L"downloaded size mismatch");
  if (key == L"bad_exe") return L10(L"下载文件不是有效的程序", L"downloaded file is not a valid executable");
  if (key == L"io") return L10(L"写入文件失败", L"failed to write file");
  if (key == L"helper") return L10(L"无法启动替换助手", L"failed to start updater");
  if (key == L"bad_tag") return L10(L"远端版本号无效", L"invalid remote version");
  if (key == L"internal") return L10(L"内部错误", L"internal error");
  return L10(L"未知错误", L"unknown error");
}

struct UpdateResult {
  enum Kind { Latest, Found, Ready, Fail } kind = Latest;
  std::wstring ver;
  std::wstring reasonKey;
  DWORD code = 0;
};

struct UpdateOp {
  std::wstring apiUrl;
  std::wstring downloadOverride;
};

static void postUpdateResult(UpdateResult::Kind kind, const std::wstring& ver, const std::wstring& reasonKey, DWORD code) {
  UpdateResult* r = new UpdateResult();
  r->kind = kind;
  r->ver = ver;
  r->reasonKey = reasonKey;
  r->code = code;
  if (g_hwnd && PostMessageW(g_hwnd, WM_APP_UPDATE, 0, (LPARAM)r)) return;
  delete r;
}

// ---- versions ----

static bool parseVersionNums(const std::wstring& in, std::vector<long long>& out) {
  out.clear();
  std::wstring s = trim(in);
  if (!s.empty() && (s[0] == L'v' || s[0] == L'V')) s = s.substr(1);
  size_t cut = s.find_first_of(L"-+");
  if (cut != std::wstring::npos) s = s.substr(0, cut);
  if (s.empty()) return false;
  size_t i = 0;
  for (;;) {
    size_t dot = s.find(L'.', i);
    std::wstring part = s.substr(i, dot == std::wstring::npos ? std::wstring::npos : dot - i);
    if (part.empty() || part.size() > 9) return false;
    long long v = 0;
    for (wchar_t c : part) {
      if (c < L'0' || c > L'9') return false;
      v = v * 10 + (c - L'0');
    }
    out.push_back(v);
    if (dot == std::wstring::npos) break;
    i = dot + 1;
  }
  return !out.empty();
}

static int compareVersionNums(const std::vector<long long>& a, const std::vector<long long>& b) {
  size_t n = std::max(a.size(), b.size());
  for (size_t i = 0; i < n; i++) {
    long long x = i < a.size() ? a[i] : 0;
    long long y = i < b.size() ? b[i] : 0;
    if (x != y) return x < y ? -1 : 1;
  }
  return 0;
}

static std::wstring normalizeVersionTag(const std::wstring& tag) {
  std::wstring s = trim(tag);
  if (!s.empty() && (s[0] == L'v' || s[0] == L'V')) s = s.substr(1);
  return s;
}

// ---- WinHTTP ----

struct ParsedUrl {
  bool https = false;
  std::wstring host;
  INTERNET_PORT port = 0;
  std::wstring path;
};

static bool parseHttpUrl(const std::wstring& url, ParsedUrl& out) {
  URL_COMPONENTS uc{};
  uc.dwStructSize = sizeof(uc);
  wchar_t host[512] = {0};
  wchar_t path[4096] = {0};
  wchar_t extra[2048] = {0};
  uc.lpszHostName = host;
  uc.dwHostNameLength = (DWORD)(sizeof(host) / sizeof(host[0]));
  uc.lpszUrlPath = path;
  uc.dwUrlPathLength = (DWORD)(sizeof(path) / sizeof(path[0]));
  uc.lpszExtraInfo = extra;
  uc.dwExtraInfoLength = (DWORD)(sizeof(extra) / sizeof(extra[0]));
  if (!WinHttpCrackUrl(url.c_str(), (DWORD)url.size(), 0, &uc)) return false;
  if (uc.nScheme != INTERNET_SCHEME_HTTPS && uc.nScheme != INTERNET_SCHEME_HTTP) return false;
  out.https = uc.nScheme == INTERNET_SCHEME_HTTPS;
  out.host.assign(host, uc.dwHostNameLength);
  out.port = uc.nPort;
  out.path.assign(path, uc.dwUrlPathLength);
  out.path.append(extra, uc.dwExtraInfoLength);
  if (out.path.empty()) out.path = L"/";
  return !out.host.empty();
}

struct HttpConn {
  HINTERNET ses = nullptr, con = nullptr, req = nullptr;
  ~HttpConn() {
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
  }
};

static bool httpOpen(const std::wstring& url, const std::wstring& accept, HttpConn& hc, DWORD& err) {
  err = 0;
  ParsedUrl u;
  if (!parseHttpUrl(url, u)) return false;
  std::wstring ua = L"OrcaFocusPanel/" + std::wstring(kAppVersion);
  bool local = (u.host == L"127.0.0.1" || u.host == L"::1" || _wcsicmp(u.host.c_str(), L"localhost") == 0);
  hc.ses = WinHttpOpen(ua.c_str(), local ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                       WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (!hc.ses) { err = GetLastError(); return false; }
  DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
  WinHttpSetOption(hc.ses, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
  WinHttpSetTimeouts(hc.ses, 8000, 8000, 10000, 15000);
  hc.con = WinHttpConnect(hc.ses, u.host.c_str(), u.port, 0);
  if (!hc.con) { err = GetLastError(); return false; }
  hc.req = WinHttpOpenRequest(hc.con, L"GET", u.path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                              u.https ? WINHTTP_FLAG_SECURE : 0);
  if (!hc.req) { err = GetLastError(); return false; }
  std::wstring headers = L"User-Agent: OrcaFocusPanel/" + std::wstring(kAppVersion) + L"\r\n";
  if (!accept.empty()) headers += L"Accept: " + accept + L"\r\n";
  if (!WinHttpAddRequestHeaders(hc.req, headers.c_str(), (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
    err = GetLastError();
    return false;
  }
  if (!WinHttpSendRequest(hc.req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
    err = GetLastError();
    return false;
  }
  if (!WinHttpReceiveResponse(hc.req, nullptr)) {
    err = GetLastError();
    return false;
  }
  return true;
}

static DWORD httpStatus(HINTERNET req) {
  DWORD st = 0, sz = sizeof(st);
  if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz,
                           WINHTTP_NO_HEADER_INDEX))
    return 0;
  return st;
}

static bool httpReadAll(HINTERNET req, std::string& out, size_t maxBytes, DWORD& err) {
  err = 0;
  ULONGLONG deadline = GetTickCount64() + 30000;
  char buf[16384];
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(req, &avail)) { err = GetLastError(); return false; }
    if (avail == 0) break;
    if (out.size() + avail > maxBytes) return false;
    DWORD want = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
    DWORD got = 0;
    if (!WinHttpReadData(req, buf, want, &got)) { err = GetLastError(); return false; }
    if (got == 0) break;
    out.append(buf, got);
    if (GetTickCount64() > deadline) { err = ERROR_WINHTTP_TIMEOUT; return false; }
  }
  return true;
}

// Downloads into partPath. On non-200 returns true with status set and no file kept; err=0 with ok=false means size overflow.
static bool httpDownloadToFile(const std::wstring& url, const std::wstring& partPath, long long expectedSize, long long& gotBytes,
                               DWORD& status, DWORD& err) {
  gotBytes = 0;
  status = 0;
  err = 0;
  HttpConn hc;
  if (!httpOpen(url, L"application/octet-stream", hc, err)) return false;
  status = httpStatus(hc.req);
  if (status != 200) return true;
  HANDLE f = CreateFileW(partPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) { err = GetLastError(); return false; }
  ULONGLONG deadline = GetTickCount64() + 180000;  // overall download cap
  bool ok = true;
  char buf[32768];
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(hc.req, &avail)) { err = GetLastError(); ok = false; break; }
    if (avail == 0) break;
    if (expectedSize > 0 && gotBytes + (long long)avail > expectedSize) { err = 0; ok = false; break; }
    DWORD want = avail < sizeof(buf) ? avail : (DWORD)sizeof(buf);
    DWORD got = 0;
    if (!WinHttpReadData(hc.req, buf, want, &got)) { err = GetLastError(); ok = false; break; }
    if (got == 0) break;
    DWORD wr = 0;
    if (!WriteFile(f, buf, got, &wr, nullptr) || wr != got) { err = GetLastError(); ok = false; break; }
    gotBytes += got;
    if (GetTickCount64() > deadline) { err = ERROR_WINHTTP_TIMEOUT; ok = false; break; }
  }
  CloseHandle(f);
  return ok;
}

// ---- file checks ----

static long long fileSizeOf(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA fad{};
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return -1;
  ULARGE_INTEGER u;
  u.LowPart = fad.nFileSizeLow;
  u.HighPart = fad.nFileSizeHigh;
  return (long long)u.QuadPart;
}

static bool looksLikeExecutable(const std::wstring& path, long long size) {
  if (size < 100 * 1024) return false;
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  unsigned char buf[64];
  DWORD got = 0;
  bool ok = false;
  if (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got == sizeof(buf) && buf[0] == 'M' && buf[1] == 'Z') {
    DWORD peOff = (DWORD)buf[0x3C] | ((DWORD)buf[0x3D] << 8) | ((DWORD)buf[0x3E] << 16) | ((DWORD)buf[0x3F] << 24);
    if (peOff >= 0x40 && peOff < 0x10000000 && (long long)peOff + 4 <= size) {
      LONG hi = 0;
      DWORD lo = SetFilePointer(h, (LONG)peOff, &hi, FILE_BEGIN);
      unsigned char sig[4];
      DWORD g2 = 0;
      if (lo != INVALID_SET_FILE_POINTER && hi == 0 && ReadFile(h, sig, 4, &g2, nullptr) && g2 == 4 && sig[0] == 'P' &&
          sig[1] == 'E' && sig[2] == 0 && sig[3] == 0)
        ok = true;
    }
  }
  CloseHandle(h);
  return ok;
}

static bool sha256FileHex(const std::wstring& path, std::wstring& hexOut) {
  hexOut.clear();
  BCRYPT_ALG_HANDLE alg = nullptr;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return false;
  bool ok = false;
  BCRYPT_HASH_HANDLE hash = nullptr;
  HANDLE f = INVALID_HANDLE_VALUE;
  std::vector<unsigned char> obj, digest, buf(65536);
  do {
    DWORD objLen = 0, hashLen = 0, cb = 0;
    if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &cb, 0) != 0) break;
    if (BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&hashLen, sizeof(hashLen), &cb, 0) != 0) break;
    if (objLen == 0 || objLen > 4096 || hashLen != 32) break;
    obj.resize(objLen);
    digest.resize(hashLen);
    if (BCryptCreateHash(alg, &hash, obj.data(), objLen, nullptr, 0, 0) != 0) break;
    f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) break;
    bool readOk = true;
    for (;;) {
      DWORD got = 0;
      if (!ReadFile(f, buf.data(), (DWORD)buf.size(), &got, nullptr)) { readOk = false; break; }
      if (got == 0) break;
      if (BCryptHashData(hash, buf.data(), got, 0) != 0) { readOk = false; break; }
    }
    if (!readOk) break;
    if (BCryptFinishHash(hash, digest.data(), (DWORD)digest.size(), 0) != 0) break;
    static const wchar_t* hex = L"0123456789abcdef";
    hexOut.reserve(64);
    for (unsigned char b : digest) {
      hexOut.push_back(hex[b >> 4]);
      hexOut.push_back(hex[b & 0xF]);
    }
    ok = true;
  } while (false);
  if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
  if (hash) BCryptDestroyHash(hash);
  BCryptCloseAlgorithmProvider(alg, 0);
  return ok && hexOut.size() == 64;
}

// Probes the exe's own folder by creating, renaming and deleting a temp file.
static bool probeExeDirWritable(const std::wstring& exePath) {
  std::wstring dir = exeDirOf(exePath);
  std::wstring base = dir + L"\\.orca-update-probe-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
  std::wstring p1 = base + L".tmp";
  std::wstring p2 = base + L".tmp2";
  HANDLE h = CreateFileW(p1.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD wr = 0;
  bool ok = WriteFile(h, "probe", 5, &wr, nullptr) && wr == 5;
  CloseHandle(h);
  if (!ok) {
    DeleteFileW(p1.c_str());
    return false;
  }
  if (!MoveFileExW(p1.c_str(), p2.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(p1.c_str());
    return false;
  }
  DeleteFileW(p2.c_str());
  return true;
}

static bool writeAllBytes(const std::wstring& path, const std::string& data) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD wr = 0;
  bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &wr, nullptr) && wr == (DWORD)data.size();
  CloseHandle(h);
  return ok;
}

static std::wstring quoteArgW(const std::wstring& a) {
  if (a.empty()) return L"\"\"";
  if (a.find_first_of(L" \t\n\v\"") == std::wstring::npos) return a;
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

// PowerShell replacer. ASCII only so Windows PowerShell 5.1 reads it without a BOM.
// Paths / version arrive as args (Unicode-safe). It waits for the panel pid, stops any process
// running the same exe path (old daemon included), writes the pending-notify marker, swaps the
// exe with retries, relaunches in the same form (--follow when auto-start was on) and logs to update.log.
static const char* kUpdateHelperScript = R"PSS(param(
  [string]$Target = "",
  [string]$New = "",
  [int]$PanelPid = 0,
  [int]$Follow = 0,
  [string]$Marker = "",
  [string]$Log = "",
  [string]$Version = ""
)
$ErrorActionPreference = "Continue"
function Write-Log([string]$m) {
  if ($Log -eq "") { return }
  try {
    $ts = (Get-Date).ToString("yyyy-MM-dd HH:mm:ss.fff")
    [System.IO.File]::AppendAllText($Log, "[" + $ts + "] " + $m + "`r`n", (New-Object System.Text.UTF8Encoding($false)))
  } catch {}
}
Write-Log ("helper start target=" + $Target + " new=" + $New + " panelPid=" + $PanelPid + " follow=" + $Follow + " version=" + $Version)
if ($Target -eq "" -or $New -eq "") { Write-Log "helper fail missing args"; exit 2 }
# a. wait for the old panel process to exit (up to 15s)
$waited = "none"
try {
  $p = Get-Process -Id $PanelPid -ErrorAction SilentlyContinue
  if ($null -ne $p) {
    if ($p.WaitForExit(15000)) { $waited = "exit" } else { $waited = "timeout" }
  } else { $waited = "already" }
} catch { $waited = "err " + $_.Exception.Message }
Write-Log ("wait panel " + $waited)
Start-Sleep -Milliseconds 250
# b. stop leftover processes running this exact exe path (including any --follow daemon)
$exeName = [System.IO.Path]::GetFileName($Target)
$filter = "Name='" + $exeName.Replace("'", "''") + "'"
for ($round = 1; $round -le 4; $round++) {
  $found = @()
  try {
    $found = @(Get-CimInstance Win32_Process -Filter $filter -ErrorAction SilentlyContinue | Where-Object { $_.ExecutablePath -and ($_.ExecutablePath -ieq $Target) })
  } catch { Write-Log ("kill enumerate err " + $_.Exception.Message) }
  if ($found.Count -eq 0) { if ($round -eq 1) { Write-Log "kill residual none" }; break }
  foreach ($pr in $found) {
    try { Stop-Process -Id ([int]$pr.ProcessId) -Force -ErrorAction Stop; Write-Log ("kill residual pid=" + $pr.ProcessId + " round=" + $round) }
    catch { Write-Log ("kill residual fail pid=" + $pr.ProcessId + " " + $_.Exception.Message) }
  }
  Start-Sleep -Milliseconds 500
}
Start-Sleep -Milliseconds 200
# c. write the pending-notify marker before replacing
$markerWritten = $false
if ($Marker -ne "") {
  try {
    $mdir = [System.IO.Path]::GetDirectoryName($Marker)
    if ($mdir -and (-not (Test-Path -LiteralPath $mdir))) { [void](New-Item -ItemType Directory -Path $mdir -Force) }
    [System.IO.File]::WriteAllText($Marker, $Version, (New-Object System.Text.UTF8Encoding($false)))
    $markerWritten = $true
    Write-Log ("marker written " + $Marker + " version=" + $Version)
  } catch { Write-Log ("marker write fail " + $_.Exception.Message) }
}
# c. swap exe with retries: target -> target.old, new -> target
$old = $Target + ".old"
$replaced = $false
for ($i = 1; $i -le 20; $i++) {
  $stage = "start"
  try {
    if (Test-Path -LiteralPath $old) { Remove-Item -LiteralPath $old -Force -ErrorAction SilentlyContinue }
    $stage = "move-old"
    if (Test-Path -LiteralPath $Target) { [System.IO.File]::Move($Target, $old) }
    $stage = "move-new"
    [System.IO.File]::Move($New, $Target)
    $replaced = $true
    Write-Log ("replace ok attempt=" + $i)
    break
  } catch {
    Write-Log ("replace attempt " + $i + " fail stage=" + $stage + " " + $_.Exception.Message)
    try { if ((-not (Test-Path -LiteralPath $Target)) -and (Test-Path -LiteralPath $old)) { [System.IO.File]::Move($old, $Target) } } catch {}
    Start-Sleep -Milliseconds 400
  }
}
if (-not $replaced) {
  try {
    if ((-not (Test-Path -LiteralPath $Target)) -and (Test-Path -LiteralPath $old)) { [System.IO.File]::Move($old, $Target); Write-Log "restore old ok" }
  } catch { Write-Log ("restore old fail " + $_.Exception.Message) }
  if ($markerWritten) { try { Remove-Item -LiteralPath $Marker -Force -ErrorAction SilentlyContinue; Write-Log "marker removed" } catch {} }
  try { if (Test-Path -LiteralPath $New) { Remove-Item -LiteralPath $New -Force -ErrorAction SilentlyContinue } } catch {}
  try { if (Test-Path -LiteralPath ($New + ".part")) { Remove-Item -LiteralPath ($New + ".part") -Force -ErrorAction SilentlyContinue } } catch {}
  try {
    if ($Follow -ne 0) { Start-Process -FilePath $Target -ArgumentList "--follow" -WindowStyle Hidden; Write-Log "restart old follow" }
    else { Start-Process -FilePath $Target -WindowStyle Hidden; Write-Log "restart old" }
  } catch { Write-Log ("restart old fail " + $_.Exception.Message) }
  Write-Log "result fail"
  try { Remove-Item -LiteralPath $PSCommandPath -Force -ErrorAction SilentlyContinue } catch {}
  exit 1
}
# d. launch the new exe in the same startup form (follow daemon when auto-start is on)
try {
  if ($Follow -ne 0) { Start-Process -FilePath $Target -ArgumentList "--follow" -WindowStyle Hidden; Write-Log "launch new follow" }
  else { Start-Process -FilePath $Target -WindowStyle Hidden; Write-Log "launch new" }
} catch { Write-Log ("launch new fail " + $_.Exception.Message) }
Start-Sleep -Milliseconds 1500
$alive = @()
try {
  $alive = @(Get-CimInstance Win32_Process -Filter $filter -ErrorAction SilentlyContinue | Where-Object { $_.ExecutablePath -and ($_.ExecutablePath -ieq $Target) })
} catch {}
if ($alive.Count -eq 0) {
  try { Start-Process -FilePath $Target -WindowStyle Hidden; Write-Log "launch retry direct" } catch { Write-Log ("launch retry fail " + $_.Exception.Message) }
} else { Write-Log ("launch check count=" + $alive.Count) }
# cleanup old + temp files
for ($k = 1; $k -le 5; $k++) {
  if (-not (Test-Path -LiteralPath $old)) { break }
  try { Remove-Item -LiteralPath $old -Force -ErrorAction Stop; Write-Log "cleanup old ok" } catch { Start-Sleep -Milliseconds 300 }
}
try { Remove-Item -LiteralPath $New -Force -ErrorAction SilentlyContinue } catch {}
try { Remove-Item -LiteralPath ($New + ".part") -Force -ErrorAction SilentlyContinue } catch {}
Write-Log "result ok"
try { Remove-Item -LiteralPath $PSCommandPath -Force -ErrorAction SilentlyContinue } catch {}
exit 0
)PSS";

static std::wstring powershellPath() {
  wchar_t sys[MAX_PATH];
  DWORD n = GetEnvironmentVariableW(L"SystemRoot", sys, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    std::wstring p = std::wstring(sys) + L"\\System32\\WindowsPowerShell\\v1.0\\powershell.exe";
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
  }
  return L"powershell.exe";
}

// Background worker: check -> download -> verify, posting progress/results to the UI thread.
static DWORD WINAPI updateThread(LPVOID param) {
  UpdateOp* op = (UpdateOp*)param;
  std::wstring apiUrl = op->apiUrl;
  std::wstring dlOverride = op->downloadOverride;
  delete op;
  logLine(L"update check start url=" + apiUrl);

  // 1. GET releases/latest and parse it.
  HttpConn hc;
  DWORD err = 0;
  if (!httpOpen(apiUrl, L"application/vnd.github+json", hc, err)) {
    if (err == ERROR_WINHTTP_TIMEOUT) {
      logLine(L"update check fail reason=timeout");
      postUpdateResult(UpdateResult::Fail, L"", L"timeout", 12002);
    } else {
      logLine(L"update check fail reason=net err=" + std::to_wstring(err));
      postUpdateResult(UpdateResult::Fail, L"", L"net", err);
    }
    return 0;
  }
  DWORD status = httpStatus(hc.req);
  if (status != 200) {
    logLine(L"update check fail reason=http status=" + std::to_wstring(status));
    postUpdateResult(UpdateResult::Fail, L"", L"http", status);
    return 0;
  }
  std::string body;
  if (!httpReadAll(hc.req, body, 1024 * 1024, err)) {
    if (err == ERROR_WINHTTP_TIMEOUT) {
      logLine(L"update check fail reason=timeout");
      postUpdateResult(UpdateResult::Fail, L"", L"timeout", 12002);
    } else if (err != 0) {
      logLine(L"update check fail reason=net err=" + std::to_wstring(err));
      postUpdateResult(UpdateResult::Fail, L"", L"net", err);
    } else {
      logLine(L"update check fail reason=parse detail=too_large");
      postUpdateResult(UpdateResult::Fail, L"", L"parse", 0);
    }
    return 0;
  }
  JValue j;
  if (!parseJson(utf8ToWide(body), j) || j.type != JValue::Object) {
    logLine(L"update check fail reason=parse detail=json");
    postUpdateResult(UpdateResult::Fail, L"", L"parse", 0);
    return 0;
  }
  bool isDraft = j.getBool(L"draft", false);
  bool isPre = j.getBool(L"prerelease", false);
  if (isDraft || isPre) {
    logLine(L"update check ignored release draft=" + std::to_wstring(isDraft ? 1 : 0) + L" prerelease=" + std::to_wstring(isPre ? 1 : 0));
    postUpdateResult(UpdateResult::Latest, L"", L"", 0);
    return 0;
  }
  std::wstring tag = j.getStr(L"tag_name");
  std::wstring remoteVer = normalizeVersionTag(tag);
  std::vector<long long> rv, cv;
  if (!parseVersionNums(remoteVer, rv) || !parseVersionNums(kAppVersion, cv)) {
    logLine(L"update check fail reason=bad_tag tag=" + tag);
    postUpdateResult(UpdateResult::Fail, L"", L"bad_tag", 0);
    return 0;
  }
  if (compareVersionNums(rv, cv) <= 0) {
    logLine(L"update check latest current=" + std::wstring(kAppVersion) + L" remote=" + remoteVer);
    postUpdateResult(UpdateResult::Latest, remoteVer, L"", 0);
    return 0;
  }

  // 2. Find the exe asset.
  const JValue* asset = nullptr;
  const JValue* assets = j.get(L"assets");
  if (assets && assets->type == JValue::Array) {
    for (const auto& a : assets->arr) {
      if (a.type == JValue::Object && a.getStr(L"name") == L"OrcaFocusPanel.exe") {
        asset = &a;
        break;
      }
    }
  }
  if (!asset) {
    logLine(L"update check fail reason=no_asset remote=" + remoteVer);
    postUpdateResult(UpdateResult::Fail, remoteVer, L"no_asset", 0);
    return 0;
  }
  std::wstring dlUrl = asset->getStr(L"browser_download_url");
  std::wstring digest = trim(asset->getStr(L"digest"));
  double sizeNum = asset->getNum(L"size", 0);
  long long expected = (long long)sizeNum;
  logLine(L"update check available current=" + std::wstring(kAppVersion) + L" remote=" + remoteVer + L" size=" + std::to_wstring(expected));
  postUpdateResult(UpdateResult::Found, remoteVer, L"", 0);
  if (dlUrl.empty()) {
    logLine(L"update download fail reason=no_asset");
    postUpdateResult(UpdateResult::Fail, remoteVer, L"no_asset", 0);
    return 0;
  }
  if (expected <= 0 || expected > 64LL * 1024 * 1024 || (double)expected != sizeNum) {
    logLine(L"update download fail reason=bad_size size=" + std::to_wstring(expected));
    postUpdateResult(UpdateResult::Fail, remoteVer, L"bad_size", 0);
    return 0;
  }
  if (!dlOverride.empty()) dlUrl = dlOverride;

  // 3. The exe folder must be writable before we download anything.
  std::wstring target = currentExePath();
  if (target.empty() || !probeExeDirWritable(target)) {
    logLine(L"update probe writable=0 target=" + target);
    postUpdateResult(UpdateResult::Fail, remoteVer, L"not_writable", 0);
    return 0;
  }
  logLine(L"update probe writable=1 target=" + target);

  // 4. Download to OrcaFocusPanel.exe.new.part, then verify and rename to .new.
  std::wstring udir = updateDir();
  std::wstring newPath = udir + L"\\OrcaFocusPanel.exe.new";
  std::wstring partPath = newPath + L".part";
  DeleteFileW(partPath.c_str());
  logLine(L"update download start url=" + dlUrl + L" expected=" + std::to_wstring(expected));
  long long gotBytes = 0;
  DWORD dlStatus = 0, dlErr = 0;
  bool dlOk = httpDownloadToFile(dlUrl, partPath, expected, gotBytes, dlStatus, dlErr);
  if (dlStatus != 0 && dlStatus != 200) {
    DeleteFileW(partPath.c_str());
    logLine(L"update download fail reason=http status=" + std::to_wstring(dlStatus));
    postUpdateResult(UpdateResult::Fail, remoteVer, L"http", dlStatus);
    return 0;
  }
  if (!dlOk) {
    DeleteFileW(partPath.c_str());
    if (dlErr == ERROR_WINHTTP_TIMEOUT) {
      logLine(L"update download fail reason=timeout bytes=" + std::to_wstring(gotBytes));
      postUpdateResult(UpdateResult::Fail, remoteVer, L"timeout", 12002);
    } else if (dlErr != 0) {
      logLine(L"update download fail reason=net err=" + std::to_wstring(dlErr) + L" bytes=" + std::to_wstring(gotBytes));
      postUpdateResult(UpdateResult::Fail, remoteVer, L"net", dlErr);
    } else {
      logLine(L"update download fail reason=size_mismatch expected=" + std::to_wstring(expected) + L" got=" + std::to_wstring(gotBytes));
      postUpdateResult(UpdateResult::Fail, remoteVer, L"size_mismatch", 0);
    }
    return 0;
  }
  long long fsz = fileSizeOf(partPath);
  if (gotBytes != expected || fsz != expected) {
    DeleteFileW(partPath.c_str());
    logLine(L"update download fail reason=size_mismatch expected=" + std::to_wstring(expected) + L" got=" + std::to_wstring(gotBytes) +
            L" file=" + std::to_wstring(fsz));
    postUpdateResult(UpdateResult::Fail, remoteVer, L"size_mismatch", 0);
    return 0;
  }
  logLine(L"update download ok bytes=" + std::to_wstring(gotBytes));

  if (digest.empty()) {
    DeleteFileW(partPath.c_str());
    logLine(L"update verify fail reason=digest_missing");
    postUpdateResult(UpdateResult::Fail, remoteVer, L"digest_missing", 0);
    return 0;
  }
  std::wstring dl = toLower(digest);
  bool hexOk = dl.rfind(L"sha256:", 0) == 0 && dl.size() == 7 + 64;
  if (hexOk) {
    for (size_t i = 7; i < dl.size(); i++) {
      wchar_t c = dl[i];
      if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) { hexOk = false; break; }
    }
  }
  if (!hexOk) {
    DeleteFileW(partPath.c_str());
    logLine(L"update verify fail reason=digest_bad digest=" + digest);
    postUpdateResult(UpdateResult::Fail, remoteVer, L"digest_bad", 0);
    return 0;
  }
  std::wstring wantHex = dl.substr(7);
  std::wstring actual;
  if (!sha256FileHex(partPath, actual)) {
    DeleteFileW(partPath.c_str());
    logLine(L"update verify fail reason=hash_error");
    postUpdateResult(UpdateResult::Fail, remoteVer, L"io", 0);
    return 0;
  }
  if (actual != wantHex) {
    DeleteFileW(partPath.c_str());
    logLine(L"update verify fail reason=digest_mismatch expected=" + wantHex + L" actual=" + actual);
    postUpdateResult(UpdateResult::Fail, remoteVer, L"mismatch", 0);
    return 0;
  }
  logLine(L"update verify ok sha256=" + actual);
  if (!looksLikeExecutable(partPath, fsz)) {
    DeleteFileW(partPath.c_str());
    logLine(L"update verify fail reason=bad_exe size=" + std::to_wstring(fsz));
    postUpdateResult(UpdateResult::Fail, remoteVer, L"bad_exe", 0);
    return 0;
  }
  DeleteFileW(newPath.c_str());
  if (!MoveFileExW(partPath.c_str(), newPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DWORD e = GetLastError();
    DeleteFileW(partPath.c_str());
    logLine(L"update download fail reason=rename err=" + std::to_wstring(e));
    postUpdateResult(UpdateResult::Fail, remoteVer, L"io", 0);
    return 0;
  }
  logLine(L"update ready version=" + remoteVer + L" file=" + newPath + L" size=" + std::to_wstring(fsz) + L" sha256=" + actual);
  postUpdateResult(UpdateResult::Ready, remoteVer, L"", 0);
  return 0;
}

static bool startUpdateThread() {
  UpdateOp* op = new UpdateOp();
  std::wstring api = envOverride(L"ORCA_PANEL_UPDATE_API");
  op->apiUrl = api.empty() ? std::wstring(kUpdateApiDefault) : api;
  op->downloadOverride = envOverride(L"ORCA_PANEL_UPDATE_URL");
  HANDLE t = CreateThread(nullptr, 0, updateThread, op, 0, nullptr);
  if (!t) {
    delete op;
    return false;
  }
  CloseHandle(t);
  return true;
}

static void showUpdateToast(const std::wstring& s, ULONGLONG ms = 2600) {
  showToast(s, ms);
  logLine(L"update toast " + s);
}

// Writes apply-update.ps1 and starts the hidden PowerShell replacer. Follows the panel's own
// startup form: --follow when "Start with Orca" is on, direct panel otherwise.
static bool launchUpdateHelper(const std::wstring& ver) {
  std::wstring udir = updateDir();
  std::wstring scriptPath = udir + L"\\apply-update.ps1";
  if (!writeAllBytes(scriptPath, std::string(kUpdateHelperScript))) {
    logLine(L"update apply fail reason=write_helper");
    return false;
  }
  std::wstring target = currentExePath();
  if (target.empty()) {
    logLine(L"update apply fail reason=no_target");
    return false;
  }
  std::wstring newPath = udir + L"\\OrcaFocusPanel.exe.new";
  std::wstring marker = udir + L"\\pending-notify.txt";
  std::wstring ulog = udir + L"\\update.log";
  bool follow = g_autoStart;
  std::wstring ps = powershellPath();
  std::wstring cmd = quoteArgW(ps) + L" -NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -File " +
                     quoteArgW(scriptPath) + L" -Target " + quoteArgW(target) + L" -New " + quoteArgW(newPath) +
                     L" -PanelPid " + std::to_wstring(GetCurrentProcessId()) + L" -Follow " + (follow ? L"1" : L"0") +
                     L" -Marker " + quoteArgW(marker) + L" -Log " + quoteArgW(ulog) + L" -Version " + quoteArgW(ver);
  std::vector<wchar_t> buf(cmd.begin(), cmd.end());
  buf.push_back(0);
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(ps.c_str(), buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
    logLine(L"update apply fail reason=start_helper err=" + std::to_wstring(GetLastError()));
    return false;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  logLine(L"update apply helper pid=" + std::to_wstring(pi.dwProcessId) + L" target=" + target + L" new=" + newPath +
          L" follow=" + (follow ? L"1" : L"0") + L" version=" + ver);
  return true;
}

static void updateOpFinished() {
  InterlockedExchange(&g_updateBusy, 0);
  InterlockedExchange(&g_updateManualPending, 0);
  g_updateNextAuto = GetTickCount64() + kUpdateIntervalMs;
}

static void onUpdateResult(UpdateResult* r) {
  bool manual = InterlockedCompareExchange(&g_updateManualPending, 0, 0) != 0;
  switch (r->kind) {
    case UpdateResult::Latest:
      updateOpFinished();
      if (manual) showUpdateToast(L10(L"已是最新版本 v", L"Already on the latest version v") + std::wstring(kAppVersion));
      break;
    case UpdateResult::Found:
      if (manual) showUpdateToast(L10(L"发现新版本 v", L"New version v") + r->ver + L10(L"，正在更新…", L" found, updating…"));
      break;
    case UpdateResult::Ready: {
      updateOpFinished();
      showUpdateToast(L10(L"发现新版本 v", L"New version v") + r->ver + L10(L"，正在自动更新…", L" found, updating automatically…"), 4000);
      if (!launchUpdateHelper(r->ver)) {
        if (manual) showUpdateToast(L10(L"检查更新失败：", L"Update check failed: ") + updateReasonText(L"helper", 0), 3200);
        break;
      }
      if (g_hwnd) SetTimer(g_hwnd, TIMER_UPDATEQUIT, 1300, nullptr);
      break;
    }
    case UpdateResult::Fail:
      updateOpFinished();
      if (manual) showUpdateToast(L10(L"检查更新失败：", L"Update check failed: ") + updateReasonText(r->reasonKey, r->code), 3200);
      break;
  }
}

static void manualUpdateCheck() {
  logLine(L"update manual check");
  if (InterlockedCompareExchange(&g_updateBusy, 1, 0) == 0) {
    InterlockedExchange(&g_updateManualPending, 1);
    if (!startUpdateThread()) {
      InterlockedExchange(&g_updateBusy, 0);
      InterlockedExchange(&g_updateManualPending, 0);
      g_updateNextAuto = GetTickCount64() + kUpdateIntervalMs;
      logLine(L"update check fail reason=thread");
      showUpdateToast(L10(L"检查更新失败：", L"Update check failed: ") + updateReasonText(L"internal", 0), 3200);
    }
  } else {
    // Join the running check/download: its result will be reported as a manual result.
    InterlockedExchange(&g_updateManualPending, 1);
    logLine(L"update manual joined running check");
  }
}

static void updateTick() {
  if (g_updateNextAuto == 0) return;
  ULONGLONG now = GetTickCount64();
  if (now < g_updateNextAuto) return;
  if (InterlockedCompareExchange(&g_updateBusy, 1, 0) != 0) return;
  InterlockedExchange(&g_updateManualPending, 0);
  g_updateNextAuto = now + kUpdateIntervalMs;
  logLine(L"update auto trigger");
  if (!startUpdateThread()) {
    InterlockedExchange(&g_updateBusy, 0);
    logLine(L"update auto fail reason=thread");
  }
}

// First start after a replacement: toast once and consume the marker written by the helper.
static void showPendingUpdateNotice() {
  std::wstring marker = updateDir() + L"\\pending-notify.txt";
  HANDLE h = CreateFileW(marker.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return;
  char buf[128];
  DWORD got = 0;
  ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
  CloseHandle(h);
  DeleteFileW(marker.c_str());
  std::wstring ver = trim(utf8ToWide(std::string(buf, got)));
  if (!ver.empty() && ver[0] == 0xFEFF) ver = trim(ver.substr(1));
  std::wstring clean;
  for (wchar_t c : ver) {
    if ((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'.' || c == L'-' || c == L'+')
      clean.push_back(c);
    if (clean.size() >= 32) break;
  }
  if (clean.empty()) clean = kAppVersion;
  logLine(L"update notify version=" + clean + L" current=" + std::wstring(kAppVersion));
  showUpdateToast(L10(L"已更新到 v", L"Updated to v") + clean, 5000);
}

static const int kArchivePresets[4] = {3, 7, 14, 30};
static const int kArchiveCmdBase = 1020;

static void setArchiveDays(int d) {
  if (d < 1) d = 1;
  if (d > 365) d = 365;
  if (d == g_archiveDays) return;
  g_archiveDays = d;
  savePageState();
  RebuildLayout();
  if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
  showToast(g_lang == 1 ? (L"Range: last " + std::to_wstring(d) + L" days")
                        : (L"时间范围：近 " + std::to_wstring(d) + L" 天"));
  logLine(L"archive days " + std::to_wstring(d));
}

static void showArchiveRangeMenu(int sx, int sy) {
  HMENU menu = CreatePopupMenu();
  for (int i = 0; i < 4; i++) {
    std::wstring label = g_lang == 1 ? (L"Last " + std::to_wstring(kArchivePresets[i]) + L" days")
                                     : (L"近 " + std::to_wstring(kArchivePresets[i]) + L" 天");
    UINT flags = MF_STRING | (g_archiveDays == kArchivePresets[i] ? MF_CHECKED : 0);
    AppendMenuW(menu, flags, (UINT)(kArchiveCmdBase + i), label.c_str());
  }
  SetForegroundWindow(g_hwnd);
  int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, sx, sy, 0, g_hwnd, nullptr);
  DestroyMenu(menu);
  if (cmd >= kArchiveCmdBase && cmd < kArchiveCmdBase + 4) setArchiveDays(kArchivePresets[cmd - kArchiveCmdBase]);
}

static const wchar_t* windowTitle() { return L10(L"Orca 指挥台", L"Orca Panel"); }

static void toggleLanguage() {
  g_lang = (g_lang == 1) ? 0 : 1;
  savePageState();
  if (g_hwnd) SetWindowTextW(g_hwnd, windowTitle());
  if (g_searchEdit && g_placeholderActive) SetWindowTextW(g_searchEdit, placeholderText());
  RebuildLayout();
  wakeAll();  // refresh localized strings produced by the poll threads (status labels, errors)
  if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
  showToast(g_lang == 1 ? L"Language: English" : L"语言：简体中文");
  logLine(g_lang == 1 ? L"lang en" : L"lang zh");
}

static void handleMenuCmd(int cmd) {
  if (cmd >= kArchiveCmdBase && cmd < kArchiveCmdBase + 4) {
    setArchiveDays(kArchivePresets[cmd - kArchiveCmdBase]);
    return;
  }
  switch (cmd) {
    case 1001: manualRefresh(); break;
    case 1002: toggleTopmost(); break;
    case 1003: if (g_hwnd) DestroyWindow(g_hwnd); break;
    case 1004: toggleSound(); break;
    case 1005: toggleDnd(); break;
    case 1006: toggleCollapsed(); break;
    case 1007: toggleAutoStart(); break;
    case 1030: toggleLanguage(); break;
    case 1031: manualUpdateCheck(); break;
    default: break;
  }
}

static bool rowSelectable(const UiRow& r) {
  switch (r.kind) {
    case UiRow::Need: case UiRow::Archive: case UiRow::Unread:
    case UiRow::TabCard: case UiRow::BotRow: case UiRow::More:
      return true;
    default: return false;
  }
}

static void ensureRowVisible(const UiRow& r) {
  if (!g_hwnd) return;
  RECT rc;
  GetClientRect(g_hwnd, &rc);
  Metrics m = calcMetrics(rc.right, rc.bottom);
  int listH = m.listBottom - m.listTop;
  if (listH <= 0) return;
  int ry = r.y - g_scrollY;
  if (ry < 0) g_scrollY = r.y;
  else if (ry + r.h > listH) g_scrollY = r.y + r.h - listH;
  clampScroll();
}

static void moveSelection(int dir) {
  std::vector<int> idx;
  for (int i = 0; i < (int)g_rows.size(); i++) {
    if (rowSelectable(g_rows[(size_t)i])) idx.push_back(i);
  }
  if (idx.empty()) return;
  int cur = -1;
  for (int k = 0; k < (int)idx.size(); k++) {
    if (g_rows[(size_t)idx[(size_t)k]].key == g_selectedKey) {
      cur = k;
      break;
    }
  }
  int nk;
  if (cur < 0) nk = dir > 0 ? 0 : (int)idx.size() - 1;
  else nk = std::max(0, std::min((int)idx.size() - 1, cur + dir));
  g_selectedKey = g_rows[(size_t)idx[(size_t)nk]].key;
  ensureRowVisible(g_rows[(size_t)idx[(size_t)nk]]);
  if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
}

static bool selectionIsFirst() {
  for (const auto& r : g_rows) {
    if (!rowSelectable(r)) continue;
    return r.key == g_selectedKey;
  }
  return true;
}

static void openSelectedRow() {
  if (!g_hwnd || g_rows.empty()) return;
  RECT rc;
  GetClientRect(g_hwnd, &rc);
  Metrics m = calcMetrics(rc.right, rc.bottom);
  int target = -1;
  for (int i = 0; i < (int)g_rows.size(); i++) {
    if (rowSelectable(g_rows[(size_t)i]) && g_rows[(size_t)i].key == g_selectedKey) {
      target = i;
      break;
    }
  }
  if (target < 0) {
    for (int i = 0; i < (int)g_rows.size(); i++) {
      if (rowSelectable(g_rows[(size_t)i])) {
        target = i;
        break;
      }
    }
  }
  if (target < 0) return;
  UiRow row = g_rows[(size_t)target];
  g_selectedKey = row.key;
  int rowScreenY = m.listTop + row.y - g_scrollY;
  int x = rc.right / 2;
  int y = rowScreenY + row.h / 2;
  handleRowClick(row, x, y, m);
}

static void manualRefresh() {
  logLine(L"manual refresh");
  wakeAll();
}

static void applySnapshot() {
  if (!g_hwnd) return;
  UiState s;
  {
    AcquireSRWLockExclusive(&g_stateLock);
    s.bots = G.bots;
    s.items = G.itemNeeds;
    s.agents = G.agentNeeds;
    s.unread = G.unread;
    s.workingTabs = G.workingTabs;
    s.doneTabs = G.doneTabs;
    s.archive = G.archive;
    s.archiveLoaded = G.archiveLoaded;
    s.envHealth = G.envHealth;
    s.chatPreview = G.chatPreview;
    s.fastOk = G.fastError.empty();
    s.error = !G.fastError.empty() ? G.fastError : (!G.slowError.empty() ? G.slowError : G.archiveError);
    s.updatedAt = G.updatedFast > G.updatedSlow ? G.updatedFast : G.updatedSlow;
    s.loaded = G.updatedFast > 0;
    ReleaseSRWLockExclusive(&g_stateLock);
  }
  // Reconcile optimistic unread hides against fresh data.
  std::set<std::wstring> freshUnread;
  for (const auto& u : s.unread) freshUnread.insert(u.key);
  for (auto it = g_hideUnread.begin(); it != g_hideUnread.end();) {
    if (!freshUnread.count(it->first)) it = g_hideUnread.erase(it);
    else ++it;
  }

  // New needs / new unread detection for notifications (skip first snapshot and reconnects).
  if (g_ui.loaded && s.loaded && g_ui.fastOk && s.fastOk) {
    std::set<std::wstring> oldNeeds, oldUnread;
    for (const auto& it : g_ui.items) oldNeeds.insert(it.key);
    for (const auto& it : g_ui.agents) oldNeeds.insert(it.key);
    for (const auto& u : g_ui.unread) oldUnread.insert(u.key);
    std::vector<std::wstring> newNeeds, newUnread;
    for (const auto& it : s.items) {
      if (!oldNeeds.count(it.key)) newNeeds.push_back(!it.title.empty() ? it.title : it.bot);
    }
    for (const auto& it : s.agents) {
      if (!oldNeeds.count(it.key)) newNeeds.push_back(!it.bot.empty() ? it.bot : it.title);
    }
    for (const auto& u : s.unread) {
      if (!oldUnread.count(u.key)) {
        newUnread.push_back(!u.title.empty() ? u.title : (!u.workspaceName.empty() ? u.workspaceName : (!u.bot.empty() ? u.bot : u.env)));
      }
    }
    if ((!newNeeds.empty() || !newUnread.empty()) && !g_dnd) {
      auto part = [](const wchar_t* prefix, const std::vector<std::wstring>& v, const wchar_t* unit) {
        std::wstring out = std::wstring(prefix) + firstLine(v[0], 18);
        if (v.size() > 1) {
          out += g_lang == 1 ? (L" +" + std::to_wstring(v.size() - 1) + L" more")
                             : (L" 等 " + std::to_wstring(v.size()) + L" " + unit);
        }
        return out;
      };
      std::wstring msg;
      if (!newNeeds.empty()) msg += part(L10(L"需要你：", L"Needs you: "), newNeeds, L"项");
      if (!newUnread.empty()) {
        if (!msg.empty()) msg += L" · ";
        msg += part(L10(L"新未读：", L"New unread: "), newUnread, L"条");
      }
      g_notify = msg;
      g_notifyUntil = GetTickCount64() + 8000;
      g_notifyTargetPage = !newNeeds.empty() ? PAGE_NEEDS : PAGE_OVERVIEW;
      g_notifyOpenUnread = newNeeds.empty();
      logLine(L"notify " + msg);
      FLASHWINFO fwi{};
      fwi.cbSize = sizeof(fwi);
      fwi.hwnd = g_hwnd;
      fwi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
      FlashWindowEx(&fwi);
      if (g_soundOn) MessageBeep(MB_ICONASTERISK);
    }
  }

  g_ui = std::move(s);
  RebuildLayout();
  InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void resizeWindowForScale() {
  if (!g_hwnd) return;
  applyAppBarPos();
}

static void applyAppearance(const Appearance& a) {
  g_app = a;
  g_zoom = std::pow(1.2, a.zoomLevel);
  if (g_zoom < 0.64) g_zoom = 0.64;
  if (g_zoom > 2.5) g_zoom = 2.5;
  g_face = resolveFace(a.fontFamily);
  buildTheme(a.dark);
  createFonts();
  g_themeReady = true;
  if (g_hwnd) {
    if (g_bgBrush) DeleteObject(g_bgBrush);
    g_bgBrush = CreateSolidBrush(g_th.bg);
    if (g_editBrush) DeleteObject(g_editBrush);
    g_editBrush = CreateSolidBrush(g_th.inputBg);
    if (g_searchEdit) {
      SendMessageW(g_searchEdit, WM_SETFONT, (WPARAM)g_fEdit, TRUE);
      RedrawWindow(g_searchEdit, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
    }
    resizeWindowForScale();
    positionControls();
    RebuildLayout();
    InvalidateRect(g_hwnd, nullptr, FALSE);
  }
  logLine(L"appearance theme=" + a.theme + L" dark=" + (a.dark ? L"1" : L"0") + L" font=" + g_face +
          L" zoom=" + std::to_wstring(a.zoomLevel) + L" src=" + a.source);
}

static void reloadAppearance() {
  Appearance a;
  readOrcaAppearance(a);
  g_appStamp = appearanceStamp();
  if (g_themeReady && g_app.valid == a.valid && g_app.theme == a.theme && g_app.fontFamily == a.fontFamily &&
      std::fabs(g_app.zoomLevel - a.zoomLevel) < 0.001 && g_app.dark == a.dark) {
    return;
  }
  applyAppearance(a);
}

// =====================================================================
// Edit subclass
// =====================================================================

static LRESULT CALLBACK EditProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (msg == WM_KEYDOWN) {
    bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    if (ctrl && wParam >= '1' && wParam <= '4') {
      switchPage((int)(wParam - '1'));
      return 0;
    }
    if (ctrl && wParam == VK_TAB) {
      int dir = (GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1;
      switchPage((g_page + dir + PAGE_COUNT) % PAGE_COUNT);
      return 0;
    }
    if (wParam == VK_F5) {
      manualRefresh();
      return 0;
    }
    if (wParam == VK_ESCAPE) {
      if (!g_query.empty()) {
        clearSearch();
        SetFocus(g_hwnd);
        RebuildLayout();
        InvalidateRect(g_hwnd, nullptr, FALSE);
      } else {
        SetFocus(g_hwnd);
      }
      return 0;
    }
    if (wParam == VK_DOWN) {
      moveSelection(1);
      if (!g_selectedKey.empty()) SetFocus(g_hwnd);
      return 0;
    }
    if (wParam == VK_RETURN) {
      if (!trim(g_query).empty()) {
        openSelectedRow();
        if (g_hwnd && GetFocus() == h) SetFocus(g_hwnd);
      } else {
        SetFocus(g_hwnd);
      }
      return 0;
    }
    if (wParam == 'K' && ctrl) {
      SendMessageW(h, EM_SETSEL, 0, -1);
      return 0;
    }
  }
  if (msg == WM_CHAR && (wParam == VK_ESCAPE || wParam == VK_RETURN || wParam == VK_TAB)) return 0;
  return CallWindowProcW(g_oldEditProc, h, msg, wParam, lParam);
}

// =====================================================================
// Window procedure
// =====================================================================

static void showContextMenu(int sx, int sy) {
  HMENU menu = CreatePopupMenu();
  AppendMenuW(menu, MF_STRING, 1001, L10(L"立即刷新\tF5", L"Refresh now\tF5"));
  AppendMenuW(menu, MF_STRING | (g_topmost ? MF_CHECKED : 0), 1002, L10(L"置顶显示", L"Pin on top"));
  AppendMenuW(menu, MF_STRING | (g_collapsed ? MF_CHECKED : 0), 1006,
              g_collapsed ? L10(L"展开面板", L"Expand panel") : L10(L"折叠为迷你条", L"Collapse to mini strip"));
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (g_soundOn ? MF_CHECKED : 0), 1004, L10(L"提示音", L"Sound"));
  AppendMenuW(menu, MF_STRING | (g_dnd ? MF_CHECKED : 0), 1005, L10(L"免打扰", L"Do Not Disturb"));
  AppendMenuW(menu, MF_STRING | (g_autoStart ? MF_CHECKED : 0), 1007, L10(L"随 Orca 启动", L"Start with Orca"));
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  std::wstring updateLabel = L10(L"检查更新", L"Check for updates") + std::wstring(L" (v") + kAppVersion + L")";
  AppendMenuW(menu, MF_STRING, 1031, updateLabel.c_str());
  AppendMenuW(menu, MF_STRING, 1030, g_lang == 1 ? L"切换到中文" : L"Switch to English");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, 1003, L10(L"退出", L"Exit"));
  SetForegroundWindow(g_hwnd);
  int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, sx, sy, 0, g_hwnd, nullptr);
  DestroyMenu(menu);
  if (cmd != 0) handleMenuCmd(cmd);
}

static bool rowClickable(UiRow::Kind k) {
  return k == UiRow::Tiles || k == UiRow::More || k == UiRow::Need || k == UiRow::Archive || k == UiRow::Seg ||
         k == UiRow::Chips || k == UiRow::Unread || k == UiRow::BotRow || k == UiRow::WorkSeg ||
         k == UiRow::TabCard;
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (g_msgTaskbarCreated != 0 && msg == g_msgTaskbarCreated) {
    // Explorer restarted: re-register the AppBar reservation.
    g_appBarRegistered = false;
    g_lastAppBarRc = {0, 0, 0, 0};
    applyAppBarPos();
    return 0;
  }
  switch (msg) {
    case WM_APP_APPBAR: {
      if (wParam == ABN_POSCHANGED) applyAppBarPos();
      return 0;
    }
    case WM_APP_DOCKFIX: {
      placePanelWindow();
      return 0;
    }
    case WM_WINDOWPOSCHANGED: {
      // If anything (e.g. the shell right after ABM_SETPOS) moves us away from the reserved
      // strip, snap back. Guarded by g_inPlace so our own placement doesn't loop.
      if (!g_inPlace && g_appBarRegistered) PostMessageW(hwnd, WM_APP_DOCKFIX, 0, 0);
      break;
    }
    case WM_CREATE: {
      g_hwnd = hwnd;
      g_dpi = (int)queryDpiForWindow(hwnd);
      if (!g_themeReady) reloadAppearance();
      if (!g_bgBrush) g_bgBrush = CreateSolidBrush(g_th.bg);
      if (g_editBrush) DeleteObject(g_editBrush);
      g_editBrush = CreateSolidBrush(g_th.inputBg);
      createFonts();

      RECT rc;
      GetClientRect(hwnd, &rc);
      g_clientW = rc.right;
      g_clientH = rc.bottom;

      g_placeholderActive = true;
      g_searchEdit = CreateWindowExW(0, L"EDIT", placeholderText(),
                                     WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT, 0, 0, S(100), S(22),
                                     hwnd, (HMENU)(INT_PTR)ID_EDIT, GetModuleHandleW(nullptr), nullptr);
      if (g_searchEdit) {
        SendMessageW(g_searchEdit, WM_SETFONT, (WPARAM)g_fEdit, TRUE);
        g_oldEditProc = (WNDPROC)SetWindowLongPtrW(g_searchEdit, GWLP_WNDPROC, (LONG_PTR)EditProc);
      }
      positionControls();
      if (g_collapsed && g_searchEdit) ShowWindow(g_searchEdit, SW_HIDE);
      RebuildLayout();

      g_orcaHwnd = findOrcaMainWindow();
      g_orcaSeen = g_orcaHwnd != nullptr;
      logLine(std::wstring(L"orca window ") + (g_orcaHwnd ? L"found" : L"absent"));
      SetTimer(hwnd, TIMER_TICK, 1000, nullptr);
      SetTimer(hwnd, TIMER_ORCAWATCH, 1000, nullptr);
      SetTimer(hwnd, TIMER_ORCAFIT, 250, nullptr);
      g_updateNextAuto = GetTickCount64() + kUpdateFirstDelayMs;
      HANDLE t1 = CreateThread(nullptr, 0, fastPollThread, nullptr, 0, nullptr);
      if (t1) CloseHandle(t1);
      HANDLE t2 = CreateThread(nullptr, 0, slowPollThread, nullptr, 0, nullptr);
      if (t2) CloseHandle(t2);
      HANDLE t3 = CreateThread(nullptr, 0, archivePollThread, nullptr, 0, nullptr);
      if (t3) CloseHandle(t3);
      return 0;
    }
    case WM_SIZE: {
      g_clientW = LOWORD(lParam);
      g_clientH = HIWORD(lParam);
      positionControls();
      RebuildLayout();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_DPICHANGED: {
      g_dpi = HIWORD(wParam);
      createFonts();
      if (g_searchEdit) SendMessageW(g_searchEdit, WM_SETFONT, (WPARAM)g_fEdit, TRUE);
      g_lastAppBarRc = {0, 0, 0, 0};
      applyAppBarPos();
      positionControls();
      RebuildLayout();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_SETTINGCHANGE: {
      if (lParam && _wcsicmp((const wchar_t*)lParam, L"ImmersiveColorSet") == 0) reloadAppearance();
      return 0;
    }
    case WM_ACTIVATE: {
      if (LOWORD(wParam) != WA_INACTIVE) stopFlash();
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc;
      GetClientRect(hwnd, &rc);
      int W = rc.right, H = rc.bottom;
      if (W > 0 && H > 0) {
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, W, H);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        paintAll(mem, W, H);
        BitBlt(hdc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
      }
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_APP_REFRESH:
      applySnapshot();
      return 0;
    case WM_APP_TOAST: {
      std::wstring* s = (std::wstring*)lParam;
      if (s) {
        showToast(*s);
        delete s;
      }
      return 0;
    }
    case WM_APP_OPEN_DONE:
      scheduleReconcile();
      return 0;
    case WM_APP_UPDATE: {
      UpdateResult* r = (UpdateResult*)lParam;
      if (r) {
        onUpdateResult(r);
        delete r;
      }
      return 0;
    }
    case WM_CTLCOLOREDIT: {
      HDC dc = (HDC)wParam;
      SetTextColor(dc, g_placeholderActive ? g_th.dim : g_th.text);
      SetBkColor(dc, g_th.inputBg);
      return (LRESULT)g_editBrush;
    }
    case WM_COMMAND: {
      int id = LOWORD(wParam), code = HIWORD(wParam);
      if ((id >= 1001 && id <= 1007) || id == 1030 || id == 1031) {
        handleMenuCmd(id);
        return 0;
      }
      if (id >= kArchiveCmdBase && id < kArchiveCmdBase + 4) {
        handleMenuCmd(id);
        return 0;
      }
      if (id == ID_EDIT) {
        if (code == EN_SETFOCUS) {
          g_editFocused = true;
          if (g_placeholderActive) {
            g_placeholderActive = false;
            SetWindowTextW(g_searchEdit, L"");
          }
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (code == EN_KILLFOCUS) {
          g_editFocused = false;
          if (GetWindowTextLengthW(g_searchEdit) == 0) {
            g_placeholderActive = true;
            SetWindowTextW(g_searchEdit, placeholderText());
            if (!g_query.empty()) {
              g_query.clear();
              RebuildLayout();
            }
          }
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (code == EN_CHANGE) {
          if (!g_placeholderActive) {
            int len = GetWindowTextLengthW(g_searchEdit);
            std::wstring t;
            if (len > 0) {
              t.resize((size_t)len + 1);
              int n = GetWindowTextW(g_searchEdit, t.data(), len + 1);
              t.resize((size_t)(n > 0 ? n : 0));
            }
            if (t != g_query) {
              g_query = t;
              g_scrollY = 0;
              g_hoverKey.clear();
              g_selectedKey.clear();
              RebuildLayout();
              InvalidateRect(hwnd, nullptr, FALSE);
            }
          }
        }
        return 0;
      }
      break;
    }
    case WM_NCHITTEST: {
      // Docked to the left screen edge via AppBar: position is managed by the dock, no dragging.
      return HTCLIENT;
    }
    case WM_MOUSEMOVE: {
      int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
      if (g_collapsed) return 0;
      if (g_dragThumb) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        Metrics m = calcMetrics(rc.right, rc.bottom);
        ScrollInfo si = scrollInfo(m, rc.bottom);
        int trackH = si.track.bottom - si.track.top;
        int thumbH = si.thumb.bottom - si.thumb.top;
        int scrollable = trackH - thumbH;
        if (scrollable > 0 && g_maxScroll > 0) {
          int dy = y - g_dragStartY;
          int ns = g_dragStartScroll + (int)((long long)dy * g_maxScroll / scrollable);
          if (ns < 0) ns = 0;
          if (ns > g_maxScroll) ns = g_maxScroll;
          if (ns != g_scrollY) {
            g_scrollY = ns;
            InvalidateRect(hwnd, nullptr, FALSE);
          }
        }
        return 0;
      }
      RECT rc;
      GetClientRect(hwnd, &rc);
      Metrics m = calcMetrics(rc.right, rc.bottom);
      int nb = buttonAt(x, y, rc.right, m.headerH);
      int nt = (nb == 0) ? tabAt(x, y, m) : -1;
      std::wstring nk;
      int ri = (nb == 0 && nt < 0) ? rowAt(x, y) : -1;
      if (ri >= 0) {
        const UiRow& r = g_rows[(size_t)ri];
        if (r.kind == UiRow::Tiles) {
          int ti = tileAt(x, m);
          if (ti >= 0) nk = L"tile:" + std::to_wstring(ti);
        } else if (r.kind == UiRow::WorkSeg) {
          if (g_workSeg == 1 && ptIn(g_arcPillRect, x, y)) nk = L"arcrange";
          else {
            int si = workSegAt(x, m);
            if (si >= 0) nk = L"wseg:" + std::to_wstring(si);
          }
        } else if (r.kind == UiRow::ArcHeader) {
          if (ptIn(g_arcPillRect, x, y)) nk = L"arcrange";
        } else if (r.kind == UiRow::Seg) {
          int si = segAt(x, m);
          if (si >= 0) nk = L"seg:" + std::to_wstring(si);
        } else if (r.kind == UiRow::Chips) {
          if (ptIn(g_arcPillRect, x, y)) nk = L"arcrange";
          else {
            int ci = chipAt(x);
            if (ci >= 0) nk = L"chip:" + std::to_wstring(ci);
          }
        } else if (r.kind == UiRow::Need || r.kind == UiRow::Archive || r.kind == UiRow::Unread ||
                   r.kind == UiRow::BotRow || r.kind == UiRow::TabCard || r.kind == UiRow::More) {
          nk = r.key;
        }
      }
      if (nb != g_hoverBtn || nt != g_hoverTab || nk != g_hoverKey) {
        g_hoverBtn = nb;
        g_hoverTab = nt;
        g_hoverKey = nk;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      if (!g_mouseTracked) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd;
        TrackMouseEvent(&tme);
        g_mouseTracked = true;
      }
      return 0;
    }
    case WM_MOUSELEAVE: {
      g_mouseTracked = false;
      if (!g_hoverKey.empty() || g_hoverBtn != 0 || g_hoverTab != -1) {
        g_hoverKey.clear();
        g_hoverBtn = 0;
        g_hoverTab = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }
    case WM_LBUTTONDOWN: {
      SetFocus(hwnd);
      int x = GET_X_LPARAM(lParam), y = GET_Y_LPARAM(lParam);
      if (g_collapsed) {
        RECT crc;
        GetClientRect(hwnd, &crc);
        int bi = miniBlockAt(x, y, crc.right);
        toggleCollapsed();
        if (bi == 0) switchPage(PAGE_NEEDS);
        else if (bi == 1) openOverviewUnread();
        else if (bi == 2) switchPage(PAGE_WORKING);
        return 0;
      }
      RECT rc;
      GetClientRect(hwnd, &rc);
      Metrics m = calcMetrics(rc.right, rc.bottom);
      if (!g_notify.empty() && GetTickCount64() < g_notifyUntil && g_notifyRect.right > g_notifyRect.left &&
          ptIn(g_notifyRect, x, y)) {
        int target = g_notifyTargetPage;
        bool openUnread = g_notifyOpenUnread;
        dismissNotify();
        if (target == PAGE_NEEDS) g_needsSeg = 0;
        if (openUnread) openOverviewUnread();
        else if (target >= 0 && target < PAGE_COUNT) switchPage(target);
        RebuildLayout();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      int btn = buttonAt(x, y, rc.right, m.headerH);
      if (btn == 1) {
        DestroyWindow(hwnd);
        return 0;
      }
      if (btn == 2) {
        toggleTopmost();
        return 0;
      }
      if (btn == 3) {
        manualRefresh();
        return 0;
      }
      if (btn == 4) {
        toggleCollapsed();
        return 0;
      }
      if (g_arcPillRect.right > g_arcPillRect.left && ptIn(g_arcPillRect, x, y)) {
        POINT pt{g_arcPillRect.right, g_arcPillRect.bottom + S(2)};
        ClientToScreen(hwnd, &pt);
        showArchiveRangeMenu(pt.x, pt.y);
        return 0;
      }
      int tab = tabAt(x, y, m);
      if (tab >= 0) {
        switchPage(tab);
        return 0;
      }
      ScrollInfo si = scrollInfo(m, rc.bottom);
      if (si.visible && x >= m.W - S(10) && y >= m.listTop && y < m.listBottom) {
        if (y >= si.thumb.top && y < si.thumb.bottom) {
          g_dragThumb = true;
          SetCapture(hwnd);
          g_dragStartY = y;
          g_dragStartScroll = g_scrollY;
        } else {
          int dir = (y < si.thumb.top) ? -1 : 1;
          g_scrollY += dir * (m.listBottom - m.listTop) * 3 / 4;
          clampScroll();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      int ri = rowAt(x, y);
      if (ri >= 0) handleRowClick(g_rows[(size_t)ri], x, y, m);
      return 0;
    }
    case WM_LBUTTONUP:
      if (g_dragThumb) {
        g_dragThumb = false;
        ReleaseCapture();
      }
      return 0;
    case WM_MOUSEWHEEL: {
      if (g_collapsed) return 0;
      int delta = GET_WHEEL_DELTA_WPARAM(wParam);
      int step = S(56);
      g_scrollY -= (delta / WHEEL_DELTA) * step;
      clampScroll();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }
    case WM_SETCURSOR: {
      if (LOWORD(lParam) == HTCLIENT) {
        if (g_collapsed) {
          SetCursor(LoadCursorW(nullptr, IDC_HAND));
          return TRUE;
        }
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        if (!g_notify.empty() && GetTickCount64() < g_notifyUntil && g_notifyRect.right > g_notifyRect.left &&
            ptIn(g_notifyRect, pt.x, pt.y)) {
          SetCursor(LoadCursorW(nullptr, IDC_HAND));
          return TRUE;
        }
        RECT rc;
        GetClientRect(hwnd, &rc);
        Metrics m = calcMetrics(rc.right, rc.bottom);
        bool hand = buttonAt(pt.x, pt.y, rc.right, m.headerH) != 0;
        if (!hand) hand = tabAt(pt.x, pt.y, m) >= 0;
        if (!hand && g_arcPillRect.right > g_arcPillRect.left && ptIn(g_arcPillRect, pt.x, pt.y)) hand = true;
        if (!hand) {
          ScrollInfo si = scrollInfo(m, rc.bottom);
          if (si.visible && pt.x >= m.W - S(10) && pt.y >= m.listTop && pt.y < m.listBottom) hand = true;
        }
        if (!hand) {
          int ri = rowAt(pt.x, pt.y);
          if (ri >= 0) {
            UiRow::Kind k = g_rows[(size_t)ri].kind;
            hand = rowClickable(k);
            if (k == UiRow::Tiles) hand = tileAt(pt.x, m) >= 0;
          }
        }
        if (hand) {
          SetCursor(LoadCursorW(nullptr, IDC_HAND));
          return TRUE;
        }
      }
      break;
    }
    case WM_RBUTTONUP: {
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      ClientToScreen(hwnd, &pt);
      showContextMenu(pt.x, pt.y);
      return 0;
    }
    case WM_CONTEXTMENU: {
      int sx = GET_X_LPARAM(lParam), sy = GET_Y_LPARAM(lParam);
      if (sx == -1 && sy == -1) {
        POINT pt;
        GetCursorPos(&pt);
        sx = pt.x;
        sy = pt.y;
      }
      showContextMenu(sx, sy);
      return 0;
    }
    case WM_KEYDOWN: {
      bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (g_collapsed && (wParam == VK_RETURN || wParam == VK_SPACE)) {
        toggleCollapsed();
        return 0;
      }
      if (wParam == VK_F5) {
        manualRefresh();
        return 0;
      }
      if (ctrl && wParam >= '1' && wParam <= '4') {
        switchPage((int)(wParam - '1'));
        return 0;
      }
      if (ctrl && wParam == VK_TAB) {
        int dir = (GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1;
        switchPage((g_page + dir + PAGE_COUNT) % PAGE_COUNT);
        return 0;
      }
      if (wParam == 'K' && ctrl) {
        if (g_searchEdit) SetFocus(g_searchEdit);
        return 0;
      }
      if (wParam == VK_ESCAPE) {
        if (!g_query.empty()) {
          clearSearch();
          RebuildLayout();
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (!g_selectedKey.empty()) {
          g_selectedKey.clear();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }
      if (!g_collapsed) {
        if (wParam == VK_DOWN) {
          moveSelection(1);
          return 0;
        }
        if (wParam == VK_UP) {
          if (selectionIsFirst() && !g_query.empty() && g_searchEdit) {
            SetFocus(g_searchEdit);
            SendMessageW(g_searchEdit, EM_SETSEL, 0, -1);
          } else {
            moveSelection(-1);
          }
          return 0;
        }
        if (wParam == VK_RETURN) {
          openSelectedRow();
          return 0;
        }
      }
      if (wParam == VK_NEXT) {
        g_scrollY += listPageStep();
        clampScroll();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wParam == VK_PRIOR) {
        g_scrollY -= listPageStep();
        clampScroll();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wParam == VK_HOME) {
        g_scrollY = 0;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wParam == VK_END) {
        g_scrollY = g_maxScroll;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      break;
    }
    case WM_TIMER: {
      if (wParam == TIMER_RECONCILE) {
        KillTimer(hwnd, TIMER_RECONCILE);
        wakeAll();
        return 0;
      }
      if (wParam == TIMER_UPDATEQUIT) {
        KillTimer(hwnd, TIMER_UPDATEQUIT);
        DestroyWindow(hwnd);
        return 0;
      }
      if (wParam == TIMER_TICK) {
        bool need = false;
        if (!g_toast.empty() && GetTickCount64() >= g_toastUntil) {
          g_toast.clear();
          need = true;
        }
        if (!g_notify.empty() && GetTickCount64() >= g_notifyUntil) {
          g_notify.clear();
          g_notifyTargetPage = -1;
          g_notifyOpenUnread = false;
          g_notifyRect = {0, 0, 0, 0};
          need = true;
        }
        // restore optimistic hidden rows once their window expires
        ULONGLONG now = GetTickCount64();
        bool expired = false;
        for (auto it = g_hideUnread.begin(); it != g_hideUnread.end();) {
          if (now >= it->second) {
            it = g_hideUnread.erase(it);
            expired = true;
          } else {
            ++it;
          }
        }
        if (expired) {
          RebuildLayout();
          need = true;
        }
        g_tickCount++;
        if (g_tickCount % 2 == 0) {
          uint64_t st = appearanceStamp();
          if (st != g_appStamp) reloadAppearance();
        }
        if (g_tickCount % 20 == 0) need = true;
        updateTick();
        if (need) InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wParam == TIMER_ORCAFIT) {
        fitMaximizedOrca();
        return 0;
      }
      if (wParam == TIMER_ORCAWATCH) {
        HWND ow = findOrcaMainWindow();
        if (ow) {
          if (!g_orcaSeen) logLine(L"orca window found");
          g_orcaHwnd = ow;
          g_orcaSeen = true;
        } else if (g_orcaSeen) {
          logLine(L"orca window gone, exiting");
          DestroyWindow(hwnd);
        }
        return 0;
      }
      break;
    }
    case WM_DESTROY: {
      KillTimer(hwnd, TIMER_TICK);
      KillTimer(hwnd, TIMER_RECONCILE);
      KillTimer(hwnd, TIMER_ORCAWATCH);
      KillTimer(hwnd, TIMER_UPDATEQUIT);
      removeAppBar();
      g_hwnd = nullptr;
      AcquireSRWLockExclusive(&g_wakeLock);
      g_stop = true;
      ReleaseSRWLockExclusive(&g_wakeLock);
      WakeAllConditionVariable(&g_wakeCv);
      PostQuitMessage(0);
      return 0;
    }
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// =====================================================================
// Entry point
// =====================================================================

static const wchar_t* kClassName = L"OrcaFocusPanelWnd";

static void enableDpiAwareness() {
  HMODULE u32 = GetModuleHandleW(L"user32.dll");
  typedef BOOL(WINAPI * SetCtxFn)(HANDLE);
  auto setCtx = u32 ? (SetCtxFn)GetProcAddress(u32, "SetProcessDpiAwarenessContext") : nullptr;
  if (setCtx) {
    // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
    if (setCtx((HANDLE)-4)) return;
  }
  SetProcessDPIAware();
}

static int systemDpi() {
  HDC dc = GetDC(nullptr);
  int d = dc ? GetDeviceCaps(dc, LOGPIXELSX) : 96;
  if (dc) ReleaseDC(nullptr, dc);
  return d ? d : 96;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR lpCmdLine, int) {
  enableDpiAwareness();
  if (lpCmdLine && containsCI(lpCmdLine, L"--follow")) return followMain();

  HANDLE mutex = CreateMutexW(nullptr, FALSE, kPanelMutex);
  if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
    HWND existing = FindWindowW(kClassName, nullptr);
    if (existing) {
      ShowWindow(existing, SW_SHOW);
      SetWindowPos(existing, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    }
    return 0;
  }

  logLine(L"启动");
  g_dpi = systemDpi();
  loadPageState();
  bool regFollow = readAutoStart();
  if (!g_followStateLoaded) {
    // First run of the follow feature: enable 随 Orca 启动 by default.
    if (setAutoStart(true)) regFollow = true;
    logLine(L"follow init on");
  }
  g_autoStart = regFollow;
  savePageState();
  if (g_autoStart) startFollowDaemon();
  g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
  reloadAppearance();

  HICON hIconBig = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                     GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
  HICON hIconSmall = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                       GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = kClassName;
  wc.hIcon = hIconBig;
  wc.hIconSm = hIconSmall;
  if (!RegisterClassExW(&wc)) return 1;

  int width = S(g_collapsed ? 48 : 320);
  RECT wa{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
  int height = wa.bottom - wa.top;

  HWND hwnd = CreateWindowExW(0, kClassName, windowTitle(), WS_POPUP | WS_CLIPCHILDREN, wa.left, wa.top, width, height, nullptr,
                              nullptr, hInst, nullptr);
  if (!hwnd) return 1;
  if (hIconBig) SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)hIconBig);
  if (hIconSmall) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)hIconSmall);

  SetWindowPos(hwnd, HWND_TOPMOST, wa.left, wa.top, width, height, SWP_SHOWWINDOW | SWP_NOACTIVATE);
  applyAppBarPos();
  UpdateWindow(hwnd);
  showPendingUpdateNotice();

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  AcquireSRWLockExclusive(&g_wakeLock);
  g_stop = true;
  ReleaseSRWLockExclusive(&g_wakeLock);
  WakeAllConditionVariable(&g_wakeCv);
  logLine(L"退出");
  return (int)msg.wParam;
}
