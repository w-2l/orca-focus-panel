# Orca 指挥台

[English](README.md) | **简体中文**

原生 C++ Win32 面板，停靠在屏幕左侧，实时显示 Orca 动态。点击卡片直接跳到 Orca 里对应的标签页或工作区。单 exe，无运行时依赖。

![总览](docs/screenshots/overview.png)

## 功能

- 页面：总览、需要我（待处理 + 已归档）、工作中、Bots。
- 需要我：`待处理｜已归档` 胶囊切换；待处理按 `需要你 / 进行中 / 已计划 / 等待中` 四个栏目竖排（标题带数量），已归档按 `全部 / 已完成 / 已取消` 分栏并按近 3/7/14/30 天筛选；搜索时混排显示全部状态；条目标题带 `#编号`。
- 工作中：`工作中｜已完成` 胶囊切换；每张卡片一个 tab（状态标记、标题、最新回复、Agent 图标 + Bot）；已完成按近 3/7/14/30 天筛选。
- 点击卡片跳转并唤醒 Orca。
- 全局搜索、键盘导航、新事项提醒、底部状态栏。
- 跟随 Orca 主题 / 字体 / 缩放；AppBar 停靠；随 Orca 启动；可折叠为 48px 迷你条。
- 中英文界面：默认跟随 Windows 显示语言，右键菜单可切换。
- 自动更新：启动约 12 秒后自动检查 GitHub Release，之后每 6 小时一次；右键「检查更新 (v当前版本)」可手动检查；下载并校验 SHA-256 后自动替换 exe 并重启；安装目录不可写时提示手动下载。

## 下载

[Release v1.2.0](https://github.com/w-2l/orca-focus-panel/releases/tag/v1.2.0) — `OrcaFocusPanel.exe`

## 构建

需要 MinGW-w64 g++ 与 windres：运行 `build.cmd` → `bin\OrcaFocusPanel.exe`。

## 许可证

MIT
