# Orca Focus Panel

**English** | [简体中文](README.zh-CN.md)

A native C++ Win32 panel docked to the left edge of the screen, showing live Orca activity. Click a card to jump to the matching tab or workspace in Orca. Single exe, no runtime.

![Overview](docs/screenshots/overview.png)

## Features

- Pages: Overview, Needs You (pending + archived items), Working, Bots.
- Needs You: `Pending | Archived`; Pending sections `Needs you/In progress/Planned/Waiting`; Archived `All/Done/Cancelled` + 3/7/14/30-day range; search mixes all statuses.
- Working: `Working | Done` capsule tabs; one card per tab (status mark, title, latest reply, Agent icon + Bot); Done covers the last 3/7/14/30 days.
- Click any card to jump and wake Orca.
- Global search, keyboard navigation, reminders, status bar.
- Follows Orca theme, font and zoom; AppBar dock; starts with Orca; collapses to a 48 px mini strip.
- English and 中文 UI: follows the Windows display language; switch in the right-click menu.

## Download

[Release v1.0.0](https://github.com/w-2l/orca-focus-panel/releases/tag/v1.0.0) — `OrcaFocusPanel.exe`

## Build

MinGW-w64 g++ and windres: run `build.cmd` → `bin\OrcaFocusPanel.exe`.

## License

MIT
