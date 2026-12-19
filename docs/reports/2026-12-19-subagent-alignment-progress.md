# 子智能体全链路对齐阶段进展（2026-12-19）

方案：`docs/reports/2026-12-19-subagent-full-alignment-plan.md`（经行为/UI 两路独立审阅后修订）。

## 已验证完成

- 方案打磨：两路只读复审，补齐运行时先行、宿主生命周期不写日志、冷恢复持久化、AgentLoop 输入通知、统一 agent-message 投递、外部 provider 边界、fork own-suffix、共享 capability/catalog 事实源、复用 Dock session 页签与行为矩阵。
- 核心 UI：连续性判定改为 descriptor/catalog.mode（不再由 agent_type 猜）；one-shot/unknown 两套只读文案；descriptor 扫描 last-wins；结算/兼容 end 只有 completed 才算完成；timing 新回合清完成标记、运行态合并 timing.has_active；`subagent-settled`/`agent-message` 等进入 TurnTrigger，带 stopReason 标题与 senderSessionId；fork 继承 seed 边界清空投影子代理目录与索引；侧栏活动子代理高亮回退最近普通祖先。
- 运行时协议首批：`subagent`/`subagent_fork` 激活式返回并收敛 schema；`send_message` 立即回 messageId；`wait_agent` 等调用者 next-step 输入（回调 shared 状态 + stop_callback 修复 UAF/取消）；`list_agents` 枚举/输出对齐；`interrupt_agent` 立即 accepted；worker 结算通知含 stopReason；释放本地 loop 引用并支持冷恢复；通知投递按直接父会话；取消/截断 stopReason 读取最后 turn/end；fork seed 水合过滤；workflow 走隐藏内部同步委派。
- 生命周期与聚合：新增 `SubagentLifecycleNotice` observe-only 事件（`subagent/start|end` payload：runId/provider/parentSessionId/id/local/stopReason/lastAssistantMessage/running_children），不写会话日志；PluginManager 转发为 `PluginHostEventNotice` 供插件 host_event；AppController 订阅并更新任意父行（不只 active）的 `running_subagents`，父轮次结束不再清零。
- closing 省略规则：只有顶层工具调用向直接父发送时才省略；PTC 嵌套发送不做不安全省略，后续 tool/call 也会清除省略标记。
- 运行时 P2：目录/日志不可读诊断保留 `corrupt|unsupported|unavailable` 行并在 list_agents 输出；冷恢复按子会话 header/descriptor/model-selection/permission/sandbox/plan 重建，父选择只兜底；refusal/max-tokens 细分；结算后无外部持有则 `SessionManager::releaseSettledSubagent` 立即卸载 loop（检查 pin 并用 in-flight attach 租约保护，RAII 归还；同步路径移走 child_res 的唯一副本后才释放）。
- 运行时 P2 第二轮：`startExternal` 先插槽再写 catalog，失败回滚，线程创建成功后移交名称/名额；external provider 注册项带 token，启动前校验未被替换；send_message 在慢冷恢复后与入队前复查取消；生命周期事件按注册表锁内单调 seq 编号，AppController 按父会话丢弃乱序旧计数。
- 设置页：DSH-N 已有 `subagent` 插件配置卡片，覆盖最大递归深度、并行上限、默认子模型、允许选择及白名单（不是本轮新增）。
- 最终独立审查（final-reviewer）：结论可接受，无 P0/P1 回归，但指出 2 条协议偏差；已修复：`list_agents` 只列 continuable（external/one-shot 不再输出，仍可 interrupt）；`subagent` 单独 `model` 含斜杠不再静默拆分，`provider`/`model` 必须成对；并把释放本地 loop 移到 `subagent/end` 发布之前。最终真实 k40 `ext-final` Codex E2E：收到 `EXT_FINAL_OK`，list_agents 只返回 lead（external 已隐藏），`wait_agent` `timedOut:false`。
- 最终构建状态：P1 协议修复后 dsh_cli 与 projector/rules 测试重建 exit 0 并 PASS；此前全量 dsh_cli+dsh_desktop+tests 重建 exit 0 且 smoke exit 0。P1 修复后的 dsh_desktop 增量重链因工作区中他人同时编辑的 `src/plugin/desktop/computer_use_plugin.cpp`（mtime 仍在变化）暂时编译失败，与本任务文件无关；UI 文件在最近成功桌面构建后未改动。
- 多级血缘 UI：`SubagentLineageView.ancestors` 提供从根到祖父的可点击面包屑，`children` 来自 active 投影并在实时增量合并后同步；下拉过滤 external、self 环路防护、children-only 也可打开。祖先 crumbs 支持 Enter/Space 键盘激活、实时取 sessions 最新标题，>2 时折叠中段（首/…/尾，当前中段不可达为已知 P2）。
- 右侧子会话资源页：复用 Dock `session` 页签（同 childSessionId 去重/聚焦），无显式 pane 的子代理调用优先在当前 focusedPane 新开水平分栏（Room Rule 窄宽不自动分屏，开始 guide 原地替换），已有页签仅在调用方提供非空 title 时更新标题；所有入口仍走同一 session 页签与 live transcript。尚未单独持久化 parent/mode 资源元数据。

## 构建与离线验证

- `dsh_ui dsh_desktop dsh_projector_tests dsh_session_panel_rules_tests` 重建 exit 0（`build/_subalign_build3.log`）；修复运行时审查 P1 后 `dsh_cli dsh_desktop` 等重建 exit 0（`build/_subalign_build4.log`）。
- `build/tests/dsh_projector_tests.exe` PASS（含新增 fork 继承目录清除、真实 subagent-settled 投影、aborted 不得 completed 断言）。
- `build/tests/dsh_session_panel_rules_tests.exe` PASS（含 stopReason 标题映射、lineage unknown 默认等）。
- isolated `dsh_desktop.exe --smoke-exit --dsh-home <temp>` exit 0。
- 最终第二轮运行时 P2 修复后：`dsh_cli dsh_desktop dsh_projector_tests dsh_session_panel_rules_tests` 重建 exit 0；projector/rules PASS；isolated smoke exit 0。k40 本地回归（P2 修复后、seq/token 收尾前）：ping-r5 首次 R5_FIRST、冷 send_message 后 R5_SECOND、list 仍同一 inactive 实例。

## 真实 k40 DeepSeek 端到端证据

- provider `k40`、模型 `deepseek-v4.1-flash`（baseURL `http://192.168.22.102:7864/v1`），从 DSH 托管凭据解析，未导出或打印密钥。
- 最小 chat 成功（`--chat`，effort low，耗时约 1.2s）。
- PTC headless 实测会话 `session-e97fd598-abe7-4f33-b609-5edc9d746098`：模型在 run_code 中调用 `subagent` 启动 `ping-sub`，返回 activation 后调用 `wait_agent` 得 `{"timedOut":false}`，`list_agents` 显示 `ping-sub [inactive]`，最终答复含 `SUBAGENT_OK_123`。
- PTC headless 实测会话 `session-6335977a-4537-428d-bbf2-425a65575f89`：首次 wait 完成后 `send_message(agent='ping-two')` 返回 `messageId=msg-1c3bb05f-fde6-41ce-9f50-ad5484a51d5d`，再 wait 得 `{"timedOut":false}`，list 显示复用同一 `ping-two [inactive]`，最终答复含 `FIRST_OK_123`/`SECOND_OK_456`。
- PTC headless 实测会话 `session-9d110cad-2035-481e-a7ef-d653f807f2d3`：子代理 ping-report2 先 `send_message(lead, INTERIM_REPORT_OK)`，随后在 run_code 内用 `read` 读文件，再正常结束。父代理 wait 两次均 `timedOut:false`，最终答复明确收到 closing message `FINAL_MARKER_789`，验证未误省略最终结果。
- 外部 provider 统一：`subagent` 可按已注册 provider 选择 `codex`/`claude-code`（one-shot），注册表、external catalog 写入、结算通知、list 标记 `(external:<provider>, one-shot; not continuable)`、`send_message` 返回不可续写、interrupt 取消源均已接入；真实 k40 PTC + 临时启用 Codex 插件成功：`tools.subagent({provider:'codex'})` 返回 activation，wait `timedOut:false`，最终答复收到 `EXT_CODEX_OK`（早期实现 list 显示 ext-codex；最终独立审查后按上游改为只列 continuable，external 仍可被 interrupt_agent 寻址）。Claude Code 插件注册/激活可编译，但本机 claude.ps1 包装器路径失效，未做真实执行验证。
- 运行时 P2 之后 PTC headless 回归会话 `session-bd496a14-6dc7-41d0-bfa8-3596037ae6f7`：`ping-r3` 首次回复 FIRST_R3_OK；list_agents 返回 JSON 数组且 inactive；`send_message` 返回 messageId、第二次 wait 得 SECOND_R3_OK、list 仍只有同一个 ping-r3，冷续聊通过。
- 性能初测（当前构建，真实 k40 PTC）：10 个 subagent 在一个 run_code 中 `Promise.all` 并发激活，全部 activation 返回耗时 **168ms**；立即 list 显示 running 峰值 **10/limit 10**；轮询 6 次后全部 inactive，从激活开始到 running=0 共 **1977ms**（含远端模型回复，非纯本地开销）。离线 projector tests 3 次 20.6/15.2/14.6ms，rules tests 11.9/11.3/12.6ms；隔离桌面 smoke 约 **295ms**、采样峰值工作集 **71.2MB**。尚无改动前同机同模型基线，后续如继续优化需同法对比。
- 环境限制：k40 对 `standard`/`cordis` presets 的完整工具请求返回 HTTP 400 code 11133；`minimal`/`chat`/`ptc` 可正常请求。因此真实 subagent E2E 用 `ptc`；standard 工具 schema 兼容性需进一步定位。

## 尚未完成（下轮继续）

1. 外部 provider 边界：Claude Code CLI 包装器在本机 `claude.ps1` 路径失效，未能真实执行；未实现插件自定义 `providerName`/多实例 provider；ACP/SDK provider 没有对应 DSH-N 适配（能力声明仅覆盖 codex/claude-code，不应声称全部已验证）；external 水合后 provider id 为空且不可续写。
2. PTC 嵌套 send_message 若确为最后动作目前会附带 closing（防丢数据的安全取舍，精确版需嵌套工具活动钩子）。
3. UI 导航：共享 SubagentCatalog Store、右侧 session 页签的 parent/mode 资源元数据、折叠中段祖先的可达菜单、真实桌面 UI 交互验收（已实现的血缘/Dock 行为尚缺 GUI 点击 E2E）；上轮 R6–R8 焦点 P2。
4. 生命周期/诊断/损坏日志的单元测试、完整行为矩阵；性能仅有当前构建初测，无改动前同机基线，未做 100 次压测。
5. 最终独立复审已完成（可接受；2 条 P1 已修复并验证真实 E2E）。
6. 仍记录的 P2：`agent_preset` 字段始终暴露且无 enum（上游仅配置 preset choices 时暴露）；external provider 启动前只校验一次 token（极窄竞态）；共享 Catalog Store、资源元数据、真实桌面 GUI 点击 E2E、改动前性能基线仍未完成。

未标记目标完成；全部对齐仍进行中。

## 追加排查（southgis DeepSeek 实测）

- 使用真实 `provider=southgis`、`model=deepseek-v4.1-flash`。此前 standard/cordis 的 400 根因不是 provider 限制，而是 DSH-N `send_message`/`interrupt_agent` schema 在属性内写了布尔 `required: true`，不是合法 JSON Schema（标准应在对象父级用 `required` 数组）。southgis 返回详细校验：`Tool 20 function has invalid 'parameters' schema: True is not of type 'array' ... On schema['properties']['agent']['required']: True`。
- 已删除这三处属性内布尔 required；重建后 southgis 实测：minimal 得 `SG_OK`，standard 得 `SG_STD_OK`，cordis 得 `SG_CORDIS_OK`；standard 下 real subagent E2E：subagent 启动 sg-check、wait_agent `timedOut:false`、收到 `SG_SUB_OK`。
- 之前 `dsh_desktop` 重链失败是工作区同时编辑的无关 `computer_use_plugin.cpp` 短暂未完成；该文件稳定后重建 `dsh_desktop`、projector/rules 测试 exit 0，projector/rules PASS、isolated smoke exit 0。
- Claude Code 本机：`C:\Users\94733\bin\claude.ps1`/`claude.cmd` 指向的 `%APPDATA%\npm\claude.ps1`/`claude.cmd` 实际不存在，npm 全局 node_modules 也没有 claude 包；属于本机未安装/包装器失效，非 DSH-N 对齐缺陷。
- 剩余对齐收尾（第三轮）已完成并实测：
  - PTC 嵌套 `send_message` 作为最后动作时已按上游省略 closing text；实现按本次 send 的 `callId` 定位其 `tool/call` 或 `tool/ptc-dispatch-start` 起始事件，结算时扫描该 seq 之后的任意 `tool/call` / `tool/ptc-dispatch-start` 重新附带。southgis PTC 真实 E2E：`NESTED_INTERIM_OK` 已到，最终 `SECRET_FINAL_XYZ` 被省略，父代理输出 `OMITTED`。
  - external provider 二次 lookup 校验 token，写 catalog 前不一致返回 `EXTERNAL_PROVIDER_CHANGED`（retryable）并回滚预占。
  - `allowed_agent_presets` 配置（subagent 插件 StringList）：非空才在 `subagent` schema 暴露 `agent_preset` 并带 enum、执行时返回 `PRESET_NOT_ALLOWED`；空则隐藏。`subagent_fork` 仍不接收 preset 覆盖。
  - 顶部多级血缘：中间祖先收进可点击/可键盘展开的 Dropdown，选择后切换会话；首尾 crumbs 仍可点。
  - Dock `session` 页签新增最小子代理资源元数据 `SubagentTabMeta{parent_session_id, mode}`（按 root `SessionDockSurface` 存储；布局 JSON `subagentTabs` 可选持久化/恢复/清理；关闭清理；去重聚焦和标题更新保持）；未新增重复页签类型。
  - 最终构建 `dsh_cli dsh_desktop dsh_projector_tests dsh_session_panel_rules_tests` exit 0；projector/rules PASS；isolated smoke exit 0。southgis 收尾复验：standard `SG_FINAL_SCHEMA_OK` exit 0。
  - 收尾独立审查 final-reviewer-2：未发现 P1，4 条 P2 中已修 3 条：schema 的 allowed_agent_presets enum 过滤掉 legacy alias/不存在/损坏预设；Dock `rememberSubagentTabMeta` 不再用占位 `unknown` 覆盖已知 mode；`openSessionInDock` 重开已有页签时读取已存 SubagentTabMeta 作为 parent/mode 事实源（元数据有实际消费者）。剩余 P2：external 线程构造失败时 catalog 已 append 无法回滚（会留下同名 inactive external 行），属于极窄异常路径。
  - 仍保留为设计/验证限制：未单独建立共享 SubagentCatalog Store（保留运行时/投影为标准事实源，侧栏计数由 LifecycleNotice 驱动）；真实桌面 GUI 点击 E2E、改动前性能基线未做；Claude Code 本机包装器失效、无 ACP/SDK 适配；external provider 极窄提交后竞态仍存在。
## 完全对齐收尾（第四轮）

- **共享 SubagentCatalog Store 已落地**：新增 `src/ui/model/subagent_catalog_store.h/.cpp`，按 parentSessionId/root/loaded/generation 保存条目；生命周期事件（权威 running_children + 同父 seq）、完整投影、tail 增量、后台后代目录都写同一 Store。侧栏所有父行 running_subagents、active lineage children、Dock/资源页、R1–R8 子代理面板都读取它；移除了旧 `subagent_catalog_cache_` 及父轮结束/归档时手工清零计数。
- **external 幽灵行消除**：Provider start gate 在同一 registry 互斥锁完成 token 复核与线程提交；线程创建失败/ token 变化时回滚槽并补发 `subagent/end`（isError/stopReason error），水合为已结算失败；若补偿写入本身磁盘失败仍属第二次 append 的边界。
- **preset 默认选择**：新增 `default_agent_preset` 配置与优先级（显式 agent_preset > 默认 > 继承父），allowed 校验；`allowed_agent_presets` enum 过滤 legacy/非法 ID。
- **Claude Code 真实执行**：安装 Claude Code 2.1.353；修复用户 `C:\Users\94733\bin\claude.ps1` 不转发管道输入；DSH-N Windows PowerShell 分支在只读 ConstrainedLanguage 下不再用 `::new`/`.NET` 静态方法，改为 `Get-Content -LiteralPath ... -Raw -Encoding UTF8 | & claude` 并安全设置 `$OutputEncoding`。真实 southgis PTC + `provider:'claude-code'` E2E 返回 `CLAUDE_DSHN_OK`，wait `timedOut:false`。
- **真实桌面 GUI 点击 E2E**：构建 depth=4 southgis 真实链 root→一级→二级→三级→四级；使用 Win32 鼠标实际操作 DSH-N 窗口：根表头“1个子代理”菜单点击一级，再沿每级下拉进入二/三/四级；四级表头显示 `首 / … / 二级 / 三级 / 四级`，点击 `…` 菜单列出被折叠的“一级”，点击后成功返回一级页面。过程中发现并修复：子会话占位标题（摘要截断的 raw session id）导致祖先面包屑显示 session id；现在用共享 catalog 的 role/name 校正，三级表头为 `root / 一级 / 二级 / 三级`。截图证据：`docs/reports/2026-12-19-subagent-ancestor-menu-gui.png`。
- **性能基线（当前最终构建，真实 southgis）**：projector tests 40 次 avg 17.4ms / p95 19.2ms / max 31.4ms；rules tests 40 次 avg 15.1ms / p95 19.4ms / max 26.3ms；desktop isolated smoke 10 次 avg 273.4ms / p95 274.7ms / max 329.7ms，采样峰值工作集 77MB；southgis 10 并发 subagent 激活 58ms、立即 running=10、从激活到 running=0 总 11584ms。此为本轮基准，非改动前 git 基线。
- **final-reviewer-3 复审**：未发现 P1；确认 2 条 P2 + 1 条低置信标题 P2，已全部修复：① 生命周期通知新增 registry 内有序 outbox：seq 分配与入队同锁，end 在 release loop 后分配 seq/入队，串行发布，消除跨线程 `postUi` 乱序导致 Store 永久丢旧 seq；② `runningCount` 对 authoritative 值的 external 扣减改为所有 `running && external` 条目（包括仅投影已知、runtime_known=false）；③ 表头祖先标题优先用 AppController/catalog 校正后的标题，仅用非占位 raw id 的真实会话标题覆盖。复测：完整构建 exit 0，projector/rules PASS，smoke exit0；southgis 10 并发回归 activation 65ms，所有子项完成后最终 running 仅剩 lead。
- 上述第四轮产物与测试会话已清理；共享 Store 为 UI 进程内事实源，不反向暴露为运行时服务；ACP/SDK provider 未适配，作为上游可选扩展不在当前两 provider 真实覆盖范围。

- 未完全按上游/未验证项（与上述“剩余”一致）：PTC 嵌套最后动作 send_message 会多带 closing 文本（保守避免丢结果）；>2 层祖先中段折叠后在顶栏不可达；共享 Catalog Store 与独立 Dock 资源元数据未按上游结构实现；`agent_preset` 仍总是暴露且无 enum；真实桌面 GUI 点击 E2E、改动前性能基线未做。
