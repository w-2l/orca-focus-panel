# Orca 指挥台（orca-focus-panel）

一个独立的 **C++ Win32 原生** 小程序：停在屏幕左侧、置顶显示 Orca 的动态 —
总览、需要我、未读消息、工作中、Bots；点击即可跳到 Orca 里对应的标签页 / 工作区。
不依赖 Electron / 浏览器 / Node 运行时，单个 exe 秒开。

## 功能

- 无边框自绘窗口：基础宽度 320px（按 DPI 与 Orca 缩放比例缩放）、贴左全高、默认置顶。
- **AppBar 停靠与随 Orca 启动**：
  - 面板用系统 AppBar（`SHAppBarMessage`）在屏幕左侧保留一条停靠区，Orca 最大化时与面板并排不遮挡；
    折叠为迷你条时停靠区同步缩到 48px，展开恢复 320px。停靠模式下头部不能拖动。
  - **随 Orca 启动**（右键菜单开关，默认开启）：在 `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`
    写入 `OrcaFocusPanel` = `"<exe 路径>" --follow`。`--follow` 是同一 exe 的隐藏守护模式（无窗口）：
    每 0.7 秒查找 Orca 主窗口（`Orca.exe` 的 `Chrome_WidgetWin_1` 进程窗口，按正常位置矩形面积最大者，
    排除 “Orca Pet” 等浮窗）；Orca 出现时若面板未运行就启动面板；Orca 主窗口消失后面板自动退出；
    手动关闭面板不会立刻被重拉，直到 Orca 下次重新出现。关闭「随 Orca 启动」会删除 Run 值并让守护自行退出。
    首次运行本功能时自动开启一次。
  - **最大化并排（伪最大化）**：Orca 是无边框 Electron 窗口，最大化时会铺满整个显示器并忽略 AppBar 工作区，
    也无法用 `SetWindowPos` 移动。因此面板检测到 Orca 最大化时，把它 `SW_RESTORE` 后放到当前工作区
    （面板右侧、任务栏上方），并持续跟踪：之后面板折叠 / 展开、工作区变化时重新贴合（`refit`）；
    用户手动移动或缩放 Orca 后停止跟踪（`untrack`）；面板退出时若 Orca 仍处于伪最大化则
    `SW_MAXIMIZE` 还原为真正的最大化。普通位置（非最大化）的 Orca 窗口不跟随。
- **跟随 Orca 外观**：读取 Orca 当前主题（暗 / 亮 / 跟随系统）、界面字体与 UI 缩放级别，
  颜色映射到 Orca 内置的亮 / 暗 token，字体、字号、间距、窗口宽度一起缩放。
  - 数据来源：`%USERPROFILE%\.orca\settings.json`（存在时优先），否则只读解析
    `%APPDATA%\orca\orca-profile-index.json` 指向的当前档案 `profile-state.db`
    （SQLite WAL 模式，内置只读解析器，支持 overflow 页与 WAL 帧，`src/appearance.cpp`）。
  - `theme=system` 时读取 Windows 应用主题（`AppsUseLightTheme`），并响应 `WM_SETTINGCHANGE`。
  - 每 2 秒检查设置文件变化，Orca 里换主题 / 字体 / 缩放后面板自动刷新（无需重启）。
- **五个页面**：顶部标签栏 `总览 / 需要我 / 未读 / 工作中 / Bots`，标签内带数量（总览无数量）；
  活动标签为胶囊高亮。上次停留的页面保存在 `%LOCALAPPDATA%\OrcaFocusPanel\state.json`，默认打开总览。
  - **总览**：三个可点击统计磁贴（需要我 / 未读 / 工作中）+ 各分区预览
    （需要我卡片、未读卡片、工作中卡片、最近 Bot），每段带「查看全部 N」入口；
    全部为空时显示「一切安静 · 没有待办」面板。
  - **需要我**：顶部二段切换 `待处理 N｜留档 M`。
    - 待处理：各 Bot 的 needs-you 条目，以及卡住 / 等你回应的 agent。
    - 留档：每个 Bot 的全部条目（`orca bot item list --all --limit 100`，每 60 秒刷新，
      总上限 200 条，按关闭 / 更新时间倒序）。状态筛选胶囊 `全部 / 需要我 / 进行中 / 等待中 / 已完成 / 已取消`；
      卡片显示状态徽标（已完成绿、已取消灰、需要我琥珀、进行中蓝、等待中紫、计划中灰）、标题、
      关闭说明（`closeNote`，没有则显示问题摘要）、`Bot · 环境 · #编号`、时间；点击跳 `orca://bot/<id>?botItem=<n>`。
  - **未读**：有未读的工作区 / Bot 会话，带最新消息摘要。
  - **工作中**：顶部胶囊二段切换 `工作中 N｜已完成 M`（进入页面默认「工作中」，不持久化）。
    - 每张卡片 = 一个 tab（一个 agent 会话），不再按工作区分组；本机在前，其余按最近活动倒序。
    - 卡片排版：左侧窄栏放状态标记（工作中 = 绿色圆点，右侧时间 `现在`，超过 1 分钟显示 `N前`；
      已结束 = 绿色 ✓ success、红色 ⚠ failure、灰色 ✕ cancellation），右侧内容列与标题对齐：
      第一行粗体 tab 标题（`conversationName`，空则依次回退 `taskTitle` / `prompt` / `displayName`），
      正文最多两行自动换行加省略号，底部是 Agent 图标 + Bot 名（没有 Bot 时显示工作区名）。
    - 正文：优先取 `orca worktree ps` 的 `lastAssistantMessage`；工作中为 null 时对缺少正文的 tab
      并行调用 `orca agent read <sessionId> --limit 100 --json` 取最新 assistant 消息（4 秒缓存，
      列表刷新时补齐）；仍为空则回退最后一条用户消息 `prompt`（工作中再回退为 `正在回复…`，已结束为 `（暂无回复）`）。
      正文会清理换行 / 多余空白 / 反引号 / `**`。
    - `已完成`：**不在工作中**（agent 状态不是 `working` / `blocked` / `waiting`）且最后活动时间
      （`updatedAt`）在近 N 天内的 tab；胶囊右侧带范围胶囊 `近 N 天 ▾`，点击弹出菜单可选 `3 / 7 / 14 / 30 天`
      （默认 7），切换立即生效并保存到 `state.json` 的 `archiveDays`（也可手工改成 1–365 之间的任意整数，重启生效）。
      日期范围只影响「已完成」，`工作中` 不受影响。
      两个胶囊为空时分别显示空状态（「现在没有正在工作的 Agent」/「还没有已完成的会话」/
      「近 N 天内没有已完成的会话」）。已完成不计入顶部标签 `工作中 N`、迷你栏绿色齿轮与总览磁贴数量。
    - 点击任意卡片按 tab 跳转（本机 Bot 会话 `orca bot chats open <sessionId> --bot <name> --focus`，
      否则回退工作区激活 / `orca://bot/<id>` 深链，同样会唤醒最小化的 Orca）。
    - Agent 图标来自 Orca 仓库（`stablyai/orca`）：`src/shared/agent-icons/*.png` 彩色图标与
      `agent-icon-glyphs.tsx` / `provider-icons.tsx` 内的内联 SVG（`tools/make-agent-icons.js` 用无头 Chrome
      渲染成 64px 透明 PNG，单色图标运行时按主题文字色着色），内嵌进 exe（`src/agent-icons/` + `src/app.rc`）；
      未知类型回退为字母徽标。
  - **Bots**：全部 Bot（本机在前，其余按最近活动排序），状态点 + 名称 + 状态或时间。
- **状态栏**：窗口底部常驻 22px 细条（所有页面可见，折叠时隐藏）：左侧 `更新于 HH:MM:SS` +
  各环境健康点（本机 / ldcsh…，绿 = 该环境轮询正常，红 = 失败）；右侧 `今日完成 N`
  （今天关闭且状态为已完成的条目数，不含已取消），免打扰时追加 ` · 静音`。
- **新事项提醒**：出现新的「需要我」（新条目或新的 blocked / waiting agent）或新的未读时，
  面板顶部弹出一行轻提示（如「需要你：标题」「新未读：名称」，同时出现多项时合并为一行），
  并闪烁任务栏（`FlashWindowEx`，窗口被激活后停止）；提示 8 秒后自动消失，点击提示条跳到对应页面
  （需要我页面并切回待处理段 / 未读）。提示音默认关闭，可在右键菜单开启（仅播放一次系统提示音）。
  右键「免打扰」开启后不弹提示、不闪烁、不响，状态栏显示「静音」。首次启动已有事项、断线重连后不提醒。
- **折叠迷你模式**：头部折叠按钮（或右键菜单「折叠为迷你条」）把面板收成左侧 48px 宽窄条：
  logo + 需要我 / 未读 / 工作中三个纵向计数块（每块 = 大数字 + 下方专属图标：
  需要我 = 铃铛、未读 = 信封、工作中 = 齿轮，颜色沿用琥珀 / 蓝 / 绿，数量为 0 时变灰）
  + 底部展开箭头与静音标记（免打扰时为带斜杠的铃铛图标）。
  点击某个计数块会展开面板并直接切到对应页面（需要我 / 未读 / 工作中），点击 logo、静音图标、
  展开箭头等其它区域则展开并停留在上次的页面；`Enter` / `空格` 展开到上次页面。
  折叠时仍闪烁提醒、搜索框与状态栏隐藏；折叠状态记忆在 `state.json`。
- **全局搜索**：搜索框输入关键词后，列表变为跨页分组结果（需要我 / 留档 / 未读 / 工作中 / 已完成（tab 卡片）/ Bots，
  每组带数量，可滚动）；匹配标题、正文、Bot、环境、工作区、Agent 类型。空搜索显示当前页；
  `Esc` 清空回原页；搜索激活时点顶部标签页或 `Ctrl+1..5` 会清空搜索并切到该页。
- **键盘导航**：`↑/↓` 在可点击行（需要我 / 留档卡片、未读、工作中 / 已完成 tab 卡片、Bot、查看全部）之间移动选中高亮并滚动可见；
  `Enter` 打开选中行（没有选中时打开第一项）；在搜索框按 `↓` 跳到第一条结果并聚焦主窗口；
  搜索结果第一项按 `↑` 回到搜索框并全选；`Esc` 先清空搜索，再取消选中。
- **按类型精确跳转**（后台线程执行，不阻塞界面；日志记录耗时与结果）：
  - 本机 Bot 会话（有会话 ID）：`orca bot chats open <sessionId> --bot <name> --focus --json`。
  - git 工作区：`orca worktree activate --worktree id:<worktreeId> [--environment <env>] --json`。
  - 其余（远程 Bot / folder 工作区 / 缺会话 ID）回退 `orca://bot/<botId>` 深链；上一级失败自动尝试下一级。
  - 需要我条目：普通条目走 `orca://bot/<id>?botItem=<n>`；agent 类按上面规则精确跳转。
  - 跳转成功后（无论是 CLI 步骤还是深链）都会把 Orca 主窗口从最小化（Orca 的关闭按钮是最小化到任务栏）
    或隐藏状态恢复并切到前台（`wakeOrcaWindow`，必要时附加到当前前台线程的输入队列再
    `SetForegroundWindow`）——CLI 的 `--focus` 只切换 Orca 内的活动标签页，不会自己还原最小化的窗口。
  - 点击瞬间乐观更新（未读条目立刻移除、条目高亮），约 1.1 秒后静默刷新纠偏；全部失败时弹轻提示。
- 搜索框（`Ctrl+K` 聚焦；占位符「搜索全部页面」，空时显示当前页，输入后全局分组搜索）。
- 头部：极简图标 + 标题 + 折叠 / 刷新 / 置顶 / 关闭按钮；
  右键菜单：立即刷新（F5）、置顶显示、折叠为迷你条（展开面板）、提示音、免打扰、随 Orca 启动、退出。
- 图标：圆角深色方块 + 三条带圆点横线（`src/app.ico`，由 `tools/make-icon.js` 生成，
  内嵌 16–256px 多种尺寸；窗口图标与界面左上角 logo 同款，logo 随明暗主题反色）。
- 数据来自官方 `orca` CLI（后台线程，剥离 `ORCA_*` 环境变量，隐藏控制台）：
  - 快轮询（每 3 秒）：`orca bot list` + 各环境 `orca worktree ps`，聚合工作中 / 已完成 tab 卡片
    （缺少正文的工作中 tab 额外并行 `orca agent read`）。
  - 慢轮询（每 9 秒）：逐 Bot `orca bot item list --status needs-you`；仅对未读 Bot 额外取 `orca bot chats` 作为摘要。
  - 留档轮询（每 60 秒）：逐 Bot `orca bot item list --all --limit 100`，合并后按关闭 / 更新时间倒序保留前 200 条。
  - 读取失败的容错：慢轮询 / 留档轮询失败自动重试一次；`No bot named ...`（Bot 已删除的过期条目）只记日志
    不报错；暂停的 Bot 不计入失败。仍失败时只记 `slow fail <bot>: ...` / `archive fail <bot>: ...` 到日志，
    红色「部分待办读取失败 / 部分留档读取失败」提示条只在 总览 / 需要我 / Bots 页显示，不再出现在 工作中 / 未读 页。
- 关闭窗口即退出面板（无托盘）；「随 Orca 启动」开启时会有一个隐藏的 `--follow` 守护进程随登录运行，
  在 Orca 下次出现时重新拉起面板。

## 构建

需要 MinGW-w64 g++ 与 windres（例如 `scoop install gcc`）。在工作区根目录运行：

```bat
build.cmd
```

产物：`bin\OrcaFocusPanel.exe`（静态链接，无运行时 DLL 依赖）。

编译参数：`-std=c++17 -O2 -municode -mwindows -static -static-libgcc -static-libstdc++`，
资源脚本 `src\app.rc` 用 `windres -O coff` 编译后链接；只链接系统库 `shell32 user32 gdi32 advapi32 ole32 uuid gdiplus`。

图标重新生成（仅在修改图标设计后需要，Node.js 无额外依赖）：

```bat
node tools\make-icon.js
node tools\make-agent-icons.js
```

`make-agent-icons.js` 用本机 Chrome 无头模式把 Orca 的内联 SVG 图标渲染成 `src/agent-icons/glyph-*.png`
（彩色图标 PNG 直接取自 Orca 仓库 `src/shared/agent-icons/`）；新增 / 删除图标后同步更新 `src/app.rc`
与 `agentIconResId`（`src/main.cpp`）。同时会在 `design\icon-256.png` 输出预览图。

## 运行

直接双击 `bin\OrcaFocusPanel.exe`（或由登录项 `"<exe>" --follow` 在 Orca 打开时自动拉起）。单实例：重复启动只会把已有窗口显示到最前。

- 快捷键：`Ctrl+1..5` 切页（同时清空搜索）、`Ctrl+Tab` 循环切页、`F5` 刷新、`Ctrl+K` 搜索、
  `↑/↓` 选择行、`Enter` 打开选中行（搜索框内 `↓` 进第一条结果、`↑` 从第一条结果回搜索框）、
  `Esc` 清空搜索 / 取消选中、`PageUp/PageDown/Home/End` 滚动。
- 日志：`%LOCALAPPDATA%\OrcaFocusPanel\panel.log`（启动、外观读取 `appearance ... src=file/db/default`、
  切页 `page N`、分段 / 筛选切换 `needs seg N`、工作中胶囊切换 `work seg N`、已完成范围切换 `archive days N` / 提示 `已完成范围：近 N 天`、
  轮询失败 `slow fail <bot>: ...` / `archive fail <bot>: ...`、过期 Bot `slow skip stale bot <bot>: ...`、折叠 `collapse` / `expand`、免打扰 `dnd on/off`、
  提示音 `sound on/off`、随 Orca 启动 `follow on/off` / `follow init on`、守护 `follow start/exit` /
  `follow launch panel` / `follow daemon started`、Orca 窗口 `orca window found/gone`、
  停靠 `dock rc=l,t,r,b`、伪最大化 `fit orca rc=...` / `refit orca rc=... try=N` / `untrack orca` /
  `restore orca maximize`、唤醒 Orca 窗口 `wake orca restore=1 fg=1`、提醒 `notify ...`、每次跳转的命令 / 结果 / 耗时）。
- 界面状态：`%LOCALAPPDATA%\OrcaFocusPanel\state.json`（`{"page":N,"collapsed":0|1,"dnd":0|1,"sound":0|1,"follow":0|1,"archiveDays":7}`）。

## 设计

界面重设计参考了 [`pbakaus/impeccable`](https://github.com/pbakaus/impeccable)（Apache 2.0）的
Operate 模式与 craft-floor 规则，文档副本放在 `design/impeccable/`（`SKILL.md` 与 `reference/` 精选，
许可文本见 `design/impeccable/LICENSE`），
并结合本地 `frontend-design` 指南：克制的暗 / 亮双主题、单一字体家族、清晰的字号层级、
胶囊标签页、无装饰侧条、可读的空状态与错误状态、静态骨架加载态。

## 许可证

本项目以 MIT 许可证发布，见 `LICENSE`；`design/impeccable/` 下的第三方文档副本遵循 Apache-2.0，见 `design/impeccable/LICENSE`。

## 源码结构

| 文件 | 说明 |
| --- | --- |
| `src/orca.h` / `src/orca.cpp` | 工具函数、内置极简 JSON 解析器、`orca` CLI 调用（CreateProcessW + 管道 + 清理环境变量）、`orca://` 深链打开 |
| `src/appearance.h` / `src/appearance.cpp` | 读取 Orca 主题 / 字体 / UI 缩放：`settings.json` + 只读 SQLite（WAL、overflow 页）解析器 + 系统主题注册表 |
| `src/main.cpp` | 数据模型与解析、快/慢/留档轮询线程、主题与字体、五页布局与 GDI 自绘、tab 卡片与 GDI+ Agent 图标、筛选、全局搜索、键盘导航、折叠迷你条、提醒与状态栏、命中测试、异步分类型跳转、AppBar 停靠、Orca 窗口检测与伪最大化跟随、`--follow` 守护 |
| `src/app.rc` / `src/app.ico` | 内嵌应用图标资源（资源 ID 1）与 Agent 图标（RCDATA 101–150） |
| `src/agent-icons/` | Agent 图标 PNG（Orca 仓库彩色图标 + `make-agent-icons.js` 生成的单色 glyph） |
| `tools/make-icon.js` | 纯 Node 生成多尺寸 ICO 与预览 PNG |
| `tools/make-agent-icons.js` | 用无头 Chrome 把 Orca 内联 SVG Agent 图标渲染为 `src/agent-icons/glyph-*.png` |
| `design/impeccable/` | 设计参考文档副本 |
| `build.cmd` | 构建脚本（windres + g++） |
