<div align="center">

<img src="res/icons/dsh-native-256.png" alt="DSH-N Logo" width="96" height="96" />

# DSH-N (DeepSeek Harness Native)

**基于现代 C++20 与自研 GPU 桌面引擎打造的高性能 DeepSeek Harness 原生桌面端 & 无头 CLI**

零 Electron · 零 Node.js 运行时 · `160 ms` 冷启动 · `57 MB` 私有内存 · `11.7 MB` 安装包 · 与原版 DSH `0.4.1-alpha.1` 共享 `$DSH_HOME` 数据生态

**中文** | [English](README.en.md)

[![License](https://img.shields.io/badge/License-Apache%202.0-blue.svg?style=flat-square)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?style=flat-square&logo=cplusplus&logoColor=white)](CMakeLists.txt)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64%20%7C%20Linux%20x64-2ea44f?style=flat-square)](CMakePresets.json)
[![DSH Compat](https://img.shields.io/badge/DSH%20Compat-0.4.1--alpha.1-4D6BFE?style=flat-square)](src/compat)
[![GPU UI](https://img.shields.io/badge/UI%20Engine-elcpp%20(D2D%20%7C%20Vulkan%20%7C%20Cairo)-6E56CF?style=flat-square)](https://github.com/MoyuDRCC/elcpp)
[![CTest](https://img.shields.io/badge/CTest-22%20Suites-brightgreen?style=flat-square)](tests/CMakeLists.txt)

[核心特性](#features) · [性能与体积实测](#benchmarks) · [界面展示](#screenshots) · [插件系统与原版差异](#plugin-differences) · [官方连接器与 MCP](#connectors) · [架构设计](#architecture) · [构建与使用](#quickstart)

<br />

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/screenshots/chat-dark.png" />
  <source media="(prefers-color-scheme: light)" srcset="docs/screenshots/chat-light.png" />
  <img src="docs/screenshots/chat-dark.png" alt="DSH-N 原生桌面端工作台" width="100%" />
</picture>

</div>

---

<a id="features"></a>
## ✨ 为什么选择 DSH-N？

**DSH-N** 是 [DeepSeek Harness (DSH)](https://github.com/deepseek-ai/deepseek-harness) 的社区独立原生 C++20 实现（含桌面端与无头 CLI）。它在完整对齐原版 `0.4.1-alpha.1` 核心功能、交互细节、7 大官方连接器与 MCP 生态的同时，以原生系统级工程彻底移除了 Electron / Chromium / Node.js 带来的体积与内存负担。

### 核心特点

- **⚡ 极致轻量与零空闲耗电**：完整 Windows x64 发行目录（含桌面端 + CLI + 图标）仅 **`46.74 MB`**、NSIS 图形安装程序仅 **`11.73 MB`**（对比原版安装目录 `1,120.1 MB` 缩减 **95.8%**）；冷启动首屏 **`160.6 ms`**，启动稳态私有内存 **`57.2 MB`**，纯空闲 CPU 消耗 **`0.00 ms`（0.0%）**。
- **🔄 与原版 DSH `$DSH_HOME` 无缝互通**：直接共用 `~/.dsh` 下的 Zstd 增量事件日志（`session.v4.jsonl.zstd`，含 `environment/change` 环境跟随）、双层 `cordis.patch.yml`、加密凭据库 `.credentials.yaml`（30s 跨进程文件锁），以及 `storages/workspace.json` v3 与 `storages/schedule.json` v3（多文件夹工作区环境与日程目标）；支持聚焦轻量外部变更检测，与官方版可随时切换。
- **🎨 自研声明式 GPU UI 引擎（[elcpp](https://github.com/MoyuDRCC/elcpp)）**：Windows 采用 Direct2D / DirectComposition，Linux 支持 Vulkan / Cairo；单 UI 节点仅 **`416 bytes`**，通过 `Scope` 局部重组隔离、多脏区局部重绘与 120Hz 物理动效，在 800+ 历史会话下保持毫秒级帧率。内置 `zh-CN` / `en` 零哈希查表译文，并通过 `$DSH_HOME/locales/<lang>.json` 与高频回退词库扩展至 8 语种（`zh/en/ja/de/es/fr/pt/ru`）。已内置词条覆盖的界面显示对应语种；DSH-N 自有且上游无对应原文的提示文字回退英文。
- **🧩 原生隔离插件系统（`.dshn`）**：以拓扑 C++ 插件管理器替代 Node/Cordis，支持 **QuickJS 沙盒脚本（`script`）/ C++ Native 二进制 SDK（`native`）** 两种插件运行时（无 `runtime` 字段为声明式原生界面包）、声明式原生 UI 槽位与内置 `PluginUiGateway`（WebView2 DirectComposition 合成 + SSE 复用），插件崩溃不拖垮宿主。
- **🔌 官方 7 大连接器与完整 MCP 生态**：内置飞书、企业微信、钉钉、腾讯会议、Notion、腾讯文档、Linear 7 大官方连接器（镜像竞速 + 21 组 SHA-256 校验 + 5 态账号管理），完整支持自定义 MCP（`stdio` / `Streamable HTTP` / `SSE`）、OAuth 2.1（RFC 9728 / 8414 / 9207 / 7591）、`on-demand` 按需工具加载与 **Codex / Claude Code / Kimi Code / ZCode** 4 来源一键导入（防 TOCTOU HMAC 验签）。
- **🖥️ 原生 Computer Use 与内置浏览器人机协同**：
- **Computer Use（CUA）**：仅在本机 Windows 执行，默认采用 **Level 4 后台窗口消息**（不抢占宿主机物理键鼠），显式请求时经二次审批启用 **Level 1 系统键鼠**（`scroll` 使用系统指针且不单独申请审批）；具备 WGC 硬件截屏（P50 `~61 ms`）、UIA 增量 Diff、剪贴板无损保护、原生钴蓝流光边框与物理虚拟指针、多窗口本机悬浮投屏、双击 Esc 急停 / 暂停，CUA 同时受全局开关与 Agent 预设约束：智能体模式（PTC）暴露 `cua`，传统模式暴露 `cua_run_code`，聊天与极简模式默认不启用，自定义预设可显式声明 `cuaExposedTool`。
  - **内置浏览器（`browser-use`）**：免 Node.js 原生 **Edge WebView2 + CDP** 右侧浏览器（支持离屏保活、语义快照与多端设备视口仿真），与 CUA 共用物理与色彩视觉内核（钴蓝/暖琥珀边框、物理虚拟指针、点击涟漪、元素高亮与雷达扫描，零截屏污染、零 DOM 侵入），内置每会话**暂停 / 人工接管 / 急停**闭环、侧栏折叠迷你状态胶囊，以及聊天流紧凑动作行与截图点击准星回显。
- **🧠 全功能 Agent 工程工作台**：覆盖多协议 LLM 路由（DeepSeek Messages / OpenAI Completions & Responses / Anthropic / Gemini）、三泳道轨迹分析器、Win32 ConPTY 常驻终端、QuickJS PTC 编排运行时、多层级子智能体与 Agent Team DAG、定时任务、Git Worktree、SSH 远程工作区、语音输入与语音朗读（Read Aloud）。
- **🗂️ 工作区环境模型与日程存储 v3**：对齐 0.4.1-alpha.1 的 workspace 存储 v3——每个工作区拥有一个环境，可列出多个本地目录；会话在日志中通过 `environment/change` 跟随环境，附加目录仅在 `workspace-write` 下按会话隔离授权为可写根。「编辑工作区」弹窗管理名称与文件夹，会话面板显示所属工作区行；日程存储升为 v3，新会话目标按 `workspaceId` 归属工作区，可按调用来源解析并在界面选择工作区。Windows 安装版拒绝把应用安装目录或其子目录加入工作区（错误码 `workspace/installation-directory`，消息包含完整路径），界面会就风险确认一次；已有工作区不受影响。
- **🔎 流式会话搜索与永久删除**：侧栏会话搜索改走 `sessionSearch` 流式检索 provider（NFKC + 完整 case folding、CJK 二元候选、UTF-16 高亮区间与增量索引），`session_search` / `session_event_search` 参数与上游 `fields` 对齐；支持会话永久删除——写占用预留、目录原子改名为 `~deleting-`、删除集停止编排与确认弹窗。
- **🧠 模型与上下文治理对齐 0.4.1-alpha.1**：接入 `auxiliary-model` 辅助模型路由（会话标题、Timeline 报告、独立翻译共享或固定选择）、`pi-ai` 1.12 模型目录（44 家 provider / 1767 个模型；纯文本模型将历史图片替换为文本占位，新图片由发送前校验拒绝）、`agent/request-finish` 钩子与上下文压力触发（默认 0.9 / 32768，不预扣请求输出上限）；会话分叉按父日志已存前缀原子发布并继承子代理已完成步骤，仅对已正常结束且含最终正文的回复开放（中断/崩溃轮禁用）。
- **🧭 会话模式对齐 0.4.1-alpha.1**：新任务默认「智能体模式」；聊天模式首次使用或导入对话时自动启用（手动关闭后保持关闭）；传统模式收在「高级设置」之后，极简模式隐藏；内置创造模式移除，未自定义声明时 `cordis` 作为传统模式别名运行并保留旧会话日志 ID；配置中的旧默认 `standard`/`cordis`/`minimal` 迁移为智能体模式；压缩摘要提示词不再追加末尾两条 checkpoint 指令。
- **🛡️ 自动审查（Auto 权限，实验性）**：开启「自动授权审查」插件后，Auto 模式按一条助手回复整批审查，`run_code` 整体作为一个调用；只读工具与工作区可写内的 `write`/`edit`/`str_replace_editor` 默认跳过，可用 `safeCalls` 关闭。任一调用被拒则整批不执行（被拒 `AUTO_REVIEW_DENIED`、其余 `AUTO_REVIEW_STOPPED`），审查失败时有人值守整批只询问一次；插件缺失/停用时以 `AUTO_PRESET_UNAVAILABLE` 拒绝，运行时停用会把活跃 Auto 会话收紧到工作区可写，绝不以未审查的完全访问执行。DeepSeek 审查模型使用更严格策略，其余模型使用标准策略，模型默认跟随当前对话。

---

<a id="benchmarks"></a>
## 📊 性能与体积实测

> 测试环境：Windows 11 x64（Release `/O2` 构建），本机实测发行产物）、原版 DeepSeek Harness 安装目录、真实 `~/.dsh/sessions` 813 会话数据集、`dsh_desktop --budget` 与 `dsh_perf_bench` 实测。

### 1. 同口径分发体积实测对比

| 交付形态 | DSH-N（原生 C++20） | 原版 DSH（Electron / Node.js） | 对比 |
| --- | --- | --- | --- |
| 完整 Windows x64 发行目录 | **`46.74 MB`**（6 个文件，含桌面端 + CLI + 图标） | `1,120.1 MB`（本机安装目录实测） | **缩减 95.8%（~24.0×）** |
| Windows 图形安装包（NSIS） | **`11.73 MB`**（NSIS 图形安装包） | — | 单文件轻量分发 |
| 桌面端主程序 (`dsh_desktop.exe`) | **`34.36 MB`** | 含 Chromium + Node.js 运行时 | 无外部运行时依赖 |
| 独立无头 CLI (`dsh_cli.exe`) | **`12.36 MB`** | 依赖 Node.js + `node_modules` | 零图形库依赖 |

### 2. DSH-N 运行时资源预算与 813 真实会话压测

| 观测维度 | 实测指标 | 底层机制 |
| --- | --- | --- |
| 冷启动至首屏渲染 (`--budget`) | **`160.61 ms`** | 纯原生静态链接，零 JS 解析与包加载 |
| 启动稳态内存占用 (`--budget`) | **`57.2 MB`** Private / **`75.2 MB`** Working Set | `elcpp` 单 UI 节点仅 **`416 bytes`** |
| 纯空闲 1500 ms 窗口 CPU 消耗 | **`0.00 ms`**（0.0% 后台占用） | 事件驱动渲染，空闲期零定时唤醒 |
| 813 真实会话稳态 5s 读盘速率 | **`0.000 MB/s`**（`ReadOps = 0`） | 目录 `mtime` 缓存 + `session_index.json` 增量索引 |
| 813 真实会话稳态帧渲染耗时 | 均值 **`0.81 ms`**（峰值 `1.96 ms`） | 主线程零磁盘 I/O + 异步会话恢复与投影 |
| 侧边栏 2s 连续悬停扫描 | 均值 **`2.26 ms`**（P95 `5.85 ms`，`0 MB` 读盘） | `el::ui::Scope` 三类会话行局部重组隔离 |

### 3. 核心引擎微观基准（`dsh_perf_bench` 实测）

| 基准项目（12,508 事件 / 250 轮会话） | 实测耗时 / 吞吐 | 说明 |
| --- | --- | --- |
| 全量事件投影 (`SessionViewProjector`) | **`88.88 ms`** | 吞吐 **`140,730 events/sec`**（生成 9,504 条轨迹行） |
| Zstd 冷会话流式加载（96 KB `.jsonl.zst`） | **`109.51 ms`** | 单遍流式解压扫描 + 增量投影 |
| 对话可见行过滤（5,250 → 3,000 行） | **`14.79 µs`** | 缓存悬停/打字帧 **`0.000 µs`**，较 O(M²) 提速 **341.9×** |
| 轮次导航二分查找（100,000 次） | **`16.18 ns/op`** | O(log T) 精准锚定压缩前后任意历史轮次 |
| 37 节点插件拓扑冷启基准 | **`4.07 ms`** | 热启停切换仅 **`25.41 µs/次`** |
| 10 路并行只读工具池（100 并发调用） | **`1.64 ms`** | 均摊 **`16.39 µs/call`** |
| Win32 ConPTY 常驻 Shell 热命令 | **`10.66 ms/cmd`** | 对比冷启 `pwsh.exe`（约 120–250 ms）提速 **10×+** |
| 23,500 事件 + 插件/PTY 压测后内存 | **`55.82 MB`** Private | Working Set `68.26 MB`、峰值 `88.23 MB` |

---

<a id="screenshots"></a>
## 🖼️ 界面展示

> 以下截图均来自隔离演示环境下的 Windows x64 Release 实机渲染（1600×1000 高分捕获），无任何个人数据。

### 深色 / 浅色双主题对话工作台

支持流式思考过程折叠、语法高亮代码块、Markdown 表格、行级代码 Diff（`+N / -M`）、交付物卡片、可折叠待办清单与实时 Token / 缓存命中率统计：

<table>
  <tr>
    <td width="50%" align="center">
      <img src="docs/screenshots/chat-dark.png" alt="深色主题对话工作台" />
      <br /><sub><b>深色主题工作台</b>（代码高亮、压测表格、Diff 与交付物卡片）</sub>
    </td>
    <td width="50%" align="center">
      <img src="docs/screenshots/chat-light.png" alt="浅色主题对话工作台" />
      <br /><sub><b>浅色主题工作台</b>（原生自定义标题栏与亮色排版规范）</sub>
    </td>
  </tr>
</table>

### 三泳道轨迹分析器（Trajectory Inspector）

按 **输入 / 模型 / 工具** 三条泳道可视化呈现整场会话的轮次、步骤、调用时间轴、Token 用量与毫秒级耗时，支持实时关键词搜索：

<img src="docs/screenshots/trajectory-dark.png" alt="三泳道轨迹分析器" width="100%" />

### 官方连接器、自定义 MCP 与插件中心

对齐原版「已安装 / 连接器」分段滑块、7 大品牌矢量 SVG 图标、2× 中英文预览图、5 态账号管理、Codex / Claude Code / Kimi Code / ZCode 4 来源导入弹窗与自定义 MCP 表单：

<table>
  <tr>
    <td width="50%" align="center">
      <img src="docs/screenshots/connectors-light.png" alt="官方连接器与自定义 MCP 标签页" />
      <br /><sub><b>连接器标签页</b>（7 大官方连接器 + 导入/添加 + 自定义 MCP）</sub>
    </td>
    <td width="50%" align="center">
      <img src="docs/screenshots/connector-detail-dark.png" alt="Notion 官方连接器详情页" />
      <br /><sub><b>连接器详情页</b>（2× 预览图、5 态账号区与托管 MCP 状态）</sub>
    </td>
  </tr>
</table>

<details>
<summary><b>展开查看：插件中心总览（内置插件配置 + 实验性插件分组）</b></summary>
<br />
<img src="docs/screenshots/plugins-overview-light.png" alt="插件中心总览" width="100%" />
</details>

---

<a id="plugin-differences"></a>
## 🧩 插件系统与原版 DSH 的核心差异

由于 DSH-N 彻底移除了 Node.js 与 Chromium 宿主，其插件架构在**保持生态能力对齐的同时进行了原生重构**。了解以下差异有助于开发者快速评估迁移与扩展边界：

| 对比维度 | 原版 DeepSeek Harness (DSH) | DSH-N (Native C++20) |
| --- | --- | --- |
| **宿主插件框架** | Node.js + **Cordis** 服务依赖注入 + `pnpm` 依赖树 | 纯 C++20 **拓扑插件管理器 (`PluginManager`)**，零 Node / npm / pnpm |
| **分发包格式** | npm 包（`@deepseek-ai/dsh-*`），安装至 profile `node_modules` | 内置 C++ 编译期插件（CLI 内置模块 + 桌面端 CUA / 语音输入 / 语音朗读）+ 外部 **`.dshn` 归档包**（`$DSH_HOME/plugins/<id>/plugin.json`） |
| **外部插件运行时** | 进程内 Node.js ESM / CJS 模块，直接共享宿主进程内存 | **2 种隔离运行时**：① **`script`**（内置 **QuickJS** 沙盒，零外部依赖即时执行，进程内 Actor 直接调用 Host API）；② **`native`**（`bin/<win-x64\|linux-x64>/` 原生二进制 + 极简 C++ SDK `sdk/dsh_plugin_sdk`），经 **Stdio NDJSON 全双工 JSON-RPC 2.0** 通信。无 `runtime` 字段为声明式原生界面包；`command` 只是 MCP server 声明，不能作为 `.dshn` 插件运行时安装 |
| **UI 扩展机制** | 前端打包注入 **React** 组件，直接读写宿主 DOM / Store | **原生槽位 + 沙盒网关双轨**：① 声明式原生槽位（侧栏导航页、右键菜单、输入框/消息按钮、QuickPick / FormModal / Confirm 原生弹窗）；② 内置 **`PluginUiGateway`**（`127.0.0.1:0` + WebView2 DirectComposition 合成 + SSE 复用 + 自动注入 `/__dsh/theme.css` 与 `window.dsh` 桥） |
| **权限隔离与容错** | 插件异常可能影响主进程稳定性 | 细粒度 `capabilities` 白名单（`agent_hooks` / `host_ui` / `host_workspaces` / `host_sessions`）、Hook 超时熔断器、单组件独立开关、插件崩溃自动取消在途请求且不拖垮主进程 |
| **创造模式闭环** | 基于 Cordis 动态加载器热重载（`dsh-cordis-host-runner`） | 内置 `plugin-dev-tools` 自省/调试工具：Agent 可直接脚手架生成、打包、热安装 QuickJS / Native `.dshn` 插件并读取运行时日志排错 |
| **生态兼容边界** | 可直接安装任意 npm Cordis 插件及未开放实验包 | ✅ **100% 互通**：全部 MCP 服务器（stdio / HTTP / SSE / OAuth 2.1）、`SKILL.md` 技能包、7 大官方连接器及官方核心内置插件能力<br />⚠️ **不直接兼容**：依赖 Node.js / React 宿主的第三方 npm Cordis 插件需改写为 `.dshn`（QuickJS / Native）或通过 MCP 协议接入；未正式发布的实验性 IM 机器人包不在对齐范围内 |

<details>
<summary><b>展开查看：`.dshn` 外部插件包结构与 C++ Native SDK 极简示例</b></summary>

```text
my-plugin.dshn (ZIP 归档)
├── plugin.json                 # 清单：id、runtime(script|native)、capabilities、UI 槽位与 config_schema
├── main.js                     # script 模式：QuickJS 沙盒入口（零外部依赖）
├── bin/
│   ├── win-x64/my_plugin.exe   # native 模式：Windows 原生二进制
│   └── linux-x64/my_plugin     # native 模式：Linux 原生二进制
└── web/
    └── index.html              # 可选前端页面（自动注入 /__dsh/theme.css 与 window.dsh.invoke）
```

基于头文件 SDK [plugin_app.hpp](sdk/dsh_plugin_sdk/include/dsh_sdk/plugin_app.hpp) 编写原生插件：

```cpp
#include <dsh_sdk/plugin_app.hpp>

int main() {
  dsh::sdk::PluginApp app("my-plugin", "1.0.0");
  app.addTool({"ping", "Health check", {{"type", "object"}}, /*read_only=*/true},
              [](const nlohmann::json&) { return R"({"ok":true})"; });
  app.addUiMethod("status", [](const nlohmann::json&) { return nlohmann::json{{"ready", true}}; });
  return app.run();
}
```

</details>

### React Slot Surface（上游槽位）

`.dshn` 脚本插件还可以用 `dsh.slots.register(options, 'component.js')` 注册真正的 React 组件：Shell 内置的 `SlotBroker` 承接上游的 `surface.plugin.page`（插件页 →「插槽」）与 `settings.section`（设置 →「插件设置」）两个 list 槽位，由一个共享 WebView2 Surface 以 React 19.3.1 渲染（共享 `react` / `react-dom` / `react/jsx-runtime` 与 `@tanstack/react-virtual`）。组件 props 与上游一致：`props` / `slot` / `entry` / `intent` / `t` / `locale` / `storeName` / `useStore`；Store seat、intent 回传与 `dsh.slots.onAction` 走同一条受控消息通道。示例：[examples/react-surface-demo](examples/react-surface-demo)、[examples/settings-surface-demo](examples/settings-surface-demo)。

### 宿主版本兼容与精确版本豁免

安装、更新、回滚或启用外部插件前，DSH-N 按上游语义校验插件声明的 DSH 宿主版本：`engines.dsh` 优先且单独决定（忽略 `peerDependencies`）；未声明时逐个校验 `@deepseek-ai/dsh` 与 `@deepseek-ai/dsh-*` peer 范围；`workspace:^` / `workspace:~` / `workspace:*` 等同当前宿主版本。预发布版本参与比较（例如 `0.4.1-alpha.1` 满足 `^0.4.0-rc.0`，不满足 `>=0.4.0`），空区间、非法区间与格式错误的声明一律拒绝。

确需运行不兼容的精确版本时，可在 `$DSH_HOME/profiles/desktop/compatibility.json` 写入精确版本豁免（与上游同文件、同语义）：

```json
{
  "my-plugin@1.2.3": ["0.4.1-alpha.1"],
  "@scope/some-plugin@2.0.0": ["0.2.5", "0.4.1-alpha.1"]
}
```

- 键为 `<owner>@<精确 SemVer>`，值必须是精确 DSH 版本的数组（不接受范围、通配或 `v` 前缀）。只有同一精确版本、同一精确宿主版本才生效，升级插件或 DSH 不会继承。
- `<owner>` 同时接受 DSH-N 插件 `id`（如 `my-plugin`）与上游风格 npm 包名（含 `@scope/name`）。两类键可共存于同一文件，上游写入的条目不会再被 DSH-N 视为损坏文件。DSH-N 插件按自身 manifest 的 `id@version` 命中（无 scope 的 npm 包名与 id 相同时两种写法等价）；带 scope 的上游条目会被原样保留并可由下列 CLI 管理，但 DSH-N 的插件 id 不含 scope，对 DSH-N 插件授权请使用其 `id@version` 键。
- 文件不可读、非 JSON、非对象，或任一记录的键/版本列表不是精确 SemVer 时，该记录被忽略并产生警告；存在警告时整个文件不可重写，需手工修复后才能由 CLI 修改，其余合法记录仍生效。

```bash
dsh_cli --plugins version-exemptions
dsh_cli --plugins allow-version my-plugin@1.2.3 --dsh-version 0.4.1-alpha.1 --accept-risk
dsh_cli --plugins allow-version @scope/some-plugin@2.0.0 --dsh-version 0.4.1-alpha.1 --accept-risk
dsh_cli --plugins revoke-version @scope/some-plugin@2.0.0 --dsh-version 0.2.5
```

授予豁免必须显式传入 `--accept-risk` 且只能批准当前宿主的精确版本；撤销可按 `--dsh-version` 移除当前或历史宿主版本；写入在跨进程文件锁内原子落盘。授予/撤销不会重载已运行的插件（重试激活、重启应用或重新安装后生效）。

---

<a id="connectors"></a>
## 🔌 官方连接器与 MCP 生态

### 7 大官方连接器

| 连接器 | 接入类型 | 核心能力与实现细节 |
| --- | --- | --- |
| **飞书 (`feishu`)** | CLI 连接器 | 官方 CLI 下载（SHA-256 校验）、内嵌 `SKILL.md`、5 态账号生命周期管理 |
| **企业微信 (`wecom`)** | CLI 连接器 | 文档/日程/会议/待办/消息接入、官方二进制与上游技能包镜像竞速下载 |
| **钉钉 (`dingtalk`)** | CLI 连接器 | 日程/待办/文档/AI 表格/群聊接入、`releaseUrls` 镜像配置与自定义超时 |
| **腾讯会议 (`tencent-meeting`)** | CLI 连接器 | 会议/录制/纪要/报告接入、非阻塞异步子进程执行与统一目录解析 |
| **Notion (`notion`)** | 托管 OAuth MCP | Streamable HTTP 托管服务、RFC 9728 路径优先发现与一键 OAuth 浏览器授权 |
| **腾讯文档 (`tencent-docs`)** | 托管 OAuth MCP | 带路径保护资源元数据发现、5 态账号状态投影与 `on-demand` 按需工具加载 |
| **Linear (`linear`)** | 托管 OAuth MCP | 议题/项目/评论工具接入、30s 跨进程文件锁内自动无感刷新令牌 |

### 自定义 MCP 与安全能力

- **全传输协议**：支持 `stdio`（Windows 异步重叠命名管道零空闲 CPU；POSIX `fork()` 前预构造 `argv`/`envp`/`PATH` + `FD_CLOEXEC` + `setpgid` 进程组隔离）、`Streamable HTTP` 与 `Legacy SSE`（严格同源校验）。
- **标准 OAuth 2.1 + PKCE S256**：完整实现 RFC 9728 §3.1 路径优先发现、RFC 8414、RFC 9207 `iss` 校验、RFC 7591 动态客户端注册（按完整回环 `redirect_uri` 隔离 `clientKey` 且延迟落盘）、`commitGrant` 锁内原子提交守卫与仅删 Grant 的安全登出。
- **配置分层与一键导入**：基于双层 `cordis.patch.yml`（`$DSH_HOME` 继承层 + `profiles/desktop` 覆写层），乐观锁 `revision` 冲突防护，字节级无损保留 `!!js` 不可编辑行与未知段；支持从 **Codex / Claude Code / Kimi Code / ZCode** 4 来源一键解析并迁移 MCP 配置（跨源同名去重、HMAC-SHA256 防 TOCTOU 验签与 `stdio` 风险二次确认）。

---

<a id="architecture"></a>
## 🏗️ 架构设计

DSH-N 采用严格无环 DAG 静态库分层（共 694 个 C/C++ 源码文件），业务内核与桌面图形层彻底解耦：

```mermaid
flowchart TD
  base["dsh_base<br/>日志 / UTF-8 / SHA-256 / 内存擦除 / 线程池"]
  net["dsh_net<br/>HTTP/1.1 / SSE / URL 与 SSRF 防护"]
  compat["dsh_compat<br/>Zstd 会话存储 / cordis.patch.yml / .credentials.yaml"]
  account["dsh_account<br/>DeepSeek 账号 / PKCE / 回环回调服务"]
  llm["dsh_llm<br/>多协议路由 (DeepSeek / OpenAI / Anthropic / Gemini)"]
  agent["dsh_agent<br/>AgentLoop / 上下文治理 / 子智能体 / Team DAG / 动态技能"]
  exec["dsh_exec<br/>ConPTY 终端 / Worktree / SSH / QuickJS PTC / 工具箱"]
  proto["dsh_proto<br/>MCP (stdio/SSE/HTTP/OAuth 2.1) / LSP / SDK & ACP RPC"]
  plugin["dsh_plugin<br/>拓扑插件运行时 / QuickJS & Native 外部插件 / 7 大连接器 / CUA"]
  uimodel["dsh_ui_model<br/>零依赖会话投影器 / 轨迹泳道 / 工具卡片模型"]
  cli["dsh_cli<br/>无头 CLI (headless / sdk / acp / plugin)"]
  ui["dsh_ui + elcpp<br/>声明式 GPU UI (D2D / Vulkan / Cairo) + PluginUiGateway"]
  desktop["dsh_desktop<br/>原生桌面主程序 (自定义标题栏 / 托盘 / 崩溃守卫)"]

  base --> net & compat
  net & compat --> account & llm
  compat & llm --> agent
  agent & net --> exec & proto
  account --> proto
  agent & exec & proto --> plugin
  agent & compat --> uimodel
  plugin & uimodel --> cli & ui
  ui --> desktop
```

### 目录结构

```text
DSH-N/
├── src/
│   ├── base/           # 基础设施：日志、编码、加密、并发线程池、Win32 参数转义
│   ├── net/            # 原生 HTTP/1.1 传输、SSE 流式解析与 SSRF/元数据防护
│   ├── compat/         # 原版 DSH 兼容层：Zstd 会话存储、cordis.patch.yml、凭据库与校验
│   ├── account/        # DeepSeek 账号服务、双轨认证与本地回环 OAuth 回调服务
│   ├── llm/            # 多协议模型网关与流式响应解析
│   ├── agent/          # Agent 主循环、上下文压缩、子智能体、Team 状态机与定时任务
│   ├── exec/           # 本地/SSH 工作区、ConPTY 常驻终端、QuickJS PTC 与内置工具集
│   ├── proto/          # MCP 客户端/探活/导入器/OAuth 2.1、LSP、SDK & ACP 协议服务
│   ├── plugin/         # 拓扑插件运行时、QuickJS/Native 外部宿主、7 大官方连接器与 CUA
│   ├── ui/             # 基于 elcpp 的声明式界面（聊天、轨迹、插件、连接器、设置、Dock）
│   ├── app_cli/        # 独立无头 CLI 入口（dsh_cli）
│   └── app_desktop/    # 原生桌面端入口（dsh_desktop）
├── sdk/dsh_plugin_sdk/ # C++20 外部原生插件极简头文件 SDK（Stdio NDJSON JSON-RPC 2.0）
├── res/                # 品牌图标、7 大连接器矢量 SVG、2× 中英文预览图与内嵌 SKILL.md
├── tests/              # 22 组模块化 CTest 自动化测试（base/compat/llm/agent/plugin/ui/perf）与性能基准；3 组 CUA 桌面测试仅构建、不注册进 CTest
├── docs/screenshots/   # 项目展示截图
├── cmake/              # CMake 构建选项与三方依赖装配
└── tools/              # 资源同步脚本与 Windows NSIS/ZIP 打包脚本
```

---

<a id="quickstart"></a>
## 🚀 快速构建与使用

### 平台支持与环境要求

- **支持平台**：**Windows x64**（Direct2D / DirectComposition）、**Linux x64**（Vulkan / Cairo）
- **不支持平台**：macOS（[CMakeLists.txt](CMakeLists.txt) 显式限制仅面向 Windows / Linux）
- **工具链**：C++20 编译器（Windows：Visual Studio 2022/2026 MSVC；Linux：GCC 11+ / Clang 16+）、CMake ≥ 3.25、Ninja
- **UI 引擎依赖**：[elcpp](https://github.com/MoyuDRCC/elcpp)（优先自动复用本地同级目录 `../elcpp`，未检测到本地目录时 CMake 自动通过 `FetchContent` 从 GitHub 拉取；亦可通过环境变量 `DSH_ELCPP_DIR`、`-DDSH_ELCPP_DIR=<path>` 或 `-DDSH_ELCPP_MODE=SDK -DCMAKE_PREFIX_PATH=<sdk_path>` 指定）

### Windows x64 构建、测试与打包

在 Visual Studio Developer PowerShell / `vcvars64.bat` 环境下执行：

```powershell
# 1) 克隆仓库并配置编译 Release（本地无 ../elcpp 时自动通过 FetchContent 拉取 MoyuDRCC/elcpp）
git clone https://github.com/MoyuDRCC/DSH-N.git
cd DSH-N
cmake --preset win-x64-release
cmake --build --preset win-x64-release

# 2) 运行全部 22 组 CTest 回归测试（cordis.patch.yml 与 MCP OAuth 2.1 状态机等；会操作真实桌面窗口的 CUA 测试不注册进 CTest）
ctest --preset win-x64-release

# 3) 运行核心与 UI 热路径性能基准
.\build\win-x64\release\tests\dsh_perf_bench.exe

# 4) 启动桌面端 / 查看冷启动与内存预算诊断
.\build\win-x64\release\src\app_desktop\dsh_desktop.exe
.\build\win-x64\release\src\app_desktop\dsh_desktop.exe --budget

# 5) 离屏截图（Windows）：软件渲染把当前窗口导出为 PNG；窗口会短暂显示，建议配合隔离的 --dsh-home
.\build\win-x64\release\src\app_desktop\dsh_desktop.exe --dsh-home .\tmp-home --screenshot .\shot.png --screenshot-delay-ms 3500 --window-size 1600x1000 --open-settings presets

# 6) 一键打包便携 ZIP 与 NSIS 图形安装程序（输出至 dist/）
.\tools\package_release.ps1
```

### Linux x64 构建（原生或 Windows 交叉编译）

```bash
# Linux 原生构建（本地无 ../elcpp 时自动通过 FetchContent 拉取 MoyuDRCC/elcpp）
git clone https://github.com/MoyuDRCC/DSH-N.git
cd DSH-N
cmake --preset linux-x64-release
cmake --build --preset linux-x64-release

# 或从 Windows 通过 zig c++ 工具链一键交叉编译 Linux x64（需预先同级检出 ../elcpp 并配置 EL_CROSS_ROOT）
cmake --preset cross-linux-x64-release
cmake --build --preset cross-linux-x64-release
```

### 无头 CLI 常用命令

```bash
# 查看版本与支持的模型目录
dsh_cli --version
dsh_cli --list-models

# 无头执行任务（支持 --json 流式输出、权限模式与配置覆写）
dsh_cli --profile headless --permission-mode workspace-write "分析当前仓库的构建性能瓶颈"

# 作为 SDK / ACP 协议服务端运行（供 IDE 或外部编排系统集成）
dsh_cli --profile sdk
dsh_cli --profile acp

# 管理插件、.dshn 打包安装与 MCP 连通性探活
dsh_cli --plugins list
dsh_cli --plugins install feishu
dsh_cli --plugins pack ./my-plugin -o my-plugin.dshn
dsh_cli --plugins inspect my-plugin.dshn
dsh_cli --test-mcp

# 登录 LLM 提供商（OAuth 设备码/浏览器 PKCE，或交互式输入 API Key）
# 不带 provider 时列出全部 flow 与其方法；provider 可写全 key 或末段短名（anthropic / xai / radius …）
dsh_cli --login
dsh_cli --login anthropic --method copy_code
dsh_cli --login xai --method api-key
```

`--login` 写入 `.credentials.yaml`：OAuth 令牌保存为 `records.llm-pi-ai/<provider>` 的 grant（`type: oauth`，到期前 5 分钟自动刷新）；交互式 API Key 保存为同 key 的 `kind: api-key` 记录（Cloudflare / Bedrock / Vertex 的登录还会写入账号 ID、AWS profile 等 env 映射）。运行时已存凭据优先于环境变量。Ctrl+C 可撤销正在进行的登录。

---

## 📂 与原版 DSH 的目录互通说明

DSH-N 默认读写 `$DSH_HOME`（通常为 `~/.dsh`，亦可通过 `--dsh-home <path>` 隔离指定）：

| 路径 | 共享级别 | 用途说明 |
| --- | --- | --- |
| `sessions/` | **完全共享** | `session.v4.jsonl.zstd` 增量事件流与目录索引（含 `environment/change` 环境跟随） |
| `storages/workspace.json` & `storages/schedule.json` | **完全共享（v3）** | 工作区环境（多文件夹）与日程目标；workspace 启动时迁移 v2→v3，schedule 兼容读取 v1/v2 并写入 v3 |
| `cordis.patch.yml` & `profiles/desktop/cordis.patch.yml` | **完全共享** | 模型路由、通用设置、官方连接器与自定义 MCP 分层配置（30s 文件锁 + 乐观锁 revision） |
| `.credentials.yaml` | **完全共享** | API Key、DeepSeek 账号、LLM 提供商 OAuth Grant / api-key 记录与 MCP OAuth Grant / 动态客户端记录（POSIX `0600`） |
| `profiles/desktop/compatibility.json` | **与原版兼容共享** | 精确版本豁免（DSH-N `id@version` 与上游 npm `package@version` 两套键共存） |
| `plugins/<id>/` | DSH-N 专属 | 外部 `.dshn` 插件解包目录（QuickJS 脚本 / 原生二进制 / Web 资源） |
| `dsh-native/config.json` | DSH-N 专属 | 原生桌面窗口布局、自定义快捷键、LSP 与桌面端特有偏好 |

---

## 📄 开源协议与致谢

- 本项目基于 [Apache License 2.0](LICENSE) 开源。
- 本项目为社区独立发起的原生 C++20 重构实现，并非 DeepSeek 官方发行版；数据格式、配置规范与官方连接器生态对齐 [DeepSeek Harness (DSH)](https://github.com/deepseek-ai/deepseek-harness) `0.4.1-alpha.1`。
- 桌面端图形渲染、布局与硬件加速由原生 C++20 声明式 UI 引擎 [elcpp](https://github.com/MoyuDRCC/elcpp) 提供支持。
