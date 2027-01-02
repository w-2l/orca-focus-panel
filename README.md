# Orca Focus Panel

**English** | [简体中文](README.zh-CN.md)

Native C++ Win32 panel docked to the left screen edge, showing live Orca activity. Click a card to jump. Single exe, no runtime.

![Overview](docs/screenshots/overview.png)

## Features

- Pages: Overview, Needs You, Working, Bots.
- Needs You: `Pending | Archived`; Pending `Needs you/In progress/Planned/Waiting`; Archived `All/Done/Cancelled` + 3/7/14/30 days.
- Working: `Working | Done`; one card per tab (status, title, latest reply, Agent icon + Bot); Done covers 3/7/14/30 days.
- Click any card to jump and wake Orca.
- Search, keyboard nav, reminders, status bar.
- Follows Orca theme/font/zoom; AppBar dock; starts with Orca; collapses to a 48 px strip.
- English / 中文 UI follows Windows language; switch in the right-click menu.
- Auto-update: checks GitHub releases at start and every 6 h; right-click → Check for updates (v current); verifies SHA-256, replaces exe and restarts.

## Download

[Release v1.2.0](https://github.com/w-2l/orca-focus-panel/releases/tag/v1.2.0) — `OrcaFocusPanel.exe`

## Build

MinGW-w64 g++ and windres: run `build.cmd` → `bin\OrcaFocusPanel.exe`.

## License

MIT
