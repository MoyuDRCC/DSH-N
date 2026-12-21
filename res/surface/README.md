# DSH-N Slot Surface（首切片）

独立 WebView2 页面内用离线预打包 React 19.3.1 渲染原生 SlotBroker 推送的条目，零 Node 运行时。

## 文件

- surface.html：随仓库提供的预编译单文件页面（CSS + React/ReactDOM/jsx-runtime + 应用代码内联），由 CMake 嵌入为 dsh::ui::kSlotSurfaceHtml。
- src/app.tsx、src/surface.css、src/index.template.html：页面源。
- build.mjs：开发期离线构建脚本，使用现有 esbuild 从 rc.4 的 node_modules 打包；产物运行时不访问网络。
- LICENSE.react.txt：React / ReactDOM / scheduler 的 MIT 许可文本。
- surface-preview.png：浏览器无宿主预览（surface.html?demo=1）的渲染截图。

## 来源与许可

| 资产 | 版本 | 来源（rc.4 对照检出） | 许可 |
| --- | --- | --- | --- |
| react | 19.3.1 | node_modules/.pnpm/react@19.3.1/node_modules/react（含 jsx-runtime） | MIT |
| react-dom | 19.3.1 | node_modules/.pnpm/react-dom@19.3.1_react@19.3.1/node_modules/react-dom | MIT |
| scheduler | 0.28.0 | node_modules/.pnpm/scheduler@0.28.0（react-dom 依赖） | MIT |

React/ReactDOM/scheduler 均以 MIT 许可随产品预编译发布，许可全文见 LICENSE.react.txt。

## 重新构建

    node res/surface/build.mjs

默认从 E:/MyWork/Github/dsh 取 React 19.3.1 与 esbuild；可用环境变量 DSH_RC4_DIR 覆盖。
surface.html 打开时带 ?demo=1 可使用内置预览快照（与 slot_surface_demo.cpp 同形）。
原生无宿主时页面显示“等待原生 SlotBroker 推送”。

## 消息协定（protocol = 1）

- 原生 → Surface：{type:"dsh.surface.snapshot", protocol, theme, snapshot}；snapshot = {protocol, revision, epoch, slots[]}。
- 原生 → Surface：{type:"dsh.surface.theme", protocol, theme:"dark"|"light"}。
- Surface → 原生：{type:"dsh.surface.ready", protocol}、{type:"dsh.surface.requestSnapshot", protocol}。
- Surface → 原生：{type:"dsh.surface.intent", protocol, slot, pluginId, registration, intent, payload}。

页面通过 window.__DSH_SURFACE_MODULES__ 暴露 react、react-dom/client、react/jsx-runtime
已发布实例；window.__DSH_SURFACE__ 提供 applySnapshot/applyMessage/requestSnapshot/info 测试入口。

## 本切片验证

- 临时 C++ 校验（已清理）通过：single/list/keyed 胜者选择、priority 遮蔽、同优先级按注册顺序、
  list 按 order 排序、移除后次优先级恢复、按插件卸载、declarationEpoch / epoch / revision 递增、监听通知；
  以及并发/重入通知串行化为严格递增 revision、SlotSurface 在途回调期间析构的存活令牌验证。
- 临时原生 WebView2 demo 实际运行结果：页面报告 react=19.3.1、transport=webview2、slotCount=4、itemCount=7；
  点击 React 按钮后原生收到 dsh.surface.intent（intent=surface.inspect，pluginId=dsh.expressive）；
  工作线程修改 SlotBroker 后，经 WindowPostToken 投递到 UI 线程再进 WebView2，页面 itemCount 从 7 变为 8 且新条目可见。
- 浏览器测试页验证 revision 守卫：revision 6 的迟到快照不会覆盖 revision 8 的状态，更新的快照正常应用。
- surface.html?demo=1 在 Chromium 预览渲染见 surface-preview.png。

## 明确未包含（剩余差距）

- 未接入真实 233 槽位目录、区域布局迁移与主 UI 菜单入口；当前仅 4 个 demo 槽位。
- 仅实现 single / list / keyed；chain、hoc、Component Factories、store seat、hooks/locale 注入未实现。
- 第三方 React 插件 bundle 投放、共享模块表导入与重打包流程未实现（模块表已暴露）。
- owner 驱动的 keyed entryKey 下发、list only/fallback、错误边界/诊断 UI 尚未接入。