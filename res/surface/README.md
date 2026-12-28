# DSH-N Slot Surface（第二切片）

独立 WebView2 页面内用离线预打包 React 19.3.1 渲染原生 SlotBroker 推送的条目，零 Node 运行时。
在首切片 single / list / keyed 的基础上，按 rc.4 SlotCore 语义补齐 chain、hoc、Component Factory、Store seat 与 hooks / locale 注入。

## 文件

- surface.html：随仓库提供的预编译单文件页面（CSS + React/ReactDOM/jsx-runtime + 应用代码内联），由 CMake 嵌入为 dsh::ui::kSlotSurfaceHtml。
- src/app.tsx、src/surface.css、src/index.template.html：页面源。
- build.mjs：开发期离线构建脚本，使用现有 esbuild 从 rc.4 的 node_modules 打包；产物运行时不访问网络。
- vendor/react-virtual.esm.js、vendor/virtual-core.esm.js：从 rc.4 对应包预编译的浏览器 ESM（react-virtual 外置 react / react-dom / virtual-core）。
- LICENSE.react.txt：React / ReactDOM / scheduler 的 MIT 许可文本。
- LICENSE.tanstack-virtual.txt：TanStack Virtual 的 MIT 许可文本。
- surface-preview.png：浏览器无宿主预览（surface.html?demo=1）的渲染截图。

## 来源与许可

| 资产 | 版本 | 来源（rc.4 对照检出） | 许可 |
| --- | --- | --- | --- |
| react | 19.3.1 | node_modules/.pnpm/react@19.3.1/node_modules/react（含 jsx-runtime） | MIT |
| react-dom | 19.3.1 | node_modules/.pnpm/react-dom@19.3.1_react@19.3.1/node_modules/react-dom | MIT |
| scheduler | 0.28.0 | node_modules/.pnpm/scheduler@0.28.0（react-dom 依赖） | MIT |
| @tanstack/react-virtual | 3.14.10 | node_modules/.pnpm/@tanstack+react-virtual@3.1_04f016fc2f4db5b96c554fa85fcbd7b7 | MIT |
| @tanstack/virtual-core | 3.17.8 | node_modules/.pnpm/@tanstack+virtual-core@3.17.8 | MIT |

React/ReactDOM/scheduler 与 TanStack Virtual 均以 MIT 许可随产品预编译发布，许可全文见 LICENSE.react.txt 与 LICENSE.tanstack-virtual.txt。
locale 演示词条取自 rc.4 的 ui-slots 与 client-ui-slot-inspector（zh / en），未新增用户可见文案。

## 重新构建

    node res/surface/build.mjs

默认从 E:/MyWork/Github/dsh 取 React 19.3.1、TanStack Virtual 3.14.10/3.17.8 与 esbuild；可用环境变量 DSH_RC4_DIR 覆盖。
构建脚本会同时刷新 `vendor/*.esm.js` 并把同一份 ESM 源内联进 `surface.html`，运行时不访问网络。
surface.html 打开时带 ?demo=1 可使用内置预览快照（与 slot_surface_demo.cpp 同形）。

## 槽位语义（协议 protocol = 1，字段为向后兼容的增量）

- declareSlot(key, kind, owner, owner_data)：owner_data 可带 props（chain 选择器输入）、content（hoc owner 内容）、fallback（chain 全未命中回退）与 entryKey（hoc 派发键）。setSlotOwner 可更新这些输入。
- single / list / keyed 保持原语义：priority 升序（同优先级按注册顺序）遮蔽；list 按 order 排序；keyed 每 key 一个胜者。
- chain：全部候选按 priority 升序（同优先级按注册顺序）进入快照，shadowed 恒为 0；Surface 逐条对 owner props 求值声明式选择器，首个命中者当选并把命中值作为 matched 注入上下文，全部未命中回退 fallback。选择器支持 true / false、prop + equals / in / exists / truthy，以及 all / any / not；注册时 select 为 null 的条目会被拒绝。
- hoc：cell = (key 或通配, id)，同 cell 只留优先级最高者；Surface 用 entryKey 选层，命中该键的层替换同 id 的通配层；各层按 order 升序嵌套（order 小者最外，同 order 按 priority 再按注册顺序），最内层是 owner 的 content。无层时直接渲染 content。描述符中的 {type:"children"} 是包裹占位符。
- 描述符文本支持 ${path} 绑定，读取 owner props、matched、store state 与 t 词表。
- owner props / owner 回调：槽位的 `slots[].props` 由宿主 `setSlotOwner` 下发（SlotBroker owner_props）；`single`/`list`/`keyed` 条目与 `chain`/`hoc` 一样收到 `ctx.props`。React 组件把 owner props 展开到顶层（并提供 `owner` / `ownerProps` 与 `slot.props`），其中以 `true` 占位的 `on[A-Z]…` 键被还原为回调函数，调用时回传 `intent: "$owner:<回调名>"`（单参数作 payload，无参数为 null）。原生只接受 owner 槽位白名单（当前仅 `workspace.dialogs.directoryFlow` 的 `onPicked`/`onCancel`/`onError`），并校验 `registration` 与 `pluginId` 属于该槽位当前条目；其余 `$owner:` 直接拒收且不转发插件 `dsh.slots.onAction`。
- `workspace.dialogs.directoryFlow` owner 契约：宿主发布 `{open, busy, onPicked, onCancel, onError}`；`open=true` 表示目录选择交互进行中，`onPicked(path)`/`onCancel()`/`onError(message)` 提交唯一结果后宿主把 `open` 置回 false；三个回调在快照中以 `true` 占位。

## Component Factory / Store seat / hooks / locale

- 原生 SlotBroker 通过 registerFactory / unregisterFactory 维护命名 Component Factory（component 描述符模板、可选 locale / store）；通过 declareStore / setStoreState 维护 Store 状态与 action 名。
- 快照新增 factories、stores 与 locale 字段；工厂用描述符 {type:"factory", name, props} 调用，Surface 解析模板并把调用方 props、store state 与 t 注入 useContext。
- Store seat：条目或工厂声明 store 名后，Surface 提供 useStore(name)（返回 {state, actions}）；描述符文本可用 ${store.<key>} 投影 state，按钮用 storeAction 字段调用 action。点击回传 {type:"dsh.surface.storeAction", protocol, store, action, payload}，原生 handler 更新 Store 后推送新快照。
- hooks / locale：SurfaceContext 提供 t（取自 rc.4 词条）、locale 与 store / factory 解析；window.__DSH_SURFACE__.hooks 暴露 useStore 与 useTranslate。locale 随快照下发，切换语言即产生新 revision 与新 t 引用。
- 原生 allowlist：storeAction 与 intent 共用 SlotSurface 的受控消息通道和 intent handler。

## 消息协定（protocol = 1）

- 原生 → Surface：{type:"dsh.surface.snapshot", protocol, theme, snapshot}；snapshot = {protocol, revision, epoch, locale, slots[], factories[], stores[]}。
- 原生 → Surface：snapshot 消息另带 moduleBase（PluginUiGateway 基地址），用于解析相对组件模块地址。
- 原生 → Surface：{type:"dsh.surface.theme", protocol, theme:"dark"|"light"}。
- Surface → 原生：{type:"dsh.surface.ready", protocol}、{type:"dsh.surface.requestSnapshot", protocol}。
- Surface → 原生：{type:"dsh.surface.intent", protocol, slot, pluginId, registration, intent, payload}。
- Surface → 原生：{type:"dsh.surface.storeAction", protocol, store, action, payload}。

页面通过 window.__DSH_SURFACE_MODULES__ 暴露 react、react-dom、react-dom/client、react/jsx-runtime、react/jsx-dev-runtime 以及 @tanstack/react-virtual、@tanstack/virtual-core 的已发布模块命名空间；
import map 把 `react` 系列指向基于该模块表生成的 ESM shim，把 `@tanstack/*` 指向预编译 ESM 的 Blob URL（内部裸导入仍走同一 import map），因此插件与 Surface 共用同一 React 实例。
TanStack 模块在启动时异步载入，`window.__DSH_SURFACE__.modulesReady` 在全部就绪后 resolve（`getModules()` 返回同一张表）。
window.__DSH_SURFACE__ 提供 applySnapshot / applyMessage / requestSnapshot / getModules / hooks / info 测试入口。

## 本切片验证

- 临时 C++ 校验（已清理）通过：chain 按 priority 排序且不做遮蔽、缺失 select 拒绝、all-decline fallback；hoc 同 (key,id) 优先级遮蔽、order 包裹排序、精确键替换通配层、content / entryKey 快照；setSlotOwner；Factory / Store / locale 快照与卸载；single / list / keyed 回归；以及首切片已验证的线程 / 重入通知与 SlotSurface 存活令牌契约。
- 临时编译通过：slot_broker.cpp、slot_surface_demo.cpp、slot_surface.cpp。
- Chromium 预览验证：?demo=1 渲染 7 个槽位 / 16 个条目；chain 在 priority 0 未命中时选 priority 10（matched="settings"），命中 priority 0 与全未命中 fallback 均正确；hoc 仅渲染外层 order 10 与精确键替换后的 order 20 两层，同 id 低优先级层被遮蔽；Factory 解析模板并显示 Store count=2，点击 +1 后预览 state 变为 3；locale 切到 en 后 rc.4 词条正确翻译。
- 首切片已通过的原生 WebView2 真实运行与线程投递验证未被本次改动破坏（见 slot_surface 线程契约注释）；本切片未重新跑共享构建。
- surface.html?demo=1 在 Chromium 预览渲染见 surface-preview.png。
- TanStack Virtual 验证（Chromium，临时静态服务器）：`modulesReady` 后模块表包含 `@tanstack/react-virtual` / `@tanstack/virtual-core`，`import('@tanstack/react-virtual')` 得到同一命名空间；examples/react-surface-demo 的 panel.js 经带空格/`?`/`#`/`%` 的 percent-encode URL 动态导入后，1000 行列表初始只渲染 13 行（总高度 28000px），滚动到 scrollTop=14000 后渲染 494..512 共 19 行且首行文本切换为 `virtual row #494`。

## 外部 .dshn 插件 React 组件投放（端到端）

- 脚本插件用 `dsh.slots.register({ name: 'surface.plugin.page', id, order, priority, locale, props }, 'panel.js')` 注册条目；第二个参数是相对插件 `ui.web_root` 的 ESM 组件模块路径（由 PluginUiGateway 的 `/plugins/<id>/<path>` 静态路由提供）。
- `UiPluginHost` 持有唯一的 `SlotBroker` + `SlotSurface`；每次贡献变更从 `HostApiDispatcher::surfaceSlotEntries()` 全量同步到 `surface.plugin.page` list 槽位，主 UI 插件页顶栏「插槽 / Slots」按钮进入 `MainPage::PluginPage` 的 `__surface__` 页渲染。
- Surface 页面用 import map 把 `react` / `react-dom` / `react-dom/client` / `react/jsx-runtime` 指向基于 `window.__DSH_SURFACE_MODULES__` 的 ESM shim（blob URL），再 `import()` 插件模块；组件 props 提供 `props` / `slot` / `entry` / `owner` / `ownerProps` / `intent` / `t` / `locale`（owner props 的 on* 键为 `$owner:` 回调）。
- 组件 `intent(name, payload)` 回传 `dsh.surface.intent`，原生转入 `UiPluginHost::dispatchSlotAction`，脚本侧 `dsh.slots.onAction` 收到后可用 `dsh.host.toast` 等 Host API。
- 真实示例：`examples/react-surface-demo`（`index.js` + `web/panel.js`）。

## 明确未包含（剩余差距）

- 未接入真实 233 槽位目录与区域布局迁移；主 UI 现有「插件 → 插槽」入口，但只有一个宿主 `surface.plugin.page` list 槽位。
- chain 选择器是可序列化的声明式匹配语言，而非 rc.4 的任意 JS 纯函数；matched 注入到描述符上下文 / ${path} 文本与 data 属性，不是真实 React 组件 prop。
- 第三方 React 插件可通过 `surface.plugin.page` 投放单文件 ESM 组件模块；共享模块表已含 React 19.3.1 与 TanStack Virtual 3.14.10/3.17.8；尚未实现原版共享模块表之外的依赖重打包、Factory React 组件、useFactorySlot 局部槽或按 occurrence 的独立 Store 生命周期。
- Store 为单一共享实例与字符串 action 名单，未实现 rc.4 的 defineStore / selector 订阅 / 草稿变换与 per-scope 隔离。
- React 模块有独立错误边界展示；abdicate 失败回退、owner 驱动的 keyed entryKey、list only、chain overlay、hoc span anchor 等尚未接入；locale 仅内置 zh / en 两个 rc.4 词表。