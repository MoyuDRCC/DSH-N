# Creator React Counter 验证报告

- 插件路径：`build/creator-react/creator-react-counter/`
- 插件类型：`runtime.type = "script"`（QuickJS，零编译）
- 能力：`ui_contributions`、`storage_kv`、`host_ui`
- Slot 注册：`surface.plugin.page` / id `creator-react-counter` / order `20` / props `{ heading: 'Creator React Counter' }` / 组件模块 `panel.js`
- Intent 处理：`counter.bump` → `dsh.host.kvSet('counter', count)` + `dsh.host.toast(...)`
- 组件实现：`web/panel.js`（ESM，import 共享 `react` 与 `react/jsx-runtime`，`useState` 计数，按钮触发 `props.intent('counter.bump', { count: next })`）

## 验证结果

| 步骤 | 结果 |
| --- | --- |
| `dshn_plugin_dev validate` | `valid: true`，`errors: []`，`warnings: []`，`runtimeType: script`，`version: 1.0.0` |
| `dshn_plugin_dev install_or_reload (enable=true)` | `ok: true`，`state: active`，`lastError: ""`，`warnings: []` |
| `dshn_plugin_dev logs` | `state: active`，日志输出 `[INFO] [creator-react-counter] React counter slot registered` |

## 说明

- 仅验证 manifest / 脚本运行时加载 / Slot 注册与日志，未验证桌面端 WebView2 实际渲染与点击交互，留待后续桌面端测试。
- 未修改 DSH-N 源码，插件文件仅位于 `build/creator-react/` 下。

## 桌面端真实窗口验证

`build/src/app_desktop/dsh_desktop.exe`（新 Surface 插件 API）启动后，进入「插件 → 插槽」：
- 页面标题显示 DSH-N Slot Surface，状态栏 revision 2 / epoch 1 / 1 slots · 1 entries / zh / WebView2。
- `surface.plugin.page` LIST 槽位用离线 React 19.3.1 渲染出本插件：Creator React Counter、计数 0、按钮 +1。截图 `screenshots/desktop-react-surface.webp`。
- 点击 +1 后组件内部 useState 计数 0→1，`intent('counter.bump',{count:1})` 回传原生 → 脚本 onAction 写 KV 并调用 `dsh.host.toast`：桌面真实弹出「计数器已更新：1」。截图 `screenshots/desktop-react-surface-click.webp`。
- 验证完毕后关闭本次启动的 DSH-N 窗口；插件保持启用。

## Store seat / 增量刷新桌面验证（R10 修复后）

- 进入「插件 → 插槽」：revision 4 / epoch 1 / 1 slots · 2 entries；同时渲染 react-surface-demo 与 creator-react-counter。
- 点击 react-surface-demo 的「Store +1」：`defineStore count` 从 0→1，revision 4→6，React 本地状态保持 0 不重挂。截图 `screenshots/desktop-react-surface-store.webp`。
- 点击「点击测试」：React state 0→1、sent 0→1，并弹出原生 Toast「React Surface 点击已回传（第 1 次）」。截图 `screenshots/desktop-react-surface-demo-click.webp`。
- 点击 Surface 顶栏刷新按钮：revision 6→7，React state 仍为 1、Store count 仍为 1（增量对账未重挂组件，模块没丢）。截图 `screenshots/desktop-react-surface-refresh.webp`。
- 以上证明：Store seat、intent 回传、Toast、增量 registration 对账均通过真实桌面端验证；验证完毕关闭本次 DSH-N 进程。

## TanStack Virtual 共享模块验证

- 更新 `examples/react-surface-demo`（内联 TanStack Virtual 3.14.10 / virtual-core 3.17.8）并重新安装后启动 DSH-N 桌面端；进入「插件 → 插槽」。
- 真实 WebView2 中渲染出 `TanStack Virtual · 1000 行`，状态显示 `渲染 13 / 1000`，列表显示 virtual row #0..#6（start/size），页面无错误边界。截图 `screenshots/desktop-react-surface-tanstack.webp`。
- 子智能体 Chromium 实测滚动：scrollTop 14000 后实际渲染行 494..512（19 行），首行 495，总高 28000px，证明虚拟化生效；import('@tanstack/react-virtual') 与共享模块表同一对象，React hooks 正常。
- 桌面窗口因前台聚焦被系统拒绝，未在桌面端滚动；滚动虚拟化由 Chromium + 子智能体验证。验证后已关闭 DSH-N 进程。
