# 聊天区工作执行步骤 UI 对齐审查报告（PTC 专项）

## 1. 审查范围与对照基线

- 原版 DSH：`E:\MyWork\Github\dsh`，版本 `0.3.0-rc.4`，提交 `9e7a095561`
- DSH-N：`E:\MyWork\Windows\DSH-N`，提交 `948c9f3`（工作区另有未提交的 `chat_item_view.cpp` 用户技能令牌改动，与本报告无关）
- 审查范围：聊天区「工作执行步骤」过程分组、工具行、PTC 程序调用头、PTC 子调用行、各类工具展开卡片（文件改写 / Diff / 读取 / 搜索 / 终端 / 图片 / Web）
- 实测样本：`C:\Users\94733\.dsh\sessions\--E-MyWork-Windows-DSH-N--\session-b4b470ae-172b-4d60-a257-172898b348ca\session.v4.jsonl.zstd`，包含 382 对 `tool/ptc-dispatch-start` / `tool/ptc-dispatch` 事件（`pwsh` 118、`read` 97、`grep` 95、`write` 20、`apply_patch` 19、`read_image` 9、`edit` 6 等）

截图所展示的原版行结构为：

```
编辑文件 · 写入报告第二部分：接口、数据模型与部署配置   ← PTC 程序头（共享活动标题 + 描述）
└─ 源代码                                            ← 程序源码行
   └─ 编辑 · docs\2026-12-18_逆向分析-JiuQuanInforQuery-report.md 13KB  ← 子调用行
```

## 2. 结论总览

| 优先级 | 问题 | 主要位置 |
| --- | --- | --- |
| P0 | PTC 子调用行没有复用统一工具行模型：编辑/写入缺少 `KB` 大小后缀；`apply_patch` 子调用完全没有路径和文件目标 | `src/ui/views/chat/ptc_subcall_view.cpp`、`src/ui/model/ptc_projection.cpp` |
| P0 | PTC 子调用结果文本在后端写 `tool/ptc-dispatch` 时被 `truncateUtf8Safe` 压平成单行并截断到 4096 字节，导致子调用展开的读取/搜索/终端输出全部变形 | `src/agent/tool_batch.cpp`、`src/base/utf.cpp` |
| P1 | 文件改写 `KB` 后缀的取值规则与字体排版均与原版不一致（顶层编辑/写入同样受影响） | `src/ui/model/tool_card_projector.cpp`、`src/ui/views/chat/tool_card_view.cpp` |
| P1 | PTC 子调用行的摘要优先级、错误态、运行态、展开态、悬停 Inspect、列表间距、128 条硬上限等行为未对齐 | `ptc_subcall_view.cpp`、`ptc_projection.cpp` |
| P1 | 顶层工具行标题文案、读取行行号范围、多文件补丁行内链接、Diff/读取/搜索卡片折叠与布局未对齐 | `tool_card_projector.cpp`、`tool_card_view.cpp`、`tool_card_blocks.cpp` |
| P2 | 过程分组文案/分类枚举、程序头计数排版、终端头部细节等差异 | `tool_card_projector.cpp`、`tool_card_view.cpp`、`tool_card_blocks.cpp` |

## 3. 详细分析

### 3.1 P0：PTC 编辑/写入子调用行缺少大小后缀，`apply_patch` 子调用缺少路径

#### 原版实现链路

1. PTC 子调用与原版根调用共用同一套 `ToolCallTree -> ToolCall -> tool.call.toolview` 分发（`E:\MyWork\Github\dsh\packages\client\ui-tool\src\client\tool\ToolCallTree.tsx:143-210`）。
2. `edit` / `write` / `apply_patch` 命中 `FileMutationRow`（`packages\client\ui-tool\src\client\tool\toolviews\file-mutation-row.tsx:19-29, 35-70`）：
   - 摘要为路径（`model.summary`）；
   - 大小后缀 `summarySuffix` 由 `contentKilobytes(block)` 计算：对 `content`、`old_string`、`new_string` 求和后取 `Math.ceil(总字符数 / 1024)`，只要任一内容字段出现就返回数值（最小 `1KB`，内容为空时 `0KB`）；
   - `apply_patch` 的摘要来自 `toolRowModel` 解析补丁得到的 `fileTargets`，原版在行内渲染全部目标路径链接与移动箭头（`ToolRow.tsx:262-282`）。
3. 子调用下 `block.parentCallId !== undefined`，`diffCardModel` / `readCardModel` / `searchCardModel` / `webCardModel` 均主动返回 `null`（`models\diff-card-model.ts:103`、`read-card-model.ts:105`、`search-card-model.ts:83`、`web-card-model.ts:59`），因此原版子调用只显示“工具标题 + 路径/摘要 + 大小后缀”，不显示 Diff 统计和结构化卡片；但大小后缀仍会显示。

#### DSH-N 实现链路

1. PTC 子调用没有走 `renderSingleToolRow` / `renderExpandedToolBody`，而是由 `renderPtcSubCallsList` 用独立的紧凑行手写渲染（`src\ui\views\chat\ptc_subcall_view.cpp:101-360`）。
2. `summarizeSubCallArgs` 只对 `read` / `write` / `edit` / `read_image` 提取 `file_path` 作为摘要（`src\ui\model\ptc_projection.cpp:136-164`）：
   - 不计算任何内容大小，`SubCallEntry` 也没有大小字段；
   - `apply_patch` 的参数只有 `input`，既不进入 `file_path`/`path` 提取，也不进入摘要键列表，最终 `summary` 与 `file_path` 均为空。
3. 子调用行中 `is_file_subcall` 只认可 `Read/Write/Edit` 且要求 `file_path` 非空（`ptc_subcall_view.cpp:202-205`），`Patch` 不在其中；`apply_patch` 的 `classifyToolVariant` 返回 `ToolVariant::Patch`（`tool_card_projector.cpp:101`），因此这类子调用只能落入纯文本摘要分支（`ptc_subcall_view.cpp:242-254`），显示为孤立的「编辑」。
4. 文件子调用行只渲染标题 + 点状下划线路径链接（`ptc_subcall_view.cpp:231-241`），没有 `summary_suffix`，也没有任何大小信息。
5. `ptc_subcall_view.cpp:207-219` 运行态把「标题 · 路径/摘要」整体交给 `TextShimmer`，丢失了点状下划线、可点击路径与大小后缀。

#### 实测证据（样本会话 `session-b4b470ae...`）

- 6 次 `edit` 子调用均带 `file_path`，展开前显示为「编辑 · 相对路径」，无 `KB` 后缀：
  - 例如 `old_string` 1924 字符 + `new_string` 0 字符，按原版 `ceil(1924/1024)` 应显示 `2KB`，DSH-N 无后缀；
  - 约 200~300 字符的小修改，按原版规则应显示 `1KB`，DSH-N 无后缀。
- 19 次 `apply_patch` 子调用（参数仅 `{input}`）全部没有路径、没有文件目标、没有 `KB`，行内只显示「编辑」；原版应显示补丁解析后的目标文件路径（多文件时为路径链接列表）。
- 9 次 `read_image` 子调用：`summarizeSubCallArgs` 虽填了 `file_path`，但 `is_file_subcall` 排除 `Image` 变体，行内退化为普通文本摘要，不可点击、无下划线；原版 `ReadImageRow` 走 `readFamilyRow`，带文件链接并在展开态显示图片卡（`image-card-model.ts:208` 允许子调用）。
- `write` 子调用同样显示路径但无大小后缀（原版同 `FileMutationRow`，非空内容至少 `1KB`）。

#### 修复方向

- 在 `SubCallEntry` / `SubCallView` 中补齐与原版一致的大小字段，计算入口与 `FileMutationRow.contentKilobytes` 保持一致（字段集合、求和、`ceil(/1024)`），由渲染层显示在路径之后；
- `apply_patch` 子调用复用 `parseApplyPatchText`（`tool_card_projector.cpp` 已有实现）提取目标文件列表，填充 `file_targets` 并渲染行内多文件链接；
- 更根本的方案是让 PTC 子调用走统一工具行模型（至少共享标题、摘要、后缀、文件目标、错误/停止态、悬停 Inspect、展开态判定），而不是继续在 `ptc_subcall_view.cpp` 内维护一套平行逻辑。

### 3.2 P0：PTC 子调用结果文本被压平换行并截断

- `src\agent\tool_batch.cpp:1014-1017` 在写入 `tool/ptc-dispatch` 事件时：

  ```cpp
  {"text", utf::truncateUtf8Safe(tr.output, 4096, "\n...[truncated in ptc log]")}
  ```

- `utf::truncateUtf8Safe` 是为单行摘要设计的函数（`src\base\utf.cpp:341-380`），会把 `' '`, `'\t'`, `'\r'`, `'\n'` 一律折叠为一个空格。
- 原版 `packages\core\tool-registry-ptc\src\ptc.ts:603-623` 将 `result.content` 原样写入 `tool/ptc-dispatch`（大结果只按 spill 策略替换为预览 + 定位信息，不会压平空白）。
- 实测样本中 97 条 `read` 的 `tool/ptc-dispatch` 内容全部被压平，例如：

  ```
  "220 } 221 if (!cmd_id.empty()) crec.manual = true; 222 if (crec.summary_utf8.empty()) ..."
  ```

  原本应为每行带 `  220\t...` 的多行读取结果；`pwsh` 输出同样被压平。

- 对 UI 的连带影响：
  - PTC 读取子调用展开时进入 `renderReadToolBlock`（`ptc_subcall_view.cpp:302-303`），其行号剥离逻辑依赖逐行 `"\n"` 拆分（`tool_card_blocks.cpp:441-487`），压平后无法识别行号，整段输出成为一整行；
  - 终端子调用的 ANSI 回放按行处理（`tool_card_blocks.cpp:790-817`），压平后所有输出挤成一行；
  - 所有 IO 卡片中的多行输出、缩进、表格、代码全部失真，复制内容也丢失换行；
  - 4096 字节硬截断与原版不截断/溢写策略不一致。

#### 修复方向

- 为“保留换行的 UTF-8 安全截断”提供独立函数（只按字节边界截断，不折叠空白），`tool/ptc-dispatch` 内容不再调用 `truncateUtf8Safe`；
- 截断/溢写策略与原版 `shapeDispatchLog` + spill 保持一致，至少保留完整换行结构。

### 3.3 P1：文件改写 `KB` 大小后缀规则与排版

原版（`file-mutation-row.tsx:15-29, 42-59` + `ToolRow.module.css:50-56`）与 DSH-N（`tool_card_projector.cpp:521-537` + `tool_card_view.cpp:564-573`）对比：

| 项目 | 原版 | DSH-N |
| --- | --- | --- |
| 参与计算的字段 | `content` + `old_string` + `new_string` 之和 | `edit` 只用 `new_string`（`diff_after_utf8`）；`write` 只用 `content` |
| 取整方式 | `Math.ceil(总字符数 / 1024)` | 先判断 `>= 1024`，再用 `(len + 512) / 1024` 四舍五入 |
| 小内容 | 只要有内容字段即显示，非空最小 `1KB` | 小于 1024 字节完全不显示 |
| 示例：`edit` old 1924 + new 0 | `2KB` | 不显示 |
| 示例：1500 字符 `new_string` | `2KB` | `1KB` |
| PTC 子调用 | 同样显示后缀 | 完全不显示 |
| 字体/间距/颜色 | 继承摘要的 secondary 字号（13px），`margin-left: 4px`，颜色跟随行色 | 等宽字体、字号 `max(10.5, secondary - 1.5)`、placeholder 色；外层 Row gap 6px |
| 错误/停止态隐藏 | 是 | 顶层是；PTC 子调用没有后缀 |

### 3.4 P1：PTC 子调用行其它未对齐点

| # | 项目 | 原版行为 | DSH-N 行为 | 代码位置 |
| --- | --- | --- | --- | --- |
| 1 | 摘要优先级 | 按变体取键：`bash` 先 `description` 再 `command`；`search` 先 `query/pattern/url`；未知字段再按对象值首字符串兜底（`tool-call-model.ts:266-295`） | 所有工具共用固定键序 `action, pattern, command, description, url, query, selector, title, name, prompt, tree, task`，`command` 先于 `description`；不处理 `queries` 数组 | `ptc_projection.cpp:157-163` |
| 2 | 摘要截断 | 保留首行完整文本，由 CSS `ellipsis` 按实际宽度截断 | 先折叠空白并硬截断到 64 字符（结果预览 48 字符），窄/宽窗口都提前出现省略号 | `ptc_projection.cpp:158-161, 242-246` |
| 3 | 错误态折叠行 | 摘要位切换为错误输出首行（红色），文件行不再显示路径链接，后缀与 Diff 统计隐藏（`ToolRow.tsx:229-236, 266-282`） | 文件子调用仍显示红色路径链接；非文件子调用仅把摘要染红，不显示错误输出首行 | `ptc_subcall_view.cpp:181-182, 231-254` |
| 4 | 运行态文件行 | 路径仍为点状下划线可点击链接，大小后缀一起做 shimmer | 整行变成纯 `TextShimmer`，无下划线、不可点击、无后缀 | `ptc_subcall_view.cpp:207-219` |
| 5 | 展开态内容（edit/write） | 子调用 `FileMutationRow` 不传 `bodyRaw`，展开只有 `OUT` 输出卡；错误时同样只显示错误输出 | 展开为 `IN/OUT` 卡，额外展示参数 JSON；运行中也因参数非空即可展开 | `ptc_subcall_view.cpp:272-316` |
| 6 | 展开态内容（read/search/web） | 子调用卡片模型因 `parentCallId` 返回 `null`，展开为通用 `OUT` 原始文本 | 分别渲染结构化的读取块 / 搜索块 / Web 块（且读取块受 §3.2 压平影响无法正常分行） | `ptc_subcall_view.cpp:300-307` |
| 7 | 展开态内容（read_image） | 子调用显示图片画廊 + 路径与尺寸说明（`ToolRow.tsx:371-400`） | 走通用 IO 卡，不显示图片 | `ptc_subcall_view.cpp:308-311` |
| 8 | 悬停 Inspect 胶囊 | `ToolCallTree` 给每个子调用传 `inspectCall`，子调用行悬停同样出现 Inspect | PTC 子调用行没有 `data-inspect-scope`/Inspect 胶囊 | `ptc_subcall_view.cpp:185-270` |
| 9 | 工具标题兜底 | 未注册专用视图的工具走 `GenericToolCard`：标题「工具调用」，摘要前缀工具名；专用视图（如 `ask_user_question`）使用自己的标题「提问」 | `localizeSubCallTitle` 未覆盖的名称直接返回线上工具名（如 `ask_user_question`、`skill`） | `ptc_subcall_view.cpp:183`、`tool_card_blocks.cpp:374-394` |
| 10 | 子调用列表间距 | 相邻行间距 4px（`ToolCallTree.module.css:5-9`） | `Column(...gapSize(2.f))`，行间距 2px | `ptc_subcall_view.cpp:116` |
| 11 | 子调用数量上限 | 无 128 上限；UI 以 24/20 分页并每次激活翻倍 | 聚合阶段硬截断到 128 条，超过部分没有省略行；UI 分页上限只作用于被截断后的列表 | `ptc_projection.cpp:447-472`、`ptc_subcall_view.cpp:106-114` |
| 12 | 嵌套 PTC 子调用 | `parentCallId` 保留真实父调用，递归树渲染 | 聚合固定按 `rootCallId` 挂到根程序行，嵌套子调用被平铺；后端事件 `parentCallId` 也统一写 `root_call_id` | `ptc_projection.cpp:222-230`、`src/agent/tool_batch.cpp:832-834` |
| 13 | `cordis_` 标题字重 | `ToolRow.module.css:18-20` 对 `data-tool^='cordis_'` 标题 500 | PTC 子调用标题固定 400 | `ptc_subcall_view.cpp:221-224` |
| 14 | 展开可用性 | 运行中的 edit/write/read 子调用无结果、无卡片不可展开，落定后才可展开 | 仅凭参数非空即判定 `has_io` 可展开 | `ptc_subcall_view.cpp:178, 193` |
| 15 | 路径链接宽度 | `flex: 0 1 auto; min-width: 0` 按实际剩余宽度收缩并省略 | 用 `resolveChatContentWidth - 160` 估算固定最大宽度，窄面板/右侧栏开启时可能过早截断 | `ptc_subcall_view.cpp:235` |
| 16 | 目录/补丁路径链接可点击条件 | 子调用只有绝对工作区路径才生成链接，普通根调用落定成功后才生成 | 只要相对路径非空即生成链接 | `tool_card_view` 对比 `ptc_subcall_view.cpp:231-241` |

### 3.5 P1：顶层工具行（非 PTC）与原始实现的差异

#### 3.5.1 工具标题文案不一致

DSH-N 的标题在 `tool_card_projector.cpp` 中硬编码，与原版 `ui-conversation/src/client/locales.ts` 的 `tool.title.*` / `ask.rowTitle` / `todo.rowTitle` 不一致：

| 工具 | DSH-N 标题 | 原版标题 |
| --- | --- | --- |
| `read` | 读取文件 | 读取 |
| `read_image` | 查看图片 | 读取图片 |
| `write` | 写入文件 | 写入 |
| `edit` | 编辑文件 | 编辑 |
| `apply_patch` | 应用补丁 | 编辑 |
| `grep` | 搜索代码 | 搜索文件内容 |
| `glob` | 检索文件 | 查找文件 |
| `web_search` | 搜索网页 | 网页搜索 |
| `web_fetch` | 读取网页 | 网页获取 |
| `subagent` | 委派子代理 | 创建子智能体 |
| `subagent_fork` | 分叉子代理 | 派生子智能体 |
| `ask_user_question` | 向用户提问 | 提问 |
| `todo_write` | 更新待办清单 | 更新任务清单 |

（`run_code` / `cua_run_code` 的「源代码」源码子行标题与 PTC 程序头「工具调用」描述已基本一致；上表以外未逐项列出的别名工具也建议统一收口到同一份映射。）

#### 3.5.2 读取行摘要附加了行号范围

- 原版读取行 summary 只是路径，行号通过 `readCallLine` 单独传给打开文件动作，不显示在行文本里（`read-row.tsx` / `read-card-model.ts:85-89`）。
- DSH-N 在 `tool_card_projector.cpp:425-434` 把 ` L起始–结束` 拼进 `tool_summary`，导致顶层读取行显示「读取文件 · path L360–659」，而 PTC 读取子调用又不拼该范围，两处不一致。

#### 3.5.3 多文件 `apply_patch` 行内路径

- 原版在行内为每个目标渲染完整的显示路径链接，支持移动箭头 `→`，不截断文件个数（`ToolRow.tsx:262-282`，`fileTargets` 来自补丁解析）。
- DSH-N 只显示最多 3 个目标的**文件名（basename）**并用 `, +N` 折叠（`tool_card_view.cpp:483-515`，`std::filesystem::path(pf.path).filename()`），丢失目录层级与移动语义；展开后另有芯片条（`tool_card_view.cpp:112-137`）也只列最多 6 个。

#### 3.5.4 顶层文件改写展开态 Diff

- 原版使用 `DiffBlock`（统一 diff 样式）：顶部 `CodeToolbar`（语言/复制/折行），正文单列 `-/+` 行配红绿背景，路径行作为 hunk 标题，`CHAT_DIFF_MAX_LINES = 9` 行后折叠（`ToolRow.tsx:351-353`、`DiffBlock.tsx`、`DiffBlock.module.css`、`diff-card-model.ts:8`）。
- DSH-N 使用 `CodeDiffView`：
  - 左右标题「原内容 / 修改后（路径）」，按 `diff_added + diff_removed + 6` 估算高度，默认阈值 16 行、展开按钮文案「展开更多 Diff 行」，与原版统一 diff 的样式/折行阈值不同（`tool_card_view.cpp:221-260`）；
  - 错误态仍会绘制 Diff（`tool_card_view.cpp:222` 未排除 `item.is_error`），原版在错误时 `diffCardModel` 返回 `null`，只显示错误 `OUT` 卡（`diff-card-model.ts:112`、`ToolRow.tsx:352-363`）；
  - `diff_added` / `diff_removed` 在 DSH-N 中对 `apply_patch` 记录差异的关联、以及 `write` 无 meta 时按换行计数（`tool_card_projector.cpp:544-547`）与原版 `diffTotals` 的 structuredPatch 计数方式不同。

#### 3.5.5 读取 / 搜索结构化卡片

- 原版读取卡：`ReadBlock` 始终带行号列（`ReadBlock.module.css:7-14`）、顶部 `CodeToolbar` 显示路径标题、语言、折行展开与复制；`maxLines = 8`（`CHAT_READ_MAX_LINES`），折叠显示头 4 + 尾 4（`ReadBlock.tsx:108-111`）。
- DSH-N 读取卡（`tool_card_blocks.cpp:434-627`）：
  - 折叠态 `showLineNumbers = is_expanded`，即默认不显示行号；展开后才显示（`tool_card_blocks.cpp:596`）；
  - 自行剥离行号后渲染，折叠显示头 8 + 尾 8 共 16 行，且触发折叠的阈值是 `total > 8 + 8 + 2`（第 496-499 行），18 行以内的文件完全不折叠，而原版超过 8 行即折叠；
  - 顶栏自定义为「路径 · 显示 N / M 行 / 共 N 行」，原版只有在读取窗口小于总行数时才显示 `Showing N of M lines` 状态，整文件读取不显示；语言标签、工具栏结构也不同（`ReadBlock.tsx:130-137`）。
- 搜索卡同样使用头 8 + 尾 8（`tool_card_rich_blocks.cpp:368-370`），原版 `CHAT_SEARCH_MAX_LINES = 8`（`search-card-model.ts:12`，`SearchBlock` 按 8 行折叠）。

#### 3.5.6 终端（Bash/Pwsh）卡片

- 原版 `TerminalBlock`（`TerminalBlock.tsx:232-292`、`TerminalBlock.module.css`）：
  - 左侧 30px 状态点专用 gutter，命令横幅内边距 `9px 14px 9px 30px`；
  - 复制控件是文字按钮（「复制 / 已复制」），位于头部右侧；
  - 状态胶囊使用 `Pill`，标签文案来自 `terminal.*`：`signal` 为「信号 X」、无退出码为「未正常退出」；
  - 输出区默认 16 行折叠，但聊天行传入 `maxLines={Infinity}`，实际由 `--dsl-terminal-output-max-height: 224px` 滚动。
- DSH-N `renderBashToolBlock`（`tool_card_blocks.cpp:675-831`）：
  - 头部内边距 `(10, 9, 14, 9)` + 20px 图标槽 + 8px 间距，提示符起点约 38px，与原版 30px gutter 不一致；
  - 复制按钮为图标按钮（tooltip 说明），无原位文字反馈；
  - `signal` 文案仍为英文 `signal X`，无退出码文案为「无退出码 / no exit code」，原版为「未正常退出 / no exit code」；
  - 输出区与 224px 上限基本对齐（`tool_card_blocks.cpp:789-829`），但受 §3.2 压平影响，PTC 子调用终端内容仍会挤成一行。

### 3.6 P2：工作执行步骤过程分组 / 程序头的细节差异

- 阶段文案：DSH-N `Preparing questions` 的中文为「准备向你提问」（`tool_card_projector.cpp:145-158` 附近），原版 `message.stepProcess.prepare.questions` 为「准备提问」（`ui-chat/src/client/locale.ts:34`）。
- 过程分组分类：DSH-N `classifyTool`（`tool_card_projector.cpp:55-85`）把 `document_render/office_render` 归为 Read、`list_dir` 归为 Search、`timeline_*` 归为 Plan，并增加 `task/delegate` 等别名；原版 `process-activity.ts:9-23` 中这些未列出的工具统一归入 `tools`。如果分类必须与原版一致，需要收口映射表。
- 程序头 `×N` 计数：原版 `.count` 使用正文字体、`margin-left: 5px`、`tabular-nums`、caption 色（`ProgramCallRow.module.css:21-28`）；DSH-N 使用 `kFontMono`（`tool_card_view.cpp:740-752`）。
- 程序头错误态：原版 Auto-review 拒绝时用本地化拒绝原因替换「失败」并隐藏描述（`ProgramCallRow.tsx:73-77, 88-93`）；DSH-N `renderProgramCallItem` 固定显示「失败」且保留描述（`tool_card_view.cpp:679-682, 755-762`）。
- 过程分组头：图标/标题防抖、150ms 稳定切换、展开高 32px、body 上限 `min(400px, 50vh)` 与渐变遮罩 24px 等已基本对齐（`chat_process_view.cpp:317-558` 对照 `ChatGroupSeat.tsx` / `ChatGroupSeat.module.css`）。

## 4. 建议修复顺序

1. **先修 PTC 子调用结果文本压平/截断**（§3.2）：这是数据层问题，修复后读取/搜索/终端/IO 卡的所有多行展示才可能正确。
2. **修复 PTC 子调用模型与行渲染**（§3.1、§3.4）：
   - 补大小计算与显示；
   - `apply_patch` 解析补丁路径与多文件链接；
   - 对齐摘要优先级、错误态首行、运行态链接+shimmer、展开态内容策略；
   - 统一 `read_image`、Inspect 胶囊、`cordis_` 字重、列表间距、128 上限。
3. **修复文件改写大小规则与排版**（§3.3），覆盖顶层与 PTC 两侧。
4. **对齐顶层工具行标题、读取行范围、补丁多文件链接、Diff/读取/搜索卡片结构**（§3.5）。
5. **收口文案与过程分组细节**（§3.6）。

主要涉及文件：

- `src/agent/tool_batch.cpp`
- `src/base/utf.cpp`
- `src/ui/model/ptc_projection.cpp`
- `src/ui/views/chat/ptc_subcall_view.cpp`
- `src/ui/model/tool_card_projector.cpp`
- `src/ui/views/chat/tool_card_view.cpp`
- `src/ui/views/chat/tool_card_blocks.cpp`
- `src/ui/views/chat/tool_card_rich_blocks.cpp`
- `src/ui/views/chat/tool_card_io_plan_blocks.cpp`

## 5. 回归验证建议（不新增测试代码到仓库）

- 用同一份 PTC 会话回放，检查：
  - 编辑/写入子调用行右侧显示 `路径 + ceil(内容总字符/1024)KB`；
  - `apply_patch` 子调用行显示全部目标路径链接；
  - 读取子调用展开后按原行号分行、搜索/终端输出保留换行与缩进；
  - 子调用运行态路径仍可点击且带 shimmer，错误态显示输出首行并隐藏链接/后缀；
  - 超过 128 条子调用时仍有「显示更多（已折叠 N 项）」且可翻倍展开；
  - 顶层工具标题、`apply_patch` 行内完整路径、读取卡 8 行折叠、Diff 错误态隐藏等与原版逐项对照。
