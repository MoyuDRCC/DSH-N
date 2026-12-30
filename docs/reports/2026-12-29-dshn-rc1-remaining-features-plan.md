# DSH-N 0.4.0-rc.1 剩余功能与验证项实施方案（2026-12-29）

- 状态：**方案（未实施）**；本文只做范围、设计、验收与优先级规划，不改代码、不提交。
- 基线：上游 `dsh-v0.4.0-rc.1`（本地 `E:\MyWork\Github\dsh`，`a27af8b272`）；DSH-N HEAD `f4bbf80`；elcpp HEAD `5ba1440`。两仓工作树干净、未 push。
- 依据：`docs/reports/2026-12-28-dshn-040-rc1-final-acceptance.md`（§3 残余 R-01..R-28、§5.1、§7 补记）与 `docs/reports/2026-12-29-ecpp-upgrade-verify.md`。
- 约束沿用仓库规范：核心逻辑中文注释；单文件有效代码尽量 ≤1000 行；禁止 v1/v2 兼容层与过程性注释；不新增测试文件/CTest 项须经用户同意（既有测试文件内可扩展断言）；所有验证使用隔离 `--dsh-home`/`DSH_HOME` 与仓库外 TEMP，不触真实 `~/.dsh`、Documents；临时产物结束清理；提交按仓库分开、不 push。

## 0.1 决策锁定（2026-12-30，用户确认「按推荐全部对齐」）

- 范围：F1–F15 全部实施（含 P0/P1/P2），不再保留仅登记不做的功能项；已闭环的 R-17/R-19 与 R-16 ②③④ 不重做。
- R-04 PTC：做真进程隔离（独立 worker 进程 + IPC），最终代码只保留 worker 路径，不留进程内旧实现或版本兼容层。
- R-08 RPC：按上游 session-controller 契约实现队列恢复 RPC（先评估 DSH-N JsonRpcPeer/现有分发面；无现成会话 RPC 面时做最小新增，保持本地桌面按钮行为不变）。
- R-16 整块选区：选 A（把 Table/Mermaid 等顶层块登记为整块 entry）+ 残余未登记块间隔回退（有非空间隔则 wholeBlock=false）。
- R-20..R-23 凭据：全部对齐（严格校验全路径并迁移旧测试夹具、欢迎页持久提示、POSIX relaunch、生命周期/多实例）。
- R-26：task-29 五项全部实现（>10 折叠、Connectors 统一详情、第三方 tab、选择持久化、搜索折音）。
- R-11/R-12：引入持久化 search 索引 provider；优先评估 vendor SQLite（对齐上游可选 SQLite provider），不可行再选自研文件索引；本地排序按上游 local tier 对齐。
- R-02/R-03/R-05：多主机/PTC 路由、host 作用域提权边界、真实 SSH/SFTP E2E 均做；SSH 使用本机隔离环境（WSL2 Ubuntu 或 Docker，仅 127.0.0.1 高端口；验收时探测可用性）。
- 测试文件政策：沿用仓库约定，不新增测试文件/CTest 项，只扩展现有测试函数/断言；新 harness/脚本放仓库外并清理。
- 构建/提交：DSH-N 与 elcpp 分开提交、只 add 各自线文件、核对 staged 清单、不 push；新增源文件由 lead 统一登记到模块 CMakeLists。
- **用户红线（2026-12-30 追加）**：绝不改动/读写真实 `~/.dsh` 中的配置与数据；必须与原版 DSH 正常运行兼容（共用 `$DSH_HOME`）。共享文件（session v4、workspace v3、schedule v3、credentials、profiles/cordis.patch、MCP/插件配置等）只允许上游可忽略的增量化改动，不改名/移动/删除/改含义/改 schema；新字段需核对上游解析器容忍度。DSH-N 专属缓存/索引放 DSH-N 专属目录或名称（如 `dsh-native/cache/session-search/`、`storages/ui_chat_state.json` 若确认上游不读），不得覆盖上游索引；不自动迁移/重写用户既有数据；所有验证仅使用隔离 `--dsh-home`/`DSH_HOME` 与仓库外 TEMP。

## 0. 范围与总原则

1. 已闭环的 R-17/R-19（sidebar 后台标签/拖放）与 R-16 的 ②③④ 不重做；剩余工作分为三类：**界面/端到端验证**、**功能补齐**、**架构级对齐或产品取舍**。
2. 每项先冻结可观察验收标准再动代码；优先扩展既有测试目标，不新增独立测试工程，除非用户批准。
3. 上游契约以 `packages/core/system-prompt/src/index.ts`、`packages/api/session-controller`、`packages/session/session-persistence-sqlite` 等真实代码为准；DSH-N 是原生实现，不复制 TypeScript/Cordis 结构。
4. 估算单位为人天（含实现 + 自测 + 文档补记），仅供排期，不含跨团队等待；不确定项先做 0.5–1 天探针再承诺。

## 1. 剩余项总表

| 优先级 | 编号 | 项 | 现状 | 目标 | 估算 | 依赖 |
|---|---|---|---|---|---|---|
| P0 | N-01/R-16①⑤⑥ | DSH-N 界面级 E2E：后台标签/重启懒加载/拖出切主视图；聊天区划选/剪贴板/侧边对话 | 未做界面自动化（代码已过 /Zs、构建、25 项 ctest；elcpp demo 已实测） | 隔离 `--dsh-home` 下脚本化复现并留存截图/日志 | 2–3d | — |
| P0 | F1 (R-07) | `toolOrder` | 未实现，源码无 `toolOrder` | 对齐上游契约：顺序、`<unlisted-tools>` 占位、非法配置阻断与诊断 | 2d | — |
| P0 | F2 (R-25) | 宿主 `openSettings` section 参数与提示 | 脚本 openSettings 无 section；`plugin_dev_tools` 未列新路由 | 支持可选 section id + 未知 id 报错；补预设提示/发现表 | 1d | — |
| P0 | F3 (N-02/N-04/N-03) | 小修：`world_==nullptr` 通知时序、PDF 既有失败、demo 行数 | N-02 极低概率；N-04 `agent_kit_test:322`；N-03 1148 行 | `ensureDockTabMaterialized` 空 world 守卫；确认/修复 PDF 回退；拆分 demo | 1d | — |
| P0 | F4 (R-24) | Antigravity UI 滑块/导入端到端 | UI 仅编译/静态，未实测 | 隔离 GUI 实测分段滑块宽度/切换与 5 来源导入合并 | 1–2d | — |
| P1 | F5 (R-26) | task-29 五项：>10 折叠、Connectors 逐条详情、第三方 tab、选择持久化、搜索折音 | 均未做，UI 行为未覆盖 | 逐项实现并有隔离 GUI 证据 | 3–5d | — |
| P1 | F6 (R-11/R-12) | sessionSearch 落盘索引 + 预热 + 本地排序对齐 | 纯内存派生索引，无持久化；本地 4 档模糊分、远程按 provider 序 | 持久化索引 provider、增量更新与预热；排序/计时对齐或明确差异 | 5–8d | 需先选持久化载体 |
| P1 | F7 (R-13/R-14) | schedule/workspace 真实 UI 与迁移端到端 | UI 未实跑；v2→v3、多文件夹、CLI/ACP/SDK 环境跟随未端到端 | 隔离 GUI + 迁移夹具全链路通过 | 3–5d | — |
| P1 | F8 (R-09) | QuickJS 真实插件/Release UI 端到端 | 仅组件/探针证据，未完整端到端 | 隔离 home 加载探针/真实插件并重启/卸载/错误路径验证 | 2–3d | 探针插件（仓库外） |
| P1 | F9 (R-02) | 真实 SSH/SFTP 端到端 | 环境无 sshd，仅单测/静态 | 隔离 sshd + 密钥/known_hosts 跑通 allowed hosts、hostId、SFTP 边界 | 2–3d | 可用 sshd 环境 |
| P1 | F10 (R-16 剩余) | 整块选区跨未登记块语义、剪贴板回读、聊天区 GUI 复测 | 连续源区间语义已有取舍；剪贴板/侧边对话未 GUI 验证 | 语义确认并实现（或登记）；E2E 覆盖 | 2d | 与 N-01 共用 harness |
| P1 | F11 (R-28) | 260 字符路径原子写失败根因 | 深层 TEMP 下 `writeFileAtomic` 失败，未定位 | 根因 + 长路径修复 + ≥260 字符回归用例 | 1–2d | — |
| P2 | F12 (R-04) | PTC 真进程隔离 | 进程内 QuickJS；owner token/临时环境不是进程隔离 | 独立 worker 进程 + IPC + 取消/配额/崩溃恢复 | 15–25d | 产品决策 |
| P2 | F13 (R-03/R-05) | 远端世界 run_code 提权与多主机/PTC 路由 | 远端仅绑 host 放行，本地 JS 策略不变；多主机不做 | host 作用域执行上下文、路由与权限矩阵 | 5–10d | 依赖 F12 或明确进程内边界 |
| P2 | F14 (R-20..R-23) | 凭据差异（若要求彻底对齐） | 严格校验仅启动/新 API；toast 非欢迎页；非 Windows 不支持 relaunch | 全路径严格化/持久提示/POSIX relaunch/多实例生命周期 | 3–5d | 产品决策（当前 lead 已接受差异） |
| P0/P1 | F15 (R-01/R-15) | 验收环境：提权 SACL、CUA 干净桌面稳定化 | Medium 令牌缺 SeSecurityPrivilege 时失败；CUA 前台敏感 | 专用提权 runner 与串行干净桌面 runner，记录原始日志 | 1–2d | 环境权限 |

## 2. 详细方案

### V1 / N-01：界面级 E2E 自动化（P0，2–3d）

**现状**：R-17/R-19 代码经 `/W4 /Zs`、全量构建、25 项 ctest 与 elcpp demo 验证；DSH-N 自身的侧栏后台入口、重启非活动标签懒加载、拖 session tab 出 dock 切主视图没有界面级实测（子会话 CUA 批准不可用；曾用 Win32 脚本验证 task-17/23）。

**目标（验收）**：在隔离 `--dsh-home` + 仓库外 TEMP 下，用系统鼠标/UIA/截图自动化确认：
1. 会话行右键与 `...` 菜单出现「后台打开（懒加载）」「后台预加载」，触发后主页面/焦点不变、dock 标签新增且原活动标签不变；
2. 懒加载标签在首次可见前不渲染正文；首次点击后出现正文；预加载标签未激活时正文已挂载（可从 UIA 文本判断）；
3. 重启应用后非活动标签不立即物化，点击后才加载；
4. 拖 session tab 到 dock 根矩形外（窗内）：回调返回 true、切到该会话主视图、原 tab 保留；归档会话不切视图不误报接受；
5. CUA 不可用时不阻塞，脚本放仓库外、结束删除。

**方案**：
- 夹具：在隔离 `DSH_HOME` 预先写 2–3 个合法会话（复用 `dsh_cli --write-compat-fixture` 或最小 session v4 JSONL），并写入扩展的 dock 布局 JSON（含 file/browser/terminal/session tab、expanded=true）。若 CLI 无法离线生成，使用固定 JSONL 夹具（不改产品代码）。
- 自动化：Python `ctypes` + Win32（PerMonitorV2、`SetCursorPos`/`mouse_event`、`GetForegroundWindow`、UIA 可用 `comtypes`/PowerShell UIAutomation），每步 `ImageGrab` 存图；运行前显式 `ShowWindow` + 置顶 + 前台校验（本次 el_demo 实测的做法）；执行步骤与期望写入脚本常量。
- 观测：状态判断优先 UIA 文本/控件（避免仅靠像素）；懒加载验证用“点击前 UIA 无正文文本、点击后有” + dock 标签标题；不向产品代码加入调试日志。
- 产物：`docs/reports/ecpp-upgrade-evidence/` 或新的本地证据目录（仓库外运行脚本，结束时清理脚本与隔离目录）；结果回写验收文档 §7。
- 风险：DSH-N 桌面端可能因真实 profile/启动恢复提示弹窗阻断自动化；使用隔离 home 并等待首帧稳定；若 CUA/前台仍不可用，保留为人工验收清单（步骤 + 预期 + 截图位）。

### F1 / R-07：`toolOrder`（P0，2d）

**上游契约**（`packages/core/system-prompt/src/index.ts:260-344`）：
- 常量 `TOOL_ORDER_REST = "<unlisted-tools>"`；未配置时按工具名字典序；
- 配置校验：不得重复；必须包含 rest 占位（否则报 `toolOrder must contain "<unlisted-tools>" rest entry`）；
- 工具组装：保留名不得作为 provider 工具名（报 `tool provider returned reserved tool name`）；列出未注册工具名 → 阻断并列出未知工具（`toolOrder lists unregistered tool(s) ...; known tools: ...`）；
- 输出顺序：按 `toolOrder` 顺序，遇到 rest 占位处插入未列出的工具（按名字字典序）；已知但被限制的工具不参与。

**DSH-N 落点**：`src/agent/system_prompt.{h,cpp}`（`collectActivePromptSections`/组装入口）、`src/agent/agent_loop_turn.cpp:616`（`SystemPromptAssemblyInput` 构造）、`src/agent/preset_registry.cpp` 与 `src/compat/cordis_profile_loader_apply.cpp`（profile/preset 读取，已有 personaPrefix/Suffix 解析）。当前 `src` 无 `toolOrder` 实现。

**设计**：
1. 在配置模型中加入可选 `toolOrder`（JSON 数组字符串；profile 层同名字段，与上游 preset 配置同语义）；配置解析缺失/空白等价未配置。
2. 在 `system_prompt.cpp` 增加纯函数：`validateToolOrder(vector<string>)`（重复/缺 rest/未知/保留名）与 `orderToolSchemas(schemas, toolOrder, knownNames)`；组装工具 schema 列表处调用；`knownNames` 取当前注册工具全集（包含被权限/模式限制而暂时剔除的已知工具，避免误报未知）。
3. 非法配置处理沿用上游“阻断本次组装并报错”语义，同时保留上一次有效顺序（热重载/设置变更时），错误写出可读诊断（设置页/日志）；是否让错误直接阻断回合需与预设加载失败策略一致（先读 `preset_registry` 现有失败路径再定，建议一致）。
4. Volatile/热更新：若 preset 配置支持运行期刷新，`toolOrder` 变更在当前会话下一步生效，不重建会话（参照上游 `Volatile`）；首期可在新回合读取预设快照，若只需静态则记录差异。

**改动点**：`src/agent/system_prompt.{h,cpp}`、`src/agent/preset_registry.cpp`、preset 配置模型/解析（`src/compat/...` 或 `src/agent/...`）、`tests/agent/agent_tests.cpp`（既有目标内追加断言：未配置字典序、配置顺序 + rest 字典序、重复、缺 rest、未知工具、保留名）。

**验收**：`dsh_agent_tests`/`dsh_ptc_preset_tests` 既有目标新增用例 PASS；`dsh_cli`/桌面在隔离 home 加载带 `toolOrder` 的 preset 后，实际发送给模型的 tools 数组顺序符合契约；非法配置得到与上游一致的错误文案要点。

### F2 / R-25：宿主 `openSettings` 的 section 参数与提示（P0，1d）

**现状**：`src/ui/plugin_ui/ui_plugin_host_external.cpp:382` 的 `openSettings()` 无参数、固定 `SettingsSection::General`；`openSettingsById` 已存在（`7bfd411`）；`src/agent/preset_registry.cpp:727` 的 Additional Host APIs 提示与 `plugin_dev_tools` 的 hostApiMethods 未列出/未带 section 参数。

**设计**：
- 宿主 API `dsh.host.openSettings(section?: string)`：缺省行为不变（General）；传入 id 后调用既有 `openSettingsById(target)`；未知/空 section 返回结构化错误（不崩溃、不改变当前页面）；同时接受已知内置 section id 与插件 settings.section id（沿用 `openSettingsById` 解析）。
- 需要同时更新宿主桥接（脚本侧调用签名/参数校验）与 `plugin_dev_tools` 的 API 发现清单、`preset_registry.cpp` 提示文案（使新会话模型知道该参数）。
- 可选：`dsh/host/settings/open` 路由若已有 section 参数则保持；无则按同一解析函数复用，避免两套校验。

**验收**：`dsh_plugin_tests` / `dsh_interaction_gate_tests`（既有）新增断言：无参打开 General、已知 id 打开对应页、未知 id 返回错误且页面不变；`plugin_dev_tools` 输出包含 `openSettings(section?)`；隔离 GUI 验证一次脚本触发设置跳转（可复用 task-28 探针）。

### F3 / N-02、N-04、N-03（P0，1d）

- **N-02**：`src/ui/state/app_controller_dock.cpp:629` 的 `ensureDockTabMaterialized` 开头加 `if (!world_) return;`（或检查后不触发任何通知），避免本地重型 loading 在 world 解析前首渲染多次 notify；改完跑 `dsh_interaction_gate_tests` 与隔离 ctest。
- **N-04**：`tools/agent_kit_bench/agent_kit_test.cpp:322` 的 PDF 回退断言失败；先确认是 `el_pdf::PdfDocument::openMemory` 既有行为还是测试夹具问题（本次未改 `src/pdf`）。修复后重链 `agent_kit_test`；若属于测试期望与产品语义不一致，需用户确认更新断言。
- **N-03**：把 `sections_ai_agent.cpp` 的 Dock 演示状态/按钮/renderTab 构建抽到新 demo 源文件（如 `demos/demo/content/sections_ai_agent_dock.cpp` + 小头文件；CMake 的 GLOB CONFIGURE_DEPENDS 自动收录，仍需确认 `EL_ENABLE_*` 关闭组合），使主文件回落 ≤1000 有效行；不改演示行为，仅做结构搬迁。

### F4 / R-24：Antigravity UI 与端到端导入（P0，1–2d）

**现状**：`src/ui/views/plugins/mcp_import_modal.cpp:784` 有 `antigravity` 来源标签，扫描状态/切换逻辑在 797-810 行；task-24 交付了第五来源与合并，但分段滑块真实宽度/切换与端到端导入未充分验证（子代理收尾中断）。

**方案**：
1. 在仓库外准备 5 个来源（Codex/Claude Code/Kimi Code/ZCode/Antigravity）的假配置目录与 MCP server 定义；隔离 `--dsh-home` 启动 Release 桌面，打开 Connectors → 导入弹窗。
2. 实测：窄/宽窗口下分段滑块各段宽度、选中态、点击切换（含 `active_tab` 状态）、Antigravity 列表加载/勾选/导入/合并、重复 server 去重、导入后写入配置与重启保持；截图 + 读取隔离 home 的 MCP 配置文件。
3. 若发现仅验证不足则补记录；若发现真实布局/状态缺陷，修 `mcp_import_modal.cpp`（滑块最小宽度/等分/可滚动）与 `mcp_config_importer_adapters.cpp`（仅必要修复）。

**验收**：5 来源端到端导入成功、重启后 MCP server 存在且可查看；滑块切换无错位/不可点击；证据归档。

### F5 / R-26：插件已安装工作区五项（P1，3–5d）

落点：`src/ui/views/plugins/`（已安装工作区、Connectors 分区、搜索）与 `src/plugin/builtins/` 的连接器/市场服务。逐项：
1. **`>10` 折叠**：已安装列表超过 10 项时显示前 10 + “展开全部/收起”，记住展开态于视图状态（不写配置）；验收：12+ 项夹具下初始折叠、展开后可滚动、导航切换不丢状态。
2. **Connectors 逐条统一 section 详情**：每条连接器/来源用统一的详情布局（标题、状态 badge、描述、操作区）；把现有分散分支收敛为一个渲染函数/共享组件；验收：所有内置来源与插件连接器详情一致、窄栏不截断操作按钮。
3. **第三方 tab 接入**：定义插件 tab 注册（优先复用现有 `ui_contrib`/slot 机制，不新造并行注册表）；已安装工作区 tab bar 渲染第三方 tab 并承载其 surface；未授权/卸载后消失；验收：探针插件注册 tab 可见、切换、卸载清理。
4. **选择持久化**：把当前选中的 tab/插件/连接器 ID 写入隔离 home 的 UI 状态文件（沿用 `ui_chat_state.json` 或新增字段前先确认上游文件格式，避免破坏兼容）；启动恢复，失效 ID 回退首项；验收：重启恢复、未知 ID 回退、不污染 workspace 存储。
5. **搜索折音**：复用 `src/compat/session_search_casefold.inc` 的 Unicode casefold/去重音范围表，对插件名/描述/连接器名做归一化匹配（保留原文显示）；验收：`e/é`、大小写、中文/符号混合检索结果符合预期；在既有 plugin/search 测试中加断言。

### F6 / R-11、R-12：sessionSearch 持久化、预热与排序（P1，5–8d）

**现状**：`src/compat/session_search_service.{h,cpp}`、`session_search_match.*`、`session_search_text.*`、`session_search_casefold.inc` 为内存派生索引；provider 由工具/侧栏进程内驱动（`src/plugin/builtins/session_search_plugin.cpp`、`host_query_service.cpp`）；DSH-N 当前 CMake 无 SQLite 依赖。上游在 `packages/session/session-search-sqlite` 提供可选 SQLite provider。

**方案（分两期，不破坏现有 provider/complete/hasMore/progress 契约）**：
- 期 1（持久化 + 预热）：给 sessionSearch provider 抽象增加磁盘索引 provider。若引入 SQLite 需评估第三方依赖与离线构建（DSH-N 当前无 SQLite；优先方案：vendor SQLite amalgamation 到 `third_party/` 并加入构建，或实现基于 mmap/文件的倒排索引；二者选型先做 0.5d 评估，标准是增量写入简单、崩溃安全、无后台服务）。索引在会话日志追加/删除/fork 时增量更新（与 `session-persistence` 事件流对齐），启动时后台线程对未索引会话做预热，查询先命中索引、未完成时降级现有内存扫描并上报 `progress`。
- 期 2（排序/计时对齐）：本地元数据 4 档模糊分改为上游 local tier 重排（按命中字段权重、出现次数、最近时间等，从上游 `session-search-*` 源码提取规则表）；远程 provider 仍按 provider 序合并（与上游契约一致）。

**验收**：10k 会话/大日志夹具下冷启动首查延迟与内存占用对比（记录基线）；增量更新后立即命中；删除/fork 后索引一致；错误/损坏索引可重建；`dsh_plugin_tests`（sessionSearch 文本/匹配 golden、provider 过滤排序、complete/hasMore/错误码）通过；侧栏搜索做一次隔离 GUI 截图验证。

### F7 / R-13、R-14：schedule / workspace 真实 UI 与迁移端到端（P1，3–5d）

- **schedule（R-13）**：隔离 home 中通过真实 UI/CLI 创建一次性/周期任务，验证按 id 管理、时区触发、重启保持、删除与停用；对照 `storages/schedule.json` v3 内容。对“load 即 adopt、整体规范化旧行”决定是否按上游改（若要求旧行字节保持，按行写回并补既有断言）；UI 端至少覆盖列表/新建/编辑/删除/禁用/时区显示。
- **workspace（R-14）**：准备 v2 工作区夹具（隔离 home），首启触发迁移并验证 v3（global + environments/workspaces）；覆盖多文件夹添加/移除/编辑、附加目录授权、`environment/change` 跟随、会话日志中的环境记录；覆盖 CLI/headless 创建/打开会话带入环境，ACP/SDK 若存在则在各自入口做环境注入断言；不触真实 Documents。
- 验收：迁移夹具 + GUI 截图 + 存储 JSON 校验；既有 workspace/schedule 测试通过。

### F8 / R-09：QuickJS 真实插件与 Release UI 端到端（P1，2–3d）

**现状**：插件脚本运行时在 `src/plugin/script_plugin_runtime*.cpp`、`host_api_dispatcher.cpp`；仅零散探针（task-17 directoryFlow、task-25 CUA）；未在 Release 桌面走完整加载/卸载/重启/错误路径。

**方案**：在仓库外构建探针插件（沿用既有 dirflow-ui-probe 模式，不改仓库测试目录）：包含 QuickJS 入口、`dsh.host.*` 调用、一个 UI slot（directoryFlow 或自定义 tab，依赖 F5）、CUA `registerExtension` 声明；在隔离 home 启用插件，启动 Release 桌面验证：加载成功、host API 调用、UI 呈现、错误（缺权限/JS 异常/宿主版本不符）时不崩溃且可诊断、卸载后 UI 消失、重启后持久化正确。同时跑 `dsh_plugin_tests`、`dsh_ui_contrib_runtime_tests`、`dsh_cua_ptc_bridge_tests`。

**验收**：探针插件端到端记录与截图；原有插件测试全绿；若发现真实缺陷按最小范围修复并回归。

### F9 / R-02：真实 SSH/SFTP 端到端（P1，2–3d）

**环境**：在验收机启用隔离 OpenSSH Server（Windows 可选功能或 WSL/容器，仅监听 127.0.0.1 高端口），生成临时密钥与 known_hosts；不连接真实远端。

**矩阵**：allowed hosts 放行/拒绝（含 `exec-host-policy`）；会话首轮单主机记录与 fork/子代理/恢复继承；`workspaceFiles` 的 hostId 绑定与错误 hostId 不建 SFTP；SFTP 只读 stat/read/readBytes/list/search、根边界与符号链接越界、根外读允许但目录拒绝、watch unsupported；冷/未验证 fail-closed；SSH 会话 `ssh_*` 工具独立不受限；删除/断连后资源回收。

**验收**：隔离脚本逐项记录；对默认预期与错误码写入本地验证记录；环境无 sshd 时保持未验证，不以单测替代。

### F10 / R-16 剩余：整块源区间语义、剪贴板回读与聊天区 GUI（P1，2d）

- **未登记块间隔**：`elcpp/src/widgets/markdown_select.cpp` 的 `collectDocSelection` 目前以首末 entry 的 `sourceStart/End` 取 min/max；若中间夹有未登记块（Table/Mermaid 等），`wholeBlock=true` 的源切片会包含该块原文而 `text` 不包含。二选一（需产品确认）：A) 把 Table/Mermaid/其他顶层块也登记为 WholeBlock entry（推荐，复用 `markdown_blocks.cpp` 的块发射与 source 范围）；B) 检测 entry 间非空源文本间隔，存在则 `wholeBlock=false` 走文本反推。实现后加最小 harness（仓库外）验证并重编 el_demo。
- **剪贴板回读**：隔离桌面自动化中用独立进程 `OpenClipboard/GetClipboardData(CF_UNICODETEXT)` 读取引用/复制后的剪贴板内容，与工具栏引用 markdown 对照（此前仅通过 chip 持久化核对）。
- **聊天区划选与侧边对话**：在隔离 home 启用的侧边对话配置下，对用户气泡（RichText 技能标签）与助手 Markdown 做真实鼠标划选、工具栏引用、复制、清除；记录截图；覆盖 R-16 ①⑤⑥。与 V1 共用 harness。

### F11 / R-28：长路径原子写失败（P1，1–2d）

**现状**：深层 TEMP 下会话日志临时文件全路径 260 字符，`dsh_plugin_tests` 报 `Failed to create temp file for atomic write`；`writeFileAtomic` 位于 `src/support`（按 grep 定位实际文件）。

**方案**：复现 260/261 字符路径；检查临时文件名生成（`file.tmp-<pid>` 常增加长度）与 Win32 `CreateFile` 长路径支持——统一走 `\\?\` 原生长路径（已有 `compat::toNativeLongPath` 可复用）或在临时目录用短随机名 + 原目录同卷原子改名；补一条既有 support/compat 测试（需用户同意才新增断言文件）。

**验收**：≥260 字符路径下原子写成功；原短路径行为不变；`dsh_plugin_tests` 在深层 TEMP 隔离目录复现用例通过。

### F12 / R-04：PTC 真进程隔离（P2，15–25d，需产品决策）

**背景**：DSH-N PTC 为进程内 QuickJS（`src/exec/ptc/ptc_js_runtime.*`、`qjs_value_bridge.*`、`qjs_ts_compiler.*`、`src/agent/ptc_executor.cpp`）；task-21 明确不做真进程隔离。上游是 Node 子进程级隔离。

**方案（建议分三期，先做风险探针）**：
- 期 0（1–2d 探针）：冻结进程边界协议：`init(session, ownerToken, env, limits)`、`invokeTool(name,args)`、`resolveToolResult`、`getState/setState`、`cancel`、`shutdown`；值序列化复用 JSON/自定义桥接；评估 QJS 运行时与 TS 编译在独立进程中的打包方式。
- 期 1（5–10d）：单会话本地 worker 可执行程序（常驻子进程、stdin/stdout 或命名管道 IPC），`ptc_executor` 通过 `IExecutionWorld`/runtime 接口路由到 worker；工具回调作为 IPC 请求回到宿主执行（权限仍在宿主判定）；超时/取消 → 终止 worker 并重建；worker 崩溃不拖垮桌面；临时目录/环境变量按上游语义清零。
- 期 2（5–10d）：状态所有权/恢复（stateOwner 与 tools:sdk 语义）、并发会话多 worker 上限、资源配额（CPU/内存/输出上限）、嵌套 schema 剔除与外层 `run_code` 提权仅传同 host 的边界；验收隔离性（worker 看不到宿主进程内存/环境，只暴露声明工具）。
- 期 3（3–5d）：安全与踩测：恶意 JS 死循环/大内存/OOM、IPC 协议模糊、worker 被杀、宿主退出清理孤儿进程；与 `dsh_cua_ptc_bridge_tests`、`dsh_ptc_preset_tests` 对齐。

**决策建议**：若产品会执行第三方/不可信脚本，此项优先级应提前；若 PTC 仅运行受信内置预设，可保持进程内实现并在 README/验收中明确标注差异（不称为真隔离）。

### F13 / R-03、R-05：exec-host 远端世界提权与多主机/PTC 路由（P2，5–10d）

**现状**：task-16 已实现 allowed hosts、SSH 会话首轮单主机、fork/子代理继承与 `HOST_NOT_ALLOWED`；task-21 仅本地 world 通过 `IExecutionWorld` clone hook 继承外层一次获批提权，远端 host 只校验绑定 host；task-16 明确不做多主机、change_host/list_host/PTC 路由。设计参考 `docs/reports/2026-12-28-dshn-exec-host-allowed-hosts-design.md`。

**方案**：把“执行主机”提升为会话/执行世界的一等坐标：`ExecutionHostRef{hostId, pathRoot}` 进入 `IExecutionWorld` 与 PTC executor；工具调用按 hostId 路由到本地/SSH world；远端世界 run_code 的外层提权继承按 host 隔离（不把 A host 的批准传给 B host）；补 `change_host/list_host` 时先在会话日志定义 `environment/change` 兼容记录与允许列表校验；worktree 维持禁止切主机。与 F9 共用真实 sshd 验证，未实现前继续登记残余。

**验收**：本地 + 双 fake host + 真实 sshd 单 host：提权不跨 host、allowed hosts 拒绝、fork/子代理继承 host、PTC 工具路由到正确 world、失败错误码清晰；`dsh_ssh_xlsx_tests`/`dsh_exec_tests`（提权环境）通过。

### F14 / R-20..R-23：凭据差异（P2，3–5d，当前已接受）

若产品要求彻底对齐上游：
- **R-20 严格校验全路径**：先把 `tests/agent/ssh_xlsx_tests.cpp` 的旧宽松夹具迁移为合法凭据（或显式测试严格错误码），再将读取入口统一到严格分类器；保留一次迁移提示/拒绝启动语义，错误面板复用 task-26 面板。
- **R-21 欢迎页持久提示**：新增 `WelcomeNotice` 状态并持久化（`ui_state` 或凭据状态），首次重置后显示、确认后关闭；与 8 秒 toast 二选一，避免重复。
- **R-22 非 Windows relaunch**：在 `fatal_recovery` 提供 POSIX `execve`/子进程启动；仅在 Linux/macOS 构建验证。
- **R-23 生命周期/多实例**：`--credentials-reset` 与恢复/更新交接的参数传播规则、单实例锁下的提示去重；隔离 home 全链路（损坏→重置→重启→普通重启→再次损坏）回归。

若维持当前接受差异，则只需在 README/验收文档保持声明，不再投入。

### F15 / R-01、R-15：验收环境（P0/P1，1–2d）

- **R-01**：准备具备 `SeSecurityPrivilege` 的高完整性 Windows runner（或明确标注无法提供的审批流程），单独运行 `dsh_exec_tests` 并记录 ACL 断言结果；Medium 环境失败不再作为产品失败，但也不得标为已通过。
- **R-15**：CUA 测试固定串行、干净已解锁桌面、无前台抢占；失败时保存 `FOREGROUND_DENIED/STALE_SNAPSHOT` 等原始输出，重试只用于环境预检失败并记录次数，不掩盖真实断言失败。

## 3. 里程碑与建议推进顺序

| 里程碑 | 内容 | 估算 | 退出标准 |
|---|---|---|---|
| M1（收尾与低风险） | V1 GUI E2E、F3 小修、F2 设置路由、F4 Antigravity UI、F10 剪贴板/聊天区 GUI | 5–8d | E2E 证据归档；R-24/R-25 关闭；N-02/N-03/N-04 处理；全量 ctest 通过 |
| M2（功能补齐） | F1 toolOrder、F5 task-29 五项、F7 schedule/workspace E2E、F8 插件 E2E、F15 环境 | 8–12d | 各功能验收 + 既有测试扩展通过；验收文档回写 |
| M3（体验/持久化） | F6 sessionSearch 持久化与排序、F9 SSH E2E、F11 长路径、F10 整块语义（若选实现） | 8–14d | 性能/一致性对比记录；SSH 矩阵通过；深层 TEMP 通过 |
| M4（架构级，需决策） | F12 PTC 进程隔离、F13 多主机路由、F14 凭据差异 | 20–40d | 架构评审 + 隔离性/安全测试；或明确保留为已接受差异 |

建议先做 **M1**：它把“已实现但未界面验证”的 rc.1 收尾项变成可复核证据，成本低且不影响现有契约；再做 M2 的功能补齐；M3/M4 涉及持久化载体、进程模型与产品取舍，先评审再开工。

## 4. 需用户拍板的决策点

1. **R-04 PTC 真进程隔离**：是否必须？若仅受信内置预设，建议保留进程内并明确标注差异；若执行第三方脚本，按 F12 立项。
2. **R-08 队列恢复 RPC**：DSH-N 目前无对外 session-controller RPC（仅桌面本地 `SessionTurnPump::resumeQueue` 与 InputBar 按钮）。若不做远程/多客户端控制，建议登记为已接受差异、不新增 RPC；若需要，再补 RPC 契约（F3 方案的另一支）。
3. **R-16 未登记块语义**：整块选区跨表格/Mermaid 等未登记块时，选 A（登记更多块类型，推荐）还是 B（间隔存在即 `wholeBlock=false` 走文本反推）？
4. **R-20..R-23 凭据差异**：维持已接受差异，还是按 F14 彻底对齐？
5. **task-29 五项（R-26）**：是否全做或只做 >10 折叠/搜索折音/选择持久化等高收益项？第三方 tab 需要先定插件 UI 扩展机制。
6. **测试文件政策**：DSH-N 仓库约定不新增测试文件/CTest 项；方案默认只扩展既有测试（`tests/agent/agent_tests.cpp`、`tests/plugin/plugin_tests.cpp`、`tests/ui/interaction_gate_tests.cpp` 等）。若 search 持久化/长路径需要独立测试目标，请确认是否允许新增。
7. **sessionSearch 持久化载体**：vendor SQLite（与上游一致但引入第三方依赖）vs 自研文件倒排索引（无新依赖、实现/维护成本高）；建议先做 0.5d 评估后定。
8. **SSH 验证环境**：验收机是否允许启用本地隔离 sshd（Windows 可选功能或 WSL/容器）；不允许则 F9 只能保持“未验证”并登记。

## 5. 每项完成后的统一收尾清单

- 隔离验证（`--dsh-home` + 仓库外 TEMP），不触真实 `~/.dsh`/Documents；脚本/夹具结束清理。
- 既有测试扩展 + 定向 ctest + 最终全量隔离 ctest；构建保持 exit 0；`/W4 /Zs` 抽查。
- 更新 `docs/reports/2026-12-28-dshn-040-rc1-final-acceptance.md`（对应 R 编号关闭/部分关闭）与 `docs/reports/2026-12-29-ecpp-upgrade-verify.md`/新证据目录。
- 提交只含本项文件、按仓库分开、核对 staged 清单、不 push；工作树干净。
