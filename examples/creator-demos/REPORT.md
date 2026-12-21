# Creator 模式插件端到端验证报告

- 时间：2026-12-21
- 环境：win-x64，Workspace `E:\MyWork\Windows\DSH-N`，`$DSH_HOME=C:/Users/94733/.dsh`
- 产物目录：`build/creator-e2e/`

## 0. 环境探查

| 项目 | 结果 |
| --- | --- |
| 加载 `dsh-doc` 技能 | 成功 |
| `dshn_plugin_inspect` | 成功。runtime 支持 `script`/`native`/`command`/`declarative`；可用槽位 `chat.header_bar`、`composer.actions` 等；Host API 含 `getTheme`、`getLocale`、`listSessions`、`listWorkspaces`、KV 等 |
| PowerShell (`pwsh`) | 失败：`SetNamedSecurityInfoW failed (win32=5)`，本次改用文件工具创建产物与 `dshn_plugin_dev` 验证 |

## 1. 插件 A：creator-quick-actions

- 路径：`build/creator-e2e/creator-quick-actions/`
- 类型：`runtime.type = "script"`（QuickJS），无编译步骤
- 能力：`ui_contributions`、`commands_dynamic`、`mcp_tools`、`storage_kv`、`host_ui`
- 功能实现：
  - `dsh.slots.register` 注册原生声明式槽位 `chat.header_bar` 与 `composer.actions`
  - 动态斜杠命令 `/quick-actions`
  - MCP 工具 `mcp__creator-quick-actions__quick_status`
  - 使用插件独立 KV 统计点击次数，槽位点击后弹出 Toast

### 步骤与结果

| 步骤 | 命令/动作 | 结果 |
| --- | --- | --- |
| manifest 校验 | `dshn_plugin_dev validate`（dir=上述路径） | 成功：`valid=true`，`errors=[]`，`warnings=[]`，`runtimeType=script` |
| 首次安装 | `dshn_plugin_dev install_or_reload`（enable=true） | 失败：`SCRIPT_LOAD_FAILED` / `TypeError: dsh.slots.register(options) requires an options object at index.js:5` |
| 修正 | 将 `dsh.slots.register(name, obj)` 改为 `dsh.slots.register({ name, ...obj })` | 完成 |
| 重新安装 | `dshn_plugin_dev install_or_reload`（enable=true） | 成功：`ok=true`，`state=active`，`lastError=""` |
| 日志 | `dshn_plugin_dev logs`（plugin_id=creator-quick-actions） | `[INFO] [creator-quick-actions] initialized, theme=light, lang=zh`，`state=active` |
| 工具实测 | 调用 MCP 工具 `mcp__creator-quick-actions__quick_status` | 成功返回：`{"clickCount":0,"lang":"zh","plugin":"creator-quick-actions","theme":"light"}` |

## 2. 插件 B：creator-gateway-dashboard

- 路径：`build/creator-e2e/creator-gateway-dashboard/`
- 类型：`runtime.type = "script"` + `ui.nav_pages`（PluginUiGateway WebView 页面）
- 能力：`ui_rpc`、`host_ui`、`host_sessions`、`host_workspaces`、`storage_kv`
- 功能实现：
  - `web/index.html` 作为导航页，使用 `window.dsh.invoke('dashboard_snapshot')` 与 `window.dsh.invoke('bump_refresh')`
  - 后端 `dsh.ui.handle` 聚合真实 Host API：`getTheme`、`getLocale`、`listSessions`、`listWorkspaces`、KV `refreshCount`
  - 页面展示主题、语言、会话数量/当前会话/最近会话标题、工作区数量、KV 刷新计数与原始 JSON
  - 监听 `dsh/ui_context` 事件以响应主题/语言变化

### 步骤与结果

| 步骤 | 命令/动作 | 结果 |
| --- | --- | --- |
| manifest 校验 | `dshn_plugin_dev validate`（dir=上述路径） | 成功：`valid=true`，`errors=[]`，`warnings=[]`，`runtimeType=script` |
| 安装 | `dshn_plugin_dev install_or_reload`（enable=true） | 成功：`ok=true`，`state=active`，`lastError=""` |
| 日志 | `dshn_plugin_dev logs`（plugin_id=creator-gateway-dashboard） | `[INFO] [creator-gateway-dashboard] initialized, theme=light, lang=zh`，`state=active` |
| 运行时检查 | `dshn_plugin_inspect`（plugin_id=creator-gateway-dashboard） | 已列为已安装插件：`runtimeType=script`、`source=bundle`、`state=active`、`lastError=""` |

## 3. 已知限制与问题

1. `dsh.slots.register` 的入参形式与技能文档示例里的 `register(name, item)` 不同，实测必须是包含 `name` 的单个 options 对象；已按实际契约修正。
2. 当前会话为 headless/无桌面实时界面，WebView 页面 `web/index.html` 的可视化渲染与 `window.dsh.invoke` 前端点击交互未在真实窗口内肉眼验证；后端 RPC 注册与插件安装、初始化日志均已验证。页面代码按 Gateway 契约（`window.dsh.invoke` + `dsh/ui_context`）实现。
3. `pwsh` 在本会话沙箱内报 `SetNamedSecurityInfoW failed (win32=5)`，未影响 manifest 校验、安装和日志检查。
4. 未修改 DSH-N 源码，未触碰原版 DSH 的 `storages/workspace.json`、`profiles/desktop/cordis.patch.yml`、`$DSH_HOME/plugin-data/`；新文件仅在 `build/creator-e2e/`。

## 4. 桌面端真实窗口验证（DSH-N Desktop）

用 `build/src/app_desktop/dsh_desktop.exe` 启动 DSH-N 桌面端，启动后两个插件均已被加载（先通过 `dsh_cli --plugins enable` 持久启用）：

- 原生槽位：窗口顶栏出现「快捷操作 demo」标签，输入区出现「快捷操作」按钮；点击顶栏标签后弹出 Toast「快捷操作标签点击（累计 1 次）」，KV 写入成功。截图：`screenshots/desktop-quick-actions-toast.webp`。
- 网关页面：从「更多 → 网关仪表盘」打开 WebView2 页面；页面通过 `window.dsh.invoke` 成功显示真实 Host 数据：主题 `light`、语言 `zh`、会话数量 `200`、工作区数量 `50`、页面刷新计数 KV 1、最近会话标题与原始 JSON。
- 点击页面「刷新数据」按钮后，更新时间刷新、KV 计数从 `1` 变为 `2`，证明页面 → 插件后端 → Host API → 页面 的真实 RPC 闭环。截图：`screenshots/desktop-gateway-dashboard.webp`。
- 桌面端验证完毕后已关闭本次启动的 DSH-N 窗口；两个插件保持启用（`$DSH_HOME/plugins`）。
