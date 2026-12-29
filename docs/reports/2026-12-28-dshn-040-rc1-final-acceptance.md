# DSH-N 0.4.0-rc.1 最终验收与残余风险登记（最终验收版）

- 文档状态：**最终验收版（2026-12-29）**。已按 lead 最终验收命令在最终 HEAD 完成 clean-first 全量 Release 构建、隔离全量 ctest、版本串与相关插件测试抽查、上游 rc.1 三类互读抽查；结论见 §6：**带残余通过**。
- 起草日期：2026-12-28；最终验收日期：2026-12-29（Asia/Shanghai）
- 时间线：`tree-738ed1b543a3203d`（DSH-N 0.4.0-rc.1 分阶段适配实施）
- 最终 HEAD：`098ccdc7b023c598a2f24db1b791e14be9fe5a22`（`098ccdc`，task-29）；elcpp 外部仓 HEAD：`77f12cea72dd1499f013908d4c3b6ad22a1161b9`（`77f12ce`）。
- 分支/推送状态：`main`，未 push；最终验收时 `git status` 干净，elcpp 工作树同时干净。`docs/reports/` 被 `.gitignore` 忽略，本文仅本地交付。
- 证据来源：共享任务板 task-1..29 描述、时间线记录、仓库 `git log`、最终验收命令与日志。保留任务板已记录验证与中间树证据，并补录最终 HEAD 实测结果；未发生的测试不虚构结果。
- 交付方式：`docs/reports/` 被 `.gitignore` 忽略，本文仅本地交付，不入库。
- **验收补记（2026-12-29，elcpp 升级后）**：本版验收结论仍为「带残余通过」。后续 DSH-N HEAD 更新至 `f4bbf80`（elcpp `5ba1440`），完成 sidebar 后台标签/拖放（R-17/R-19 闭环）与 Markdown 块级选区/清除 API（R-16 部分闭环）；最新验证为两仓 Release 构建 exit 0、隔离全量 ctest 25/25、el_demo 真实鼠标拖选与 drop-outside 通过。详细说明见 §7；原 §1–§6 的 HEAD、验证矩阵与残余表保留为 `098ccdc` 基线记录。

---

## 1. 版本与基线

| 项目 | 值 | 证据/说明 |
|---|---|---|
| DSH-N 版本 | **0.4.0-rc.1** | `CMakeLists.txt`：`project(dsh_native VERSION 0.4.0)` + `DSH_APP_VERSION_PRERELEASE "rc.1"`；`9248edb` 统一根 CMake 版本，`bb255b8` 统一源码回落串/README |
| 上游参考版本 | **dsh-v0.4.0-rc.1**，commit `a27af8b2726eccfcbdbffc1c79b5100248bb81bc`（2026-12-26） | 本地对照仓库 `E:\MyWork\Github\dsh`；任务板审计范围 `42235f1263..a27af8b272` |
| 未 push 提交范围 | `4e30ce7..HEAD`（最终共 37 个提交） | 基线 `4e30ce7` = `fix(compaction): 对齐默认阈值/余量与 maxTokens 继承`；最终验收时 `main` 相对 `origin/main` 领先 47（含历史提交）；`git rev-list --count 4e30ce7..HEAD` = 37 |
| 起始基线提交 | `4e30ce7cbc73225da54fe9a37dbd08806f3f2685` | 本轮适配的未 push 范围起点（不在 37 个提交内） |
| 基线之后的关键新增提交 | `cffa093`、`092aefc`、`3c884a6`、`0ad2b21`、`dbd99b8`、`fd1288f`、`a021944`、`6e01387`、`1f69923`、`08ebf4b`、`7bfd411`、`aaf39a3`、`098ccdc` 等 | 完整 37 提交台账见 §2.2；`aaf39a3`=task-27，`098ccdc`=task-29（最终 HEAD） |
| 最终 HEAD | **`098ccdc7b023c598a2f24db1b791e14be9fe5a22`**（`098ccdc`，task-29） | 最终验收时 `git status` 干净；已完成 clean-first 全量构建、隔离全量 ctest、版本抽查与上游三类互读（见 §4/§6） |
| elcpp 外部仓 HEAD | **`77f12cea72dd1499f013908d4c3b6ad22a1161b9`**（`77f12ce`） | `E:\MyWork\Windows\elcpp`；`feat(widgets): Mention 支持外部候选刷新与高亮/滚动保持`；task-27 联动，仅 Mention 相关 2 文件，工作树干净 |

### 1.1 验收边界说明

- DSH-N 是 C++/QuickJS 原生实现，不是上游 TypeScript/Cordis/Electron 的镜像；能力对齐以可观察契约、持久化互读和原生实现语义为准。
- 上游部分域在 DSH-N 无对应实现（如 Node Cordis 插件生命周期、IM/Liveshare、完整 CodeMirror 等），任务板 task-4/task-6/task-7 已将「只迁契约语义 / 记为差异」列为边界；这些不等同于本轮缺陷。
- 各任务隔离验证均使用仓库外临时目录（如 `Z:\TEMP\...`、`%TEMP%`、`E:\MyWork\Windows\_dsh_verify_tmp`），不读写真实 `~/.dsh`/Documents；最终验收使用 `DSH_HOME=Z:\TEMP\dshn_fa_home`、`TEMP/TMP=Z:\TEMP\dshn_fa_tmp`。例外登记见 R-06（workspace cleanup 事故）与 R-27（UI 隔离验证误建临时目录披露）。

---

## 2. 各阶段交付清单、提交与验证证据

### 2.1 只读审计与规划阶段（task-1..7、10、12、19、20）

这些任务本身不提交源码，交付物是任务板描述中的上游变更核对、破坏性契约、原生实施设计与验证清单。

| 任务 | 领域 | 主要交付（摘要） | 验证证据/范围 |
|---|---|---|---|
| task-1 | 核心 Agent/压缩 | request-finish、输出上限拟合、压缩阈值不预扣、检查点契约、压力暂停等上游 0.4.0-rc.1 核对 | 只读审计，未改文件/未构建/未跑测试 |
| task-2 | 执行宿主/工作区/工具 | workspace v3+环境、environment/change、schedule/webhook 按 id、workspaceFiles/SSH 契约等 | 只读审计 |
| task-3 | 会话持久化/分叉/检索 | sessionSearch、flush/persistenceId、删除预留、fork 前缀等 | 只读审计 |
| task-4 | 模型/PTC | pi-ai 1.11 目录、Gemini compat、auxiliary-model、PTC scoped-repl/嵌套沙箱 | 只读审计 |
| task-5 | 前端/桌面 | 空闲队列恢复、Markdown 选区引用、右侧栏后台标签/拖放、CodeMirror 等 | 只读审计 |
| task-6 | 插件/CUA/生态 | CUA 扩展注册、渐进披露、mouseMove/DPI/键名、插件推荐/设置面等 | 只读审计 |
| task-7 | 横切升级/持久化 | 升级指南、持久化变更、破坏性契约清单（rc.5→rc.1） | 只读审计 |
| task-10 | exec-host/安全设计 | allowed execution hosts、exec-host-policy、worktree 禁切主机、workspaceFiles hostId 设计 | 输出 `docs/reports/2026-12-28-dshn-exec-host-allowed-hosts-design.md`（只读设计，未实现） |
| task-12 | 工作区收尾规划 | WorkspaceRegistry rc.1 语义、CLI/headless/ACP/SDK 注入、environment/change 重试、编辑 UI/目录流 | 只读规划 |
| task-19 | p2-runtime 规划 | 队列恢复、PTC stateOwner/tools:sdk/嵌套提权、workflow/ralph 下线、Team/实时提示、toolOrder 判断 | 只读规划，未改代码/未构建 |
| task-20 | p3-ui 规划 | directoryFlow owner props、Markdown 引用、Connectors/Antigravity、插件设置、后台标签/拖放等清单 | 只读规划，未改代码/未构建 |

### 2.2 实现阶段提交台账（`4e30ce7..HEAD`，37 个提交）

| 任务/阶段 | 提交 | 交付内容 |
|---|---|---|
| task-8（WIP 收口） | `b8a5c15`、`a590545`、`2826f0e`、`fbf6362`、`89e5491` | environment/change 投影、会话环境可写根、会话跟随环境/附加目录授权、会话列表跳过暂存/删除残留、CUA 后台鼠标 DPI 缩放 |
| task-9（日程 v3） | `d8586ad`、`14740bb`、`63e2c99` | schedule 存储 v3、调用来源解析新会话目标、UI 目标工作区选择 |
| task-11（压缩/请求生命周期） | `a30c067`、`f95ae37`、`2088e60` | 压力触发线与摘要请求语义、按目录模型上下文拟合输出上限、既有断言更新 |
| task-12/14（工作区/bootstrap/UI） | `dca88f9`、`9b3d5a3`、`22c7b07`、`30bdf7b`、`121dad2`、`3d7c7c7` | 工作区复用/主目录查询/失效会话过滤、CLI 非桌面注入 WorkspaceRegistry、重挂载重试、编辑工作区 UI/目录流槽位/会话环境行、initialized=false bootstrap/默认工作区、create 不写 defaultWorkspaceId |
| task-13（会话持久化） | `caad2af`、`10b0586`、`23e08e6` | flush 通知/persistenceId/revision、永久删除预留与编排/UI、fork 前缀原子发布与子代理步骤继承 |
| task-15（sessionSearch） | `b0a09a8`、`398934b` | rc.1 文本匹配/provider/工具 fields、侧栏流式搜索与高亮 |
| task-18（release 版本） | `bb255b8`、`9248edb` | 版本回落串与 README 更新、根 CMake 版本统一为 0.4.0-rc.1 |
| task-16（exec-host 安全） | `092aefc` | SSH 会话 allowed hosts 门禁、worktree host 拒绝、workspaceFiles roots/host 授权 |
| task-21（p2-runtime） | `cffa093` | 队列恢复、PTC owner/temp env、tools:sdk、嵌套提权继承（local world）、workflow/ralph 下线、Team/实时提示 |
| task-22（workspaceFiles/SSH） | `3c884a6`、`0ad2b21` | workspaceFiles RPC (sessionId, location{path,hostId?})、scopeOf.roots、SSH SFTP 只读、Host API 迁移；UI 文件预览按 hostId 隔离缓存 |
| task-17（directoryFlow） | `dbd99b8` | $owner 回调、owner props、插件目录流座位与内建选择器协同、surface 构建 |
| task-26（凭据恢复） | `fd1288f` | credentials 文档分类/inspect/reset/relaunchCommandLine、桌面启动恢复、8 语种面板、一次性提示、测试断言 |
| task-24（Antigravity 第五来源） | `1f69923` | Connectors/Antigravity MCP 第 5 来源、导入弹窗/合并（9 文件） |
| task-25（CUA） | `a021944`、`08ebf4b` | moveBy、审批后隐式激活、渐进披露、registerExtension、CUA 测试断言；`08ebf4b` 将 `tests/plugin/cua_tests.cpp` 断言对齐隐式激活失败语义 |
| task-23（Markdown 引用） | `6e01387` | 选区转 Markdown、用户/助手/详情选区索引、剪贴板/工具栏、引用 chip 与测试 |
| task-28（插件设置 by-id） | `7bfd411` | 插件设置按 settings.section id 打开、openSettingsById、dsh/host/settings/open（9 文件） |
| task-27（输入候选） | `aaf39a3` | 输入候选节流刷新与默认引用图标（8 文件，+338/−20）；联动 elcpp `77f12ce` Mention 外部候选刷新与高亮/滚动保持 |
| task-29（插件工作区改版） | `098ccdc` | 插件已安装工作区左右双栏、粘性导航、搜索与欢迎空态、连接器分区（10 文件，+1043/−425）；最终 HEAD |

### 2.3 各任务交付/验证证据与已验证范围

#### task-8 — 30 文件在途适配（owner=wip-owner，completed）

- 任务板仅记录任务指令（审计 30 个在途修改、按逻辑拆分提交、禁止混入未完成功能）；对应提交 `b8a5c15`、`a590545`、`2826f0e`、`fbf6362`、`89e5491`。
- 交付/验证证据：提交带 `tests/ui/projector_tests.cpp`、`tests/agent/exec_tests.cpp`、`tests/agent/agent_tests.cpp` 断言；任务板未保留独立构建/测试日志。
- 已验证范围：最终 HEAD 全量 Release 构建与全量 ctest 通过编译/测试（仅既有 `dsh_exec_tests` SACL 环境失败；见 §4/§6）。

#### task-11 — 压缩与请求生命周期（owner=compaction，completed）

- 交付：`a30c067` 对齐压力触发线/不预裁剪/摘要请求语义，`f95ae37` 按目录模型上下文拟合输出上限，`2088e60` 更新旧断言。
- 验证证据：任务板描述确认实现项；提交带 `tests/agent/agent_tests.cpp` 断言更新；任务板未附独立运行日志。
- 已验证范围：随中间树全量构建/ctest 编译通过；最终 HEAD 全量构建/ctest 亦通过（仅既有 `dsh_exec_tests` SACL 环境失败）。

#### task-9 — schedule 存储 v3 与目标工作区（owner=schedule，completed）

- 提交：`d8586ad`、`14740bb`、`63e2c99`。
- 构建/回归（任务板已记录）：`cmake --build build` 全部目标通过；`ctest --test-dir build --timeout 180 --output-on-failure` 24/25 通过，唯一失败 `dsh_exec_tests`（Win32 SACL 10 项断言，与本任务无关，单跑仍失败）；`dsh_net_schedule_tests`、`dsh_tool_system_tests` 通过。
- 隔离存储/adopt/投递/事务/pump/tool 验证：按任务板描述全部通过（v1/v2/v3 三态、strict 拒绝与 `.corrupt-*` 原字节保留、legacy adopt 唯一匹配、deleted workspace runNow not-found、保存失败事务回滚、调用来源目标解析等）。
- 上游真实互读（任务板已记录）：使用上游 `0.4.0-rc.1` 的 `scheduleDomain.tables.tasks.valueSchema` + JsonStorageBackend 验证 DSH-N 9 个导出文件全部通过；上游生成 reverse 夹具经 DSH-N 读改再上游 validate 通过；正向 roundtrip 通过。
- 残余：load 后即 adopt 一次（上游仅投递前/进程一次）；每次写操作整体规范化所有行（非上游按行保留旧字节）；UI 仅编译与静态核对，未跑真实界面验收。

#### task-13 — 会话持久化、删除与 fork（owner=session-dev，completed）

- 提交：`caad2af`、`10b0586`、`23e08e6`。
- 任务板已记录验证：
  - 删除：reserveDeletion/deleteHistory 占用冲突（本进程 retryable=true、跨进程 lease retryable=false）、原子 `~deleting-` 改名与残留清理、重复调用 `SESSION_DELETION_RESERVATION_ENDED`；WorkspaceRegistry::deleteSession 删除集/创建者存活拒绝/停止与广播/引用清理；ScheduleService 订阅 stop。
  - fork：父已存前缀、seeded 校验、继承计数不匹配、非连续 seq、缺失 marker、父缺失 `SESSION_NOT_FOUND`、失败无 child 残留、父字节不变、marker 时间边界；子代理 fork step 切点与继承测试适配通过。
  - 回归：`dsh_compat_tests`、`dsh_agent_tests`、`dsh_mcp_subagent_tests`、`dsh_skills_fork_progress_tests`、`dsh_tool_system_tests`、`dsh_plugin_tests` PASS；TEMP 仓库外隔离。
  - 上游互读：DSH-N 生成的 parent/fork/deleted 语料由上游 rc.1 `session-persistence-jsonl` 读取，`UPSTREAM_READ_OK`。
- 未在本轮实施：sessionSearch（按 lead 安排留到 task-15）。

#### task-15 — sessionSearch 服务、工具与侧栏流式检索（owner=session-dev，completed）

- 提交：`b0a09a8`、`398934b`。
- 任务板已记录验证：全量构建通过；`dsh_plugin_tests`（文本/匹配 golden、provider 过滤排序/complete/hasMore/错误码、工具 fields/授权/排除自身/当前步骤）PASS；`dsh_projector_tests` PASS；`dsh_compat_tests`、`dsh_tool_system_tests`、`dsh_session_panel_rules_tests` PASS；TEMP 隔离并清理。
- 残余：内存派生索引，无落盘 SQLite/后台预热线程；未做真实窗口视觉截图验证；侧栏本地元数据仍沿用原 4 档模糊分数，远程命中遵循 provider 序而非完整复刻上游 local tier 重排。

#### task-12 / task-14 — 工作区规划、bootstrap 与首启（owner=workspace，completed）

- task-12 为只读规划；实现提交 `dca88f9`、`9b3d5a3`、`22c7b07`、`30bdf7b`。
- task-14 交付：initialized=false 历史 bootstrap 与首启默认工作区（`121dad2`）、create 不写 defaultWorkspaceId 与断言更新（`3d7c7c7`）；相关提交带 `tests/agent/agent_tests.cpp` 断言。
- 任务板未附独立构建/测试日志；后续中间树全量构建/ctest 编译通过（仅 `dsh_exec_tests` SACL 失败）；最终 HEAD 全量构建/ctest 通过（仅同一 SACL 环境失败）。真实 Documents 初始化与 v2→v3 迁移未做端到端（R-14）。

#### task-18 — 版本统一与 README（owner=release，completed）

- 交付：`bb255b8`（6 文件：版本回落串 0.4.0-rc.1、README.md/README.en.md 能力与目录互通更新、版本兼容示例）；`9248edb` 根 CMake `0.4.0-rc.1`。
- 验证证据：task-18 描述明确只做静态核对（`git grep` 0.3.0 仅剩兼容语义注释/README 历史示例；4 个源文件版本串与 README 命中 0.4.0-rc.1），未构建/未测试。根 CMake 由后续 `9248edb` 统一。
- 已验证范围：后续中间树全量 Release 构建通过；最终 HEAD 构建通过，隔离 `dsh_cli --version` 输出 `dsh-cli 0.4.0-rc.1 (DSH-N native C++20)`，4 处回退串与 README 0.4.0-rc.1 复核通过（见 §4/§6）。

#### task-16 — exec-host allowed hosts（owner=security，completed）

- 提交：`092aefc`（17 文件）：allowed-hosts list、workspace-root/change host 坐标、SSH 会话首轮前单主机记录、子代理/fork/恢复继承、HOST_NOT_ALLOWED 门禁、workspaceFiles host 授权、worktree 两条 `WORKTREE_HOST_UNSUPPORTED`、`ssh_*` 独立不受限。
- 验证证据：任务板仅保留任务指令，未记录独立运行日志；提交未新增独立测试文件。中间树全量构建/ctest 编译通过（仅 `dsh_exec_tests` SACL 失败）。
- 未覆盖：真实 SSH 网络/SFTP 端到端（环境无 sshd）；最终 HEAD 全量构建/ctest 通过（仅 exec SACL），SSH 专项验证仍受环境限制（R-02）。

#### task-21 — p2-runtime 实施（owner=runtime，completed）

- 提交：`cffa093`（39 文件）。任务板描述列出实施清单：AgentLoop::wake/SessionTurnPump::resumeQueue + InputBar 继续队列、PTC owner token/临时环境/tools:sdk、嵌套 schema 剔除并继承外层 run_code 提权（local world via IExecutionWorld clone hook）、workflow/ralph 下线与历史兼容/诊断、Team 默认开关持久化与系统提示 live identity/runtime-context。
- 验证证据：提交更新 `tests/agent/ptc_preset_tests.cpp`、`tests/plugin/plugin_tests.cpp`、`tests/plugin/cua_ptc_bridge_tests.cpp`、`tests/agent/exec_tests.cpp`；任务板状态 completed，但描述未附逐项运行结果。最终 HEAD 全量 ctest 已复跑：除既有 `dsh_exec_tests` SACL 外全部通过（含 plugin/CUA/PTC 相关套件）。
- 残余：真进程隔离不做（见 §3.1）；toolOrder 未实现；远端世界外层 run_code 提权继承保持原会话策略。

#### task-22 — workspaceFiles hostId 与 SSH 只读（owner=security，completed）

- 提交：`3c884a6`（13 文件，含 `host_query_remote.cpp` 与 Host API/plugin bridge 迁移）、`0ad2b21`（UI 文件页签/缓存按 hostId 隔离）。
- 交付：六个 workspaceFiles RPC 迁移到 `(sessionId, location{path,hostId?}, ...)` + `scopeOf.roots`；本地 hostId 错误码矩阵；SSH 会话 SFTP 只读 stat/read/readBytes/list/search、canonical 边界/符号链接越界、根外读允许而目录拒绝、watch unsupported、错误 hostId 不建 SFTP、冷/未验证 fail-closed；D8 迁移所有内置调用方/插件桥/文档不留旧签名。
- 验证证据：任务板未记录独立运行日志；提交无新增测试文件。中间树全量构建/ctest 编译通过；最终 HEAD 全量构建/ctest 通过（仅 exec SACL）；SSH 实网验证仍受无 sshd 限制（R-02）。
#### task-17 — directoryFlow owner props 与插件座位（owner=ui，completed）

- 提交：`dbd99b8`（6 文件，未 push）。
- 任务板已记录验证：Node v24.19 `res/surface/build.mjs` 成功（surface.html 283443 bytes）；TS 6.0.3 strict 0 诊断；VS18 Release 全量构建成功；定向 CTest（plugin/ui_contrib/projector/interaction_gate/file_link）5/5 通过；全量 CTest 24/25（仅 `dsh_exec_tests` SACL 失败）。
- GUI 隔离两态验证（`--dsh-home`，探针插件 dirflow-ui-probe）：有插件无内建添加按钮、36px 座位 owner props/回调、恶意 `$owner:evil`/错误 payload 被拒、onError/onCancel/onPicked 流程、保存后 workspace.json 新增目录；无插件保留内建选择器且无空座位；SSH 只读无按钮/座位。证据截图与 JSON 保存在 `Z:\TEMP\dshn-task17-2019\shots`。
- 残余：隔离验证目录按描述暂留复核（见 §3.4）；其他无已知功能残余。

#### task-23 — Markdown 选区引用/剪贴板/工具栏（owner=ui，completed）

- 提交：`6e01387`（16 文件）。
- 任务板已记录验证：拆分后 `/W4 /Zs` 无 warning/error；隔离 harness 抽取引用断言 37 条全 PASS；全量 Release 构建（vcvars64+Ninja）成功；定向 `dsh_projector_tests` PASS、`dsh_interaction_gate_tests` 7 cases/78 checks PASS；ctest 首次 23/25（`dsh_exec_tests` SACL + `dsh_cua_tests` 前台/charmap 环境失败，同轮 CUA FOREGROUND_DENIED/STALE_SNAPSHOT），关闭隔离测试窗口后单独重跑 `dsh_cua_tests` 1/1 PASS。
- GUI 隔离验证：助手 Markdown 全选出现引用/复制工具栏；点击引用生成 chip，切换会话恢复；`ui_chat_state.json` 保存完整 Markdown（标题/样式/TeX/列表/表格等），未被 600 字截断；截图在 `Z:\TEMP\task23-shots`。
- 残余：详见 §3.4 的 Markdown 选区残余；最终 HEAD 全量构建/ctest 通过（本轮 `dsh_cua_tests` 通过），选区/前台残余仍见 R-16/R-15。

#### task-25 — CUA moveBy、审批激活、渐进披露与扩展注册（owner=ecosystem，completed）

- 提交：`a021944`（23 文件）。交付：协议 schema `moveBy`（与 normalized/元素 ID 互斥，int32）、窗口/系统相对位移、审批通过后隐式激活目标并处理失败 `SYSTEM_INPUT_APPROVED`/hold 中 `INPUT_BUSY`、`progressiveDisclosure` 默认 true 与短提示/全量选择、`registerExtension` 幂等 disposer/运行时重建/错误上报、CUA 配置迁移诊断。
- 验证证据：提交新增/更新 `tests/plugin/cua_consent_state_tests.cpp`（+126 行）、`tests/plugin/cua_ptc_bridge_tests.cpp`（+129 行）；任务板描述未附逐项运行日志；最终 HEAD 全量 ctest 已复跑，CUA 相关套件（`dsh_cua_tests`、`dsh_cua_consent_state_tests`、`dsh_cua_ptc_bridge_tests`）均通过。
- 追加证据（`08ebf4b`）：`dsh_cua_tests` 在非活动桌面下旧断言 `FOREGROUND_REQUIRED` 会失败；新语义为 `SYSTEM_INPUT_APPROVED` + `FOREGROUND_DENIED`，已由 `08ebf4b` 修正 `tests/plugin/cua_tests.cpp` 断言。该证据同时说明前台环境敏感，仍需干净桌面复验（见 R-15）。
- 残余：真实桌面前台环境下的 `dsh_cua_tests` 偶发失败/挂起需干净桌面复验（见 §3.4）；最终 HEAD 全量 ctest 中 `dsh_cua_tests` 直接通过（7.29s，见 §6），前台环境敏感仍保留为 R-15；真实 CUA 交互验收未在本文记录。

#### task-26 — 凭据文档损坏恢复（owner=release，completed，已验收）

- 提交：`fd1288f`（13 文件，含新增 `src/compat/credentials_document_internal.h`、`src/compat/credentials_document.cpp`、测试断言写入 `tests/compat/config_cred_bom_tests.cpp`）。
- 构建（中间树窗口，lead 授权）：VS18 vcvars64 + Ninja Release reconfigure 成功，全量 374 目标成功（含 `dsh_compat`、`dsh_config_cred_bom_tests`、`dsh_desktop.exe`）；修复一处编译错误（`utf::stripUtf8Bom` 返回 `string_view` → `stripUtf8BomInPlace`）。注意：该次构建早于 `a021944`/`6e01387` 的最终提交，只作 task-26 中间树证据，不能替代最终 HEAD 全量验收。
- 测试（中间树窗口）：`ctest -L compat` 3/3 通过；全量 ctest 24/25 通过，唯一失败 `dsh_exec_tests`（既有 SACL，10 项）。
- 隔离 GUI 验证（`Z:\TEMP\dsh_cred_verify\home*`，已清理）：损坏凭据启动→面板（标题/文件/原因/建议/报告，按钮 重置并重启[首选]/显示凭据文件/获取诊断报告/退出）；显示凭据文件打开正确 Explorer 文件夹；重置确认框 确认/取消（取消首选、Esc 取消）→原文件 SHA256 不变；确认重置→`.credentials.yaml.bak-<ms>` 备份、旧进程退出、新进程带 `--credentials-reset`（保留 `--dsh-home`）、顶部 toast 8–9 秒自动消失；普通重启无 toast；文件独占时改名失败→恢复操作失败面板（错误详情、无重装建议、重试首选、原文件保留），释放锁后 Retry 生成备份、带 `--credentials-reset` 重启且早帧可见 toast；合法/空(0 字节)/带 BOM 文档均正常进入主界面无 crash 报告。
- 残余/差异：严格校验仅启动 inspect/新 API；toast 非欢迎页内条目；非 Windows 不支持重启（见 §3.5）。

#### task-24 — Connectors/Antigravity 第五来源（owner=ecosystem，completed）

- 提交：`1f69923`（9 文件）：Connectors/Antigravity MCP 第 5 来源、MCP 导入弹窗/合并。
- 验证证据（时间线最新）：全量构建成功；`dsh_connectors_tests` PASS；`dsh_config_cred_bom_tests` 5 cases/140 checks PASS。
- 残余/限制：Antigravity UI 分段滑块真实宽度/切换与端到端导入未充分验证（见 R-24）。ecosystem 子代理在 task-24 收尾清理时因 `ATTACHMENT_NOT_FOUND` 中断；提交与清理已完成（无残留进程、工作树干净），仅 UI 验证范围有限。

#### task-28 — 插件设置 by-id 与宿主路由（owner=ui，completed）

- 提交：`7bfd411`（9 文件）：插件设置 by-id、`openSettingsById`、`dsh/host/settings/open`（或 settingsNavigation.open 等价路由）。
- 验证证据（时间线最新）：全量构建 196 目标通过；`dsh_plugin_tests` 7/7 PASS；`dsh_interaction_gate_tests` 8 cases/88 checks PASS；全量 ctest 23/25（仅既有 `dsh_exec_tests` 与并行时 `dsh_cua_tests` 环境失败，`dsh_cua_tests` 单跑通过）。
- 残余：脚本 `dsh.host.openSettings` 无 section 参数；`plugin_dev_tools` 的 hostApiMethods/预设提示未列出新路由（见 R-25）。

#### task-27 — 输入候选刷新与引用图标（owner=ui，completed）

- DSH-N 提交：`aaf39a3`（`aaf39a32410fe4ece228dddc3e71700939197a49`，8 文件，+338/−20：`feat(ui): 输入候选节流刷新与默认引用图标`）。
- elcpp 外部仓提交：`77f12ce`（`77f12cea72dd1499f013908d4c3b6ad22a1161b9`，`feat(widgets): Mention 支持外部候选刷新与高亮/滚动保持`，仅 Mention 相关 2 文件）；`77f12ce` 为 elcpp 最终 HEAD。
- 验证（时间线，中间树）：全量 Release 构建成功；定向测试通过；全量 CTest 24/25（仅既有 `dsh_exec_tests` 环境失败）；隔离 GUI 实测 slash/@/+ 图标与候选刷新后高亮保持；两仓工作树干净。
- 最终验收复核：最终 HEAD 全量构建成功；全量 ctest 24/25（仅既有 exec SACL 失败）；elcpp HEAD `77f12ce`、工作树干净。

#### task-29 — 插件已安装工作区双栏改版与连接器分区（owner=ui，completed）

- 提交：`098ccdc`（`098ccdc7b023c598a2f24db1b791e14be9fe5a22`，10 文件，+1043/−425：`feat(ui): 插件已安装工作区双栏改版与连接器分区`）；**最终 HEAD**。
- 验证（时间线，中间树）：全量构建成功；定向测试通过；全量 CTest 24/25（仅既有 `dsh_exec_tests` 环境失败）；隔离 GUI 实测 15 张截图，覆盖欢迎/搜索/Connectors/返回/窄栏/深浅色；两仓工作树干净。
- 最终验收复核：最终 HEAD clean-first 全量构建成功；全量 ctest 24/25（仅既有 exec SACL 失败）。
- **五项残余**（见 R-26）：① `>10` 折叠；② Connectors 逐条统一 section 详情；③ 第三方 tab 未接入；④ 选择持久化仅内存态；⑤ 搜索未折音。

#### sidebar 后台标签与拖放 — 未做（需 elcpp 跨仓库）

- DSH-N 无 `TabOpenMode`/`background-lazy`/`background-eager`/`drop-outside`；新标签一律前台挂载；`dock_workbench_tabs.cpp` 立即 activate；需改 elcpp `DockModel/DockSpace`。本版本明确未做，列为未完成/残余（R-17、R-19）。

#### UI 隔离验证事故披露

- UI 子代理在隔离验证中误创建 `C:\Users\94733\dsh-native\storages` 两个临时目录，已删除；最终验收核对该路径已不存在（`C:\Users\94733\dsh-native` 不存在）。
- 真实 `~/.dsh` 未被写入（以修改时间核对）：`.credentials.yaml`（2026-12-28T02:48:05Z）、`storages/workspace.json`（2026-12-28T09:22:37Z）、`storages/ui_chat_state.json`（2026-12-21T06:19:02Z）等关键 profile 文件 mtime 未因本轮 UI 隔离验证变化。另见 R-27 与 R-06 的 workspace cleanup 事故。

---

## 3. 已知差异与残余风险（按域）

### 3.1 执行宿主 / 安全 / 网络

| 编号 | 风险/差异 | 现状与证据 | 后续建议 |
|---|---|---|---|
| R-01 | `dsh_exec_tests` 在当前 Medium 令牌缺 `SeSecurityPrivilege` 的 SACL 环境失败 | 多次 ctest 唯一失败项（10 条断言，SACL/`provisionWinSandboxDirectory` 相关）；任务板 task-9/17/23/26 均记录；**最终 HEAD 全量 ctest 唯一失败仍为该 10 条断言**（见 §6）；与本轮新增代码路径无关 | 在具备 SeSecurityPrivilege 的提权/专用验收环境复跑 `dsh_exec_tests`，记录 ACL/skip 结果；不能当作已通过 |
| R-02 | 真实 SSH 网络/SFTP 未运行验证（环境无 sshd） | task-16/22 只有编译与静态/代码路径覆盖；无真实远端连接、密钥/known_hosts、SFTP 权限与失败矩阵实网记录 | 搭建隔离 sshd 做端到端：allowed hosts、hostId 绑定、SFTP 只读根边界/符号链接、错误 hostId 不建连接、冷/未验证 fail-closed、watch unsupported |
| R-03 | 远端世界外层 `run_code` 提权继承保持原会话策略 | task-21 实现本地 world 经 `IExecutionWorld` clone hook 继承外层一次获批提权；远端 host 提权只放行绑定 host，不改变本地 JS 运行时策略；任务板明确真进程隔离不做 | 若产品要求远端世界同等继承，需补充执行世界/提权传播设计并专项验证；当前按残余登记 |
| R-04 | PTC 真进程隔离未做 | DSH-N PTC 是进程内 QuickJS；owner token/临时环境不是独立 Node 子进程隔离；task-21 明确不做、文档记残余 | 如需与上游 Node 子进程级隔离对齐，另立进程化设计（IPC、状态持久化、取消/回收、沙箱边界） |
| R-05 | exec-host 多主机/PTC 路由范围有限 | task-16 明确本轮不做多主机、change_host/list_host/PTC 路由；保留 `ssh://` 会话身份、存量 SSH 会话只读派生当前主机、`ssh_*` 独立不受限 | 后续按设计文档扩展并补 V13/V14/V17 矩阵与真实 SSH 端到端 |
| R-06 | workspace cleanup 事故（操作风险） | workspace 子代理曾误启动未带 `--dsh-home` 的 `dsh_desktop.exe`，随后被终止；可能访问默认 profile，**不能保证零读取**。未发现文件改写证据，但不能证明未读取 | 在最终验收记录中保留事故说明；如需合规确认，检查默认 profile 最近访问/日志；后续启动桌面强制隔离参数或加启动守卫（不在本任务改源码） |

### 3.2 运行时 / PTC / 提示词

| 编号 | 风险/差异 | 现状与证据 | 后续建议 |
|---|---|---|---|
| R-07 | `toolOrder` 未实现 | task-19 将其列为条件项，task-21 按 lead 裁决「仅当共享 upstream 预设实际携带时」；lead 确认当前未实现；DSH-N 无 toolOrder 配置校验/排序/实时读取 | 若上游预设或用户需要，补齐加载校验（重复名/缺失 unlisted 标记）、实时读取与非法保持上次有效顺序，并加测试 |
| R-08 | 队列恢复无 RPC 表面 | task-21 实现进程内 `AgentLoop::wake`/`SessionTurnPump::resumeQueue` 与 InputBar 继续队列；DSH-N 无 session controller RPC，故未新增 `session/resumeQueue` 端点/权限 | 若未来提供远程/多客户端接口，按上游契约补 RPC/权限/错误码 `session/queue-empty` 等 |
| R-09 | QuickJS 真实插件运行与 Release UI 端到端未做 | 任务板中插件契约/测试与中间树编译有记录，但未在真实第三方插件运行时或 Release 桌面端走完整端到端；task-25 CUA 渐进披露/扩展注册还需真实插件验证；最终验收未覆盖 | 后续安排：Release 桌面 + 真实/探针插件（CUA registerExtension、directoryFlow owner props、MCP 导入等）端到端与退出/重启/持久化检查 |
| R-10 | （已闭环）最终 HEAD 全量构建/ctest/上游互读抽查 | 最终 HEAD `098ccdc`：clean-first 全量 Release 构建 exit 0（1,347 目标）；全量 ctest 24/25（唯一失败 R-01）；上游 workspace v3 / schedule v3 / session v4 互读均 `UPSTREAM_READ_OK`；详见 §4/§6 | 无需重跑；后续仅按 R-01 等环境项复验 |

### 3.3 存储 / 搜索 / 日程

| 编号 | 风险/差异 | 现状与证据 | 后续建议 |
|---|---|---|---|
| R-11 | sessionSearch 仅内存索引，无 SQLite 落盘/后台预热 | task-15 明确 P2 落盘 SQLite 与后台预热未实现；provider 由工具/侧栏 continuation 驱动；task-15 残余已记录 | 若大库/冷启动延迟成为问题，补 SQLite writer/searcher 或预热线程；当前确保调用方处理 `complete/hasMore/progress` |
| R-12 | sessionSearch 侧栏评分/排序为近似 | 本地元数据仍用原 4 档模糊分数；远程命中按 provider 序合并，未完整复刻上游 local tier 重排；无真实窗口视觉截图验证（仅模型/服务单测） | 后续做真实侧栏搜索视觉/交互抽查；如需严格对齐上游补 local tier 重排与视觉回归 |
| R-13 | schedule v3 行为/字节差异与 UI 未实机验收 | 最终 HEAD 隔离 schedule v3 夹具已由上游 `dsh-schedule` 0.4.0-rc.1 的 `JsonStorageBackend` + `tasks.valueSchema` 读取校验成功（1 行）；task-9 已记录 load 后 adopt 时机早于上游、写操作整体规范化旧行非字节保持；UI 仅编译/静态，未实跑真实日程 UI | 补真实日程 UI 操作/重启/时区触发验收；如要求旧行字节级保留，按行写回 |
| R-14 | workspace v3/环境跟随仅中间树回归 | 最终 HEAD 隔离 workspace v3 夹具已由上游 `dsh-workspace` 0.4.0-rc.1 读取并校验（global + workspaces/environments 共 2 行）；task-12/14 提交含 `agent_tests` 断言但无独立任务板运行日志；真实 Documents 初始化、CLI/ACP/SDK 环境跟随、旧 v2→v3 迁移的端到端未在最终验收覆盖 | 在隔离 home 补 v2→v3 迁移/首启/多文件夹/附加目录授权端到端 |
### 3.4 UI / 桌面 / CUA

| 编号 | 风险/差异 | 现状与证据 | 后续建议 |
|---|---|---|---|
| R-15 | `dsh_cua_tests` 真实桌面前台环境偶发失败/挂起 | task-23 首次 ctest 因真实桌面前台/charmap 环境失败（同轮 CUA FOREGROUND_DENIED/STALE_SNAPSHOT），关闭隔离测试窗口后单独重跑 1/1 PASS；task-25 追加证据：非活动桌面下旧断言 `FOREGROUND_REQUIRED` 失败，新语义 `SYSTEM_INPUT_APPROVED`+`FOREGROUND_DENIED`，已由 `08ebf4b` 修正 `tests/plugin/cua_tests.cpp`；task-28 全量 ctest 并行时 cua 环境失败、单跑通过；**最终 HEAD 全量 ctest 中 `dsh_cua_tests` 直接通过（7.29s，未触发单跑）** | 环境敏感残余保留；建议在干净、已解锁、无其他前台抢占的桌面再复验，必要时重复多次并记录失败日志 |
| R-16 | Markdown 选区残余（2026-12-29 补记：②③④ 已闭环，①⑤⑥ 仍开放，见 §7.2） | task-23 记录：① 用户气泡/详情全局 Text 鼠标拖选未 GUI 实测（CUA 前台被拒、子代理不能系统输入），仅模型切片断言+代码覆盖；② RichText skill token 分支未注册选区；③ CodeBlock/单图片段落/块级公式不进扁平 entry，真实 UI 无法单独划选（直接调用 rangeToMarkdown 已覆盖）；④ elcpp 内部高亮无公共清除 API，视觉高亮可能残留；⑤ 隔离桌面剪贴板无法由 shell 读取，Copy 仅通过 chip 持久化全文核对；⑥ 侧边对话按钮未 GUI 验证（隔离 config 关闭 sidechat） | 干净桌面前台人工/系统输入复验拖选、剪贴板粘贴、侧边对话；后续评估 RichText/CodeBlock 选区支持与高亮清除 API；在文档保留残余 |
| R-17 | 侧栏后台标签页与侧栏外拖放（2026-12-29 补记：已闭环，见 §7.1） | task-5/task-20 列为能力；task-20 明确 DSH-N 无 `TabOpenMode`/`background-lazy`/`background-eager`/`drop-outside`，新标签一律前台挂载；`dock_workbench_tabs.cpp` 立即 activate；跨仓库需改 elcpp DockModel/DockSpace；**task-29 未包含此项，最终仍明确未做** | 另立 elcpp+DSH-N 联合任务：openContent openMode/不激活插入、onDropOutside、lazy/eager 生命周期、焦点/保留策略与回归；不在本验收中声称完成 |
| R-18 | task-17/task-23 隔离证据目录暂留 | `Z:\TEMP\dshn-task17-2019`、`Z:\TEMP\task23-shots`（以及 `Z:\TEMP\task27-shots`、`Z:\TEMP\task29-shots`）已在收尾时由 lead 清理 | 已闭环；历史截图不在本仓 |
| R-19 | 未完成功能项：sidebar 后台标签页与侧栏外拖放（2026-12-29 补记：已闭环，见 §7.1） | 最终交付状态：task-27（`aaf39a3` + elcpp `77f12ce`）、task-29（`098ccdc`）已完成并补录；task-24/28 已交付；仅 sidebar 后台标签/拖放未做（需 elcpp，见 R-17） | 另立 elcpp+DSH-N 联合任务；本版本不声称完成 |
| R-24 | task-24 Antigravity UI 验证有限与收尾清理中断 | 全量构建/`dsh_connectors_tests`/`dsh_config_cred_bom_tests` 5 cases/140 checks 通过；但 Antigravity UI 分段滑块真实宽度/切换与端到端导入未充分验证；ecosystem 子代理收尾清理因 `ATTACHMENT_NOT_FOUND` 中断，提交与清理已完成（无残留进程、工作树干净）；最终验收未覆盖该 UI | 后续补真实 Antigravity UI 导入、滑块宽度/切换、MCP 合并与重启持久化；收尾避免依赖附件环境 |
| R-25 | task-28 宿主设置路由/提示残余 | 脚本 `dsh.host.openSettings` 无 section 参数；`plugin_dev_tools` 的 hostApiMethods/预设提示未列出新路由 | 补 section 参数/文档/预设提示与工具发现测试 |
| R-26 | task-29 插件工作区五项残余 | ① `>10` 折叠未做；② Connectors 逐条统一 section 详情未做；③ 第三方 tab 未接入；④ 选择持久化仅内存态；⑤ 搜索未折音。最终 HEAD 构建/全量 ctest 通过，但上述 UI 行为未覆盖 | 后续迭代按五项逐项补齐并做隔离 GUI 回归 |
| R-27 | UI 隔离验证误建默认目录披露 | UI 子代理在隔离验证中误创建 `C:\Users\94733\dsh-native\storages` 两个临时目录，已删除；真实 `~/.dsh` 未被写入（以修改时间核对）；最终验收核对该路径不存在 | 后续隔离验证启动脚本显式 `--dsh-home` 并加防呆守卫，避免组件回退使用默认 profile 路径 |
| R-28 | 深隔离 TEMP 路径下子代理会话创建失败观察（未根因定位） | 验收使用深层 TEMP `Z:\TEMP\dshn-final-accept-20261229\ctest_tmp`（补全环境后）时，`dsh_plugin_tests` 子代理创建会话返回 `Failed to create temp file for atomic write`；会话日志临时文件全路径正好 260 字符。改用短隔离 TEMP `Z:\TEMP\dshn_fa_tmp` 后同一二进制全量通过 24/25（见 §6 执行说明） | 后续用 ≥260 字符路径专项检查 `writeFileAtomic`/长路径处理；标准短路径验收不据此判产品失败 |

### 3.5 凭据恢复与桌面恢复

| 编号 | 风险/差异 | 现状与证据 | 后续建议 |
|---|---|---|---|
| R-20 | 凭据严格校验仅启动 inspect/新 API，旧宽松读取保留 | 任务板 task-26：原读取路径未收紧，因既有 `tests/agent/ssh_xlsx_tests.cpp` 仍期望旧非法/空值文档可读；严格分类仅用于桌面启动 `inspectDocument` 与新增 API | 记为与上游「provider 拒绝即启动失败」的差异；若要求彻底严格化，需评估并更新旧测试与读取调用方后另立任务 |
| R-21 | 凭据一次性提示为 sidebar toast，非欢迎页内条目 | task-26：`announceCredentialsReset` 在主窗首帧显示 8 语种 toast，8000ms 自动消失、不持久化；已验证可见性与自动消失、普通重启无 toast；与上游欢迎页 WelcomeNotice 持久条目不同 | lead 已接受该差异；如产品要求欢迎页内提示，再在 Welcome Hero/state 中实现持久条目并补视觉验收 |
| R-22 | 非 Windows 凭据重置重启不支持（既有平台限制） | `fatal_recovery.cpp` 非 Windows `relaunchProcess` 仍抛错（既有行为）；凭据重置成功但 relaunch 失败会进入恢复失败模式；Windows 已实测重置/重试/提示 | lead 已接受 Windows 重启行为；非 Windows 若要支持，需补平台 relaunch 实现与测试 |
| R-23 | 凭据提示生命周期与多实例/更新交接 | `--credentials-reset` 仅当前进程解析，恢复/崩溃重启与更新交接默认剥离；8 秒 toast 可能被启动加载延迟/用户错过（不持久化）；多实例下仅隔离 home 测试；最终验收未重跑 GUI 全链路 | 如需要更强提示，可改为欢迎页持久条目；后续在隔离 home 复跑重置→重启→普通重启链 |

---

## 4. 验证矩阵（最终验收结果与历史证据）

图例：✅ 最终 HEAD 已验证；⚠️ 已做但存在环境/范围限制；❌ 未做/已知失败；⏳ 未验证。带「中间树/历史」标注者为历史证据，不替代最终 HEAD。

| 验证项 | 方式/命令 | 已有证据与范围 | 状态 |
|---|---|---|---|
| **最终 HEAD clean-first 全量 Release 构建** | VS18 `vcvars64.bat`；`cmake --build build --clean-first --parallel` | **exit 0**；`.ninja_log` 本轮记录 **1,347 个目标**（含 27 个 `.exe`），该轮总耗时 479,282 ms；`build.exit=0`；`build.log` 因重定向缓冲为空（§6 备注） | ✅ 最终验收 |
| **最终 HEAD 全量 ctest（隔离）** | `ctest --test-dir build --output-on-failure --timeout 180`；完整 Windows env；`DSH_HOME=Z:\TEMP\dshn_fa_home`、`TEMP/TMP=Z:\TEMP\dshn_fa_tmp` | **24/25** 通过（41.53s，ctest exit 8）；唯一失败 `dsh_exec_tests`（10 条 SACL 断言）；`dsh_cua_tests` **7.29s PASS**；`dsh_plugin_tests` PASS；其余 23 项通过 | ✅（唯一失败为 R-01 已知环境权限项） |
| **最终 HEAD compat 回归** | `ctest --test-dir build -L compat --output-on-failure` | **3/3** 通过：`dsh_compat_tests`、`dsh_config_cred_bom_tests`、`dsh_account_tests` | ✅ 最终验收 |
| **最终 HEAD 版本串与插件测试抽查** | 隔离 cwd/DSH_HOME 下 `dsh_cli --version`；静态检查 4 处回落串/CMake/README；`git grep -i engines -- tests`；全量 ctest 中的 plugin/compat 套件 | 输出 `dsh-cli 0.4.0-rc.1 (DSH-N native C++20)`，exit 0；`DSH_APP_VERSION` 由 CMake `0.4.0`+`rc.1` 注入；4 处源回落串 `src/account/client_identity.h`、`src/compat/ds_session_log_slice.cpp`、`src/plugin/builtins/official_connectors_catalog.cpp`、`src/plugin/builtins/plugin_market_plugin.cpp` 均为 `0.4.0-rc.1`；`tests` 未发现 `engines` 专用用例；`dsh_plugin_tests` 通过、`dsh_compat_tests` 通过 | ✅（静态+相关套件；无专用 engines 用例） |
| **上游互读：workspace v3** | 上游 `dsh-workspace` 0.4.0-rc.1 的 `workspaceDomainSpec`/`workspaceDomainState` + `JsonStorageBackend` 读取 DSH-N 隔离夹具 | `UPSTREAM_READ_OK workspace v3 rows=2 tables=workspaces,environments`；global 与 workspaces/environments 各记录 schema 校验通过；夹具由 `dsh_cli --write-compat-fixture` 生成 | ✅ 最终验收 |
| **上游互读：schedule v3** | 上游 `dsh-schedule` 0.4.0-rc.1 的 `scheduleDomain` + `tasks.valueSchema` + `JsonStorageBackend` 读取 DSH-N 隔离夹具 | `UPSTREAM_READ_OK schedule v3 rows=1 tables=tasks`；夹具由 DSH-N `ScheduleService::createTyped` 生成（临时 helper 链接 built libs） | ✅ 最终验收 |
| **上游互读：session v4** | 上游 `dsh-session-persistence-jsonl` 0.4.0-rc.1 的 `JsonlSessionPersistence.readStoredLog` 读取 DSH-N 夹具 | `UPSTREAM_READ_OK session v4 id=sess-from-dsh-n events=22 inherited=0 status=current` | ✅ 最终验收 |
| task-27 输入候选刷新与引用图标 | DSH-N `aaf39a3` + elcpp `77f12ce`；中间树全量构建/定向测试/隔离 GUI | 时间线：全量构建成功、定向测试通过、全量 CTest 24/25（仅 exec SACL）、slash/@/+ 图标与刷新高亮保持实测、两仓干净；**最终 HEAD 全量构建/ctest 复核通过** | ✅ completed |
| task-29 插件已安装工作区改版 | `098ccdc`；中间树全量构建/定向测试/隔离 GUI 15 张截图 | 时间线：构建成功、定向测试通过、全量 CTest 24/25（仅 exec SACL）、覆盖欢迎/搜索/Connectors/返回/窄栏/深浅色；**最终 HEAD 构建/ctest 复核通过**；五项残余见 R-26 | ✅（带五项残余） |
| task-24 构建/测试 | 中间树全量构建；`dsh_connectors_tests`；`dsh_config_cred_bom_tests` | 全量构建成功；connectors PASS；config_cred_bom 5 cases/140 checks PASS；最终 HEAD 全量 ctest 中两项均 PASS；Antigravity UI 分段滑块切换/端到端导入未充分验证 | ✅（自动测试）；UI ⏳；R-24 |
| task-28 构建/测试 | 中间树全量构建 196 目标；`dsh_plugin_tests`；`dsh_interaction_gate_tests`；全量 ctest | 196 目标通过；plugin 7/7；interaction 8 cases/88 checks；全量 23/25（exec 既有 + 并行 cua 环境失败，cua 单跑通过）；最终 HEAD plugin/interaction 在全量 ctest 通过；`dsh.host.openSettings` 无 section/提示未列新路由残余 | ✅（自动测试）；R-25 |
| task-23 构建/定向/ctest/GUI | 中间树 Release build；projector/interaction；ctest；隔离 GUI | 构建成功；projector PASS；interaction 7 cases/78 checks；ctest 首次 23/25（exec SACL + cua 环境），单跑 cua PASS；GUI 引用/chip/持久化记录；最终 HEAD 全量 ctest 通过（cua 直接 PASS） | ✅（历史+最终回归）；R-16 |
| task-25 CUA | `a021944`、`08ebf4b`；中间树测试与断言修正 | 任务板历史通过；最终 HEAD 全量 ctest 中 CUA 相关套件（`dsh_cua_tests`、`dsh_cua_consent_state_tests`、`dsh_cua_ptc_bridge_tests`）均通过 | ✅（自动测试）；前台敏感 R-15 |
| task-26 中间树 compat/全量 ctest/GUI | 中间树 reconfigure + build；`ctest -L compat`；全量 ctest；隔离 GUI 全链路 | compat 3/3；全量 24/25（10 SACL）；GUI 面板/显示文件/取消与 Esc/确认/备份/重启/toast/Retry/合法空 BOM 记录；最终 HEAD compat 3/3、全量 24/25 复核 | ✅（中间树 GUI；最终 HEAD 构建/测试复核）；R-20/R-21/R-22 |
| 中间树全量 Release 构建（历史） | VS18 vcvars64 + Ninja + Release（task-26 窗口等） | 374 目标通过（历史中间树）；早于最终数提交，仅作历史，不替代 §6 最终 HEAD 构建 | ✅ 历史 |
| task-9 schedule 构建/ctest/互读（历史） | 中间树 build + ctest + 上游 schema/JsonStorageBackend | 全构建通过；24/25（exec SACL）；9 导出通过、reverse/roundtrip 通过；最终 HEAD 上游 schedule v3 互读已复核 | ✅ 历史；最终互读 ✅ |
| task-17 全量构建/定向 CTest/GUI（历史） | VS18 Release；定向 5/5；隔离 GUI 两态 | 构建成功；定向 5/5；全量 24/25（exec SACL）；GUI 两态/恶意 intent/读写证据；证据目录 `Z:\TEMP\dshn-task17-2019` 已清理 | ✅ 历史；R-18 已闭环 |
| task-17 surface 构建/类型检查（历史） | Node v24.19 `node res/surface/build.mjs`；TS 6.0.3 strict | surface.html 283443 bytes；0 诊断；字节含 `$owner:` | ✅ 历史 |
| task-13/15 会话上游互读（历史） | 上游 rc.1 session-persistence-jsonl 读取 DSH-N 语料 | task-13 记录 `UPSTREAM_READ_OK`（parent/fork/deleted）；最终 HEAD 单夹具 session v4 22 事件再次通过 | ✅ 历史 + 最终 |
| 上游 workspace v3 双向互读 | 上游 workspace schema + JsonStorageBackend；DSH-N 隔离夹具 | task-12 仅规划、此前无运行记录；最终 HEAD 正向读取校验通过（2 行）；反向 DSH-N 写回未在最终验收执行 | ✅ 正向最终验收；反向未做 |
| 凭据恢复隔离 GUI 全链路（历史） | 隔离 `--dsh-home` + 损坏/合法/空/BOM，锁定 Retry，截图 | task-26 面板/显示文件/取消与 Esc/确认/备份/重启参数/toast/普通重启无 toast/Retry/合法空 BOM 记录；未在最终 HEAD 重跑 GUI 全链路 | ✅ 历史；最终构建/测试并发通过 |
| `dsh_exec_tests` 提权复验 | 高完整性/Admin（拥有 SeSecurityPrivilege）环境运行 | 最终 HEAD 当前 Medium 环境 10 条 SACL 断言失败；未提权复验 | ❌ 已知环境失败；⏳ 提权复验（R-01） |
| `dsh_cua_tests` 干净桌面复验 | 干净、解锁、无前台抢占桌面单独运行 | 最终 HEAD 全量 ctest 直接通过（7.29s）；历史 task-23/28 环境失败与 task-25 新语义修正见 R-15；环境敏感性仍在 | ⚠️ 自动测试 ✅；环境敏感 R-15 |
| QuickJS 真实插件运行 / Release UI 端到端 | Release 桌面 + 真实/探针插件加载、UI 操作与重启 | 仅分散在 task-17/25 的组件/界面探针证据；未做完整端到端 | ⏳ 未做（R-09） |
| 真实 SSH 网络/SFTP | 真实 sshd + 隔离 home + 真实密钥/known_hosts | 环境无 sshd；仅编译/静态/单测 | ⏳ 未验证（R-02） |
| PTC 真进程隔离 | 独立进程隔离设计/验证 | task-21 明确不做，仅进程内 QuickJS | ❌ 未做（R-04） |
| sidebar 后台标签/拖放 | elcpp DockModel/DockSpace + DSH-N lazy/eager/openMode/dropOutside | 原基线未实现；2026-12-29 补记：已实现并验证，见 §7.1 | ✅ 已闭环（原 ❌ R-17/R-19） |
| **最终 HEAD 全量验收** | clean-first Release build + 隔离全量 ctest + compat + CLI 版本 + 上游三类互读 | 构建 exit 0；ctest 24/25（仅 R-01）；版本 `0.4.0-rc.1`；上游 workspace/schedule/session v4 全部 `UPSTREAM_READ_OK`；文档补录完成 | ✅ **带残余通过**（§6） |

---

## 5. 未完成事项与后续建议

### 5.1 未完成/待收敛事项

> 2026-12-29 补记：sidebar 后台标签/拖放与 Markdown 块级选区/清除 API 已在后续提交闭环或部分闭环（见 §7），以下清单与残余表保留原 `098ccdc` 基线状态；其余项的最新状态以 §3/§7 为准。

1. **未完成功能项**：**task-27、task-29 已完成**并补录（见 §2）；**sidebar 后台标签页与侧栏外拖放未做**（需 elcpp 跨仓库，见 R-17/R-19），是本版本唯一未完成的独立功能项。task-29 自身五项残余见 R-26（`>10` 折叠、Connectors 逐条统一 section 详情、第三方 tab 未接入、选择持久化仅内存态、搜索未折音）。task-24/28 已交付，残余见 R-24/R-25。
2. **最终 HEAD 全量验收**：**已完成**。最终 HEAD `098ccdc` 上 clean-first Release 构建 exit 0（1,347 目标）；隔离全量 ctest 24/25（唯一失败为既有 `dsh_exec_tests` SACL 环境权限项）；compat 3/3；版本串 `0.4.0-rc.1`；上游 workspace v3/schedule v3/session v4 互读全部 `UPSTREAM_READ_OK`。历史中间树证据保留，但不替代本次结果。
3. **提权复验 `dsh_exec_tests`**：需 SeSecurityPrivilege 的高完整性验收环境；当前 Medium 环境 10 条 SACL 断言失败未解决，不能当作已通过（R-01）。
4. **`dsh_cua_tests` 环境敏感**：最终 HEAD 全量 ctest 中直接通过（7.29s，未单跑）；历史 task-23/28 曾因真实桌面前台环境失败，task-25 已由 `08ebf4b` 对齐隐式激活失败新语义。仍建议在干净、解锁、无前台抢占的桌面复验（R-15）。
5. **真实 SSH/SFTP 端到端**：无 sshd，最终 `dsh_ssh_xlsx_tests` 仅单测通过；真实远端连接、allowed hosts、hostId、SFTP 只读/边界/fail-closed 未验证（R-02）。
6. **QuickJS 真实插件运行与 Release UI 端到端**：未做完整端到端；仅有 task-17/25 等组件/探针证据（R-09）。
7. **功能范围项**：PTC 真进程隔离（R-04）、toolOrder（R-07）、sidebar 后台标签/拖放（R-17/R-19）、sessionSearch SQLite 落盘/后台预热（R-11）、schedule 真实 UI（R-13）、workspace v2→v3 与 CLI/ACP/SDK 环境端到端（R-14）、Markdown 选区残余（R-16）、task-29 五项（R-26）、Antigravity UI（R-24）、设置路由/提示（R-25）按产品取舍后续处理。
8. **凭据设计差异**：严格校验仅启动/新 API、toast 非欢迎页持久条目、非 Windows 重启不支持均已由 lead 接受为差异；最终 HEAD compat/全量 ctest 通过，但未在最终 HEAD 重跑 GUI 全链路（R-20/R-21/R-22）。
9. **证据目录/披露**：`Z:\TEMP\dshn-task17-2019`、`Z:\TEMP\task23-shots`、`Z:\TEMP\task27-shots`、`Z:\TEMP\task29-shots` 已在收尾时由 lead 清理（R-18 已闭环）；workspace cleanup 事故保留登记（R-06）；UI 误建 `C:\Users\94733\dsh-native\storages` 两个临时目录已删除，真实 `~/.dsh` 未被写入（以修改时间核对，R-27）。
10. **task-24/task-28 残余**：Antigravity UI 分段滑块真实宽度/切换与端到端导入未充分验证（R-24）；task-28 脚本 `dsh.host.openSettings` 无 section 参数、`plugin_dev_tools` 的 hostApiMethods/预设提示未列新路由（R-25）。
11. **验收执行观察**：深层隔离 TEMP 路径（会话日志临时文件 260 字符）下 `dsh_plugin_tests` 子代理会话创建失败；改用短隔离 TEMP 后全量通过（R-28），根因未继续定位；此外 `tests` 中未找到插件 `engines` 专用用例，建议补专项测试。

### 5.2 后续建议（按优先级）

1. **验收后续**：最终验收已以「带残余通过」完成；后续首要处理 R-01 提权复验，不为本次交付引入新改动。
2. **高优先级验证**：`dsh_exec_tests` 提权环境复验；`dsh_cua_tests` 干净桌面多轮复验；task-29 五项残余与 sidebar 跨仓库改造；Antigravity UI 分段滑块/端到端导入复验；task-23 Markdown 选区前台/剪贴板/侧边对话复验；凭据恢复隔离 GUI 回归（R-20..R-22）。
3. **中优先级验证**：真实 SSH/SFTP 隔离 sshd；QuickJS 探针/真实插件端到端与 Release UI E2E；schedule 真实 UI 操作/重启/时区触发；workspace v2→v3 迁移/首启/多文件夹/环境跟随；为 `engines` 版本兼容补专用单元测试；用 ≥260 字符路径专项检查原子写入（R-28）。
4. **后续迭代设计**：PTC 真进程隔离、toolOrder、sidebar 后台标签/拖放（先 elcpp）、sessionSearch SQLite/预热、Markdown 选区增强、欢迎页凭据持久提示。
5. **流程改进**：隔离桌面/测试必须显式 `--dsh-home` 或隔离 `DSH_HOME`/`TEMP`，并在启动脚本/测试守卫中防呆；避免再次发生 workspace cleanup/误建默认目录；临时目录记录路径并在复核后清理。

---

## 6. 最终验收填写区（2026-12-29 已填）

| 项目 | 结果 |
|---|---|
| 最终 HEAD | `098ccdc7b023c598a2f24db1b791e14be9fe5a22`（`098ccdc`）；`git rev-list --count 4e30ce7..HEAD` = **37**；`git status` 干净；未 push；elcpp HEAD `77f12cea72dd1499f013908d4c3b6ad22a1161b9`（`77f12ce`），工作树干净 |
| 验收日期/验收人 | 2026-12-29（Asia/Shanghai） / release（按 lead 最终验收命令执行） |
| Reconfigure 环境 | build 目录既有配置：VS18 Community `cl.exe 14.52.37025`、Ninja、Release；`vcvars64.bat`；`CMakeCache.txt`/`build.ninja` 已存在，未重新 configure，直接 clean-first 全量重建 |
| 全量 Release 构建 | `vcvars64.bat` → `cmake --build build --clean-first --parallel`；**exit 0**；`.ninja_log` 本轮 **1,347 个目标**（含 27 个 `.exe`），该轮总耗时 479,282 ms；`build.exit=0`。备注：`build.log` 为 0 字节（cmd 重定向缓冲未落盘），目标数/完成度由 `.ninja_log` 本轮增量与 build 下 1,286 个文件更新核对；以 exit 0 和产物为准确认构建成功 |
| `ctest -L compat` | **3/3 通过**：`dsh_compat_tests`、`dsh_config_cred_bom_tests`、`dsh_account_tests`（0.98s） |
| 全量 ctest | `ctest --test-dir build --output-on-failure --timeout 180`（完整 Windows env；`DSH_HOME=Z:\TEMP\dshn_fa_home`，`TEMP/TMP=Z:\TEMP\dshn_fa_tmp`）：**24/25**，41.53s，ctest exit 8；唯一失败 `dsh_exec_tests`（10 条 SACL 断言）；`dsh_cua_tests` **7.29s PASS**（无需单跑）；`dsh_plugin_tests` PASS |
| 版本串抽查 | `dsh_cli` main 不解析 `--dsh-home`；在隔离 cwd `Z:\TEMP\dshn_fa_home` + `DSH_HOME`/`TEMP` 环境下运行 `dsh_cli --version` → `dsh-cli 0.4.0-rc.1 (DSH-N native C++20)`，exit 0。4 处源回落串均为 `0.4.0-rc.1`（`client_identity.h`、`ds_session_log_slice.cpp`、`official_connectors_catalog.cpp`、`plugin_market_plugin.cpp`）；CMake `project VERSION 0.4.0` + prerelease `rc.1`；README 中英为 `0.4.0-rc.1`。`tests` 未发现 `engines` 专用用例；`dsh_plugin_tests`、`dsh_compat_tests` PASS |
| 上游互读抽查 | 夹具：`dsh_cli --write-compat-fixture Z:\TEMP\dshn_fa_fixture`（22 events；含 `storages/workspace.json` v3 与 `session.v4.jsonl.zstd`）+ 临时 helper `gen_schedule_fixture.exe`（链接 built DSH-N libs，调用 `ScheduleService::createTyped`）生成 `storages/schedule.json` v3；上游真实库脚本 `node check_upstream.mjs Z:\TEMP\dshn_fa_fixture` 输出：`UPSTREAM_READ_OK workspace v3 rows=2 tables=workspaces,environments`、`UPSTREAM_READ_OK schedule v3 rows=1 tables=tasks`、`UPSTREAM_READ_OK session v4 id=sess-from-dsh-n events=22 inherited=0 status=current`。夹具/脚本/临时目录已清理 |
| 最终遗留失败/未验证项 | 失败：`dsh_exec_tests` 10 条 SACL 断言（R-01）。未验证/未做：真实 SSH/SFTP（R-02）、PTC 真进程隔离（R-04）、toolOrder（R-07）、QuickJS 真实插件/Release UI E2E（R-09）、sessionSearch SQLite/预热（R-11）、Markdown 选区残余（R-16）、sidebar 后台标签/拖放（R-17/R-19）、task-29 五项（R-26）、Antigravity UI/设置路由残余（R-24/R-25）、schedule 真实 UI（R-13）、workspace v2→v3/CLI 环境端到端（R-14）。环境敏感：`dsh_cua_tests`（R-15，本轮通过）。披露：R-06/R-27/R-28 |
| 验收结论 | **带残余通过**。最终 HEAD clean-first 全量 Release 构建成功；全量 ctest 24/25（唯一失败为既有 SeSecurityPrivilege/SACL 环境权限项）；compat 3/3；版本 `0.4.0-rc.1`；上游 workspace v3 / schedule v3 / session v4 三类互读全部成功。未发现新增阻断缺陷；残余/未验证项以 R-01..R-28 登记，不宣称全部测试通过。 |

**验收执行说明**：

1. 初次 ctest 由 `run_code` 以空 `process.env` 启动，子测试缺 `USERPROFILE`/`PATH`，造成 `dsh_plugin_tests` 与 `dsh_session_panel_rules_tests` 假失败；补全 Windows 环境后复跑排除。
2. 深层隔离 TEMP 下 `dsh_plugin_tests` 子代理会话临时文件全路径达 260 字符，报 `Failed to create temp file for atomic write`（R-28）；改用短隔离 TEMP `Z:\TEMP\dshn_fa_tmp` 后同一 HEAD/同一二进制全量 24/25。最终验收结论以短隔离 TEMP 结果为准。
3. `dsh_cua_tests` 在最终全量 ctest 中直接通过（7.29s），未触发单跑复验。
4. 本次临时目录 `Z:\TEMP\dshn-final-accept-20261229`、`Z:\TEMP\dshn_fa_tmp`、`Z:\TEMP\dshn_fa_home`、`Z:\TEMP\dshn_fa_fixture` 在补录后清理；任务板暂留证据 `Z:\TEMP\dshn-task17-2019`、`Z:\TEMP\task23-shots` 亦已由 lead 清理。

---

*本文为本地最终验收版（2026-12-29），`docs/reports/` 被 `.gitignore` 忽略，不入库；最终验收结论以 §6 与 lead 时间线记录为准。*

---

## 7. 验收补记（2026-12-29，elcpp 升级与 DSH-N 配套后）

- 补记范围：记录 `098ccdc` 验收之后的新提交与验证。§1–§6 保留为原基线；其中「sidebar 后台标签/拖放未做」等描述以本节为准。
- 当前 HEAD：DSH-N `f4bbf80`（`fix(ui): 后台会话恢复不再预物化文件并补发未启动的异步重载`）；elcpp `5ba1440`；两仓工作树干净、未 push。
- 相关提交：
  - elcpp：`b724bb2`（Markdown 拆分源登记）、`38654b1`（A 线 Dock）、`6a9940c`（B 线选区/引用）、`5ba1440`（审查修复）。
  - DSH-N：`00d645c`（A 线配套）、`8c08fe2`（B 线配套）、`f4bbf80`（审查修复）。
- 最新验证（详见 `docs/reports/2026-12-29-ecpp-upgrade-verify.md` 与 `docs/reports/ecpp-upgrade-evidence/`）：
  - DSH-N 全量 Release 构建 exit 0；隔离全量 ctest **25/25 通过**（多次复跑，修复后 42.53s/56.64s；`dsh_exec_tests` 本次通过）。
  - elcpp `el_demo` 构建成功并同步 `dist/win-x64/demo/el_demo.exe`；真实鼠标验证代码块/公式/图片整块选区与混合选区、RichText 回调与跨层互斥、drop-outside 接受(true)/拒绝(false)（修复后再次实测）。
  - elcpp 既有目标：`framework_bench`、`ui_kit_test`、`graph_test` 通过；`agent_kit_test` 在 PDF 回退用例失败（`el_pdf` 未被本次改动触及，属既有失败，见 N-04）。
  - 独立审查（Kimi `reviewer-r`）：无阻断项；指出的 1 项重要问题（后台会话预物化 + 全局恢复队列）与 4 项次要已修复并复核通过。

### 7.1 已闭环项

- **R-17 / R-19（sidebar 后台标签页与侧栏外拖放）**：已实现并验证。DockModel 不持久化 openMode；新增 `insertContent`、运行时挂载（`computeTabMounted`）、DockSpace/DockFloatOverlay 挂载、`onDropOutside`（仅根矩形外释放、bool 返回值、先于 detach/no-op）；DSH-N 侧栏「后台打开（懒加载）/后台预加载」、后台不抢焦点、元数据/重型物化分离与恢复延迟物化、drop-outside 对未归档 session tab 切主视图并保留原 tab。限制：DSH-N 桌面端隔离 GUI 的界面级入口、重启懒加载、拖出切主视图未做界面自动化（由 `/W4 /Zs`、干净构建、25 项 ctest 覆盖）；el_demo 的 drag 接受/拒绝已真实鼠标实测（见 N-01）。
- **R-16 部分项**：② RichText 技能标签分支已注册选区站点；③ CodeBlock/MathBlock/仅图片段落整块可选（`wholeBlock=true`，`sourceStart/End` 精确覆盖源文）；④ 公共 `clearSelection(layer)` / `clearAllSelections()` 已添加并接入工具栏清除；DSH-N `quote_markdown` 支持整块源切片。
- **R-18**：原临时证据目录已清理；本次证据归档到 `docs/reports/ecpp-upgrade-evidence/`（gitignore，仅本地）。

### 7.2 部分闭环 / 仍开放项

- **R-16 仍开放**：① DSH-N 聊天窗口内用户气泡/详情真实鼠标划选未做界面级自动化复测（RichText 站点已注册并由 elcpp demo 验证互斥）；⑤ 隔离桌面剪贴板回读未验证；⑥ 侧边对话按钮未 GUI 验证。另：整块选区跨越未登记块（表格/Mermaid 等）时采用连续源区间语义（首末 `sourceStart/End` 之间原文），列为待产品确认的设计取舍。
- **N-01**：DSH-N 后台标签/懒恢复/拖出切主视图的界面级自动化（见 §7.1 限制）。
- **N-02**：`ensureDockTabMaterialized` 在 `world_ == nullptr` 时对本地重型 loading 文件首渲染可能多触发一次 `notifyUiChanged`（极低概率，`world_` 就绪后自愈）。
- **N-03**：`demos/demo/content/sections_ai_agent.cpp` 有效代码行约 1148（基线已 1067），超出 1000 行指导线（演示文件）。
- **N-04**：`tools/agent_kit_bench/agent_kit_test.cpp:322` PDF 回退页数断言既有失败（未修）。
- **R-01..R-15、R-20..R-28** 的其余残余与差异保持原登记（其中 R-01/R-15 本次运行未复现；R-20..R-23 仍为已接受差异）。

### 7.3 后续方案

- 剩余功能与验证项的实施方案（优先级、设计、改动点、验收、估算、决策点）见 `docs/reports/2026-12-29-dshn-rc1-remaining-features-plan.md`。

---

*2026-12-29 补记；本文与方案文档均位于 `docs/reports/`（被 gitignore 忽略，仅本地）。*

