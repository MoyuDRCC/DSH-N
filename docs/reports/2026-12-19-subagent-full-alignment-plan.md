# 子智能体全链路对齐方案（2026-12-19）

基线：上游本地检出 `E:\MyWork\Github\dsh`（0.3.0-rc.4）与 DSH-N 当前工作区。右上角会话活动面板已单独完成 R1–R8；本方案覆盖其之外的运行时、工具协议、生命周期、聊天/导航 UI 与端到端验证。

## 1. 目标与完成定义

- 模型可见协议一致：`subagent` / `subagent_fork` 激活式返回；`send_message`、`wait_agent`、`list_agents`、`interrupt_agent` 的入参、行为、返回与错误码对齐上游。
- 会话事实一致：descriptor/mode/provider、catalog、start/end 生命周期事件、结算通知、命名、模型选择持久化、结算后回收与冷恢复均由统一运行时表示。
- UI 一致：可续写子代理不被误判只读；结算通知呈现为 TurnTrigger；血缘导航、侧栏父行选中与运行聚合、右侧子会话页按上游行为实现。
- 验证：离线规则/契约测试、强制 rebuild、真实 k40 deepseek（`http://192.168.22.102:7864/v1`，模型 `deepseek-v4.1-flash`）端到端、性能指标与独立静态审查。
- 未对齐项必须列出证据与阻塞原因；不能以测试通过代替实际对齐。

## 1.1 方案复审后的硬修正（施工以本节为准）

1. **先运行时状态机，后暴露工具新契约。** 先重构 `AsyncAgentRegistry` 的驻留/结算/回收：槽位仅表示本地激活的驻留权；一轮结束后捕获结果→通知父→释放 loop/容量槽→只留持久化记录；后台与内部同步委派共用 worker。完成这一步再切换模型可见工具，否则会出现只返回 `started` 但无结算通知的中间态。
2. **`subagent`/`subagent_fork` 始终激活式。** 删除模型可见的 `run_in_background`、`role`、`read_only`；`subagent_fork` 不暴露/不接受 `agent_preset/provider/model/reasoning_effort`；`subagent` 参数按上游校验（单独 `model` 需报错，模型字段受配置门控）。`workflow_tool` 等内部同步调用改为直接调用运行时“运行并等待结算”的内部 API，不再经模型工具或依赖 `kind:result`。prompt、presentCall、outputSchema、fixture 同步修改。
3. **结算通知与生命周期出口分离。** `subagent/start`、`subagent/end` 是 observe-only 宿主事件，不追加进 Session 日志；需接入 DSH-N 的事件总线/宿主通知出口并保证顺序（start 发布后运行；结算通知后、释放资源后发 end）。写入日志的只有 `subagent/descriptor`、父 `subagent/catalog`、创建时的 `model/selection`、显式 `agent-preset/selected` 与 delegation 策略事件。
4. **冷恢复使用子会话自身持久化事实。** 创建时写完整 `model/selection`、可选 `agent-preset/selected`、权限/审批策略（source=delegation）；冷恢复读子 header+日志的 descriptor/selection，不读父会话当前 options；沿 parentSession/catalog 校验祖先链后再附着；增加“重启后 send_message 仍使用创建时模型/权限/推理档位”的契约测试。
5. **`wait_agent` 必须补 AgentLoop 输入通知原语。** 在 inbox 入队处增加可订阅的条件/通知，不消费 inbox；等待“新 input id 进入 next-step”，覆盖 `subagent-settled`、`agent-message`、用户 steer；默认 30s、10s–1h、返回 `{timedOut}`；处理同一调用内已报告 id 去重与插件卸载/取消。现有只在 `steering` 时让出不足，需保证结算通知入队也能唤醒等待。
6. **`send_message` 统一投递原语。** 入参仅 `agent/message`，无论运行或空闲都走 steer/投递并立即返回 `{messageId}`；正文前缀 `Agent <sender> sent a message: `，来源 `source:{kind:'agent-message',form:'relay',senderSessionId}`；父→子/子→父统一，不再裸文本或自定义 `[Message from]`。`omitClosingText` 仅当最后动作是给直接父发消息时置位并在之后领取新 inbox 时复位。
7. **外部 provider 与 fork 继承边界收口。** Codex/Claude Code 以具名 provider 走统一 `subagent` 工具和 `subagent/catalog {mode:'external'}`；不产生本地子 Session、不列 `list_agents` 可续写、`interrupt_agent` 对其实施永久终止、结算仍走 `subagent-settled`。`one-shot` 只作历史/其他后端兼容，不凭空新写。fork 的 own-suffix（最后一个 `session/end-seed {inherited:true}` 之后）抽成共享 helper，runtime 水合、UI 投影、缓存、timing/status 消费全部使用，并在边界重置 `spawned_subagents_/subagent_idx_by_id_`。
8. **UI 建三份共享事实源，不在各视图各自猜。**
   - `SubagentAddress/Capability` 按 sessionId 索引：mode 以本会话 descriptor 为最终事实，catalog 仅线索，缺失/失败为 unknown，绝不由 agent_type/preset 推断；continuable 全可输入/Steer/Stop/附件/模型选择，one-shot/unknown 只读且文案不同，external 不可进入；异步带 generation。
   - `SubagentCatalog Store` 按 parentSessionId：idle/loading/ready/error/migration-required + error + generation + retry；按层加载、事件驱动、非渲染帧读盘；R1–R8 面板、顶栏血缘、侧栏聚合、右侧打开统一消费。
   - settled TurnTrigger 数据模型新增 stopReason、senderSessionId、relay 来源字段；stopReason 枚举 `completed/aborted/error/max-tokens/refusal/unknown`，缺失/未知不显示成功；保留旧 `subagent` 兼容，`subagent-notification` 明确映射。
9. **导航与页签边界。**
   - 标题切换器展示祖先链 + 当前/后代树；external 静态不可点、不可展开、无右开按钮；仅 inactive 且 lastTurnCompleted 显示完成点；当前节点勾选；节点级失败重试；hover 延时/离开关闭、点击固定、Esc 回触发器。根会话已有 `renderSessionTeamAndSubagentsChip` 子代理入口需与本 Store 共用数据/动作或调整，避免两个不同步入口。
   - 侧栏选中回退同时沿 `origin=subagent` 与 `side` 的 parentSessionId 上溯，缺父/环停在最后可用祖先；父行 running 计数只数该父目录的**直接子项**（不递归、不含 external），在非活跃会话也由共享 Store 实时维护，所有结束/复位路径不得清掉其他父行计数。
   - 右侧子会话优先复用现有 `kind=session` Dock 页签并补 `SubagentAddress` 元数据（parent/child/mode），不并行新增重复页签类型；统一所有打开入口（面板行、工具卡、血缘树、团队胶囊、侧栏），明确标题更新、已存在聚焦、`preferNewPane` 何时 split/无空位回退、浮动/独立窗口边界与布局恢复；页内保持 live 更新，处理草稿、队列、Stop、审批/提问与结算刷新。
10. **行为矩阵验收。** 必须覆盖 `continuable/one-shot/unknown/external × running/idle/cold reopen × main/Dock`，真实 settled 事件序列的 TurnTrigger 标题/正文，descriptor 前后到达、fork seed 继承、目录 loading/error/retry/generation、侧栏普通/side/缺父/环/非活跃父行计数、页签去重/重开/布局恢复、live 流式更新与 Stop；负例（descriptor 缺失、通知原因缺失、加载失败）不得伪造状态。实际应用 smoke/E2E 同时验证主区与右侧打开同一 child、续聊/中断后状态与重启恢复。
## 2. 已确认差距（审查证据摘要）

| 域 | 上游 | DSH-N 现状 | 级别 |
|---|---|---|---|
| 委派执行 | `subagent`/`subagent_fork` 启动即返回 activation，后台执行、结算通知 | 默认同步阻塞父轮次，可选 `run_in_background` | P1 |
| 可续写 UI | continuable 显示普通 Composer；one-shot/unknown 才只读并解释原因 | 按 agent_type 推断，continuable 可能被当只读 | P1 |
| 结算呈现 | `subagent-settled` 为可展开 TurnTrigger，按 stopReason 标题 | UI 只认 `subagent`，结算通知落为上下文注入 | P1 |
| 控制工具 | send 仅回执；wait 等 next-step inbox；list 状态枚举；interrupt 立即返回 | 同步回复/按 agent 等待/状态不同/阻塞等待退出 | P1 |
| fork 目录 | 忽略继承种子的父 catalog | 不重置 spawned_subagents，继承目录当自身 | P1 |
| 外部 provider | 统一注册，走 subagent/catalog/通知 | 独立 `subagent_codex`/`subagent_claude_code` 工具，无 ACP/SDK provider | P1/P2 |
| 生命周期 | `subagent/start`、`subagent/end`、dispose/冷恢复 | 只读旧 end，无生产；完成后保留 loop；冷恢复优先父当前 options | P1/P2 |
| 血缘 UI | 完整嵌套树、状态/耗时/tokens、右侧打开、键盘/hover、实时 | 仅直接父标题 + 同级平铺下拉，取一次 | P2 |
| 侧栏 | 子代理页选中最近普通祖先；父行实时聚合全部子代理 | 子代理页无选中行；仅当前 active 会话计算计数 | P1/P2 |
| 右侧栏 | `subagentchat` 资源页签、保留 parent/mode、新分栏 | 仅主区选择与 dock 打开；无资源页 | P2 |

## 3. 施工顺序与每阶段验收

### A. 运行时与工具协议（先改模型可见契约）
1. `src/plugin/builtins/agent_team_tools.cpp`：
   - `subagent` / `subagent_fork` 改为始终激活式：执行时只校验/预占/创建目录/启动 worker，立即返回 `{kind:'activation', name}`；移除 `run_in_background` 与结果分支；保留上游参数（description/prompt/name；subagent 的 agent_preset/provider/model/reasoning_effort），不再暴露 DSH-N 私有 `role/read_only`。
   - `send_message`：入参仅 `agent/message`；仅向 inbox 投递并立即返回 `{messageId}`，不等待回复、不执行同步轮次。运行中作为 Steer，空闲时投递后由 next-step 唤醒；发送已结束 child 时按上游冷恢复。
   - `wait_agent`：改为等待调用者自己的下一步输入（完成通知/agent 消息/用户 steer），默认 30s，范围 10s–1h，返回 `{timedOut}`。
   - `list_agents`：输出 `{name,status,description}`；状态仅 `running/inactive/corrupt/unsupported/unavailable`；只列 continuable 后代，始终含 lead；按目录树路径。
   - `interrupt_agent`：仅本地存活目标，投递取消后立即 `{accepted:true}`；不 join、不等待。
   验收：工具 schema/返回 fixture 对照上游；并行调用不阻塞父轮次；后台完成能唤醒父。
2. `src/agent/multi/async_agents.*`：inbox/steer、等输入、命名预占、回收/冷恢复；`subagent` descriptor 的 provider/mode 由实际路径决定（spawn/fork/external）。
3. 生命周期：为子代理启动/结束写 `subagent/start`/`subagent/end`；结算统一发 `subagent-settled`，包含 stopReason、summary、closing text 与 structured/diagnostic；完成后释放 loop/容量，后续 message 冷恢复并固定创建时模型/权限/推理档位。
4. 外部 provider：把 codex/claude-code 执行接入统一目录/结算通知/管理；缺失的 ACP/SDK provider 若运行时不可用，先建 provider 抽象与能力声明并记录实际支持集合。
5. fork 与投影：`session_projector.cpp` 在 inherited seed 结束处清空父 catalog 状态，并按 `seq < inheritedEventCount` 忽略继承事件；对应 `subagent_catalog_cache` 也不纳入。

### B. 核心聊天与只读 UI
1. 投影保留子会话 `mode`：`SubagentSpawnRecord`/lineage/read-only 判定以 descriptor 的 `continuable|one-shot|unknown` 为标准，不以 agent_type/preset 猜测。
2. `composer_prompts_view`：continuable 走普通 Composer；one-shot 与 unknown 各自显示上游只读原因；read-only 校验覆盖附件、模型选择、停止/取消与输入提交。
3. `session_projector_messages`：识别 `source.kind=='subagent-settled'` 与 `subagent`；按 stopReason 映射标题/图标/摘要，展开显示完整正文；保留 senderSessionId 与 agent-message 中继来源标识。
4. 工具卡/过程分组：保持现有 Subagent 变体与 Subagents 活动分类，回归确认改动不破坏。

### C. 导航与侧栏
1. 顶栏血缘：标题切换器构建完整后代目录树（嵌套层级、状态点、角色/模式、token/耗时、当前选中、右侧打开按钮、加载/失败重试）；支持 hover/点击/方向键/Enter/Space/Esc/外点；随目录/状态实时刷新。
2. 左侧栏：活动会话为子代理时，沿 `parent_session_id` 找到最近非子代理祖先并高亮；父行 `running_subagents` 对所有父会话由完整后代目录实时计算，不仅当前 active；后台结束不得误清零其他父计数。
3. 右侧栏子会话资源：增加可停靠的 `subagentchat` 页签（保留 child/parent/mode），从面板/血缘/工具卡打开时优先新分栏；页签内为普通 Chat，可续写子代理仍可输入/停止。
4. 普通侧栏继续隐藏子会话；保留待审批/计划/提问/运行/失败/未读优先级；子会话不向父行传播待审批。

### D. 验证与性能
1. 离线：更新 `dsh_session_panel_rules_tests` 与 `dsh_projector_tests`，新增协议契约、激活式返回、结算投影、mode/只读、fork seed、父行选择/聚合、缓存刷新测试。
2. 真实 k40：用隔离测试 profile + `provider=k40` / `model=deepseek-v4.1-flash`（baseURL `http://192.168.22.102:7864/v1`，凭据仅经环境/托管 secret 注入，不写入日志）运行：
   - 父会话并行发起两个 subagent（独立/分叉），父立即继续；
   - 后台完成结算通知唤醒父；check `send_message`、`wait_agent`、`list_agents`、`interrupt_agent` 行为；
   - 进入 continuable 子会话续聊、模型/权限保持、只读 one-shot/unknown 拒绝；
   - UI 层静态/投影验证：TurnTrigger 标题、顶栏血缘、侧栏选中/聚合；
   - 记录激活延迟、完成通知延迟、UI 渲染/目录扫描耗时与内存占用。
3. 性能基线：100 次激活/通知投影、10 路并发上限、缓存刷新不超过 1 worker、慢盘不阻塞 UI；与改动前同场景对比，记录 p50/p95。
4. 独立静态审查：在每次大阶段后交子智能体只读审查，最终复查所有未对齐项。

## 4. 风险、依赖与边界

- 上游现有 ui-subagent 为 React/TypeScript，DSH-N 为 C++/elcpp；对齐的是行为、信息和交互语义，不要求复制 CSS 像素。
- `K40_API_KEY` 当前不在本会话进程环境或 `.credentials.yaml` 中；真实 E2E 前必须通过不落日志的方式注入（环境变量或托管 secret）。若无法取得，将明确列为验证阻塞，不能伪造真实测试。
- 外部 ACP/SDK provider 依赖外部可执行/协议服务，若本地没有可用后端则实现统一适配层与能力探测，并用可用的 codex/claude-code 实测，明确哪些 provider 仅为接口对齐。
- 不修改非本任务的用户未提交文件；每次构建/测试生成的临时 profile/log 在收尾清理。
