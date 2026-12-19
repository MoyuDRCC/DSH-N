# 聊天界面右上角会话面板对齐审查报告（静态代码对照）

## 1. 审查结论

**结论：未对齐。** DSH-N 只复刻了「顶栏开关 → 停靠/浮层 → 环境/活动分栏」的外观骨架；从会话岛计数、分栏身份与扩展协议、活动状态模型、排序折叠，到行图标、时长、悬停卡、停止与展开内容，都与原版存在成体系差异。多数差异不是像素微调，而是 DSH-N 另写了一套硬编码模型，停在原版较早的简化形态。

| 维度 | 对齐度 | 结论摘要 |
| --- | --- | --- |
| 顶栏开关、停靠/浮层骨架 | 部分对齐 | 默认停靠、348px 预留、300–360px 宽、280px 浮层、160ms 滑入淡出、点击外部/Esc 关闭等主路径基本一致 |
| 会话岛（开关上的进行中工作） | 未对齐 | 计数来源混入共享任务、顺序不跟用户排序、图标写死、缺 attention/取消态、完成项直接消失无宽度收起过程、Chat 外不发光 |
| 分栏注册、身份与扩展 | 未对齐 | 只有 `environment`、`subagents` 两个 id 与原版一致；没有活动注册服务，也没有分栏/标题动作/状态图标/详情/展开内容等高阶槽位 |
| 分栏标题与排序 | 未对齐 | 缺整栏点击折叠、缺拖拽手柄与落点线；改为悬停上下箭头；计数由「总数徽标」变成「进行中/总数」或自定义摘要纯文字 |
| 活动状态、排序、折叠与计时 | 未对齐 | 7 态变 6 态且语义错位；除 team/jobs 外未统一排序；自动折叠权重、候选范围、fold 文案不同；计时器未按秒刷新 |
| 行渲染、悬停、动作与展开 | 未对齐 | 行首固定画分栏图标+尾随状态圆点，原版是每行状态图标；子智能体行被做成两行提示词摘要且无耗时；后台任务自创「已结束」分组和「清除」，停止/展开仅做了一版简化交互 |

### 优先级总览

| 级别 | 问题 | 主要落点 |
| --- | --- | --- |
| P0 | 活动行未复用原版统一 ActivityItem 模型：状态枚举缺项、行首图标错误、子智能体两行摘要且无耗时/tokens | `src/ui/model/session_activity_hub.*`、`src/ui/views/chat/session_panel_row.cpp:473-563` |
| P0 | 活动 id 与插件扩展协议不兼容：官方 id 5 处对不上，只支持行尾按钮，缺分栏/内容/状态/详情等槽位 | `session_activity_hub.cpp:82-283`、`session_panel_row.cpp:278-281,565-624` |
| P0 | 后台任务链路失真：自创已结束分组/清除；展开只读静态预览不走流式 observation；停止无权限、无 stopping/失败态 | `session_panel_row.cpp:506-557,655-750`、`app_controller_composer.cpp:827-835` |
| P1 | 会话岛计数、顺序、成员、图标、显隐动效与 Chat 外光晕不对齐 | `session_activity_hub.cpp:119-282`、`session_panel_view.cpp:272-417` |
| P1 | 分栏标题缺折叠/拖拽、计数徽标错、环境/Forge 内容错、自动折叠预算规则错 | `session_panel_row.cpp:196-364,755-788`、`session_panel_budget.cpp` |
| P1 | 状态排序、时间格式与刷新、悬停卡、行尾动作与键盘可达性未对齐 | `session_panel_row.cpp:69-166,384-653` |
| P2 | 浮层高度/定位用常量估算、持久化介质与作用域不同、展开态跨会话、缺面板测试 | `session_panel_view.cpp:157-160,473-522`、`app_controller.cpp:2415-2471` |

## 2. 审查范围与基线

- 原版基线：`E:\MyWork\Github\dsh`，`master` 提交 `9e7a095561`，包版本 `0.3.0-rc.4`。主范围为 `packages/client/ui-session-panel`，并核对提供活动项的 `ui-subagent`、`ui-jobs`、`ui-agent-team`、`client-ui-sidechat`、`computer-use/cua`、`client-ui-forge`。
- DSH-N 基线：`E:\MyWork\Windows\DSH-N`，提交 `5a432c9`。已确认本报告涉及的 `session_panel_*`、`session_activity_hub.*`、`session_panel_budget.*`、`app_controller_composer.cpp`、`app_controller_projection.cpp` 相对 HEAD 无本地改动；工作区其余未提交改动不在本次范围。DSH-N 自报版本仍为 rc.3，因此其中一部分差距也包含 rc.4 新增/重构内容。
- 方法：仅静态代码与现有测试/文档比对，不启动应用、不操作 UI、不做截图或运行时测量。带「风险/需复核」的条目是静态推断，不等同实测故障。
- 文中 `up` 代表 `E:\MyWork\Github\dsh`，`n` 代表 `E:\MyWork\Windows\DSH-N`；`up/packages/client/ui-session-panel/src/client/…` 简写为 `ui-session-panel/…`。

## 3. 已对齐或基本对齐的部分

1. **入口与默认显示**：原版 toggle 位于 `conversation.session.header.utilities` 首位，DSH-N 在 `chat_header_view.cpp:638` 调用 `renderSessionIslandToggle`。两边默认都是停靠显示（原版 `pinned` 默认 true，`visibility.ts:39`；DSH-N `app_controller.h:1820`）。
2. **停靠几何主公式**：原版 40px 正文间距 + 8px 右边距 + 最小宽 300px = 348px 预留（`SessionPanel.module.css:12-18,62-93`）；DSH-N 的 `kPanelClear/kPanelEdge/kPanelMinW/kPanelReserve` 为 40/8/300/348（`session_panel_view.cpp:41-48`），`canDockSessionPanel` 用可用末端预算 ≥348 判定，`sessionPanelEndInset` 会把正文向左让位，停靠宽 `clamp(gutter-48, 300, 360)`。主方向一致。
3. **浮层回退与形态**：空间不足时原版显示 280px 浮层（`SessionPanel.module.css:122-125`）；DSH-N `renderSessionPanelOverlay` 宽约 280px、突出阴影、不再停靠时为 `want_open`，获得停靠空间后延时关闭（`session_panel_view.cpp:473-522`）。
4. **开关基础行为**：28px 点按、500ms 悬停提示、非 Chat 视图置灰仍可悬停、面板打开时保留 FlatList 图标、进行中显示边框光晕、单活动源且窗口 ≥768px 才在岛中显示标题，这些主规则在 `session_panel_view.cpp:272-417` 有对应实现，与原版 `SessionPanelToggle.tsx` / `SessionPanelToggle.module.css` 大体同构。
5. **动效与关闭**：160ms 进出场、8px 位移淡入淡出、停靠变化不播放动画、减少动态效果时取消，见 `session_panel_view.cpp:204-250,437-470`；浮层点击外部与 Esc 由 `el::OverlaySpec.onDismiss` 接管（`session_panel_view.cpp:505-513`），这点并非缺失。

## 4. P0：核心模型与可扩展性没有对齐

### 4.1 活动行没有复用原版统一 ActivityItem 模型

原版所有活动分栏共用 `ActivitySection`：行首是每项状态图标，行文本单行，右侧是状态相关的时间或操作；自定义章节只贡献数据与注册槽位。DSH-N 则由 `renderSessionPanelContent` 的单个大函数逐类硬编码，没有等价的统一行组件。

| 项目 | 原版 | DSH-N |
| --- | --- | --- |
| 状态集合 | `running / attention / waiting / done / failed / canceled / inactive` 七态（`activities.ts`、`ActivitySection.tsx:42-75`） | `Queued / Running / Stopping / Done / Failed / Inactive` 六态（`session_activity_hub.h:13-20`）；实际构造代码从未写入 `Stopping`。缺 `attention`、`canceled`，`waiting` 被混成 `Queued`。 |
| 活跃/结束分组 | `attention/running/waiting` 为 active；其余为 settled。组间/组内按状态档位与最新数值时间排序（`ActivitySection.tsx:78-114`） | 仅看出 `status` 与临时规则；`isActivityInProgress` 只认 Running/Stopping（`session_activity_hub.h:22-24`），但预算又把 Queued 当 active（`session_panel_row.cpp:263`），会话岛又手工把侧栏待处理计入 `active_count`（`hub.cpp:140-146`），三处口径不一致。 |
| 会话岛统计 | 只统计 `running` 与 `attention`（`island.ts:12-22`） | 主要累加 Running/Stopping；shared tasks 额外加入；Queued 不统一；无法表达 attention。 |
| 行首图标 | 每行绘制 `ActivityStatusIcon`（running 用 StateDot、attention 警示、done 成功圈、failed 错误圈等，14px），仅当活动提供自定义 `icon` 才覆盖为 16px 图标（`ActivitySection.tsx:334-351`、`ActivityStatusIcon.tsx`） | 始终绘制分栏图标：环境 FolderOpen、Forge Fork、子智能体 BotPreset、后台任务 LayersStack、CUA 使用应用图标；再在行尾追加 6px 圆点表示状态（`session_panel_row.cpp:473-482,559-562`） |
| 行结构 | 动态活动恒为单行：状态图标 + 文本 + 时间/停止/行尾控件/展开箭头 | 可选两行：分栏图标 + 标题 + 第二行 detail；时间/标签 + 状态点 + 行尾控件（`session_panel_row.cpp:473-563`）。子智能体把 `prompt_preview` 直接当第二行（`hub.cpp:112`），因此视觉上永远与原型截图的两行不符。 |
| 时间 | 运行中数值时间 → 每 1s 更新「X分Y秒」；done/failed/canceled → 30s 刷新的「N分钟前」；字符串 time 原样显示；无时间不显示（`ActivitySection.tsx:224-235,544-554`） | 子智能体/侧栏对话不写时间；jobs 以 `started_at_ms/finished_at_ms` 自己算 `1s/1m2s/1h2m`（`session_panel_row.cpp:69-78,387-389`），结束项也显示持续时长而非相对时间；未发现按秒重算行的定时器，时长只随偶发重绘更新。 |

**子智能体的直接反例**：DSH-N `SubagentSpawnRecord` 已经有 `duration_ms` 与 `total_tokens`（`chat_models.h:224-236`），但 `buildSessionPanelSnapshot` 完全不使用这两个字段，也不填 `started_at_ms/finished_at_ms/last_used_at_ms`（`session_activity_hub.cpp:106-118`）。于是用户截图里「14分13秒 / 43分钟前 / 45分钟前」这类尾部时间在 DSH-N 中不会出现，换成的是第二行提示词；悬停卡也没有 tokens/duration 用量信息。

此外，原版子智能体活动只产出 `running / done / inactive`：未运行且首轮未正常完成只是 inactive（`SubagentCatalog.tsx:481-542`），DSH-N 却把 `sp.failed` 映射成 Failed 红点（`hub.cpp:113-114`）；原版后台任务 `killed → canceled`、`stopping → running`（`JobActivityViews.tsx:14-30`），DSH-N 的 `SessionJobSummary` 丢弃了 `killed`，非零退出码统一 Failed（`hub.cpp:223-235`）。

子智能体的覆盖范围也不同：原版从当前会话持有的 `subagentCatalog` **递归聚合全部可达后代**，以前序遍历 + `visited` 去重防环，遇到 `external` 叶子或 `migration-required` 分支即停止；所有后代仍平铺为无缩进的一行，祖先路径只放进悬停详情。`external` 项固定 inactive 且没有 goto。DSH-N 只把当前 `active_spawned_subagents_` 直接映射成行（`session_activity_hub.cpp:100-118`），没有递归遍历子会话 catalog、去重/防环、external 过滤或祖先路径；只要 `child_session_id` 非空就一律 clickable，点击只是 `selectSession(child_session_id)`（`row.cpp:89-90,115`），原版则用完整的 `{parentSessionId, childSessionId, mode}` 地址调 `uiWorkspace.openSession`（`SubagentCatalog.tsx:528-541`）。

**修复方向**：先落一个原版七态的 `ActivityItem`（含文本、状态、时间、可选图标、权重、动作、details、contextMenu、onStop），由所有活动提供者投影；UI 统一一行渲染状态图标、时间、折叠/动作，不再按 section 分支画图标与圆点。

### 4.2 活动/分栏身份与扩展契约不兼容

原版通过 `sessionPanelActivities.register({id,title,order,showOnIsland,uncounted,observe})` 收集实时分栏，另有 `conversation.session.panel.section`（静态自定义分栏）及其 `section.actions`，以及 `activity.icon / item.status / item.details / item.content / item.actions`、`environment.row` 等槽位（`ui-session-panel/index.ts:91-125`、`slots.ts:16-108`、`sections.ts:29-57`）。

DSH-N 把分栏写死在 `buildSessionPanelSnapshot` 的七段 `if` 中（`session_activity_hub.cpp:45-285`）；插件侧只读到一个声明式按钮列表 `sessionPanelActivityActions(sec.id)`（`session_panel_row.cpp:278-281`），最后通过 `dispatchSlotAction(..., "conversation.session.panel.activity.item.actions", ...)` 调按钮回调（`610-620`）。**没有**实时活动注册服务、静态自定义分栏、标题尾部动作、自定义状态图标/状态覆盖、自定义悬停详情、自定义展开内容、环境自定义行等能力。

并且分栏 id 大面积不一致：

| 分栏 | 原版注册 id（order） | DSH-N id（order） | 结果 |
| --- | --- | --- | --- |
| 环境 | `environment`（0，slot） | `environment`（0） | 一致 |
| 变更请求 | `change-requests`（100，自定义 section） | `forge`（100） | id 不同；原版是富组件，DSH-N 是伪造成一行 PR 的普通活动行 |
| 子智能体 | `subagents`（200） | `subagents`（200） | 一致 |
| 侧栏对话 | `sidechat`（220） | `sidechats`（220） | id 不同 |
| 共享任务 | `shared-tasks`（250，`showOnIsland:false`） | `team`（250） | id 不同且错误加入会话岛 |
| 后台任务 | `background-jobs`（300） | `jobs`（300） | id 不同 |
| 自动电脑操作 | `computer-use-apps`（400） | `cua`（400） | id 不同 |

原版 id 出处：`ui-agent-team/mount.ts:77-82`、`client-ui-sidechat/mount.ts:166-170`、`ui-jobs/index.ts:52-56`、`cua/app-activity.ts:12`、`client-ui-forge/mount.ts:507-535`。DSH-N 见 `session_activity_hub.cpp:82-283`。这会使按官方 activityId 注册的 `activity.item.actions` 查不到（`sec.id` 对不上）、保存的 `sessionPanelOrder` 无法表达原版 id，也使第三方分栏无法接入。

**修复方向**：以原版 activity id 为准统一外部契约；把固定分支改为注册表/活动 hub（原生 C++ 也应有等价的服务注册与快照订阅），至少先支持活动注册、分栏尾部动作、行尾动作、展开内容与悬停详情五个扩展点，再迁移内置七个来源。

### 4.3 后台任务链路失真

原版 `jobActivities`（`ui-jobs/JobActivityViews.tsx:118-146`）与 `JobOutputPanel`（169-235）的行为：

- 状态：`running`、`stopping` 一律 `running`；`completed` 且退出码 0 → done；非 0 → failed；`killed` → canceled；状态文案 `details.statusText` 取 progress/detail/退出码等；数值时间用于计时；`weight` 仅结束项为 0。
- 停止：只对 `running` 且 `mayKill`（`job/kill` 权限）提供 `onStop`；按钮未激活时是 12px 停止图标，悬停/点按逐步展开，异步等待期间行尾显示「正在停止」，失败显示「无法停止」，成功后按新状态收敛。
- 展开：仅 live 或有保留输出的项才提供 expand；展开后挂载 `JobOutputPanel`，一边保持 `observe(sessionId,id)` 实时观察，一边用 `TerminalBlock` 渲染可滚动终端输出；收起即释放观察。
- 输出通道：原版由 Host 的 `job.list`（完整集合）与 `job.follow`（流式输出）驱动，输出按 128 KiB 尾窗保留，可显示 gap / error 提示；展开面板约 288px 高，悬停命令预览最多 200 字符且 CSS 限 4 行。
- 列表：所有项在同一个 `ActivitySection` 中按 active→settled 展示，没有额外的「已结束」分组或「清除」动作。

DSH-N 的实现（`session_panel_row.cpp`、`app_controller_composer.cpp:827-835`）：

- 删除/覆盖了取消语义：`SessionJobSummary` 只用 running/exit_code 推导 Running/Done/Failed，无 canceled/stopping。
- 在 jobs 分栏内始终拆分 `live_rows` 与 `settled_rows`，把结束项塞进默认收起的「已结束（N）」分组，另加「清除」并写入进程内 `cleared_settled_jobs_`（`session_panel_row.cpp:695-749`、`app_controller_projection.cpp:1508-1520`）。原版不存在此分组与清除，默认可见行数因此不同。
- 行内停止按钮只在 jobs、且 `row_running` 时给；不检查 `job/kill` 权限、不进入异步 `stopping` 过渡、不显示「无法停止」、无失败/超时 disarm；按钮文案第一态直接是带底色的「停止」，激活态是「再次点击停止」（`session_panel_row.cpp:507-548`），与原型「停止图标 → 红色文字胶囊」的阶段不同。
- `can_inline_expand` 对 jobs 恒为 true（`session_panel_row.cpp:377-379`），无输出的已结束作业也显示展开箭头与空盒；原版仅在 live 或 `job.output.total > 0` 时才可展开。
- 展开内容每次渲染调用 `peekOutput` 取当前增量预览（`session_panel_row.cpp:658-688`），面板是 140px 高的单 Text 盒；没有订阅 observation、没有持续流追加、没有 128 KiB 尾窗/gap/error 处理，也没有 TerminalBlock 的终端排版/状态与复制能力。静态上不是原版的实时终端抽屉。

**修复方向**：补齐 `JobView` 的完整状态和权限；保留 `killed/stopping`；`onStop` 改 Promise 状态机；展开内容绑定后台观察通道而不是 `peekOutput`；移除自创的已结束分组，将 settled 并入统一列表。

## 5. P1：分栏、排序、折叠与计数

### 5.1 标题区：计数徽标、整栏折叠、拖拽排序三项都不同

| 项目 | 原版 | DSH-N |
| --- | --- | --- |
| 计数 | 仅 activity 分栏，标题后固定渲染一个 16px 高的胶囊徽标，文本恒为 `items.length`（总数），`aria-label` 为「共 N 项」（`SessionPanel.tsx:328-335`、CSS `298-317`） | 标题右侧普通文本 11.5px 占位色，无底色；值为：自定义 `count_summary`（team）或 `active_count>0 ? active/rows : rows`（`session_panel_row.cpp:337-353`）。如 1 个运行中 + 2 个已结束时显示「1/3」，原版显示「3」。 |
| 整栏折叠 | 每个 section 标题是 button（`data-section-collapse`，aria-expanded），整行可点折叠为仅标题，箭头折叠后常显、平时悬停/键盘聚焦显示（`SessionPanel.tsx:316-349`、CSS `274-288`） | 没有标题点击折叠、无标题折叠态。环境/Forge 等非活动栏完全不能折叠；活动栏只能经自动折叠按钮折叠，属另一套交互。 |
| 重排 | 非 Environment 栏悬停显示 14px 抓手指柄（位于右侧 24px 列、覆盖更多列），是唯一可拖元素；拖动有半透明缩略图、目标栏 2px 落点线、可放在目标 before/after，仅 ≥2 个可移动栏可用（`SessionPanel.tsx:109-118,164-219`、CSS `333-430`） | 无拖拽；悬停时在标题和计数之间显示最多两个 18px 上下箭头按钮，只做相邻交换（`session_panel_row.cpp:289-335`）。交互入口、位置、反馈都与原版不同。 |
| 标题动作槽 | 支持 `conversation.session.panel.section.actions`，有 keyed 动作时占用末尾列（`SessionPanel.tsx:341-343`） | 无该槽位；标题行末尾被排序箭头/计数占用。 |

### 5.2 自动折叠预算与原版不是同一套算法

- 原版：只统计「activity 分栏」且跳过被标题折叠的栏；总项数 ≤10 不折。候选条件为 `items.length - min(active 条数,4) >= 2`；权重按每个 item 的 `weight`（默认 1；jobs 的已结束项显式 0）累加；按权重升序、同权取面板中更靠下的栏先折，折到总可见 ≤10（`ActivitySection.tsx:20-24,117-165`、`SessionPanel.tsx:254-263`）。
- DSH-N：`session_panel_budget.cpp:10-95` 计算，但输入在 `session_panel_row.cpp:250-273` 被改写：
  1. 把 environment、forge 也放进候选与总预算；environment 若有两行（项目 + 分支），可能被折到 0 行只留「展开其余 2 项」。
  2. jobs 又被 `eligible_fold = !is_jobs_sec && ...` 排除（`:360-362`），原版 jobs 是参与预算的；jobs 的已结束 weight=0 也没保留。
  3. 硬编码 `sec_weight`：environment=3，subagents/sidechats/cua=1.5，其他=1；active 再 ×2；且把 Queued 当 active（`:257-269`）。这改变了按权重选择折叠栏的结果。
  4. `computeSectionFoldSplit` 的 active 只算 Running/Stopping，不含 attention/waiting；候选的 hidden_count 口径也不同。
  5. fold 按钮文案为「展开其余 N 项」/「收起」（`:756-761`），原版是「展开」/「收起」，数量只在无障碍名称里（`locales.ts` `activity.fold.*`）。
- 另外，手动展开状态放在 `AppController::session_panel_expanded_sections_`（`app_controller.h:858-866,1823`），按 section id 全控制器共享；原版 `expandedSections/collapsedSections` 在面板组件内部状态（`SessionPanel.tsx:246-253`）。静态上，切换会话后 DSH-N 仍保留同 id 的手动展开，而原版随面板挂载状态变化。

### 5.3 环境 / 变更请求 / 共享任务 / 自动电脑操作的具体偏差

| 来源 | 原版 | DSH-N |
| --- | --- | --- |
| 环境项目行 | `ProjectRow`：名称 + 三级色父目录（`名称 · 父目录`，家目录缩为 `~`），整行 `contextMenu` 菜单、悬停提示完整路径（`ProjectRow.tsx:21-50`） | 标题仅目录末级名；父目录不显示在行内，改把 `active_environment_id_` 填到行尾（`hub.cpp:55-68`）；完整路径藏在 `extra_detail`，左键直接打开资源管理器并显示 ExternalLink 箭头（`row.cpp:85-87,565-635`）。用户截图的环境单行排版因此无法复现。 |
| 环境附加行 | Forge 以 `environment.row` 注册 checkout(20)、本地变更(30)、连接状态(40)，另有独立「变更请求」section（`client-ui-forge/mount.ts:507-535`） | 只多造一条「当前 Git 分支」普通行（`hub.cpp:72-78`），没有 checkout/本地变更/连接状态行；变更请求 section 被 `forge` 伪行替代。 |
| 共享任务 | `shared-tasks`：`enabled=false` 返回空；状态仅 pending→waiting、in_progress→running、completed→done，时间固定 null；失败不是任务状态，而是额外一条 attention 错误行；`showOnIsland:false`；行详情在悬停卡与展开的 TeamTaskContent（`TeamBoard.tsx:40-99`、`mount.ts:77-112`） | `team`：未检查 `enabled`；把失败任务直接映射 Failed、pending 标 Queued，并自创 `count_summary`（完成/进行中/待办）；还把 in_progress 加入 island（`hub.cpp:159-215`）。行常年显示第二行 owner，展开直接显示 `description` 原文（`row.cpp:377-379,655-688`），不是原版结构。 |
| 自动电脑操作 | `computer-use-apps`：状态保留 running/done/inactive；running 的 time 是字符串「操作中」，done 的 time 是最后使用时间戳→「N分钟前」，inactive 的 time 是「已结束」；行无点击动作，悬停状态文案取 active/idle/finished（`app-activity.ts:27-67`） | `cua`：running 尾部固定「操作中」，done 尾部固定「空闲」，inactive 固定「已结束」；`last_used_at_ms` 只参与折叠权重，不显示为相对时间；行被设为 clickable，点击打开 CUA PiP（`hub.cpp:250-283`、`row.cpp:95-96`）。状态文案也映射为「已完成/未运行」，丢掉 idle/finished 专用文案。 |
| 侧栏对话 | `sidechat`：pending 仅 approval/plan-review/question 才映射 attention，否则 running/done；time=summary.updatedAt；goto 在右侧栏打开 sidechat 资源；contextMenu 为 sidechat 专属（重命名/复制会话 ID 等）（`section.tsx:26-97`） | `sidechats`：任意 `pending_interaction` 都变 Queued 且手工计入 island；不写 `updatedAt` 时间；点击走通用 `openSessionInDock`；右键只有通用「打开/复制标题」（`hub.cpp:126-157`、`row.cpp:81-98,397-425`）。 |

## 6. P1：会话岛（顶栏开关）的数据与视觉差异

1. **错误纳入共享任务**：原版 `shared-tasks` 显式 `showOnIsland:false`；DSH-N `hub.cpp:210-213` 有进行中就往 `island_parts` 推一条。结果是共享任务运行时顶栏会多出「共享任务 N」，原版不会。
2. **顺序不随用户排序**：DSH-N `island_parts` 在 hub 构造时按固定的 subagents→sidechats→team→jobs→cua 推入，渲染 `renderSessionIslandToggle` 直接遍历；用户在面板里调整 `sessionPanelOrder` 只影响面板正文（`row.cpp:196-224`），不影响顶栏。原版 `islandSource` 按统一 sections 名册排序（`island.ts:45-61`）。
3. **计数口径与状态**：原版只数 running/attention；DSH-N 主要数 Running/Stopping，侧栏对话把 Queued 手工加进去，team 又加 in_progress。没有 attention 的统一通道；`uncounted` 字段虽存在但 hub 从不设置，所有岛部件都带数字。
4. **图标不是活动注册图标**：原版每个活动通过 `conversation.session.panel.activity.icon` 注册，后台任务是终端图标（`ui-jobs/index.ts:113-119`），子智能体是双代理图标，侧栏对话是队列图标；DSH-N `row.cpp:172-181` 写死 `iconForSessionPanelSection`，后台任务画 `LayersStack`，无法体现原型的终端 `>_` 图标，也接不了插件自定义图标。
5. **列表成员与动效**：原版 island 快照为所有 island-visible 活动都保留 0 计数 part，由 CSS 宽度过渡和进场 keyframes 处理出现/消失；DSH-N 只有当 `active_count>0` 才创建 part，`show_island` 直接开关整个摘要区，没有 part 宽度收起/展开的 400ms 过渡（计数弹跳动画有实现）。
6. **Chat 之外的发光**：原版非 Chat 视图虽禁点、不显示摘要，但 `hasRunning` 仍令边框光晕运行（`SessionPanelToggle.tsx:54-84`、README 第 76 行）；DSH-N `show_glow = in_chat && has_running`（`session_panel_view.cpp:281`），在轨迹等视图即使有活动进行中也不发光。
7. **可访问性名称缺失**：原版按钮有 `aria-expanded/aria-controls/aria-labelledby`，把运行中活动标题和数量写进无障碍名称；DSH-N 是纯自绘控件，只有 tooltip 与鼠标点击，没有等价可访问名/展开状态。

## 7. P1：行尾动作、悬停卡、展开与键盘可达性

### 7.1 行尾动作

- 原版行尾固定顺序：`body → stop（若有）→ actions 槽（或 goto 装饰箭头）→ expand 箭头（若有）`；actions 槽被活动注册占用后替代 goto（`ActivitySection.tsx:387-451`）。DSH-N 的 `has_subagent_open` 硬编码在 `row.cpp:567-596`，其他活动才遍历 `ext_actions`，然后 `show_goto_fallback`，最后 `can_inline_expand` 箭头；顺序大体相同，但子代理按钮不是槽位渲染，动作集写死。
- 原版 goto 是 14px 的右上斜箭头，仅在 item.action 为 goto 时出现，是穿透点击的装饰（`ActivitySection.tsx:388-394`）。DSH-N 对所有 `row.clickable && !can_inline_expand && 无自定义动作` 的行都画 13px ExternalLink（`row.cpp:568,626-635`），把环境、Forge、子智能体以外很多非 goto 行也加上跳转箭头。
- DSH-N 的外部动作点击后**强制** `setSessionPanelOverlayOpen(false)`（`row.cpp:610-620`），原版把 `dismissOverlay()` 交给活动控件按自身语义决定；行为不完全等价。
- DSH-N 自造统一右键菜单「打开 / 在侧边栏打开 / 复制完整路径 / 复制标题」（`row.cpp:397-425`），原版只有活动显式提供 `contextMenu` 的行才接入共享上下文菜单（如环境目录菜单、侧栏对话专属菜单），后台任务、团队等没有这套通用复制菜单。

### 7.2 悬停详情卡

- 原版 `PanelDetails` 结构：完整标题（14px/20）、状态行（状态图标 + 状态文案 + 可选时间）、描述行数组（每条 12/16、最多 6 行）、可选活动自定义 body（如后台任务命令预览）、可选用量 facts（tokens 数据库图标、duration 时钟图标），整体 gap 8（`PanelDetails.tsx`、`PanelDetails.module.css`、`ActivitySection.tsx:254-279`）。
- DSH-N `renderActivityHoverCardContent`（`session_panel_row.cpp:102-166`）：固定 248px 宽、12×10 内边距、450ms 延迟；标题 13px 最多 2 行；状态用 6px 点 + 固定枚举文案（CUA 的 idle/finished 被说成「已完成/未运行」）；detail 最多 3 行；非 jobs 的 `extra_detail` 最多 2 行；没有 tokens/duration facts，没有 jobs 专用命令预览，没有 status/details/content 槽。
- 原版 tasks 的 owner 只在详情卡/展开中显示，DSH-N 把它放在行第二行；原版子智能体详情有名称、祖先路径、tokens、duration，DSH-N 只有提示词摘要，信息层级明显退化。

### 7.3 展开与渲染

- DSH-N 只让 team 与 jobs `can_inline_expand`（`:377-379`），展开统一成自绘的 `bg_subtle + border + radius8 + 140px scroll + 单个 Text`（`:655-688`）。原版由活动注册 `activity.item.content` 返回任意富组件：jobs 是实时 TerminalBlock，shared tasks 是描述 + 负责人，其他插件可自定义。
- DSH-N 的展开状态 `expanded_rows` 是面板 render 内的 `UseState<unordered_set>`（`:188`），jobs 的 `settled_jobs_open` 也是局部状态；与原版统一 ActivitySection 的 `expandedId`（同一时间只展开一项）不同，DSH-N 可同时展开多项。原版 `expandedId` 单值见 `ActivitySection.tsx:524,631-633`。

### 7.4 键盘与焦点

- 原版 switch/panel/section/activity 行/停止/折叠都是原生 button 或拥有完整键盘事件，带 `aria-expanded`、`aria-label`、focus-visible 环；面板隐藏时把焦点还给 toggle，Esc 在焦点原位于面板内时返回 toggle（`ActivitySection.tsx`、`SessionPanel.tsx:35-87`）。
- DSH-N 只有顶栏 toggle 设了 `spec.focusable = in_chat`；面板标题、行、折叠按钮、停止按钮、动作按钮均用 PointerDown/Click 处理器，没有 Tab 聚焦、Enter/Space 激活、焦点环或焦点归还逻辑。对键盘用户而言右上角面板基本不可操作。

## 8. P2：几何、状态作用域与维护性风险

1. **面板最大高度**：DSH-N `resolveSessionPanelMaxHeight = max(180, win_h-40-76-170-24)`（`session_panel_view.cpp:157-160`），即窗口高减 310；原版用 `calc(viewport-height - composer-height - 24px)`（`SessionPanel.module.css:73`），会跟输入框实际高度、右侧栏/窗口布局自适应。DSH-N 在输入框变高（附件/多行）时存在遮挡或过度缩短的风险。
2. **浮层定位**：DSH-N 以聊天流节点 `sr.right()-ov_w-8, sr.y+12` 锚定，退化 `(center_w-ov_w-8,56)`（`view.cpp:498-503`）；原版是 aside 层内绝对定位 `top:12; right:8`。通常在常规布局接近，但聊天区滚动位置、嵌入视图或布局变化时锚点可能不同。
3. **持久化介质/作用域**：原版 `localStorage` 键 `dsh.sessionPanel.pinned`、`dsh.sessionPanel.sectionOrder`（按浏览器源隔离）；DSH-N 写入 `%DSH_HOME%/storages/ui_chat_state.json` 的 `sessionPanelPinned/sessionPanelOrder`（`app_controller.cpp:2415-2471`）。行为上都能跨重启保留，但作用域与兼容键不同；DSH-N 自己读取时对 pinned 仅接受布尔值，原版是「非 false 即 true」的宽容策略；新分栏插入顺序也不一致（DSH-N 未保存的永远追加末尾，原版按注册前驱锚定，`sections.ts:71-86`）。
4. **overlay 状态**：原版记录打开浮层的 `sessionId | null`；DSH-N 是全局 `bool session_panel_overlay_open_`，靠切会话时清 false（`app_controller_session.cpp:885`）和 page/tab 切换清零。常规路径等效，但任何新增入口若直接切 active_session 或复用多个 Chat 实例，就可能把别的会话浮层状态带错。
5. **额外空态**：DSH-N 在 `snap.sections.empty()` 时渲染「当前会话暂无活动项」（`session_panel_row.cpp:239-248`）；原版核心没有统一空态文案，空 activity 分栏直接不渲染、空静态分栏由 CSS 隐藏，二者可见结果不同。
6. **测试空白**：DSH-N `tests/` 中未检到 `SessionPanel / session_panel / computeSectionFoldSplit / selectAutoCollapsed` 相关测试；原版 `ui-session-panel/tests` 对可见性、拖拽、折叠预算、停止状态机、样式常量有完整断言。后续修这一块若不补回归测试，很容易再次漂移。

## 9. 建议修复顺序

1. **先统一数据契约**：按原版七态重做 `ActivityItem`（状态、time、weight、action、details、onStop、自定义图标、contextMenu），拆出与 UI 无关的 `SessionActivityHub`；统一 section id 为 `environment/change-requests/subagents/sidechat/shared-tasks/background-jobs/computer-use-apps`，先保证顶栏与七个内置来源语义一致。
2. **重做统一行组件**：一行布局、左侧状态图标、文本单行省略、右侧时长/操作；子智能体补 running/done 时间与悬停 tokens/duration；jobs 恢复 stopping/canceled 与相对时间；所有列表共享 active→settled 排序与每秒计时。
3. **恢复分栏交互**：标题点击折叠 + 悬停折叠箭头；用抓手指柄拖拽重排（或至少先统一动作位置与落点语义）；总数胶囊徽标；只对活动栏按 item.weight 做 10 项预算折叠；去掉 jobs 自创已结束分组/清除。
4. **补齐动作与内容**：jobs 的权限感知 onStop Promise 状态机、观察式 TerminalBlock 展开；子智能体旁开按钮与悬停用量；侧栏对话专属右键菜单；环境项目行的名称+父目录、目录菜单及 Forge 附加行。
5. **补齐扩展面与无障碍**：引回活动注册与 section/action/status/details/content 槽位（原生 C++ 可用等价注册表 + 渲染回调）；所有可点行和按钮提供键盘焦点/激活/焦点归还。

## 10. 静态审查未覆盖 / 需实机确认

- 上述判断不依赖运行；数值对齐如 `canDockSessionPanel` 的实际像素结果、右侧栏展开后浮层实际位置与遮挡、`UseTween` 对 stop/折叠加载的体感、hover 卡在真实鼠标下的延迟与关闭时机，仍需实机确认。
- DSH-N 的 `job` 时长是否会被其他后台重绘顺带刷新、`el::OverlaySpec` 外点/Esc 与 toggle 点击冲突是否存在边界问题，属于静态推断/风险，未做运行验证。
- 原版某些内部视觉 token（如 HoverCard 默认宽高、elevation token 在亮暗主题的具体色值）未逐像素展开；本报告以行为和结构差异为主，不把未测的像素数值当作结论。
