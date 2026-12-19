# 聊天界面右上角会话面板对齐改造方案

> 对应审查：[2026-12-18-chat-session-panel-alignment-review.md](2026-12-18-chat-session-panel-alignment-review.md)。目标基线为原版 DSH `0.3.0-rc.4`。这是改造设计，不修改产品代码。

## 1. 目标、边界与验收口径

**目标**：让 DSH-N 内置会话面板在可观察行为上对齐原版，包括：七态活动语义、统一一行活动行、会话岛、分栏计数/折叠/拖拽、环境与 Forge 静态行、实时任务停止与输出、悬停详情、键盘可达性；并保留原生引擎的性能与简洁。

**不做的事**：

- 不复制 React 组件树或 Cordis 的通用插件运行时；不让每个分栏/状态各写一个子类或大 `switch`。
- 不为了兼容本次改造前的 DSH-N 内部 id/状态写旧格式适配层；统一到原版 id 后，旧的 `jobs/team/sidechats/cua/forge` 贡献项自然失效，插件文档同步改成官方 id 即可。
- 不把任意远程插件的 React UI 1:1 搬进原生 GPU 界面；扩展面分两层：原生可信模块的强类型 UI 钩子 + 插件进程的声明式数据/动作。
- 不把每个上游隐私细节都作验收目标；先保证语义、交互和可见结构，再按原生主题 token 校准像素。

**验收以审查报告第 4–7 节的每一行差异为清单**，至少覆盖：七态、只统计 running/attention 的会话岛、shared-tasks 不上岛、共享任务失败合成 attention、jobs 五种生命周期、子智能体递归平铺、最终行为与审查报告中的「原版」列一致。

## 2. 总体架构：三层 + 一份视图态

```
现有投影（SessionProjector / subagent / team / sidechat / job_manager / CUA / workspace）
        │  只做语义投影，不画像素
        ▼
ActivitySource（按 activity id 注册，collect(ctx) → ActivityItem[]）      StaticSection / DirectoryRow（按 section id 注册）
        │
        ▼
聚合与纯规则：project sections → sort items → island → 10 项折叠预算 → 排序持久化
        │
        ▼
表现层：一个 Section 骨架 + 一个 ActivityRow；按需的可选原生 UI 钩子（状态图标/详情补充/展开内容/行尾动作）
        │
        ▼
会话级视图态（展开项、停止阶段、手动展开、悬停、浮层打开者）——只活在 Chat 视图生命周期里
```

**与现有 DSH-N 的契合点**：DSH-N 是即时组合模型，一帧内 `AppController` 生成快照，视图按当前帧绘制。本方案沿用这种“拉取快照”方式，不引入响应式图/订阅蜂窝：

- 数据源改动后继续由现有 `notifyUiChanged / markUiDirty` 触发重组；注册表只多一个单调 `generation` 用于发现插件增删。
- 只有真正有副作用的资源放入视图态并由面板显式管理生命周期：任务输出观察、每秒计时、异步停止确认。其余都是纯函数。
- 视图不按 `sec.id == ...` 找数据；提供方通过闭包或值对象给出 `on_goto / on_stop / weight / details`，特殊来源只注册一个具名 UI 钩子。

## 3. 领域模型：把原版的语义原样放进值对象

放在 `src/ui/model/activity/activity_types.h`（建议约 160–220 行），不依赖 elcpp 绘制类型。

```cpp
enum class ActivityStatus : uint8_t {
  Attention, Running, Waiting, Done, Failed, Canceled, Inactive
};

struct ActivityTime {                 // 三态，不要用 0 兼作“无”
  enum class Kind : uint8_t { None, Timestamp, Label } kind = Kind::None;
  int64_t at_ms = 0;                  // Timestamp
  std::wstring label;                 // Label：操作中 / 已结束
};

struct ActivityDetails {
  std::wstring title;                 // 空=用 item.text；jobs 为 Bash / PowerShell …
  std::wstring status_text;           // 覆盖状态名：progress / exit code / 正在停止 / 空闲 …
  std::vector<std::wstring> lines;    // 名称、来源路径、负责人、描述…
  std::optional<int64_t> tokens;      // 四项 token 合计
  std::optional<int64_t> duration_ms; // 已结束后保留的耗时
};

struct ActivityItem {
  std::string id;
  ActivityStatus status = ActivityStatus::Inactive;
  std::wstring text;
  std::optional<std::wstring> icon_png; // 仅它可覆盖默认状态图标
  ActivityTime time;
  std::optional<double> weight;         // 缺省 1；已结束的 jobs 为 0
  enum class Primary : uint8_t { None, Goto, Expand } primary = Primary::None;
  std::function<void()> on_goto;        // primary==Goto；已绑定完整会话/侧栏地址
  std::function<StopRequest()> start_stop; // 仅允许停止的活动提供；异步结果，不是 Fire-and-forget
  std::optional<ContextMenuSpec> menu;  // 有才接入共享右键菜单
  ActivityDetails details;
};
```

配套约定：

- **Stopping 不是状态**。原版任务 `stopping` 仍映射为 Running，使用 `details.status_text = 正在停止`；按钮的异步过渡是局部 `StopPhase`。不要在枚举里再造 `Stopping/Queued`。
- **时间规则集中一处**：active 状态（Attention/Running/Waiting）+ Timestamp → 已经耗时；settled（Done/Failed/Canceled）+ Timestamp → 相对时间；任何状态 + Label → 原样；None → 空。Inactive 数值时间同样显示相对时间（原版按数值时间通用处理）。
- **文案与颜色不在领域模型**：模型只存语义状态与覆盖文案；`status → 图标/颜色` 由视图主题一处决定。这样不会再出现 DSH-N 现在那种 DSH-N 状态名和原版状态名两套口径。
- **动作由提供方给行为，不让视图猜 id**：子智能体主行闭包调用完整地址打开；旁开按钮作为其 UI 钩子；CUA 不注册主行动作，点击就自然无效；环境行不注册 Goto，不画跳转箭头。
- `ActivitySection` 只含 `id/label/order/show_on_island/uncounted/items`；`PanelSnapshot` 只装已解析的 section 与 island，不携带数据源对象。

## 4. 来源注册与聚合：所有内置源走同一条入口

### 4.1 ActivitySource 注册表

`src/ui/model/activity/activity_registry.*` 只保留一个很小的注册表，不建继承树：

```cpp
struct ActivityContext { /* 会话 id、当前投影/控制器只读视图、now_ms */ };
using CollectActivityFn = std::function<std::vector<ActivityItem>(const ActivityContext&)>;
struct ActivitySource {
  std::string id; std::wstring title_zh, title_en;
  int order = 200; bool show_on_island = true; bool uncounted = false;
  CollectActivityFn collect;
};
class ActivityRegistry {
  void add(ActivitySource);                 // 同 id 覆盖或报错；退出/卸载可 remove
  uint64_t generation() const;
  std::vector<ActivitySource> ordered() const; // order 升序，稳定
};
```

- 内置 `subagents / sidechat / shared-tasks / background-jobs / computer-use-apps` 由各自小适配器注册；不把分支塞回一个 hub。注册表按 `id` 寻址、按 `order` 排序、按 `show_on_island` / `uncounted` 出岛。
- `register` 在启动时由 AppController 调一次；返回作用域句柄给原生模块卸载用。远程/声明式插件继续只贡献行尾按钮；本次不为它们新增活动源协议，也不暴露 UI 回调。
- **前置数据缺口要先补在投影层**（否则 UI 只能继续造假）：
  - 子智能体：模式/是否 external、父子祖先链、`lastTurnCompleted`、activeSince/lastTurnEndedAt、四类 token 合计、可生成的完整地址。现有 `duration_ms/total_tokens` 只在直接 spawn 记录上，不够递归平铺。
  - 后台任务：显式生命周期 `Running/Stopping/Completed/Killed/Failed`、progress/detail、exitCode、finishedAt、保留输出总量；停止结果 Promise 与 `mayKill` 权限。不要再用 `running+exit_code` 反推。
  - 侧栏对话：待交互**种类**（approval / plan-review / question）与 `updatedAt`；当前只有 `pending_interaction` 布尔量无法区分 attention。
  - 共享任务：`enabled`、task failure、ready/owner/description 已存在；`show_on_island=false` 必须由注册描述而非 hub 例外决定。

**和现有 AppController / 插件通道的接法**：`AppController::buildActiveSessionPanelSnapshot()` 以后只组装 `ActivityContext` 并调用 `ActivityRegistry::collectAll()`，不再直接写七个 if；内置 C++ 适配器也通过同一注册表注册。外部插件仍走现有 `UiContributionStore` 声明式快照（`applyContributionPayload` → `notifyUiChanged`）：现阶段它只能贡献 `conversation.session.panel.activity.item.actions` 一类按钮，不能新增 source/section/details/content；渲染行只消费统一模型，行尾动作经一个窄 sink 分流——内置 source 直接回调 C++，外部 source 调现有 `UiPluginHost::dispatchSlotAction`，不让内置数据绕 JSON 再解析回来，也不为插件造第二套注册中心。

**资料口径**：现有声明式协议只接受 `sessionPanelActivityActions` 的固定字段（`activityId/labelZh/labelEn/icon/tooltipZh/tooltipEn/actionId/order/disabled`），解析器对未知 key 直接忽略；面板 action 的 payload 固定为 `{activityId,itemId,targetId,sessionId}`，调用后当前实现会自动关闭浮层。因此这次不扩展通用 UI/回调协议；要支持更多官方面板能力，只加原生强类型钩子与对应内置实现，不夸大远程插件能力。

### 4.2 七个来源的统一映射表

| 来源（官方 id / order） | 状态、时间、动作 | 说明 |
| --- | --- | --- |
| `subagents` / 200 | 递归遍历 catalog，`visited` 去重，前序平铺；external 或 migration-required 停止且无 Goto；active→Running（time=activeSince），lastTurnCompleted→Done（time=endedAt），否则 Inactive。details 带名称/模式/来源路径/tokens/已停止耗时。行尾 sidebar 钩子打开 `subagentchat`。 | 不缩进；祖先路径只在悬停卡。 |
| `sidechat` / 220 | pending 仅三类→Attention；否则 running→Running，其余→Done；time=updatedAt；Goto 到 sidechat 资源；菜单用 sidechat 专属项。 | 不再把所有 pending 变 Queued。 |
| `shared-tasks` / 250 | enabled=false→空；pending/blocked→Waiting，in_progress→Running，completed→Done；time=None；primary=Expand，内容为描述+负责人；failure 额外合成一条 Attention；show_on_island=false。 | 计数徽标仍是总项数；不能自造摘要替代。 |
| `background-jobs` / 300 | 显式生命周期映射为 Running/ Done / Failed / Canceled；live time=startedAt，settled time=finishedAt；settled weight=0；primary=Expand 仅 live 或 output.total>0；onStop 仅实际 Running 且有权限。details.statusText=progress/detail/退出码文案；details.durationMs=已结束的耗时。 | 同列，不拆「已结束」分组，不提供清除。 |
| `computer-use-apps` / 400 | 保留 running/done/inactive；running time=Label(操作中)，done time=Timestamp(lastUsedAt)，inactive time=Label(已结束)；无 Goto/Expand/Stop；可选应用 icon 覆盖状态图标；details.statusText=active/idle/finished。 | 状态图标由默认七态渲染，不要使用分栏图标。 |
| 环境（静态 0） | Project 行按 workingDirectory→cwd→workspace 取，显示 `name · parent`、`~` 缩写、完整路径 tooltip、目录右键菜单；可扩展目录行：exec-host.execution(10)、forge.checkout(20)、local(30)、connection(40)。 | 不是 ActivityItem，不进排序计数/折叠预算，不显示 goto 箭头。 |
| `change-requests` / 100 | 原生静态富 section；可保留现有 Forge 视觉，但身份、标题、空态和 `section.actions` 按原版。 | 删除伪 PR 行与自造的「当前 Git 分支」环境行，除非上游 Forge 确有对应行。 |

### 4.3 分栏投影、顺序与身份

- 静态 section 与 activity source 合成一组 `SectionDescriptor`，按 `order` 升序稳定排序；**官方 id 是唯一身份**，不存在两套别名。现有 5 个错配 id（forge/sidechats/team/jobs/cua）在改造中一次改掉。
- `orderSections` 纯函数：Environment 永远第一；用户存储的合法 id 置前；新出现且未点名的 section 按注册顺序锚到前驱之后；无效/旧 id 忽略；用户拖动后保存“所有当前 live section id”（包括暂时空的活动源）。
- `session_panel_order_` 继续用单机 profile 持久化即可；不复制浏览器的 localStorage。旧值中的错误 id 自然失效，首次升级相当于重排为默认，文档说明即可，不写兼容映射。
- 展开态与折叠态不是偏好：从 `AppController` 全局 set 移出，归 Chat 视图内的 `PanelUiState`；按会话 id 隔离，隐藏/显示保持，切会话/卸载重置。悬浮层打开者也从 bool 改为 `std::optional<SessionId>`。

## 5. 纯规则：排序、会话岛、折叠、计时都不要散在渲染里

`src/ui/model/activity/activity_rules.*`（约 200–260 行）只接收值数组与 `now_ms`，可独立测试。

### 5.1 排序

- 活跃组：Attention(0) → Running(1) → Waiting(2)，同层 Timestamp 新→旧，数值时间在无时间/字符串时间之前，后者保持原序。
- 已结束组：Done/Failed/Canceled/Inactive 全部同权，按 Timestamp 新→旧，其余稳定。
- 先输出 active 再 settled；排序在 `ActivitySection` 层统一做一次，provider 不各自排序。

### 5.2 会话岛

- 按**最终分栏顺序**遍历 activity source，只保留 `show_on_island != false` 且 `count = 统计(status ∈ {Running, Attention}) > 0` 的 part；`uncounted` 则 count 为空但“有活动”仍成立。
- 只有唯一 running part 时标题才显示；窗口 `<768px` 隐藏标题列；面板打开时顶栏保留 FlatList 图标；只要有 running/attention 就启用光晕，即使不在 Chat 视图（开关不可点但光晕仍可亮）。
- 岛快照保留 0 计数 part 的稳定槽位，由视图层做宽度折叠/展开过渡与计数弹跳；关闭面板/完成工作时不突然重排整行。

### 5.3 10 项自动折叠（和原版同一条公式）

`selectAutoCollapsed(activitySections, titleCollapsedIds, limit=4, totalLimit=10)`：

1. 只统计**未被标题折叠**的 activity section 可见项总数；静态 section 永不参加。总数 ≤10 返回空。
2. 每源：active = status∈{Attention,Running,Waiting}；隐藏数 = items.length − min(active.length, 4)；隐藏数 <2 不候选（jobs 的 live 时长不特殊，已结束项 weight=0 自然降低折叠成本）。
3. 候选权重 = 被隐藏项的 `weight ?? 1` 之和（即第 5 个及之后的 active + 所有 settled）；权重升序、平手取面板中更靠下的。
4. 逐个折叠，直到可见总数 ≤10。手动展开的 section 跳过；用户点标题折叠 section 后它的隐藏项从预算中消失。

**删除**现有 `session_panel_budget.cpp` 的自造 section 权重 3/1.5/1、active×2、Queued 计入 active 以及 environment/forge 入预算。折叠按钮文案恢复 `展开` / `收起`，不把数字“其余 N 项”拼在正文；数值留给可访问名。

### 5.4 时钟和计时器只搭一份

- `PanelClockDecision(next_tick_ms)`：shown 列表存在 running/attention 且带 Timestamp → 1 秒；否则存在 done/failed/canceled 带 Timestamp → 30 秒；否则不启动。
- 计时器挂在 Chat 视图的面板宿主上，tick 只增加 `now_ms` 并局部失效面板，不逐行 `postDelayed`；隐藏面板/切视图/切会话立即停止。
- 绝对时间只由 provider 产出；`ActivityRow` 只调用公共格式器：运行中最多两段（秒/分秒/时分），已结束用相对时间（刚刚、N 分钟前、N 小时前…），Label 原样。不要自算英文 `1m2s` 或把已结束项显示成持续时长。

### 5.5 停止与展开的异步状态归视图态

```
StopPhase: Idle --click--> Armed --second click--> Stopping --ok--> Idle（等待模型刷新）
                ^             |                        └--fail--> Failed(4s) --> Idle
                └--pointerleave / 4s touch / ...------ Armed
```

- 只有 `start_stop` 存在且仍 active 才渲染停止入口；provider 已用 `job/kill` 权限门控，不让行组件查权限。
- 按钮 idle 只显示 12px 停止图标（悬停替换时间）；Armed 显示文字胶囊「停止」；点击后停在 Stopping（行内时间位置显示「正在停止」），失败显示「无法停止」4s 并撤防；成功后丢弃该项，Idle 还原因素而不先跳到已结束。所有活动共用，不把逻辑写在 `sec.id==jobs`里。
- 展开状态是 `optional<item_id>` 单值，任何时刻只展开一项。点击 Goto/浮层外点/Esc 关闭浮层；展开内容由具名 content 钩子画，非展开状态不调用、不创建资源。
- jobs 的 `JobOutputHandle`：展开时 start(session,id)，持有 128KiB 尾窗、状态 running/stopping/ended、gap/error；tick/回调只更新该展开项；收起或卸载自动 release。不要直接读 `peekOutput` 当流。
- 子智能体的旁开按钮作为 `subagents` 的行尾钩子；team 的展开体作为 `shared-tasks` 的 content 钩子；job 的详情命令预览/流式终端各自挂 `details_extra` / `content`。这些是少而具体的原生钩子表，不是通用布局 DSL。

## 6. 渲染与交互：一个骨架、一个行、四个可选钩子

### 6.1 拆分现有文件（都低于 500 行，硬线 <1000）

| 新/职责文件（建议路径） | 职责 | 目标行数 |
| --- | --- | --- |
| `ui/model/activity/activity_types.h` | 七态、时间、Details、Action、Item/Section | 180–220 |
| `ui/model/activity/activity_registry.*` | source / UI hook 注册、generation、解注册 | 120–160 |
| `ui/model/activity/activity_rules.*` | sections 投影/排序、item 排序、island、自动折叠、停止阶段纯转移 | 220–280 |
| `ui/model/activity/source_subagents.cpp` | 递归平铺、状态/时间/details、旁开钩子 | 120–180 |
| `.../source_jobs.cpp` / `source_team.cpp` / `source_sidechat.cpp` / `source_cua.cpp` | 各来源纯投影 | 各 50–120 |
| `.../environment_rows.cpp` | 目录行 + Forge 行、环境静态 section 注册 | 180–240 |
| `ui/views/chat/session_panel_view.cpp` | 停靠/浮层/几何/进出场/焦点与 Esc/组合 | 250–350 |
| `ui/views/chat/session_panel_toggle.cpp` | toggle、island、glow、计数动画 | 220–300 |
| `ui/views/chat/session_panel_sections.cpp` | 标题徽标、折叠箭头、标题点击折叠、拖拽/落点 | 220–300 |
| `ui/views/chat/session_panel_row.cpp` | 统一 ActivityRow、hover 卡模型、停止控件、行尾列 | 300–400 |
| `ui/views/chat/session_panel_extensions.cpp` 或按需 `job_output.cpp` | 内置详情补充/展开内容；jobs 流式输出适配 | 每块 <200 |

删除旧 `session_activity_hub.*`、`session_panel_budget.*` 与 `session_panel_row.cpp` 里的逐 section 大分支；不保留双实现。每文件只写必要的“为什么”中文注释。

### 6.2 统一 Section / ActivityRow

- **标题**：一行 `<label>`（12/18、500、secondary）+ 总数徽标胶囊（16px 高、11px/500、tabular、仅 activity 有）+ 可选 `section.actions` + 折叠箭头（14px，悬停/聚焦/已折叠可见）+ 拖拽柄（24px，悬停出现在最右，不在标题布局占位）。整行点击折叠仅改变本地 collapsed 状态；不再有上下排序箭头。拖拽只从手柄开始，dragging 降透明度，目标 before/after 2px 线，Environment 只能 after；少于两个可移动栏时手柄不出现且不可交互。
- **ActivityRow**：固定一行 28px 高，padding 4×6、gap8、radius8。列顺序：`status glyph(16×20) → text(13/20 ellipsis) → time(12/20 tertiary tabular) → stop → 自定义行尾动作或 goto 箭头 → expand chevron`。禁止把 `details.lines` 或命令放第二行；命令只在悬停卡（最多 200 字符/4 行），团队负责人只在悬停/展开里。
- **状态图标**：默认由 `ActivityStatusIcon` 等价组件统一画七态（Running=StateDot ongoing；Attention=警示实心圆；Waiting/Done/Failed/Canceled/Inactive=各自圆环/语义色）；只有 `item.icon_png` 提供时才替换该行图标。会话岛的 part 图标来自 `activity.icon` 钩子（子智能体双人、后台任务终端、侧对话队列等），不是 `iconForSection` 的固定分栏图标。
- **行尾**：`actions` 钩子占用列后不再显示 goto 回退箭头；goto 只对 primary=Goto 的行显示；Goto 自动关闭浮层。外部声明式动作按 canonical activityId 查询，保留现有 `dispatchSlotAction`，失效的旧 id 直接不再命中。
- **右键**：只有 `item.menu` 非空才挂共享 ContextMenu（项目目录、sidechat）；停止展开等不再附送通用“打开/复制标题”菜单。

### 6.3 浮层、几何、无障碍的收口

- 保留现有 348px/300–360px/280px/160ms 主公式；高度改为与输入框相同的真实布局量（`viewportHeight − composerHeight − 24`，带最小/最大值），不再用 `win_h−310`；浮层固定在 Chat aside 的 top12/right8，宽 `min(280, paneWidth−16)`，不用聊天流坐标 + 200px 下限兜底。
- `PanelUiState` 管 `overlay_owner(optional<SessionId>)`、标题 collapsed、手动 expanded、单展开 item、StopPhase、Hover 暂态；焦点在原位于面板内时隐藏/ Esc 归还顶栏 toggle。`AppController` 只留业务数据与偏好，不再存 expanded_sections。
- 所有标题/行/按钮使用 `renderHoverSurface` 的可聚焦激活版本（`makeActivatableHandler` + `focusable`），给出 Tab 顺序、Enter/Space、focus-visible 环；`aria-expanded` 对应 toggle、section 折叠、expand 项；按钮有可访问名（含标题/数量/状态）。若当前 elcpp 尚无可用 UIAccessible 映射，把引擎侧 role/name/expanded 桥接列为 P2 前置任务，不在业务层假装对齐。
- 主题、颜色、字体走 DSH-N 现有 `DshPalette`/theme token，只对齐层级与尺寸；暗色不做硬编码白/黑色补充。

## 7. 扩展面：强类型原生钩子 + 声明式插件，不做“小 React”

`ActivityRegistry` 按 canonical id 提供以下可选钩子，内置源也用同一套注册：

| 钩子 | 调用方 | 原生实现 | 远程插件落地 |
| --- | --- | --- | --- |
| `activity_source` | 聚合每帧 | 内置 C++ 适配器先注册到同一 registry | 现有声明式协议无此字段；若未来开放，仅收受控 JSON 快照，不属于本次 |
| `activity.icon` | 会话岛、标题可选 | 内置图标 ID/SVG | 现有协议不支持；行尾按钮自己的 icon 字段不是活动图标 |
| `activity.status` | 行首状态覆盖 | 回调 | 现有协议不支持，统一落默认七态图标 |
| `activity.actions` | 行尾列 | 强类型按钮回调 | 复用现有 contribution + dispatcher（canonical id） |
| `activity.details_extra` | 悬停卡底部 | jobs 命令预览等原生化内容 | 现有协议不支持，不能注入任意内容 |
| `activity.content` | 展开容器 | jobs 流式终端、team 描述/负责人 | 现有协议不支持展开内容 |
| `section.actions` / `environment.row` | 标题尾 / 环境区 | 原生注册 | 现有协议不支持；不声称本次开放给外部插件 |

**取舍**：内置面板的全部体验都和原版对齐；第三方任意 React 组件不在此次原生改造范围，不夸大兼容。现有 `UiContributionStore.sessionPanelActivityActions` 保留并改查 canonical id，payload 仍按既有四字段传递，既有受控动作图标映射与未知图标回退保持插件桥现状；若插件发旧 id，按一次明确的破坏性接口升级处理，不做别名表。

## 8. 分阶段落地与验收

| 阶段 | 内容 | 完成判据 |
| --- | --- | --- |
| **P1 统一骨架（P0 主体）** | 新增 activity types/registry/rules；五个活动 source + 环境/Forge 静态 section 改为注册；重写 Section 与 ActivityRow，接上新快照。删除旧 hub/budget 与逐 section 分支。 | 七态图标与单行布局出现；子智能体不再两行、不再缺时间；固定计数/排序/折叠/会话岛口径；旧 id 全部消失；只跑一个实现。 |
| **P2 任务与详情闭环（P0/P1 交互）** | Job 生命周期/权限/异步停止状态机；128KiB 输出观察与终端展开；子智能体递归投影/完整地址/tokens/duration；team 内容；CUA/sidechat 时间与状态文案；悬停卡 facts + 详情钩子。 | 停止 arm→stopping→failed 全流程；展开只在 live/有输出时；输出 close 即释放；子智能体所有后代平铺且悬停信息齐全；无「已结束」自造分组。 |
| **P3 分栏与静态区（P1）** | 标题总数徽标、整栏点击折叠、手柄拖拽/落点、新栏锚点；环境目录行 name+parent tooltip、Forge 行与 ChangeRequests 静态富区；移除自造空态、伪 PR/分支行。 | 原版 10 项预算与折叠文案；拖拽交互只从手柄；环境单行与原版一致；空 activity 不渲染、空静态由 CSS/布局隐藏。 |
| **P4 收口（P1/P2）** | 浮层/高度真实测量；键盘焦点/ARIA；移除 Chat 外不亮等边角；扩展 hook 接口文档；几何/主题校准与失效清理。 | 聚焦激活/焦点归还验证；窗口变窄/右栏变化/输入框多行不遮挡；旧导出/测试全绿；无 dead code 与临时标志。 |

每阶段是独立可回归的垂直切片；不长期保留旧新双轨和兼容开关。是否把纯规则测试代码保留进仓库由你决定；若不保留，也应临时用上表场景做自动化/脚本回归，至少覆盖：七态排序（含无时间与 Label）、island 排除 shared-tasks、10 项阈值与权重/平手、job 生命周期/停止失败、子智能体 external/循环 catalog、折叠/标题折叠预算。

## 9. 风险与明确取舍

1. **数据层是硬前置**：job stopping/killed、sidechat 待交互种类、子智能体祖先/时序/token 若投影未提供，任何前端写法都只能伪造。先把这些字段进入既有 projector，再让 source 变薄；不要在 view 调私有字段或解析日志。
2. **破坏性接口升级**：canonical activity id 与旧 DSH-N 自定义贡献不兼容。这是对齐原版必须的一次切换；升级说明明确列出五个旧 id → 官方 id。
3. **原生 ≠ Web DOM**：键盘/ARIA/拖拽/悬停延迟要按 elcpp 能力做；若引擎缺无障碍树映射，应把它单列为公共能力项，不与面板样式混做。
4. **性能**：每帧只做 O(总活动项) 的纯排序/筛选和少量 `std::function` 调用；内置 source 读取已有内存快照，不做 I/O。输出尾窗仅对展开项开启且限制 128KiB；秒级时钟只有一项；避免为了每次重排动态分配大闭包/大字符串，buffer 可按快照复用。
5. **视觉不等同于复制 CSS**：颜色/字体以原生主题 token 为准；验收重点是层级、状态表达、布局、节奏和交互结果，不追求把 React className 机械翻译成 elcpp。
