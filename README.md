# Orca 指挥台（orca-focus-panel）

原生 **C++ Win32** 小程序：停靠在屏幕左侧，实时显示 Orca 的动态；点击卡片直接跳到 Orca 里对应的标签页 / 工作区。
不依赖 Electron / 浏览器 / Node 运行时，单个 exe 即开即用。

## 截图

| 总览 | 工作中 · 已完成 |
| --- | --- |
| <img src="docs/screenshots/overview.png" width="300" alt="总览"> | <img src="docs/screenshots/working-done.png" width="300" alt="工作中 · 已完成"> |

## 功能

### 页面

- **总览**
  - 三个可点击统计磁贴：需要我 / 未读 / 工作中。
  - 各分区预览（需要我、未读、工作中、最近 Bot），每段带「查看全部 N」入口。
  - 全部为空时显示「一切安静 · 没有待办」。
- **需要我**
  - 二段切换：`待处理 N｜留档 M`。
  - 待处理：各 Bot 的 needs-you 条目，以及卡住 / 等你回应的 agent。
  - 留档：各 Bot 的全部条目，按关闭 / 更新时间倒序，最多 200 条。
    - 状态筛选胶囊：全部 / 需要我 / 进行中 / 等待中 / 已完成 / 已取消。
    - 卡片：状态徽标（已完成绿、已取消灰、需要我琥珀、进行中蓝、等待中紫、计划中灰）、标题、关闭说明（没有则显示问题摘要）、`Bot · 环境 · #编号`、时间。
    - 点击跳转 `orca://bot/<id>?botItem=<n>`。
- **未读**
  - 列出有未读的工作区 / Bot 会话，附最新消息摘要。
- **工作中**
  - 顶部胶囊二段切换 `工作中 N｜已完成 M`，进入页面默认「工作中」。
  - 每张卡片代表一个 tab（一个 agent 会话），不按工作区分组；本机在前，其余按最近活动倒序。
  - 卡片结构：
    - 左栏状态：工作中为绿色圆点（右侧时间 `现在`，超过 1 分钟显示 `N前`）；已结束为绿色 ✓ success / 红色 ⚠ failure / 灰色 ✕ cancellation。
    - 标题：粗体 tab 标题（`conversationName`，缺失时依次回退 `taskTitle` / `prompt` / `displayName`）。
    - 正文：与标题左对齐，最多两行，超出省略。
    - 底部：Agent 图标 + Bot 名（没有 Bot 时显示工作区名）。
  - 正文来源：`lastAssistantMessage` → 工作中缺失时并行 `orca agent read <sessionId>` 取最新 assistant 回复（4 秒缓存）→ 最后一条用户消息 `prompt` → `正在回复…` / `（暂无回复）`。
  - 已完成：不在工作中（状态非 `working` / `blocked` / `waiting`）且最后活动在近 N 天内的 tab。
    - 范围胶囊 `近 N 天 ▾`：可选 3 / 7 / 14 / 30 天（默认 7），保存到 `state.json` 的 `archiveDays`（也可手改 1–365，重启生效）。
  - 空状态：两个胶囊各自显示对应的空列表提示。
  - 点击卡片按 tab 跳转（并唤醒最小化的 Orca）。
  - 「已完成」数量不计入顶部标签、迷你栏、总览磁贴与预览。
- **Bots**
  - 全部 Bot：本机在前，其余按最近活动排序；状态点 + 名称 + 状态或时间。

### 外观与窗口

- **跟随 Orca 外观**：读取主题（暗 / 亮 / 跟随系统）、界面字体、UI 缩放级别，并同步缩放字号、间距与窗口宽度。
  - 数据源：`%USERPROFILE%\.orca\settings.json`（存在时优先），否则只读解析 `%APPDATA%\orca\orca-profile-index.json` 指向的当前档案 `profile-state.db`（SQLite WAL，`src/appearance.cpp`）。
  - 每 2 秒检查设置变化，Orca 里换主题 / 字体 / 缩放后自动刷新。
- **AppBar 停靠**：贴左全高，默认置顶；折叠为迷你条时停靠区同步缩到 48px。停靠模式下头部不能拖动。
- **随 Orca 启动**（右键菜单开关，默认开启）
  - 写入 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`：`OrcaFocusPanel` = `"<exe 路径>" --follow`。
  - `--follow` 是同一 exe 的隐藏守护模式：Orca 出现时拉起面板，Orca 退出后面板自动退出。
  - 手动关闭面板不会被立刻重拉，直到 Orca 下次重新出现。
- **最大化并排（伪最大化）**
  - Orca 是无边框 Electron 窗口，最大化时会盖住整个屏幕；面板检测到后把它还原并贴合到面板右侧的工作区，持续跟踪。
  - 用户手动移动 / 缩放 Orca 后停止跟踪。
  - 面板退出时把仍处于伪最大化的 Orca 还原为真正的最大化。

### 交互

- **折叠迷你条**
  - 折叠后为 48px 窄条：logo + 需要我 / 未读 / 工作中三个纵向计数块（数量为 0 时变灰）+ 展开箭头与静音标记。
  - 每块带专属图标：需要我 = 铃铛、未读 = 信封、工作中 = 齿轮；免打扰 = 带斜杠的铃铛。
  - 点击计数块展开并直达对应页面；折叠状态记忆在 `state.json`。
- **全局搜索**
  - `Ctrl+K` 聚焦；空搜索显示当前页，输入后变为跨页分组结果：需要我 / 留档 / 未读 / 工作中 / 已完成 / Bots，每组带数量。
  - 匹配标题、正文、Bot、环境、工作区、Agent 类型；`Esc` 清空回原页。
- **键盘导航**
  - `↑/↓` 在可点击行之间移动选中高亮并滚动可见；`Enter` 打开选中行。
  - 搜索框按 `↓` 跳到第一条结果；结果第一项按 `↑` 回到搜索框；`Esc` 逐级取消。
- **新事项提醒**
  - 出现新的「需要我」或新的未读时，顶部弹出一行轻提示并闪烁任务栏，8 秒后自动消失；点击提示条跳到对应页面。
  - 提示音默认关闭（右键菜单开启）；「免打扰」开启后不弹提示、不闪烁、不响。
- **状态栏**
  - 左侧：`更新于 HH:MM:SS` + 各环境健康点（绿 = 正常，红 = 失败）。
  - 右侧：`今日完成 N`（今天关闭且状态为已完成的条目数），免打扰时追加 `· 静音`。
- **精确跳转**（后台线程执行，不阻塞界面）
  - 本机 Bot 会话：`orca bot chats open <sessionId> --bot <name> --focus --json`。
  - git 工作区：`orca worktree activate --worktree id:<worktreeId> [--environment <env>] --json`。
  - 其余回退 `orca://bot/<botId>` 深链；上一级失败自动尝试下一级。
  - 跳转成功后把最小化 / 隐藏的 Orca 主窗口恢复并切到前台。
- **头部与右键菜单**
  - 头部：logo + 标题 + 折叠 / 刷新 / 置顶 / 关闭按钮。
  - 右键菜单：立即刷新（F5）、置顶显示、折叠为迷你条、提示音、免打扰、随 Orca 启动、退出。

### 图标

- 应用图标：圆角方块 + 三条带圆点横线（`src/app.ico`，由 `tools/make-icon.js` 生成，内嵌多尺寸），界面左上角 logo 同款并随明暗主题反色。
- Agent 图标：取自 Orca 仓库（`stablyai/orca`）
  - 彩色图标：`src/shared/agent-icons/*.png`。
  - 单色图标：`agent-icon-glyphs.tsx` / `provider-icons.tsx` 的内联 SVG，由 `tools/make-agent-icons.js` 渲染成 PNG，运行时按主题文字色着色。
  - 共 49 个，内嵌进 exe（`src/agent-icons/` + `src/app.rc`），GDI+ 绘制；未知类型回退字母徽标。

## 数据来源

全部来自官方 `orca` CLI（后台线程，剥离 `ORCA_*` 环境变量，隐藏控制台）：

- **快轮询**（每 3 秒）：`orca bot list` + 各环境 `orca worktree ps`，聚合工作中 / 已完成 tab 卡片（缺正文的工作中 tab 额外并行 `orca agent read`）。
- **慢轮询**（每 9 秒）：逐 Bot `orca bot item list --status needs-you`；仅对未读 Bot 额外取 `orca bot chats` 作为摘要。
- **留档轮询**（每 60 秒）：逐 Bot `orca bot item list --all --limit 100`。
- **容错**
  - 慢轮询 / 留档轮询失败自动重试一次。
  - `No bot named ...`（已删除的过期 Bot）与暂停的 Bot 不算失败，只记日志。
  - 真正失败记 `slow fail <bot>: ...` / `archive fail <bot>: ...`；红色错误条只在 总览 / 需要我 / Bots 页显示。

## 构建

需要 MinGW-w64 g++ 与 windres（例如 `scoop install gcc`）。在仓库根目录运行：

```bat
build.cmd
```

- 产物：`bin\OrcaFocusPanel.exe`（静态链接，无运行时 DLL 依赖）。
- 编译参数：`-std=c++17 -O2 -municode -mwindows -static -static-libgcc -static-libstdc++`。
- 资源：`src\app.rc` 经 `windres -O coff` 编译后链接。
- 链接库：`shell32 user32 gdi32 advapi32 ole32 uuid gdiplus`。

图标重新生成（仅修改图标后需要，Node.js 无额外依赖）：

```bat
node tools\make-icon.js
node tools\make-agent-icons.js
```

`make-agent-icons.js` 需要本机 Chrome；新增 / 删除 Agent 图标后同步更新 `src/app.rc` 与 `agentIconResId`（`src/main.cpp`）。

## 运行

- 直接双击 `bin\OrcaFocusPanel.exe`（或由登录项 `"<exe>" --follow` 在 Orca 打开时自动拉起）。
- 单实例：重复启动只会把已有窗口显示到最前。
- 关闭窗口即退出面板（无托盘）。
- 快捷键：
  - `Ctrl+1..5` 切页（同时清空搜索），`Ctrl+Tab` 循环切页，`F5` 刷新，`Ctrl+K` 搜索。
  - `↑/↓` 选择行，`Enter` 打开，`Esc` 清空搜索 / 取消选中。
  - `PageUp / PageDown / Home / End` 滚动。
- 日志：`%LOCALAPPDATA%\OrcaFocusPanel\panel.log`
  - 主要记录：启动、外观、切页 `page N`、分段 `needs seg N`、胶囊 `work seg N`、范围 `archive days N`、轮询失败 `slow fail` / `archive fail` / `slow skip stale bot`、折叠 `collapse` / `expand`、免打扰 `dnd on/off`、提示音 `sound on/off`、随 Orca 启动 `follow ...`、停靠 / 伪最大化 `dock` / `fit orca` / `refit orca` / `untrack orca` / `restore orca maximize`、唤醒 `wake orca ...`、提醒 `notify ...`、每次跳转的命令与结果。
- 界面状态：`%LOCALAPPDATA%\OrcaFocusPanel\state.json`
  - `{"page":N,"collapsed":0|1,"dnd":0|1,"sound":0|1,"follow":0|1,"archiveDays":7}`。

## 源码结构

| 文件 | 说明 |
| --- | --- |
| `src/orca.h` / `src/orca.cpp` | 工具函数、极简 JSON 解析器、`orca` CLI 调用（CreateProcessW + 管道 + 清理环境变量）、`orca://` 深链 |
| `src/appearance.h` / `src/appearance.cpp` | 读取 Orca 主题 / 字体 / UI 缩放：`settings.json` + 只读 SQLite（WAL）解析器 + 系统主题注册表 |
| `src/main.cpp` | 数据模型与解析、快 / 慢 / 留档轮询、主题与字体、五页布局与 GDI 自绘、tab 卡片与 GDI+ 图标、全局搜索、键盘导航、迷你条、提醒与状态栏、命中测试、异步跳转、AppBar 停靠、Orca 窗口检测与伪最大化、`--follow` 守护 |
| `src/app.rc` / `src/app.ico` | 应用图标（ID 1）与 Agent 图标（RCDATA 101–150） |
| `src/agent-icons/` | Agent 图标 PNG（Orca 仓库彩色图标 + `make-agent-icons.js` 生成的单色 glyph） |
| `tools/make-icon.js` | 纯 Node 生成多尺寸 ICO 与预览 PNG |
| `tools/make-agent-icons.js` | 无头 Chrome 把 Orca 内联 SVG 图标渲染为 `src/agent-icons/glyph-*.png` |
| `docs/screenshots/` | README 截图 |
| `design/impeccable/` | 设计参考文档副本（Apache-2.0，见 `design/impeccable/LICENSE`） |
| `build.cmd` | 构建脚本（windres + g++） |

## 设计

界面设计参考 [`pbakaus/impeccable`](https://github.com/pbakaus/impeccable)（Apache 2.0）的 Operate 模式与 craft-floor 规则，并结合 `frontend-design` 指南：克制的暗 / 亮双主题、单一字体家族、清晰的字号层级、胶囊标签页、无装饰侧条、可读的空状态与错误状态。

## 许可证

本项目以 MIT 许可证发布，见 `LICENSE`。
