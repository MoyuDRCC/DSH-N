# 会话面板行为对齐改进适配方案（修订版）

> 基线：DSH-N 当前工作区；原版：E:/MyWork/Github/dsh 的 packages/client/ui-session-panel 与各 activity 插件。
> 依据：[原版审查](./2026-12-18-chat-session-panel-alignment-review.md)、[初版改造方案](./2026-12-18-chat-session-panel-refactor-plan.md)。

## 0. 修订后的取舍

这轮只做“行为对齐”的施工设计，不再以页面看起来相似作为完成。相对上一稿，明确四点：

1. **JobManager 是 job 生命周期的唯一状态源**。视图只保留 4 秒内的两段式确认态和失败提示，不再复制一套由 Promise 驱动的 stopping 状态机。
2. **优先复用现有输出设施**。现有 JobRecord 已有进程内 ring buffer、读写游标、只读 peekOutput；先补最小只读尾窗/增量快照，不先新增输出跟随封装。
3. **把规则和时间类型落到唯一位置**。纯规则放 ui/model/activity_rules.h/.cpp；hub 只负责把各来源投影成行；视图不猜状态、时间、权限。时间统一为 ActivityTime，不同时保留多套互相冲突的时间字段。
4. **先有 fixture 与断言，再改行为**。M0 产出可重复的表驱动输入；live fixture 由项目自己的事件流生成，不手改压缩会话日志。

## 1. 目标与验收口径

目标是让内置活动源在以下行为上与原版一致：

- 每个 activity section 的 active/ settled 分组和排序；
- 状态、尾随时间、悬停详情 facts 和文案覆盖；
- 10 项折叠预算、分栏标题折叠、手动展开、行内单展开；
- 主行动 Goto/Expand、停止确认与异步停止反馈、输出展开；
- 会话岛可见性、计数与顺序；
- 标题、拖拽、键盘、焦点与浮层关闭行为。

静态环境/Forge 保留自己的展示语义，不参与活动预算和会话岛。远程插件当前只暴露声明式行尾动作 sessionPanelActivityActions；本轮不虚构通用原生 UI 注入。

## 2. 行为契约（唯一规则）

### 2.1 数据形状

- ActivityTime：None，或 Timestamp(at_ms)，或 Label(text)。时间由数据源视为官方 item.time 的值，不用 started/finished/last_used 多字段让视图猜。
- SessionPanelRow 保留 id/title/icon/status/weight/primary/mayStop/expandContent/details；时间变成 ActivityTime；tokens/duration 用 optional 表示“没有”而不是 0。
- 状态映射表：Running/Attention 只进入会话岛；active group 为 Attention/Running/Waiting；settled group 为 Done/Failed/Canceled/Inactive。
- Stopping 不是活动状态：job Stopping 仍显示 Running 状态，通过 details.status_text 覆盖为“正在停止”；可停止条件来自数据源的 mayStop，而不是视图判断 running。

### 2.2 纯规则 API（新建 src/ui/model/activity_rules.h/.cpp）

- orderRows(rows): 返回新序。active 先于 settled；active 内 attention(0) → running(1) → waiting(2)；同层按 Timestamp 倒序，Timestamp 排在 None/Label 前；无 Timestamp 保持输入序；settled 同规则按时间倒序。
- rowTime(status, time, now, english): Running+Timestamp 才输出已运行时长；Done/Failed/Canceled+Timestamp 输出相对时间；Label 原样；其余返回空。
- clockInterval(visibleRows): 显示行含 Running+Timestamp → 1s；否则含 Done/Failed/Canceled+Timestamp → 30s；否则 0。计算基于折叠/标题折叠后的实际可见行。
- selectAutoCollapsedSections(...): 只在非标题折叠的 activity sections 之间计算。每分栏默认显示至多 4 个 active；隐藏数<2 无候选；权重为隐藏项 weight 之和（缺省 1，settled jobs 0）；小者优先、平手取下方；直至总可见数 ≤10。手动展开不改变候选。
- formatActivityTokens / formatActivityDuration: 统一 locale；tokens 紧凑 K/M，duration 按原版粒度。
- 旧 activityTimeText、逐 section 的排序特判全部删除，所有 activity section 调用同一组函数。

### 2.3 悬停与行尾 facts

- 标题用 details.title（若被明确设为空则无标题），否则 text；状态行用 statusText，否则七态默认标签，再加 rowTime（相同则只显示一次）。
- details.lines 原样显示；facts 中 tokens 可显示，duration 只对非 active 状态显示。
- 行尾仅当 primary 为 Goto/Expand 时让行体可点击、可聚焦；可停止但无主行动的 Running job 只让停止按钮可交互。
- 自定义 actions 占用行尾槽位；Goto 箭头只在空槽时作为装饰；仅带 contextMenu 数据的行才有右键菜单，不附送“复制标题”。

### 2.4 状态与视图归属

- AppController 生成 SessionPanelSnapshot；规则由纯函数算。
- 面板视图持有 session key 下的 collapsedBySection、expandedBySection（每分栏一个）、armedStop（当前分栏/行）、stopFailureUntil。切会话或面板卸载即清空/重建，不把上一会话的展开泄漏给下一会话。
- Job lifecycle、mayStop、statusText、output 版本属于 JobManager/投影。视图不维护第二个 stopping map，也不因 armed 以外的自己的假设覆盖 model 状态。
- 自动时钟只由 clockInterval 决定；一个面板只挂一个 timer，tick 只触发 requestCompose，卸载/无 timing 时取消。

## 3. 逐来源行为契约与适配动作

### 3.1 background-jobs（P0）

| 行为 | 原版语义 | 当前缺口 | 适配 |
| --- | --- | --- | --- |
| 状态 | running/stopping 均显示 Running；completed→Done，failed→Failed，killed→Canceled | JobView 只有 running/killed/exit_code；killJob 同步落定 | 把 JobView 的权威状态改成 JobLifecycle，其他字段由它派生 |
| 时间 | Running 用 startedAt 算 elapsed；settled 用 finishedAt 算相对时间 | 现在只靠 started_at/time 猜，三类时间字段混在一起 | 统一 ActivityTime 投影；停止后 finishedAt 是唯一相对时间来源 |
| 停止 | 必须 permission；二次确认；异步停止；显示 Stopping→完成/失败；失败提示 4 秒 | may_stop 仅等于 running；无权限；同步；无失败提示 | manager 增加 mayKill 与异步 requestStop；视图只做 armed/短暂失败提示 |
| 展开 | 仅 live 或 output.total>0；128KiB 尾窗、288px TerminalBlock；gap/error 提示；收起释放 | peekOutput 静态增量，140px 文本盒，总可展开 | 先补只读 peekTail(max_bytes)/版本；展开只读取，不消耗 readOutput 的游标 |
| 标题/详情 | job 的显示名、描述、状态 progress/exit；悬停 facts | row 用 command 当标题；缺 description/status_text | source_jobs 逐项给 text、details.statusText、lines、usage、weight |
| 排序 | 同全活动规则 | 仅 jobs 排序 | 删除专用排序，交给 orderRows |

实现落点与影响面：

- src/exec/runtime/job_manager.h/.cpp：把 JobView 改成单一 lifecycle 字段；访问器 isRunning / isSettled 由它派生，不再同时维护可独立修改的 running/killed。在 M1 对所有消费方一起改。
- 现消费方（已核对）：shell_job_tools.cpp、app_controller.cpp(.listJobs)、app_controller_composer.cpp、app_controller_update.cpp、jobs_panel_view.cpp、session_panel_row.cpp（workflow_run_view 读的是 panel 状态间接受影响）。每个都要过一遍状态语义并回归；shell kill 工具如需等待完成，用 requestStop 后的 waitForStop，不让 UI 用同步 kill 冒充。
- 权限：当前代码中没有 job/kill 的独立权限接口。M1 先定义 JobCapabilities.mayKill 的数据来源（由执行该 job 的会话授权/策略生成）；在来源未确认前不要把 may_kill 默认为 true，也不要在视图里假装校验。
- 输出：先审视 BackgroundJobManager 的 ring buffer 是否保留足够历史。只读读取用独立游标/快照，不调用会推进 out_cursor、触发 read_output_hook 的 readOutput；若窗口不足，显式返回 gap/reset，不能静默残缺。展开的 288px 终端文本与 128KiB 尾部按原版；不先引入新的输出跟随对象，只有证实 peek 不够时才增加最小方法。

**验收**：无权限没有 stop；首次只 armed、pointerleave/4s 撤销；第二次后 manager 立即处于 Stopping，行显示“正在停止”且 stop 消失；真正完成后变 Canceled/Failed；失败提示 4s。展开只对 live 或 output>0，收起后不留下读取状态；既有 Jobs 面板与 kill 工具的语义回归通过。

### 3.2 subagents（P0 数据前置）

| 行为 | 原版语义 | 当前缺口 | 适配 |
| --- | --- | --- | --- |
| 范围 | 官方 catalog 递归后代，前序平铺，visited 防环，external/migration 停止 | 直接 spawn + 用 all_sessions.modified_ms 猜后代 | 在 projector 生成完整 SubagentActivityRecord（parent_id、depth、address、external/mode、activeSince、lastTurnEndedAt、lastTurnCompleted、tokens、duration、running） |
| 状态/时间 | active Running，最近回合成功结束 Done，其余 Inactive；无 failed | 孙代理由 SessionListRow.modified_ms 猜 | 只读 catalog；Running 用 activeSince，Done 用 endedAt，Inactive 不造时间 |
| 行交互 | Goto 打开完整地址；可侧开；无 stop | 直接行只能开子会话；无完整地址 | primary Goto 关闭浮层；side open 是行尾自定义 action；depth/mode 只影响显示与可点性 |
| 详情 | 名称/来源路径/负责人/描述；tokens 四类合计、结束后 duration | 孙代理无 tokens/duration/path | details 投影；facts 按 2.3 规则显示 |

验收：A→B→C 与 A→D 的前序、循环/重复 id/孤儿、external 无 Goto；tokens/duration 不在 running 显示 duration；点击目标与地址一致。删除 all_sessions 猜测回退并以 fixture 锁定。

### 3.3 侧栏对话 / 共享任务 / CUA（P1）

- **sidechat**：投影层补 pendingKind（approval/plan/question）与真实 updatedAt，不再拿 SessionListRow.modified_ms 近似。pending→Attention，文案/详情区分 kind；running→Running；其它→Done。只有 Running 用 updatedAt 算尾随时长；Attention 数值时间不显示。主行动 Goto，关闭浮层；只给 sidechat 自己的右键菜单。
- **shared-tasks**：enabled、tasks、failure 保持现有；统一走 orderRows（无时间保持原序）；failure 合成 Attention 且 showOnIsland=false；owner/description 细节；点击只 Expand，没有停止；不造 count_summary。
- **CUA**：Running 时间 Label“操作中”且状态文案“操作中”；Done 用 lastUsedAt 相对时间；Inactive Label“已结束”；不注册 Goto/Expand/Stop；icon 只覆盖状态图标；完全走行级规则而不是 sections 特判。
- **会话岛**：本节所有来源都通过是否 Running/Attention 决定计数；section 可设 uncounted：仍占 running 但徽标/岛数字不显示（原版值 undefined）。shared-tasks 始终 false，Environment/Forge 永不进岛；岛顺序是 section 注册顺序（用户重排后同步）。

### 3.4 environment / change-requests 静态区（P1）

- environment：对齐原版 ProjectRow 的名称/cwd 选择优先级、home 缩写 ~、完整路径 tooltip、右键菜单；不注册 Goto，不画跳转箭头；只做静态分栏，不进预算。
- change-requests：只读真实 Forge 数据，无数据不造 PR/分支行；静态 section 内容/计数/操作按原版富区；不能像活动行一样被折叠预算影响。
- 拆到独立小模块（如 environment_section_rows.cpp / change_requests_rows.cpp），避免继续膨胀 session_panel_row.cpp；验收按原版 EnvironmentSection/ProjectRow 的可见行与菜单逐项对比。

## 4. 标题、拖拽、键盘（P2 交互收口）

- 标题：标题文字是折叠按钮；折叠箭头常显（ChevronRight 收 / ChevronDown 展）；标题按钮 aria-expanded，可访问名含 section title；collapsed 状态按 session 隔离（当前 DSH-N 已实现点击折叠但箭头不常显，拖拽仅限 hover 才出现是差异）。
- 拖拽：从 grip 开始，目标 section 以指针在卡片上半/下半决定 before/after，落点线；可拖到任意分栏（不是相邻互换），Environment 固定首位且只接受 after；少<2 可移时无手柄；取消/拖出/失焦回滚。moveSection(draggedId,targetId,placement) 是纯函数，先单元测试排列 -> 再接到视图。拖动不是点击，不可触发折叠。
- 键盘：主行 Enter/Space 触发 Goto/Expand；标题 Enter/Space 折叠；停止按钮仅自己可聚焦，两次确认；自定义 actions 可键盘到达；焦点环要可见；Esc/外点关闭浮层并把焦点还给 toggle（对齐原版 useOverlayDismissal/useFocusReturn）。
- 对标现状：当前 has_row_focusable 已具备但有可停止即 focusable 的错误放宽和全局展开状态；标题已可点击折叠但缺常显箭头与可访问名；拖拽是相邻 swap 而非 before/after drop。M4 按上述逐项改。

## 5. 实施顺序、依赖和退出标准

| 阶段 | 内容 | 退出标准 |
| --- | --- | --- |
| M0 规则地基（不接新数据源） | 新建 activity_rules；统一排序/rowTime/clock/tokens 格式；activity row 时间字段收口；分栏级展开；interactive 条件；悬停 facts；补 settled 30s tick；写 table-driven fixture across all statuses | 所有规则单测通过；现有 UI 行为无回退；手拍两个分栏可各展开一项；timer only drawn rows |
| M1 后台任务 | JobLifecycle 单一权威、mayKill、requestStop/async settle、失败提示、只读 tail snapshot/288px expand；更新所有消费方；权限来源确认 | 权限/armed/stopping/failed 全剧本；既有 jobs 面板、kill shell tool 回归；展开释放；live fixture 截图 |
| M2 子智能体 + sidechat | projector 完整 catalog；删除 all_sessions 猜测；pendingKind/updatedAt；orderRows 接上 | 树/循环/重复/external；完整地址；sidechat 三 kind 与真实时间；快照无猜值 |
| M3 静态区 | environment/ProjectRow/Forge 完整静态内容与菜单 | 逐项对比原版；非活动预算不变 |
| M4 拖拽/键盘与状态清理 | before/after 真实 drop、grip 显示、折叠箭头常显、焦点返回、按 session 隔离；旧全局状态/旧 id 清掉 | 拖拽/键盘全剧本；没有旧 ID 分支；文件 <1000 行/职责清楚 |
| M5 回归与实机 | 全套表测试 + 临时测试 profile 的 live CUA/sidechat/team/job，各状态截图 | 全部 pass；屏幕截图覆盖 running、stopped、错误、折叠、浮层、浅/深色；清理临时文件 |

依赖：M0 立即做，无外部数据依赖；M1 改 JobManager 是所有停止/输出行为前置，必须连全部消费方一起改；M2 改 projector；M3 可与 M1/M2 并行（不同文件）；M4 依赖 M0 的规则接口但不依赖 M1。M0、M1 没完成前不要把 M5 的截图当作行为验收。

## 6. 验收用例（最小集合）

1. **排序/时间**：同一 section 含 attention(ts10)、running(ts3)、running(ts1)、waiting(ts4)、done(ts5)、failed(无时间)、inactive(label)：顺序 attention→running(ts3)→running(ts1)→waiting→done→failed→inactive；仅 running 显示耗时，done/failed 显示相对时间，其余无尾随。
2. **折叠**：11 项跨两分栏；隐藏数<2 不候选；权重小/平手靠下先折；标题折叠分栏退出预算；手动展开不改候选；显示行 timer 选择正确。
3. **job**：权限 false 无 stop；true: idle→armed→(移出/4s 撤销)；二次按下→manager Stopping→行“正在停止”→Completed/Canceled/Failed；失败提示 4s；stopping 中重复按无效；expand 只对 live 或 output>0；out-of-window gap 提示；收起后不保留句柄/状态。
4. **subagent**：A→B→C 与 A→D 前序；重复/环/孤儿/停节点；点击地址；external 无 Goto；tokens/duration facts 与状态规则；不得从 modified_ms 猜测。
5. **sidechat/team/CUA**：pending 三 kind；team failure 合成 Attention 且不上岛；CUA 三状态的时间 label/点击禁用；island 顺序+uncounted 行为。
6. **交互**：标题 Enter/Space 折叠；行 Enter/Space Goto/Expand；stop 两次；Esc/外点关闭及焦点归还；拖拽只从 grip、before/after 落点、取消恢复；两个分栏可各自展开一项。

## 7. 改动落点与影响面

- src/exec/runtime/job_manager.h/.cpp：JobLifecycle、mayKill、requestStop/异步 settled、只读 peekTail/版本；共享所有 job 消费者一起适配。readOutput 的游标/钩子语义不动。
- src/ui/state/app_controller_projection.cpp、app_controller_composer.cpp：JobView/SubagentActivityRecord/SidechatActivity 进入 activity snapshot；不在 view 猜。
- src/ui/model/activity_rules.h/.cpp：纯规则与时间/格式；不依赖 AppController/elcpp 绘制。
- src/ui/model/session_activity_hub.h/.cpp：只做字段投影与来源适配；删除 all_sessions 猜测回退，删除 jobs 私有排序。
- src/ui/views/chat/session_panel_row.cpp / session_panel_view.cpp：统一行渲染、悬停卡、每分栏展开与 armed/failed 瞬时态；标题箭头、拖拽落点、计时、键盘焦点；按 session 隔离 UI 状态。
- src/ui/state/app_controller.h/.cpp：移除 isSessionPanelSectionExpanded/toggle... 全局状态和旧排序入口，或仅保留纯粹的顺序持久化，不把展开跨会话保存。
- CUA / team / sidechat 的 projector/provider 入口：补元数据，不把业务逻辑写进 view。
- tests/ui/session_panel_rules_tests.cpp：扩表驱动规则/状态机/fixture；是否长期保留测试代码由用户决定（不保留也须用同套场景做临时回归）。

## 8. 不做 / 风险

- 不复制 React 组件树或 Cordis 运行时；不把远程插件升级为任意原生 UI 注入。
- 不保留 jobs/team/sidechats/cua/forge → 官方 id 的别名；不留可独立修改的 running/killed 与 lifecycle 两套真值。
- 不在权限模型缺失时把 mayKill 默认为 true；不在视图伪造 Stopping；不通过手改压缩会话日志制造 live fixture。
- 主要风险：JobView 契约变更波及 Jobs 面板和 shell kill 工具；解决方式是先枚举消费方（第 3.1 节）和共同回归；不是同时保留旧字段来绕过。另：drag/focus 受 elcpp 当前事件与 UIAccessibility 能力限制，需先做最小可访问性验证，不在视图里写伪 ARIA。
