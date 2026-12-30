# pi-ai 目录生成器

`generate_provider_catalog.py` 从锁定的 `@earendil-works/pi-ai@1.12.0` 模型数据生成：

- `src/llm/provider_catalog_table.cpp`：DSH-N 内置 provider / model 目录表（两个 raw string 字面量 `kCatalogTablePart1`、`kCatalogTablePart2`）；
- `tools/pi_ai_catalog/pi-ai-1.12.0-changes.json`：相对 DSH-N 1.9.0 快照的机器可读差异，`changed` 覆盖全部实际变化的模型字段；
- `tools/pi_ai_catalog/pi-ai-1.12.0-changes.md`：同一差异的人读摘要。

生成器只依赖 Python 标准库；仓库内目录数据唯一来源是本目录 `inputs/pi-ai-1.12.0/`，基线文件只参与差异计算，不参与目录表输出。

## 重跑与校验

在本机可用打包 Python（也可以换任意 Python 3.11+）：

```powershell
$py = 'C:\Users\94733\.dsh\dsh-runtimes\dsh-primary-runtime\dependencies\python\python.exe'
& $py -B tools/pi_ai_catalog/generate_provider_catalog.py
& $py -B tools/pi_ai_catalog/generate_provider_catalog.py --check
```

生成是确定性的：连续运行两次后三个输出字节不变；`--check` 只重算并比较磁盘文件，一致时打印 `generated files are up to date` 并退出 0，否则列出陈旧文件并退出 1。

运行加 `-B`（或设置 `PYTHONDONTWRITEBYTECODE=1`）可避免生成 `__pycache__`；本目录 `.gitignore` 也忽略 `__pycache__/` 与 `*.py[cod]`，缓存不应入库。

生成后需要重新构建 C++（`dsh_llm` 及其使用者）。生成器不写源码注释以外的任何 C++ 逻辑。

## 固定输入与来源

`inputs/pi-ai-1.12.0/manifest.json` 记录并固定以下信息，生成器在写任何输出前校验哈希与文件集合：

| 项 | 值 / 路径 |
|---|---|
| npm 包 | `@earendil-works/pi-ai@1.12.0` |
| registry integrity | `sha512-JaQvaX24cTrreTFmMI9MvU2ISXCHlUe+S5NYRLhdjXkwpUEwUF8JWhNig3bqcZmQqWVj5Mvx+hMqkeWL28zSMw==` |
| tarball SHA-256 | `dea811d675a96b72d70f757edd5ce9fdd57c314b7faa202ac570d26453289c03`（`earendil-works-pi-ai-1.12.0.tgz`） |
| 模型原始数据 | `inputs/pi-ai-1.12.0/providers-data/*.json`（44 个 provider）+ `.manifest.json` |
| provider data manifest SHA-256 | `2ac370ac3dfcdf1c7207e67865d3d2ab33627806230f81adefbbe6bdf07ed075`（schemaVersion 6，generatedAt `2026-12-25T18:31:49.425Z`） |
| 上游锁定源码 | `https://github.com/deepseek-ai/deepseek-harness` commit `c66d0951286d8351e85186dc50d660ae2703ba4c`（tag `dsh-v0.4.1-alpha.1`）的 `pnpm-lock.yaml` 解析 `@earendil-works/pi-ai@1.12.0`；该 commit 的 `provider-data.generated.ts` 与输入副本内容一致（git blob `b445b1379391d48b5f22f5b4a031a7c735814f2f`） |
| provider 元数据副本 | `inputs/pi-ai-1.12.0/provider-data.generated.ts`，SHA-256 `bebc3125d4b9b9c7ae02a6e7f0625701b56775d56fcd486e39692605b78bcc72` |
| 适配 profile | `inputs/provider-profiles.json`（展示名、认证方式、凭据 env 例外、无聊天模型 provider 的协议回退） |
| 已保存基线 | `inputs/dshn-pi-ai-1.9.0-baseline.json`，SHA-256 `ccb85f91d91a3e6c48c4c382be56ab7606fd233abed56384b3474be53f768ca0`（表字段 + 旧 raw 报告字段） |

上游 `patches/@earendil-works__pi-ai@1.12.0.patch` 只调整 openai-completions 的 Gemini thoughtSignature，不改模型目录数据。
上游 1.12.0 升级指南描述的是 `1.11 → 1.12` 的变更；本仓库的变更清单从 1.9.0 基线按全部模型字段计算（`1703 → 1767`，删除 116 / 新增 180），不直接引用该指南的数量。

### 1.12.0 与升级指南核对

`1.11.0 → 1.12.0` 的原始数据差异已逐项核对：移除 22 个聊天模型条目（Amazon Bedrock 12、Hugging Face 2、OpenCode 与 OpenCode Go 各 1、OpenRouter 4、Vercel AI Gateway 2），11 个模型发生容量下降，`opencode/nemotron-3.5-super-vl-free` 的 `input` 由 `text,image` 变为 `text`。同期还新增 37 个模型、25 个模型发生容量字段变化（含容量上升），这些均由生成器从锁定输入导出，未按指南手工修改。

`provider-profiles.json` 的取值来自 DSH-N 既有目录适配：`display_names` 为 44 家既有展示名（与 1.12 provider 名称核对一致）；`auth_overrides`、`credential_envs_overrides`、`protocol_fallbacks` 为 DSH-N 的认证/凭据策略。其余 provider 字段（env、baseURLEnv、defaultBaseURL、默认协议）来自 1.12 输入。

基线文件由两部分组成：目录表字段取自 DSH-N commit `7c33a5a` 的 `provider_catalog_table.cpp` 与 `provider_catalog.cpp` 尾部（pi-ai 1.9.0 表快照）；`cost` / `inputLimits` 等仅用于变化报告的上游字段取自 `@earendil-works/pi-ai@1.9.0` raw（tarball SHA-256 `dc9c4beb852d9b97cc99a53c9950d6f7d353e30cb2bc55de8690180af66b0b5c`，记录在 `manifest.json` 的 `baseline.raw_source`）。基线只用于差异比较，不作为任何新目录条目的数据来源。

## 目录表映射

表格式由 `src/llm/provider_catalog.cpp` 的 `parseCatalogTable` 消费：provider 行 9 列，模型行 16 列，全部 TAB 分隔。

provider 行：`id display_name protocol default_base_url env_csv base_url_env_csv auth credential_envs_csv model_count`。
模型行：`protocol id name context_window max_tokens input_csv effort_pairs base_url thinking_format prompt_cache_key_mode requires_non_null requires_tools_with_history headers supports_long_cache_retention thinking_config requires_tool_call_id`。

provider 字段：

- `env` / `base_url_env` / `default_base_url`：取 `provider-data.generated.ts`；`provider-data.generated.ts` 的 44 家 env/defaultBaseURL/baseURLEnv 与旧表逐项一致。
- `protocol`：该 provider 所有 `type == chat` 模型 `api` 的众数；无聊天模型的 `typesafe` 回退为 `typesafe-system-one`。
- `auth` / `credential_envs`：默认 `by-protocol` / 与 `env` 相同；例外在 `provider-profiles.json`（Bedrock、Anthropic、Cloudflare、Google Vertex、OpenAI Codex、Google AI Ultra）。
- `display_name`：`provider-profiles.json`。

模型字段（只取 `type == chat`）：

| 表列 | 1.12 输入 | 规则 |
|---|---|---|
| `protocol` | `api` | 原样 |
| `id` / `name` | `id` / `name` | 原样 |
| `context_window` | `contextWindow` | 整数 |
| `max_tokens` | `maxTokens` | 整数 |
| `input_csv` | `input` | `text,image` 等按序逗号连接 |
| `effort_pairs` | `reasoning`, `thinkingLevelMap` | `reasoning=false` 为空；否则从 `off=,minimal=minimal,low=low,medium=medium,high=high` 开始，`thinkingLevelMap` 中 null 删除档位、非 null 覆盖/追加（新键按 map 顺序），再按序以 `level=wire` 逗号连接 |
| `base_url` | `baseUrl` | 可空 |
| `thinking_format` | `compat.thinkingFormat` | 只保留 DSH-N 支持集合 `deepseek,zai,qwen,qwen-chat-template,openrouter`，其余置空 |
| `prompt_cache_key_mode` | `compat.promptCacheKeyMode` | 可空 |
| `requires_non_null` | `compat.requiresNonNullAssistantContent` | 真为 `1`，否则空 |
| `requires_tools_with_history` | `compat.requiresToolsWithToolHistory` | 真为 `1`，否则空 |
| `headers` | `headers` | 保持键顺序，`k: v` 以 `|` 连接 |
| `supports_long_cache_retention` | `compat.supportsLongCacheRetention` | 显式 `false` 为 `0`；缺省 / `true` 为 `1`（沿用 DSH-N 既有语义） |
| `thinking_config` | `compat.thinkingConfig` | 11.0 新增；`level` / `budget` / 空 |
| `requires_tool_call_id` | `compat.requiresToolCallId` | 11.0 新增；`1` / `0` / 空（空表示未声明） |

两张新列由 `src/llm/provider_http.cpp` 消费：`thinkingConfig == level` 时发 `thinkingLevel`，`budget` 时发 `thinkingBudget`（默认预算按 pi-ai `getGoogleBudget`，`thinkingBudgets` 配置覆盖）；`requiresToolCallId` 决定 Gemini `functionCall` / `functionResponse` 是否带规范化 id（非字母数字 `_-` 替为 `_`，截断 64 字符）。未声明的自定义模型仍按 pi-ai 1.12 的模型 ID 启发式回退。

映射规则已用同一生成器的 `map_model` / `reasoning_efforts` 对 `build/verify/pi-ai-1.9.0/package` 的 1.9 raw 数据回放验证：1703 个旧模型 × 12 个旧目录表字段全部与旧表一致（0 mismatch）。`cost` / `inputLimits` / `compat.supportsStrictMode` / `compat.thinkingTokenBudgetField` 不进入目录表，只进入差异报告。

## 差异报告

- `pi-ai-1.12.0-changes.json` 包含：`from` / `to` 计数、`summary`、按 provider 的模型数变化、`removed` / `added` ID、`changed` 逐模型字段 `from` / `to`、`google_compat` 逐模型声明列表。`changed` 覆盖 1.9.0 与 1.12.0 共同模型中所有实际发生变化的模型字段；字段标签沿用上游 JSON 名（`protocol`、`name`、`contextWindow`、`maxTokens`、`input`、`reasoningEfforts`、`thinkingFormat`、`promptCacheKeyMode`、`requiresNonNullAssistantContent`、`requiresToolsWithToolHistory`、`headers`、`supportsLongCacheRetention`、`thinkingConfig`、`requiresToolCallId`、`cost`、`inputLimits`、`supportsStrictMode`、`thinkingTokenBudgetField`）。
- `pi-ai-1.12.0-changes.md` 是摘要：provider 计数表、删除/新增 ID、contextWindow 与 maxTokens 变化表、推理档位变化表、名称变化表、其他字段变化计数、仅报告未同步字段说明、新增 Google compat 汇总。`cost` / `inputLimits` 的完整 `from` / `to` 结构在 JSON 的 `changed[].changes` 中。
- 当前摘要：44 providers，模型 `1703 → 1767`（`-116 / +180`）；`changed` 覆盖 275 个共同模型：`name` 12、`contextWindow` 29、`maxTokens` 59、`reasoningEfforts` 36、`input` 3、`cost` 143、`inputLimits` 3、`compat.supportsStrictMode` 48、`compat.thinkingTokenBudgetField` 14、`compat.thinkingConfig` 48、`compat.requiresToolCallId` 48 个模型变化；`thinkingFormat` / `supportsLongCacheRetention` / `headers` / `requiresNonNullAssistantContent` / `requiresToolsWithToolHistory` / `protocol` / `promptCacheKeyMode` 无变化。
- 仅报告、未同步进目录表的上游字段：`cost`、`inputLimits`、`compat.supportsStrictMode`、`compat.thinkingTokenBudgetField`。DSH-N 的目录表 / 线协议目前不消费它们，因此仍写入报告并在 `summary` 中可见，但不进入 `provider_catalog_table.cpp`；后续若要适配需要单独同步。`name`、`compat.thinkingConfig`、`compat.requiresToolCallId` 已进入目录表并被消费。
- Google 协议 compat 声明共 50 个模型（`google`、`google-vertex` 以及使用 Google wire 协议的 `opencode` / `opencode-go`）：`thinkingConfig` budget 5 / level 45；`requiresToolCallId` true 43 / false 7。
- 删除的模型 ID 不再出现在目录中，也不会自动替换；`modelOverrides` 若仍引用这些 ID，`ProviderRegistry::loadFromConfig` 保留配置、跳过该覆盖、在 `ProviderInfo::diagnostics` 与警告日志中报告，设置页 provider 行显示警告，模型编辑保存与 `AppController::addOrUpdateCustomProvider` 拒绝带失效覆盖的写入。用户从 `cordis.patch.yml` 移除该覆盖即可恢复。
