# React Surface Demo

DSH-N `.dshn` script 插件向 React Slot Surface 投放真实 React 组件的端到端示例。

## 安装与打开

```powershell
$env:DSH_HOME = '<你的 DSH_HOME>'
dsh_cli --plugins install examples/react-surface-demo
```

启动桌面端后进入「插件」页，点顶栏「插槽 / Slots」按钮；主页面的独立 WebView2 Surface 会渲染本插件注册的 React 组件。

## 插件契约

- `index.js` 调用 `dsh.slots.register(options, 'panel.js')`：第一个参数是 rc.4 风格槽位选项，第二个参数是相对 `ui.web_root`（默认 `web`）的 ESM 组件模块路径。
- `options.name = 'surface.plugin.page'` 是 Surface 主页面声明的 list 槽位；`options.id` 必填，`order`/`priority`/`locale`/`props` 会进入原生 SlotBroker 快照并转交给 React 组件。
- `web/panel.js` 是标准 ESM 组件模块，可 `import` 共享的 `react`、`react-dom`、`react-dom/client`、`react/jsx-runtime`（Surface 通过 import map 指向同一 React 实例，不复制库）。
- 组件 props：`props`（注册时传入的 JSON 对象）、`slot`、`entry`、`intent(name, payload)` / `emitIntent`、`t`、`locale`、`children`。
- 点击按钮后 `intent('demo.click', { count })` 经 SlotSurface 回传原生 `UiPluginHost::dispatchSlotAction`，脚本侧 `dsh.slots.onAction((slot, action, payload) => ...)` 收到并弹出原生 Toast、写入 KV。

## 验证

- `dshn_plugin_dev validate`（或 `dsh_cli --plugins install`）确认 manifest/runtime 合法。
- 桌面端「插件 → 插槽」页真实 WebView2 渲染见 `screenshots/`（验证时生成）。