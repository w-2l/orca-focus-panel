# Orca Focus Panel (orca-focus-panel)

**English** | [简体中文](README.zh-CN.md)

A native **C++ Win32** panel that docks to the left edge of the screen and shows live Orca activity. Click any card to jump straight to the matching tab or workspace in Orca. Single exe, no Electron / browser / Node runtime.

## Screenshot

![Overview](docs/screenshots/overview.png)

## Features

### Pages

- **Overview**
  - Three clickable stat tiles: Needs You, Unread, Working.
  - Previews of each section with a "View all N" link.
  - Shows "All quiet · nothing to do" when everything is empty.
- **Needs You**
  - Segmented toggle: `Pending N | Archived M`.
  - Pending: needs-you items from every Bot, plus blocked / waiting agents.
  - Archived: full item list from every Bot, newest first, up to 200 items.
    - Status filter chips: All, Needs you, In progress, Waiting, Done, Cancelled.
    - Card: status badge, title, close note (or question summary), `Bot · env · #number`, time.
    - Click opens `orca://bot/<id>?botItem=<n>`.
- **Unread**
  - Workspaces / Bot chats with unread messages, with the latest message preview.
- **Working**
  - Capsule toggle `Working N | Done M`; always opens on Working.
  - One card per tab (one agent session), no workspace grouping; local first, then by recent activity.
  - Card layout:
    - Left gutter: green dot for working (`Now`, or `Nm ago` after a minute); for finished tabs ✓ success (green), ⚠ failure (red), ✕ cancellation (grey).
    - Title: bold tab title (`conversationName`, falling back to `taskTitle` / `prompt` / `displayName`).
    - Body: aligned with the title, max two lines with ellipsis.
    - Footer: Agent icon + Bot name (workspace name if there is no Bot).
  - Body source: `lastAssistantMessage` → for working tabs without one, parallel `orca agent read <sessionId>` (4 s cache) → last user `prompt` → `Replying…` / `(no reply yet)`.
  - Done: tabs not working (state not `working` / `blocked` / `waiting`) active within the last N days.
    - Range pill `Last N days ▾`: 3 / 7 / 14 / 30 days (default 7), saved as `archiveDays` in `state.json` (hand-edited 1–365 also honored).
  - Empty states for both capsules.
  - Clicking a card jumps by tab and restores a minimized Orca.
  - Done tabs are not counted in the tab badge, mini strip, or Overview tiles.
- **Bots**
  - All Bots: local first, then by recent activity; status dot + name + state or time.

### Appearance & Window

- **Follows Orca appearance**: theme (dark / light / system), UI font, and UI zoom.
  - Source: `%USERPROFILE%\.orca\settings.json` (preferred), else read-only SQLite `profile-state.db` of the active profile (`src/appearance.cpp`).
  - Polls every 2 s, so theme / font / zoom changes apply without restart.
- **AppBar dock**: left edge, full height, topmost by default; the reserved strip shrinks to 48 px when collapsed. The header cannot be dragged while docked.
- **Start with Orca** (context-menu toggle, on by default)
  - Writes `HKCU\...\Run` value `OrcaFocusPanel` = `"<exe path>" --follow`.
  - `--follow` is a hidden daemon mode of the same exe: launches the panel when Orca appears and exits when Orca closes.
  - Closing the panel manually does not relaunch it until Orca appears again.
- **Maximized side-by-side (pseudo-maximize)**
  - Frameless Electron Orca ignores the work area when maximized; the panel restores it, fits it beside the panel, and keeps tracking it.
  - Stops tracking once the user moves or resizes Orca.
  - Restores true maximize on panel exit.

### Interaction

- **Collapsed mini strip**
  - 48 px strip: logo + three vertical counters (Needs You / Unread / Working; grey at 0) + expand arrow and mute mark.
  - Icons: Needs You = bell, Unread = envelope, Working = gears; Do Not Disturb = bell with slash.
  - Clicking a counter expands straight to that page; collapsed state is remembered in `state.json`.
- **Global search**
  - `Ctrl+K` to focus; empty shows the current page, typing switches to grouped cross-page results: Needs You / Archived / Unread / Working / Done / Bots, each with a count.
  - Matches title, body, Bot, env, workspace, Agent type; `Esc` clears and returns.
- **Keyboard navigation**
  - `↑/↓` moves the selection across clickable rows and scrolls it into view; `Enter` opens it.
  - `↓` from the search box jumps to the first result; `↑` on the first result returns to the search box; `Esc` steps back.
- **Reminders**
  - New Needs You or Unread items show a one-line banner and flash the taskbar for 8 s; clicking the banner opens that page.
  - Optional sound (off by default); Do Not Disturb disables banner, flash and sound.
- **Status bar**
  - Left: `Updated HH:MM:SS` + per-environment health dots (green ok, red failed).
  - Right: `Done today N` + `· muted` under Do Not Disturb.
- **Precise jumps** (background thread, never blocks the UI)
  - Local Bot chat: `orca bot chats open <sessionId> --bot <name> --focus --json`.
  - Git workspace: `orca worktree activate --worktree id:<worktreeId> [--environment <env>] --json`.
  - Fallback: `orca://bot/<botId>` deep link; each failed step falls through to the next.
  - After a jump, a minimized or hidden Orca window is restored and brought to front.
- **Header & context menu**
  - Header: logo + title + collapse / refresh / pin / close buttons.
  - Context menu: Refresh (F5), Pin on top, Collapse to mini strip, Sound, Do Not Disturb, Start with Orca, Exit.

### Icons

- App icon: rounded square with three dotted lines (`src/app.ico`, generated by `tools/make-icon.js`), also drawn as the header logo with theme-aware colors.
- Agent icons: taken from the Orca repo (`stablyai/orca`).
  - Color icons: `src/shared/agent-icons/*.png`.
  - Monochrome icons: inline SVGs from `agent-icon-glyphs.tsx` / `provider-icons.tsx`, rendered to PNG by `tools/make-agent-icons.js` (headless Chrome) and tinted to the theme text color at runtime.
  - 49 icons embedded in the exe (`src/agent-icons/` + `src/app.rc`), drawn with GDI+; unknown types fall back to a letter badge.

## Data Sources

All data comes from the official `orca` CLI (background threads, `ORCA_*` env vars stripped, console hidden):

- **Fast poll** (every 3 s): `orca bot list` + `orca worktree ps` per environment; builds Working / Done tab cards (adds parallel `orca agent read` for working tabs without a body).
- **Slow poll** (every 9 s): `orca bot item list --status needs-you` per Bot; plus `orca bot chats` for Bots with unread messages.
- **Archive poll** (every 60 s): `orca bot item list --all --limit 100` per Bot.
- **Fault tolerance**
  - Slow and archive polls retry once; `No bot named ...` (deleted Bot) and paused Bots are only logged.
  - Real failures log `slow fail <bot>` / `archive fail <bot>`; the red error strip only shows on Overview, Needs You, and Bots.

## Build

Requires MinGW-w64 g++ and windres (e.g. `scoop install gcc`). From the repo root:

```bat
build.cmd
```

- Output: `bin\OrcaFocusPanel.exe` (statically linked, no runtime DLLs).
- Flags: `-std=c++17 -O2 -municode -mwindows -static -static-libgcc -static-libstdc++`.
- Resources: `src\app.rc` compiled with `windres -O coff`.
- Libraries: `shell32 user32 gdi32 advapi32 ole32 uuid gdiplus`.

Regenerate icons (only after icon changes; Node.js, no dependencies):

```bat
node tools\make-icon.js
node tools\make-agent-icons.js
```

`make-agent-icons.js` needs local Chrome; after adding or removing an Agent icon, update both `src/app.rc` and `agentIconResId` in `src/main.cpp`.

## Run

- Double-click `bin\OrcaFocusPanel.exe`, or let the Run entry `"<exe path>" --follow` launch it when Orca opens.
- Single instance: launching again brings the existing window to front.
- Closing the window exits the panel (no tray icon).
- Shortcuts:
  - `Ctrl+1..5` switch pages (clears search), `Ctrl+Tab` cycles pages, `F5` refreshes, `Ctrl+K` focuses search.
  - `↑/↓` select a row, `Enter` opens it, `Esc` clears search / selection.
  - `PageUp / PageDown / Home / End` scroll.
- Log: `%LOCALAPPDATA%\OrcaFocusPanel\panel.log` (startup, appearance, page switches, poll failures, reminders, jumps and more).
- UI state: `%LOCALAPPDATA%\OrcaFocusPanel\state.json` — `{"page":N,"collapsed":0|1,"dnd":0|1,"sound":0|1,"follow":0|1,"archiveDays":7}`.

## Project Structure

| File | Purpose |
| --- | --- |
| `src/orca.h` / `src/orca.cpp` | Utilities, minimal JSON parser, `orca` CLI runner (CreateProcessW + pipes + cleaned env), `orca://` deep links |
| `src/appearance.h` / `src/appearance.cpp` | Orca theme / font / zoom: `settings.json` + read-only SQLite (WAL) parser + system theme registry |
| `src/main.cpp` | Data model and parsing, fast / slow / archive polls, theme and fonts, five-page layout and GDI painting, tab cards and GDI+ icons, search, keyboard navigation, mini strip, reminders, status bar, hit testing, async jumps, AppBar dock, Orca window tracking, `--follow` daemon |
| `src/app.rc` / `src/app.ico` | App icon (ID 1) and Agent icons (RCDATA 101–150) |
| `src/agent-icons/` | Agent icon PNGs (Orca repo color icons + generated monochrome glyphs) |
| `tools/make-icon.js` | Pure Node generator for the multi-size ICO and preview PNG |
| `tools/make-agent-icons.js` | Renders Orca inline SVG Agent icons to `src/agent-icons/glyph-*.png` via headless Chrome |
| `docs/screenshots/` | README screenshots |
| `design/impeccable/` | Design reference copy (Apache-2.0, see `design/impeccable/LICENSE`) |
| `build.cmd` | Build script (windres + g++) |

## License

MIT, see `LICENSE`.
