# Settings Section Surface Demo

DSH-N `.dshn` 脚本插件向 rc.4 同名的 `settings.section`（list / root scope）槽位投放真实 React 组件的示例；组件显示在原生设置页的「插件设置 / Plugin settings」分区。

## 安装与打开

```powershell
$env:DSH_HOME = '<你的 DSH_HOME>'
dsh_cli --plugins install examples/settings-surface-demo
```

启动桌面端后打开「设置」→ 左侧导航「插件设置」，右侧独立 WebView2 Surface 会渲染本插件注册的 React 设置组件。关闭设置弹窗或点分区标题栏的返回箭头（回到通用设置）即可离开；点击窗口右上角关闭按钮可关闭设置。

## 插件契约

- `index.js` 调用 `dsh.slots.register({ name: 'settings.section', id, order, title, locale, props, store }, 'settings.js')`：`settings.section` 与 rc.4 相同为 list 槽位（root scope），`id` 必填，`order`/`priority` 控制排序与遮蔽，`title`/`titleEn`（或 rc.4 风格的 `label`/`labelEn`）是本地化标题，`component` 是相对 `ui.web_root` 的 ESM 模块路径。
- `web/settings.js` 是标准 ESM 组件模块，可 `import` 共享的 `react`、`react-dom`、`react-dom/client`、`react/jsx-runtime`。
- 组件 props 与 `surface.plugin.page` 一致：`props`、`slot`、`entry`、`intent` / `emitIntent`、`t`、`locale`、`storeName`、`useStore`。
- 点击「点击并回传意图」后 `intent('settings.demo', { count })` 经 `SlotSurface` 回传到 `UiPluginHost::dispatchSlotAction`，脚本侧 `dsh.slots.onAction('settings.section', ...)` 收到并弹出原生 Toast。
- 原生设置页通过共享的 `SlotBroker` + 独立 `SlotSurface`（`setView('settings.section')`）渲染条目；主题、中英语言变化实时同步，右侧刷新按钮会重新同步槽位并强制重发快照。
- `surface.plugin.page` 的「插件 → 插槽」页面保持不变；两个 React 槽位共用同一个原生 `SlotBroker` 台账。
