# 会话面板剩余未对齐功能适配方案（增补）

> 基线：第二轮实施完成后的 DSH-N 工作区；原版基线：E:/MyWork/Github/dsh 的 ui-session-panel、ui-subagent、experimental-ui-forge 等。
> 关联：[修订版方案](./2026-12-18-chat-session-panel-behavior-alignment-plan.md)。本文只描述剩余差异的适配方案，不表示已经实现。

## 0. 剩余差异清单

| ID | 剩余差异 | 性质 | 优先级 |
| --- | --- | --- | --- |
| R1 | 子智能体只投影直接 spawn；孙代理由 all_sessions 的 modified_ms 猜，缺 catalog 的 mode/external/路径/完整 tokens/duration | 数据前置 | P0 |
| R2 | 侧边对话三分类 pending 共用 Attention 且无状态文案；时间仍用 SessionListRow.modified_ms | 数据补全 | P0 |
| R3 | Change requests 只有当前 PR 摘要，未使用 Forge 的 open_prs/checks 真数据，静态富区动作未对齐 | 静态区 | P1 |
| R4 | Environment 未做 home 缩写「~」与完整路径 tooltip 语义；路径优先级需逐项验证 | 静态区 | P1 |
| R5 | 所有行都附送「复制标题」右键项；may_stop 在 composer 中恒为 true，未体现权限能力 | 规则/权限 | P1 |
| R6 | 停止按钮主要靠悬停；键盘聚焦、Esc 取消 armed、浮层关闭回到 toggle 的焦点未对齐 | 可访问性 | P1 |
| R7 | before/after 拖拽缺纯函数测试与真实指针链路验证；未验证指针离开 grip 后 PointerMove 是否持续送达 | 交互验证 | P1 |
| R8 | 192 DPI（200%）下主窗口逻辑尺寸缩小、面板无法在 1440 窗口 dock，导致本轮没有新的可读截图 | 高 DPI 与验证前置 | P0 验证 |

## 1. R1 子智能体完整 catalog（P0）

### 目标

只从子智能体 catalog 生成递归前序列表；状态、时间、tokens、duration 不足时留空，不再从 SessionListRow 的 modified_ms/created_ms 推测。

### 数据与文件

- `src/ui/model/chat_models.h`：`SubagentSpawnRecord` 补 `parent_session_id`、`mode`（continuable/one-shot/external）、`external`、`address_path`（或由祖先链计算）；保留已有 `started_at_ms/ended_at_ms/last_turn_completed`。
- `src/ui/model/session_projector.cpp`：解析 `subagent/catalog`、`subagent/spawn`、`subagent/descriptor` 的 `mode`、`agentType`、`role/label`、`prompt`；创建记录时写 `parent_session_id = opts_.session_id`；`subagent/end` 和完成回写只更新 ended_at/last_turn_completed。
- `src/ui/state/app_controller_composer.cpp`：新增一个只读 `SubagentActivityInput`，从当前会话的 active_spawned_subagents 加各会话 `cached_tail_views_` 中的 spawned_subagents 组装；按 parent_session_id 建树、visited 防环、前序平铺。不要继续把 `all_sessions` 的子会话行作为子智能体状态来源。
- `src/ui/model/session_activity_hub.cpp`：删除 112–176 行的 all_sessions 猜测与 appendDescendants 回退；只消费 catalog 记录。`external` 的节点不给 Goto，不继续递归；没有子会话 id 的 catalog 项保留标题但不 clickable。
- 行显示：title 取 role/label/name；detail 取 prompt；路径用祖先链拼成悬停卡 details；tokens 合计来自记录；duration 只在非 Running 显示；Running 时间用 started_at，Done 时间用 ended_at，Inactive 不造时间。
- 如需更完整：projector 提供 `address` 的规范字符串（父→子名称路径），只用于显示/打开，不改变现有 target_id。

### 验收

- fixture：A→B→C 与 A→D，断言前序 A/B/C/D、parent、depth、path、缺失时间不显示；重复 id、环、孤儿、external、migration-required 不递归、不崩溃。
- `SubagentSpawnRecord` 的 Running 用 started_at，Done 用 ended_at，Inactive 无尾随时间；不出现 modified_ms 猜值。
- 删除 all_sessions 回退后，旧会话无 catalog 时不显示伪造的子智能体行；有 catalog 但无 session 的行不可点。

## 2. R2 侧边对话 pending 文案与 updatedAt（P0）

### 目标

pending_interaction 仍映射 Attention，但悬停卡要能区分审批/计划审核/自由提问；尾随时间使用会话真实更新时间，不使用文件 mtime 近似。

### 方案

- `SessionListRow.pending_interaction` 已经有 `approval/plan/question` 三值；在 `session_activity_hub.cpp` 的 sidechat 分支设置 `row.status_text`：
  - approval → 「待审批」(Approve)
  - plan → 「计划待审」(Review)
  - question → 「待回答」(Reply)
- `details` 可追加同一句说明；不再依赖 sidechat 专用状态判断。
- 给 `SessionListRow` 增加 `updated_at_ms`（真实会话更新时间），在会话列表/索引投影处由会话头或最后一条事件时间填充；sidechat 的 `row.time` 改为该字段。不能在数据缺失时把 modified_ms 换成另一个名字继续当 updatedAt。
- 若列表索引暂无字段，先在 projector 的会话摘要输出中补 updated_at，而不是在视图补。

### 验收

- 三条 sidechat fixture 分别得到 Attention + 三类状态文案；Running 时间按 updated_at；Attention 不显示数值尾随；Done 相对时间使用 updated_at。
- modified_ms 变化但 updated_at 不变时，sidechat 时间不应变化（用这个断言防止继续猜）。

## 3. R3 Change requests / Forge 静态区（P1）

### 现状与目标

当前 composer 只在 `ForgePrView::Readiness::Ready && number > 0` 时传入一个 PR 的 number/title/checks_rollup；hub 画成一条活动样式行。原版是只读真实 Forge 数据的静态富区，不能造 PR/分支行。

### 方案

1. `app_controller_composer.cpp`：把 `ForgePrView` 转为明确的输入向量，而不是三个散字段：
   - 当前跟踪的 PR（`number/title/state/draft/author/head_branch/url/checks_rollup`）；
   - `fv.open_prs` 的列表项（`ForgePrSummaryItem`：number/title/state/draft/author/head_branch/url/updated_at）；按 url + number 去重；两者相同则保留更完整的一条。
   - 只在 `readiness == Ready` 或已有真实 open_prs 时传；无数据不建区。
2. `session_activity_hub.cpp` 的 change-requests 分支改为静态 section：`activity=false`，不进入预算/会话岛；标题「变更请求」，标题计数用真实条目数；每行显示 #号 + 标题，状态用真实 state/draft；有 checks_rollup 才显示检查状态。
3. 行操作只接真实 URL：打开 Forge（优先现有 Forge 面板；无面板时 `openExternalPath(url)`），复制链接；不要接 Goto 子会话。把变更请求渲染拆到独立模块（如 `change_requests_section.cpp`），避免 session_panel_row.cpp 继续膨胀。
4. 如果 `ForgePrSummaryItem` 没有 checks_rollup，不要为列表项补造 CI 文案；只显示其真实字段。需要对齐检查状态时，再扩展 Forge provider 的 summary fields，不在 UI 层猜。

### 验收

- readiness NotGitRepo/Unauthenticated/NoChangeRequest 均无 change-requests 区。
- 0 个 open_prs + 1 个当前 PR → 1 行；3 个 open_prs 含当前 PR → 去重后 3 行；draft/merged/closed 状态文案与数据一致；无 checks 不显示检查文案。
- change-requests 不参与活动预算计数和会话岛。

## 4. R4 Environment 路径显示与 tooltip（P1）

- `environment_cwd` 的来源按原版顺序确认：workingDirectory 投影 → 创建 cwd → 所属 workspace path；无路径时整个 Environment section 不渲染。
- 新增 `home_utf8` 输入（来自 host/compat home），显示路径做 home 前缀缩写为 `~`；名称与父目录仍分两行/两段。
- 悬停卡/完整路径显示原版语义：`工作目录` 标签 + 未缩写的完整路径；复制路径仍复制原始绝对路径。
- 右键菜单只保留「在文件资源管理器中显示」「复制完整路径」；去掉 Environment 行的「复制标题」。
- 验收：home 内路径显示 `~/…`，Windows 根路径 `C:\` 父目录不出现重复斜杠；菜单动作作用于原始绝对路径，不是缩写文本。

## 5. R5 右键菜单纯度与 may_stop 权限（P1）

### 右键菜单

- 去掉 session_panel_row.cpp 中为所有行无条件追加的「复制标题」；只有来源 truly 有 contextMenu 数据时才创建菜单：subagent 的打开/侧开、environment 的目录动作、sidechat 的真实动作。
- 如果 `ctx_items` 为空，不挂 ContextMenuProps，不显示 ... 或空白菜单。
- 验收：任意有 clickable 无 contextMenu 的行右键无菜单；subagent/environment 菜单项保持现有可用动作。

### may_stop

- 当前 `app_controller_composer.cpp` 最后一项 `may_stop` 恒传 `true`；需要让 JobView/投影给出能力。最小设计是在 JobManager 创建/采用 job 时记录 `may_stop` 能力（例如 JobCapabilities），`SessionJobSummary.may_stop` 从能力映射，视图不再无条件推导 Running 即停止。
- 当前 DSH-N 没有跨用户 Job ACL；如果产品边界仍是「列表只返回调用会话自己的 job」，可把能力定义为 `job.session_id == 当前会话 && lifecycle`，并在注释中明确这是 session ownership 边界，不是新造的 ACL。不要在全量列表上默认 true。
- 验收：may_stop=false 的行没有 stop；Running+true → 点击进入 Stopping；Stopping→false；外部/跨会话报告无停止入口。

## 6. R6 键盘、焦点与浮层关闭（P1）

- 停止按钮在行 hover 或键盘聚焦时渲染、可 Tab 到达；Enter/Space 第一次 armed，第二次发 requestStopJob；Esc、pointer leave、4s 清 armed。按钮自己 stop 事件，不冒泡成行 Goto。
- 自定义行尾 action 也需进入同一焦点顺序；焦点环用 elcpp 已有 focus 样式，不画假状态。
- 主行 Enter/Space 已有；标题按钮 Enter/Space 折叠；拖拽 grip 不是点击，不可触发行折叠。
- 浮层 Esc/外点已存在关闭逻辑；补「关闭时 requestFocus 回打开它的 toggle」：在 session_panel_view 打开时记下 toggle NodeRef，关闭/外点后恢复；无效时回退 header 第一个可聚焦节点。
- elcpp 如果没有可访问名/aria expanded 接口，不要伪写 ARIA；记录为框架能力限制，以键盘走查和可见焦点环作为验收。
- 验收：纯键盘可完成标题折叠、行 Goto/Expand、stop 二次确认、Esc 退出拖拽/关浮层；关闭浮层后焦点回到 toggle。

## 7. R7 拖拽收口（P1）

- 把当前内联在 `session_panel_row.cpp` 的目标计算/插入逻辑抽成 `activity_rules` 纯函数：`moveSectionOrder(order, dragged, target, before)`；处理 Environment 必须首位且只接受 after、重复/目标自身/no-op。先写表驱动单测。
- 视图只负责把指针窗口 Y 映射为 target/placement 并调用纯函数；保留落点线。少于两个可移动分栏时无 grip；拖动不触发行折叠。
- 重点验证 elcpp 指针路由：事件是否在指针离开 grip 后仍送达。若没有持续 PointerMove，改用 elcpp 的 `el::beginDrag` + section 级 DragOver/Drop 事件（已有这套 EventType），不另造全局钩子。
- Esc 取消拖拽、拖出/失焦清理 target、pointerup 只在有有效 target 时提交；取消不调用 setSessionPanelSectionOrder。
- 验收：a 拖到 c 上半部→a 在 c 前；拖到 c 下半部→a 在 c 后；拖到 Environment→永远首位后；取消/原位置→顺序不变；应用后重绘落点线消失。

## 8. R8 高 DPI 下的面板验证前置（P0 验证）

当前实际观察：测试桌面 `GetDpiForWindow=192`、逻辑屏幕 1600x1000；dsh_desktop 的 1440x900 窗口在截图中呈现 2 倍缩放，sidebar 占 667 物理像素，panel 放不下，触发了本轮「没有可读截图」的问题。需要先判定并修复高 DPI 行为，再做截图回归。

1. 确认 dsh_desktop 是否声明 per-monitor DPI aware v2（检查 CMake manifest / 启动时 SetProcessDpiAwarenessContext）。若没有：在创建任何 HWND 前声明；这是行为问题不是截图工具问题。
2. 窗口初始大小从写死 1440x900 改为基于工作区 DIP 的安全值（如 90% 工作区，受最小尺寸限制）；在 100/150/200% 各测 window rect、工作区、sidebarWidth、chatContentWidth。
3. 加临时可重复验证：独立 profile、pinned=true、把 chatContentWidth 设为能在当前 DPI dock 的值、按 DPI 截图；临时启动参数/脚本不要提交，结束后清理。
4. 验收：200% 下 1600x1000 物理屏也能正常看 chat（panel overlay 或可 dock）；浅/深色各一张截图覆盖 Environment、subagents、running/stopped job、折叠；截图不能只放旧图凑数。

## 9. 实施顺序与闸门

| 批次 | 内容 | 依赖 | 退出标准 |
| --- | --- | --- | --- |
| A | R1 子智能体 catalog、R2 sidechat 文案+updatedAt、R5 may_stop 与菜单纯度 | 无，先改 projector/controller | 新增 fixture 全绿；不再出现 all_sessions 猜状态/时间，不再恒 true |
| B | R3 Forge 静态区、R4 Environment 路径 | 依赖 A 的输入结构稳定 | 逐项对比原版；静态区不进预算/岛 |
| C | R6 键盘焦点、R7 拖拽纯函数与事件路由 | 最好在 B 前做的事件探测可并行 | 键盘走查 + 拖拽表测 + 真实 pointer 回归 |
| D | R8 DPI 验证、全套回归、浅深截图 | A–C 完成 | 规则/projector 测试 PASS，桌面 smoke exit 0，截图有运行态与折叠态 |

## 10. 明确不做

- 不在 UI 层把 missing time/tokens 补成 0 或 modified_ms；不造 external 的 Goto。
- 不在没有 Forge 数据时画假 PR；不为了列表项补造 checks。
- 不使用旧全局展开状态；不新增 v1/v2 兼容层；不为本方案加过度防御代码。
- 测试代码是否长期保留由用户决定；无论保留与否，上述 fixture 都应作为回归场景执行。

## 11. 实施前审查修正（本节优先于前文）

1. **R1 不要依赖 cached_tail_views_ 获取全量 catalog**：该缓存容量为 4，只保存最近访问会话，不能保证覆盖所有后代。应使用 SessionManager 已有的 `collectSubagentDescendants` 枚举后代，并在 AppController 做按根会话 + 会话列表 fingerprint 的轻量缓存；缓存未命中时读取后代会话的 subagent/descriptor/catalog 事件，不能在每个 snapshot 渲染时读盘。`readKnownSessionEvents` 只可在刷新时调用。
2. **R1 的 duration/tokens 目前没有生产者**：`SubagentSpawnRecord.duration_ms/total_tokens` 在 DSH-N 中只声明、未赋值。duration 可由 `ended_at_ms - started_at_ms` 在已结束且两者有效时计算；tokens 必须来自真实 usage/记录，未得到就保持 0 并且在 facts 不显示「0 tok」，不能把 0 当真实值。
3. **R2 的 updatedAt 需先证明语义**：`SessionListRow.modified_ms` 主要来自会话文件 mtime（compat/session_store.cpp），不是原版 summary.updatedAt 的直接同义词。实施前先决定：若只需最后写入时间，保留 modified_ms 并改注释/断言；若要真正 updatedAt，新增 `updated_at_ms` 并由最后一条会话事件时间填充，取不到则不显示相对时间，不伪造。
4. **R3 的真实数据可行，但列表项不带 checks**：`ForgePrView.open_prs` 在 GitHub/GitLab 快照路径会被填充；`ForgePrSummaryItem` 只有 number/title/state/draft/author/head_branch/url/updated_at，没有 checks_rollup。列表页只显示真实 summary 字段，检查状态仅对当前 PR 显示；不要给每个列表项补造 checks。
5. **R5 的权限最小设计**：UI 的 jobs 来源已经是 `BackgroundJobManager::listJobs(active_session_id)`，跨会话 job 不会进入快照。composer 不应再恒传 true，而应显式计算 `may_stop = (job.session_id == active_session_id_) && lifecycle == Running`；把这个「session ownership 就是 DSH-N 当前权限边界」写进注释和测试。无需为了没有的 ACL 新增 JobCapabilities。
6. **R6 的焦点返回不能改全局 setSessionPanelOverlayOpen 语义**：该方法也被大量非 UI 路径调用。只在 UI 发起的关闭（Esc、外点、toggle 再次点击）后恢复焦点；渲染 `renderSessionIslandToggle` 的 `el::Emit` 时保存返回的 NodeRef（目前被丢弃），关闭时调用 `el::requestFocus`。toggle 不在时回退到第一个可聚焦节点，不写伪 ARIA。
7. **R6 的停止按钮需要真实的 row focus 状态**：renderHoverSurface 的 focusable 只提供焦点能力，当前 stop chip 只在 hover/armed/failed 三条路径渲染；需在行容器上跟踪 FocusIn/FocusOut（或等价 API），在键盘聚焦时也挂载 stop chip。若无法从 elcpp 取到稳定焦点态，就把它降级为「鼠标可用、键盘停止为已知限制」，不能宣称完成键盘走查。
8. **R7 先验证 PointerMove 路由再选实现**：现有 before/after 代码依赖 grip 收到离开后的 PointerMove；若实测收不到，改用已存在的 `el::beginDrag` 和 section 级 DragOver/Drop 事件（EventType 已有），不要新增全局指针钩子。纯函数 moveSectionOrder 的测试应先于视图改动。
9. **R8 先诊断、不要先改 DPI 声明**：目前证据不足以判断 2 倍画布是 dsh_desktop 的 DPI 声明问题、窗口初始尺寸问题，还是 PrintWindow 的缩放。先在启动日志记录 GetProcessDpiAwareness / GetDpiForWindow / 窗口 rect / work area；再决定加 manifest 或改窗口初始尺寸。临时 DPI 代码不能留在产品路径。
10. **拆分时机**：session_panel_row.cpp 已 987 行（不含空行/注释约 800+）；实现 R3/R4 前先拆出静态 section（change_requests_section.cpp、environment_section.cpp）并把拖拽纯函数移入 activity_rules，保持 <1000 行。
11. **测试范围**：为 R1 目录/防环/时间、R2 pending 文案与时间、R3 去重/无数据、R5 may_stop 与空菜单、R7 纯排序写表驱动测试；R6/R8 用一次性 UI 走查脚本，不把临时截图或 profile 留在仓库。

## 12. 独立审查后的最终修正（优先于第 11 节）

- R1：原版 catalog 条目只有 id/createdAt/mode/label/name；descriptor 的 label/mode 在子会话日志。不要按不存在的字段扩记录。状态来自子会话列表/运行态，时间来自子会话 timing；tokens/duration 来自子会话 usage/timing，缺就留空不显示。cached_tail_views_ 仅有 4 条且会 move/erase，不能当 catalog。当前会话的直接 catalog 可直接读父会话事件；跨会话完整递归需按会话投影，不能靠缓存碰运气。
- R2：`pending_interaction` 三值全局已维护（approval→plan→question），只差 hub 写 status_text。`updatedAt` 无现成字段，不能把 modified_ms 改名；若做，给 `ProjectedSessionView` 加 `last_event_ms` 并从子会话/会话投影传递，冷会话另补索引来源。本轮至少先完成 pending 文案。
- R3：`ForgePrView.open_prs` 的 GitHub 列表含 MERGED/CLOSED，显示前必须过滤 state==OPEN；`ForgePrSummaryItem` 无 checks_rollup；按 url（空则 host/repo/number）去重且当前快照覆盖列表项。
- R4：原版 tooltip 用缩写后的 shown（`工作目录\n~/...`），不是原始绝对路径；先缩写再切分名称/父目录；原始路径只留在 row.target_id 供菜单/复制。
- R5：权限边界已经是 SessionManager 层的 session ownership（listJobs 按 session_id 过滤，requestStopJob 校验 caller_session_id）。不要新增 JobCapabilities/ACL。只把 SessionJobSummary 的 may_stop 由 composer 按 `session_id == active_session_id` 显式赋值，并修正误导注释。
- R6：elcpp 已有 Semantics {role,label,expanded}；不要写伪 ARIA，应直接用。stop chip 只有在 row_hover || armed || failed 时创建，键盘聚焦永远无法触发 hover 是循环依赖；需要行 FocusIn/Out 状态或常驻但视觉隐藏。焦点返回应记 toggle 的稳定 ui::Key 并用 requestFocusById，而不是保存可能失效的 NodeRef。
- R7：PointerMove 只在命中节点内派发，离开 14px grip 即丢失；必须用 `el::beginDrag` + DragOver/Drop/DragEnd 新链路，不再期待 pointerup。Drop 时提交纯函数；DragLeave/DragEnd 清目标；Esc 用 `el::cancelDrag()`。
- R8：DPI 感知已由 elcpp manifest 声明，不是 bug。根因是 `main.cpp` 写死 1440x900 DIP，而 1600x1000@200% 只有 800x500 逻辑工作区。改为按 `GetMonitorInfo.rcWork / DPI 换算` 取 min(原尺寸, 90% 工作区)，200% 下走 overlay（预期）而不是强求 dock；dock 回归需要至少 1440 DIP 宽的显示。
