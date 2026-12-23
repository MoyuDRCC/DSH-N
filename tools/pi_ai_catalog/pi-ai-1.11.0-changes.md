# pi-ai 1.11.0 目录变更（DSH-N 1.9.0 快照 → 1.11.0）

数据来源：`tools/pi_ai_catalog/inputs/pi-ai-1.11.0/`（`@earendil-works/pi-ai@1.11.0`，校验与版本见该目录 `manifest.json`）。
模型总数：1703 → 1752（+49）；provider 数：44 → 44。

机器可读的完整差异见同目录 `pi-ai-1.11.0-changes.json`：`changed` 列出全部发生变化的模型字段（含未进入目录表的 `cost` / `inputLimits` / compat 元数据）；本文件为摘要。

## Provider 模型数

| Provider | 1.9.0 | 1.11.0 | 删除 | 新增 |
|---|---:|---:|---:|---:|
| `amazon-bedrock` | 211 | 215 | 0 | 4 |
| `ant-ling` | 5 | 5 | 0 | 0 |
| `anthropic` | 16 | 18 | 0 | 2 |
| `azure` | 42 | 40 | 6 | 4 |
| `baseten` | 14 | 16 | 0 | 2 |
| `cerebras` | 2 | 3 | 0 | 1 |
| `cloudflare-ai-gateway` | 56 | 50 | 8 | 2 |
| `cloudflare-workers-ai` | 13 | 14 | 0 | 1 |
| `deepseek` | 2 | 2 | 0 | 0 |
| `fireworks` | 45 | 73 | 0 | 28 |
| `github-copilot` | 33 | 30 | 6 | 3 |
| `google` | 24 | 25 | 0 | 1 |
| `google-vertex` | 14 | 14 | 0 | 0 |
| `groq` | 4 | 4 | 0 | 0 |
| `huggingface` | 95 | 94 | 10 | 9 |
| `kimi-coding` | 6 | 6 | 0 | 0 |
| `meta` | 8 | 6 | 2 | 0 |
| `minimax` | 5 | 7 | 0 | 2 |
| `minimax-cn` | 5 | 7 | 0 | 2 |
| `mistral` | 22 | 24 | 0 | 2 |
| `moonshotai` | 6 | 6 | 0 | 0 |
| `moonshotai-cn` | 6 | 6 | 0 | 0 |
| `nvidia` | 12 | 13 | 1 | 2 |
| `openai` | 41 | 39 | 6 | 4 |
| `openai-codex` | 10 | 11 | 0 | 1 |
| `opencode` | 86 | 94 | 4 | 12 |
| `opencode-go` | 31 | 32 | 3 | 4 |
| `openrouter` | 420 | 432 | 18 | 30 |
| `qwen-token-plan` | 19 | 20 | 0 | 1 |
| `qwen-token-plan-cn` | 19 | 20 | 0 | 1 |
| `qwen-token-plan-individual` | 13 | 13 | 0 | 0 |
| `qwen-token-plan-individual-cn` | 13 | 13 | 0 | 0 |
| `radius` | 40 | 41 | 5 | 6 |
| `together` | 23 | 22 | 5 | 4 |
| `typesafe` | 0 | 0 | 0 | 0 |
| `vercel-ai-gateway` | 311 | 310 | 17 | 16 |
| `xai` | 4 | 4 | 0 | 0 |
| `xiaomi` | 3 | 3 | 0 | 0 |
| `xiaomi-token-plan-ams` | 3 | 3 | 0 | 0 |
| `xiaomi-token-plan-cn` | 3 | 3 | 0 | 0 |
| `xiaomi-token-plan-sgp` | 3 | 3 | 0 | 0 |
| `zai` | 8 | 3 | 5 | 0 |
| `zai-coding-cn` | 3 | 3 | 0 | 0 |
| `google-ai-ultra` | 4 | 5 | 0 | 1 |

## 删除的模型 ID

### `azure`（6）

- `gpt-5`
- `gpt-5-mini`
- `gpt-5-nano`
- `gpt-5-pro`
- `o3`
- `o3-pro`

### `cloudflare-ai-gateway`（8）

- `claude-sonnet-4-5`
- `gpt-4.1-nano`
- `gpt-5`
- `gpt-5-mini`
- `gpt-5-nano`
- `o3`
- `o3-mini`
- `o4-mini`

### `github-copilot`（6）

- `claude-fable-5`
- `gemini-3.8-flash`
- `gemini-4-argon`
- `kimi-k3`
- `grok-4.6`
- `mai-code-1.1-flash`

### `huggingface`（10）

- `deepseek-ai/DeepSeek-R1-0528`
- `deepseek-ai/DeepSeek-V3-0324`
- `google/gemma-3-4b-it`
- `inclusionAI/Ling-3.0-flash`
- `inclusionAI/Ling-3.0-flash-VL`
- `meta-llama/Llama-3.2-3B-Instruct`
- `meta-llama/Llama-4-Scout-17B-16E-Instruct`
- `Qwen/Qwen2.5-Coder-32B-Instruct`
- `Qwen/Qwen2.5-VL-72B-Instruct`
- `Qwen/Qwen3.8-Flash-Next`

### `meta`（2）

- `muse-spark-1.2-contributor`
- `muse-spark-1.3-contributor`

### `nvidia`（1）

- `mistralai/mistral-large-4-1t-a52b`

### `openai`（6）

- `gpt-5`
- `gpt-5-mini`
- `gpt-5-nano`
- `gpt-5-pro`
- `o3`
- `o3-pro`

### `opencode`（4）

- `flint-40b-free`
- `seaglass-alpha-free`
- `tidepool-alpha-free`
- `tinsel-alpha-free`

### `opencode-go`（3）

- `muse-ember-1.1-free`
- `muse-spark-1.2-contributor`
- `muse-spark-1.3-contributor`

### `openrouter`（18）

- `~google/gemini-hydrogen-latest`
- `inclusionai/ling-3.0-flash-vl`
- `meta/muse-ember-1.1:free`
- `meta/muse-spark-1.2-contributor`
- `meta/muse-spark-1.3-contributor`
- `openai/gpt-5-mini:batch`
- `openai/gpt-5-nano:batch`
- `openai/gpt-5-pro`
- `openai/gpt-5-pro:batch`
- `openai/gpt-5:batch`
- `openai/o3`
- `openai/o3-pro`
- `openai/o3:batch`
- `particle-ai/particle-1:free`
- `tencent/hy3`
- `z-ai/glm-4.5`
- `z-ai/glm-4.5v`
- `z-ai/glm-5-turbo`

### `radius`（5）

- `balanced`
- `cheap`
- `claude-opus-4-5`
- `gemini-4-argon`
- `precise`

### `together`（5）

- `Qwen/Qwen3.6-Plus`
- `Qwen/Qwen3.7-Max`
- `Qwen/Qwen3.7-Plus`
- `Qwen/Qwen3.8-Flash`
- `Qwen/Qwen4-Max`

### `vercel-ai-gateway`（17）

- `meta/muse-spark-1.2-contributor`
- `meta/muse-spark-1.3-contributor`
- `minimax/minimax-m2.7`
- `moonshotai/kimi-k2`
- `openai/gpt-5-batch`
- `openai/gpt-5-fast`
- `openai/gpt-5-mini-batch`
- `openai/gpt-5-mini-fast`
- `openai/gpt-5-nano-batch`
- `openai/gpt-5-pro`
- `openai/gpt-5-pro-batch`
- `openai/o1`
- `openai/o3`
- `openai/o3-fast`
- `openai/o3-pro`
- `openai/o4-mini`
- `thinkingmachines/inkling`

### `zai`（5）

- `glm-4.7`
- `glm-5-turbo`
- `glm-5.2`
- `glm-5.2-highspeed`
- `glm-5.3-highspeed`

## 新增的模型 ID

### `amazon-bedrock`（4）

- `global.openai.gpt-6.3-astra`
- `in.anthropic.claude-haiku-5-5`
- `openai.gpt-6.3-astra`
- `us.openai.gpt-6.3-astra`

### `anthropic`（2）

- `claude-opus-5-6`
- `claude-sonnet-5-6`

### `azure`（4）

- `gpt-6-luna-healthcare`
- `gpt-6.1-terra-healthcare`
- `gpt-6.3-astra`
- `gpt-6.3-astra-healthcare`

### `baseten`（2）

- `deepseek-ai/DeepSeek-V4.1-Flash-1214`
- `deepseek-ai/DeepSeek-V4.1-Flash-1214-Fast`

### `cerebras`（1）

- `inkling-2-small`

### `cloudflare-ai-gateway`（2）

- `workers-ai/@cf/deepseek-ai/deepseek-v4.1-flash-1214`
- `gpt-6.3-astra`

### `cloudflare-workers-ai`（1）

- `@cf/deepseek-ai/deepseek-v4.1-flash-1214`

### `fireworks`（28）

- `accounts/fireworks/models/deepseek-v4p1-flash-1214`
- `accounts/fireworks/models/minimax-m4`
- `accounts/fireworks/models/ultramarine-1-flash`
- `accounts/fireworks/routers/deepseek-v4p1-flash-1017-flex-spot`
- `accounts/fireworks/routers/deepseek-v4p1-flash-1017-us-spot`
- `accounts/fireworks/routers/deepseek-v4p1-flash-1214-flex`
- `accounts/fireworks/routers/deepseek-v4p1-flash-1214-flex-spot`
- `accounts/fireworks/routers/deepseek-v4p1-flash-1214-spot`
- `accounts/fireworks/routers/deepseek-v4p1-flash-1214-ultrafast`
- `accounts/fireworks/routers/deepseek-v4p1-flash-1214-us`
- `accounts/fireworks/routers/deepseek-v4p1-flash-1214-us-spot`
- `accounts/fireworks/routers/deepseek-v4p1-flash-us-spot`
- `accounts/fireworks/routers/ember-1-spot`
- `accounts/fireworks/routers/hy4-flash-spot`
- `accounts/fireworks/routers/inkling-2-mini-spot`
- `accounts/fireworks/routers/minimax-m3p1-flash-spot`
- `accounts/fireworks/routers/muse-spark-open-spot`
- `accounts/fireworks/routers/nemotron-3-ultra-nvfp4-spot`
- `accounts/fireworks/routers/nemotron-lightning-3p5-30b-a3b-spot`
- `accounts/fireworks/routers/qwen4-max-spot`
- `accounts/fireworks/routers/glm-5p3-flash-flex-spot`
- `accounts/fireworks/routers/glm-5p3-flash-spot`
- `accounts/fireworks/routers/glm-5p3-flash-ultrafast`
- `accounts/fireworks/routers/glm-5p3-flash-us-spot`
- `accounts/fireworks/routers/glm-5p3-us-spot`
- `accounts/fireworks/routers/kimi-k3-us-spot`
- `accounts/fireworks/routers/kimi-k3p1-pro-spot`
- `accounts/fireworks/routers/kimi-k3p1-pro-us-spot`

### `github-copilot`（3）

- `gemini-helium`
- `kimi-k3.1-pro`
- `gpt-6.3-astra`

### `google`（1）

- `gemini-helium`

### `huggingface`（9）

- `CohereLabs/c4ai-command-a-03-2025`
- `CohereLabs/c4ai-command-r-08-2024`
- `CohereLabs/c4ai-command-r-plus-08-2024`
- `CohereLabs/c4ai-command-r7b-12-2024`
- `deepseek-ai/DeepSeek-V4.1-Flash-1214`
- `meta-models/Muse-Glimmer-1.5-30B`
- `mistralai/NemoChonk-Flash-422B-A24B-Preview`
- `mistralai/NemoChonk-Nano-95B-A7B-Preview`
- `PrimeIntellect/INTELLECT-4`

### `minimax`（2）

- `DeepSeek-Flash`
- `MiniMax-M4-Highspeed`

### `minimax-cn`（2）

- `DeepSeek-Flash`
- `MiniMax-M4-Highspeed`

### `mistral`（2）

- `mistral-5-flash`
- `mistral-5-nano`

### `nvidia`（2）

- `qwen/qwen4-35b-a3b`
- `thinkingmachines/inkling-2-mini`

### `openai`（4）

- `gpt-6-luna-healthcare`
- `gpt-6.1-terra-healthcare`
- `gpt-6.3-astra`
- `gpt-6.3-astra-healthcare`

### `openai-codex`（1）

- `gpt-6.3-astra`

### `opencode`（12）

- `claude-opus-5-6`
- `claude-sonnet-5-6`
- `gemini-helium`
- `deepseek-v4.1-flash-fast`
- `flint-v1.1-free`
- `glm-5.3-fast`
- `hy4`
- `kimi-k3.1-pro-fast`
- `minimax-m3.1-flash`
- `nemotron-3.5-super-vl`
- `gpt-6.3-astra`
- `muse-ember-1.1`

### `opencode-go`（4）

- `deepseek-v4.1-flash-fast`
- `glm-5.3-fast`
- `kimi-k3.1-pro-fast`
- `muse-ember-1.1`

### `openrouter`（30）

- `anthropic/claude-opus-5.6`
- `anthropic/claude-sonnet-5.6`
- `~google/gemini-helium-latest`
- `~moonshotai/kimi-latest:tee`
- `~moonshotai/kimi-pro-latest:tee`
- `~z-ai/glm-latest:free`
- `~z-ai/glm-latest:tee`
- `amazon/ergo-1.0:batch`
- `deepseek/deepseek-v4.1-flash-1214`
- `deepseek/deepseek-v4.1-flash-1214:batch`
- `deepseek/deepseek-v4.1-flash-1214:tee`
- `google/gemini-helium`
- `google/gemini-helium:batch`
- `meta/muse-ember-1.1`
- `meta/muse-glimmer-1.5`
- `mistralai/mistral-5-flash`
- `mistralai/mistral-5-nano`
- `moonshotai/kimi-k3:tee`
- `moonshotai/kimi-k3.1-pro:tee`
- `nex-agi/nex-ic`
- `openai/gpt-6.3-astra`
- `openai/gpt-6.3-astra:batch`
- `prime-intellect/intellect-4`
- `prime-intellect/intellect-4:free`
- `qwen/qwen4-35b-a3b:batch`
- `scaledown/toolcall-fast:free`
- `subquadratic/subq-savant-1.5`
- `thinkingmachines/inkling-2-small:tee`
- `z-ai/glm-5.3:free`
- `z-ai/glm-5.3:tee`

### `qwen-token-plan`（1）

- `deepseek-v4.1-flash-1214`

### `qwen-token-plan-cn`（1）

- `deepseek-v4.1-flash-1214`

### `radius`（6）

- `deepseek-v4.1-flash-1214`
- `gemini-4-carbon`
- `gemini-helium`
- `gpt-6.3-astra`
- `mistral-5-flash`
- `mistral-5-nano`

### `together`（4）

- `deepseek-ai/DeepSeek-V4.1-Flash-1017-spot`
- `deepseek-ai/DeepSeek-V4.1-Flash-1214`
- `deepseek-ai/DeepSeek-V4.1-Flash-1214-fast`
- `deepseek-ai/DeepSeek-V4.1-Flash-1214-spot`

### `vercel-ai-gateway`（16）

- `anthropic/claude-opus-5.6`
- `anthropic/claude-opus-5.6-batch`
- `anthropic/claude-sonnet-5.6`
- `anthropic/claude-sonnet-5.6-batch`
- `deepseek/deepseek-v4.1-flash-1214`
- `deepseek/deepseek-v4.1-flash-1214-fast`
- `deepseek/deepseek-v4.1-flash-1214-ultrafast`
- `google/gemini-helium`
- `meta/muse-glimmer-1.5`
- `mistral/mistral-5-flash`
- `mistral/mistral-5-nano`
- `openai/gpt-6.3-astra`
- `openai/gpt-6.3-astra-fast`
- `quiverai/arrow-2.5`
- `quiverai/arrow-2.5-telos`
- `subquadratic/subq-savant-1.5`

### `google-ai-ultra`（1）

- `gemini-helium`

## 容量变化

### contextWindow

共 18 个模型。

| Provider | 模型 | 旧 | 新 | 变化 |
|---|---|---:|---:|---:|
| `baseten` | `openai/gpt-oss-120b` | 128072 | 131072 | +3000 |
| `huggingface` | `nvidia/NVIDIA-Nemotron-3.5-Lightning-30B-A3B-BF16` | 1048576 | 262144 | -786432 |
| `nvidia` | `nvidia/nemotron-3.5-lightning-30b-a3b` | 262144 | 1048576 | +786432 |
| `opencode-go` | `iceman-contributor-free` | 262144 | 1048576 | +786432 |
| `openrouter` | `deepseek/deepseek-chat` | 163840 | 128000 | -35840 |
| `openrouter` | `deepseek/deepseek-v3.2` | 131072 | 163840 | +32768 |
| `openrouter` | `google/gemma-4-31b-it:tee` | 131072 | 262144 | +131072 |
| `openrouter` | `minimax/minimax-m4` | 1000000 | 1048576 | +48576 |
| `openrouter` | `moonshotai/kimi-k3.1-pro` | 770000 | 1048576 | +278576 |
| `openrouter` | `qwen/qwen3-vl-235b-a22b-instruct` | 131072 | 262144 | +131072 |
| `openrouter` | `qwen/qwen4-35b-a3b` | 1048576 | 500000 | -548576 |
| `openrouter` | `qwen/qwen4-35b-a3b:tee` | 1048576 | 262144 | -786432 |
| `openrouter` | `stepfun/step-5` | 1048576 | 1000000 | -48576 |
| `openrouter` | `thinkingmachines/inkling` | 524288 | 1048576 | +524288 |
| `openrouter` | `z-ai/glm-5` | 202752 | 198000 | -4752 |
| `openrouter` | `z-ai/glm-5.1` | 202752 | 200000 | -2752 |
| `vercel-ai-gateway` | `alibaba/qwen4-35b-a3b` | 1000000 | 1048576 | +48576 |
| `vercel-ai-gateway` | `google/gemma-4-31b-it` | 262144 | 256000 | -6144 |

### maxTokens

共 49 个模型。

| Provider | 模型 | 旧 | 新 | 变化 |
|---|---|---:|---:|---:|
| `baseten` | `deepseek-ai/DeepSeek-V4-Pro-0813` | 262144 | 384000 | +121856 |
| `baseten` | `meta-models/muse-spark-open` | 1048576 | 131072 | -917504 |
| `baseten` | `moonshotai/Kimi-K3` | 262144 | 131072 | -131072 |
| `baseten` | `moonshotai/Kimi-K3.1-Pro` | 1048576 | 131072 | -917504 |
| `baseten` | `openai/gpt-oss-120b` | 128072 | 131072 | +3000 |
| `baseten` | `zai-org/GLM-5.2` | 262144 | 131072 | -131072 |
| `baseten` | `zai-org/GLM-5.3` | 262144 | 131072 | -131072 |
| `baseten` | `zai-org/GLM-5.3-Fast` | 262144 | 131072 | -131072 |
| `baseten` | `zai-org/GLM-5.3-Flash` | 131072 | 524288 | +393216 |
| `baseten` | `zai-org/GLM-5.4` | 262144 | 131072 | -131072 |
| `cloudflare-ai-gateway` | `workers-ai/@cf/deepseek-ai/deepseek-v4.1-flash-1017` | 1048576 | 384000 | -664576 |
| `cloudflare-workers-ai` | `@cf/deepseek-ai/deepseek-v4.1-flash-1017` | 1048576 | 384000 | -664576 |
| `nvidia` | `nvidia/nemotron-3.5-lightning-30b-a3b` | 262144 | 1048576 | +786432 |
| `nvidia` | `nvidia/nemotron-3.5-super-vl-120b-a12b` | 8192 | 131072 | +122880 |
| `openrouter` | `~deepseek/deepseek-flash-latest` | 384000 | 943718 | +559718 |
| `openrouter` | `~deepseek/deepseek-flash-latest:tee` | 943718 | 393216 | -550502 |
| `openrouter` | `~deepseek/deepseek-v4-flash-latest` | 943718 | 384000 | -559718 |
| `openrouter` | `~google/gemini-flash-latest` | 943718 | 65536 | -878182 |
| `openrouter` | `~google/gemini-neon-latest` | 65536 | 943718 | +878182 |
| `openrouter` | `~z-ai/glm-flash-latest` | 131072 | 943718 | +812646 |
| `openrouter` | `deepseek/deepseek-chat` | 16384 | 16000 | -384 |
| `openrouter` | `deepseek/deepseek-v3.2` | 65536 | 147456 | +81920 |
| `openrouter` | `deepseek/deepseek-v4.1-flash` | 393216 | 943718 | +550502 |
| `openrouter` | `deepseek/deepseek-v4.1-flash-1017` | 384000 | 393216 | +9216 |
| `openrouter` | `google/gemini-4-argon:batch` | 943718 | 32768 | -910950 |
| `openrouter` | `google/gemma-4-26b-a4b-it:tee` | 65536 | 235929 | +170393 |
| `openrouter` | `google/gemma-4-31b-it:tee` | 65536 | 235929 | +170393 |
| `openrouter` | `meta/muse-ember` | 943718 | 524288 | -419430 |
| `openrouter` | `minimax/minimax-m4` | 524288 | 943718 | +419430 |
| `openrouter` | `nvidia/nemotron-3.5-lightning` | 32768 | 235929 | +203161 |
| `openrouter` | `openai/gpt-5-mini` | 128000 | 360000 | +232000 |
| `openrouter` | `openai/gpt-5-nano` | 128000 | 360000 | +232000 |
| `openrouter` | `openrouter/auto` | 4096 | 65536 | +61440 |
| `openrouter` | `openrouter/auto-beta` | 128000 | 65536 | -62464 |
| `openrouter` | `openrouter/auto-code` | 128000 | 65536 | -62464 |
| `openrouter` | `qwen/qwen3-235b-a22b-2507` | 16384 | 235929 | +219545 |
| `openrouter` | `qwen/qwen3-vl-235b-a22b-instruct` | 32768 | 235929 | +203161 |
| `openrouter` | `qwen/qwen3.5-35b-a3b` | 81920 | 131072 | +49152 |
| `openrouter` | `qwen/qwen3.5-397b-a17b` | 235929 | 81920 | -154009 |
| `openrouter` | `qwen/qwen3.6-27b` | 65536 | 32768 | -32768 |
| `openrouter` | `qwen/qwen4-35b-a3b:tee` | 65536 | 235929 | +170393 |
| `openrouter` | `reflection/beam-1.0-501b-a23b` | 943718 | 131072 | -812646 |
| `openrouter` | `stepfun/step-5` | 943718 | 64000 | -879718 |
| `openrouter` | `tencent/hy4` | 943718 | 65536 | -878182 |
| `openrouter` | `thinkingmachines/inkling` | 471859 | 262144 | -209715 |
| `openrouter` | `typesafe/jev-router` | 128000 | 65536 | -62464 |
| `openrouter` | `z-ai/glm-5` | 131072 | 128000 | -3072 |
| `openrouter` | `z-ai/glm-5.1` | 131072 | 128000 | -3072 |
| `vercel-ai-gateway` | `thinkingmachines/inkling-2-small` | 262144 | 131072 | -131072 |

## 推理档位变化

共 36 个模型；旧/新为 `档位=wire` 列表。

| Provider | 模型 | 旧档位 | 新档位 |
|---|---|---|---|
| `baseten` | `deepseek-ai/DeepSeek-V4.1-Flash-1017` | `off=none,low=low,high=high,xhigh=xhigh,max=max` | `off=none,low=low,high=high,max=max` |
| `baseten` | `deepseek-ai/DeepSeek-V4.1-Flash-1017-Fast` | `off=none,low=low,high=high,xhigh=xhigh,max=max` | `off=none,low=low,high=high,max=max` |
| `google` | `gemini-flash-latest` | `minimal=minimal,low=low,medium=medium,high=high` | `low=low,medium=medium,high=high` |
| `opencode-go` | `step-5` | `off=,minimal=minimal,low=low,medium=medium,high=high` | `low=low,medium=medium,high=high,xhigh=xhigh,max=max` |
| `openrouter` | `~google/gemini-flash-latest` | `low=low,medium=medium,high=high,xhigh=xhigh` | `minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh` |
| `qwen-token-plan` | `deepseek-v4-flash-0731` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan` | `deepseek-v4-pro` | `high=high,max=max` | `off=,high=high,max=max` |
| `qwen-token-plan` | `deepseek-v4-pro-0813` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan` | `deepseek-v4.1-flash` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan` | `deepseek-v4.1-flash-1017` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan` | `kimi-k3.1-pro` | `low=low,medium=medium,high=high,max=max` | `off=,low=low,medium=medium,high=high,max=max` |
| `qwen-token-plan` | `qwen3.8-flash` | `low=low,medium=medium,xhigh=xhigh` | `off=,low=low,medium=medium,xhigh=xhigh` |
| `qwen-token-plan` | `qwen3.8-max` | `low=low,medium=medium,xhigh=xhigh` | `off=,low=low,medium=medium,xhigh=xhigh` |
| `qwen-token-plan-cn` | `deepseek-v4-flash-0731` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-cn` | `deepseek-v4-pro` | `high=high,max=max` | `off=,high=high,max=max` |
| `qwen-token-plan-cn` | `deepseek-v4-pro-0813` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-cn` | `deepseek-v4.1-flash` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-cn` | `deepseek-v4.1-flash-1017` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-cn` | `kimi-k3.1-pro` | `low=low,medium=medium,high=high,max=max` | `off=,low=low,medium=medium,high=high,max=max` |
| `qwen-token-plan-cn` | `qwen3.8-flash` | `low=low,medium=medium,xhigh=xhigh` | `off=,low=low,medium=medium,xhigh=xhigh` |
| `qwen-token-plan-cn` | `qwen3.8-max` | `low=low,medium=medium,xhigh=xhigh` | `off=,low=low,medium=medium,xhigh=xhigh` |
| `qwen-token-plan-individual` | `deepseek-v4-flash-0731` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-individual` | `deepseek-v4-pro` | `high=high,max=max` | `off=,high=high,max=max` |
| `qwen-token-plan-individual` | `deepseek-v4-pro-0813` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-individual` | `deepseek-v4.1-flash` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-individual` | `deepseek-v4.1-flash-1017` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-individual` | `qwen3.8-flash` | `low=low,medium=medium,xhigh=xhigh` | `off=,low=low,medium=medium,xhigh=xhigh` |
| `qwen-token-plan-individual` | `qwen3.8-max` | `low=low,medium=medium,xhigh=xhigh` | `off=,low=low,medium=medium,xhigh=xhigh` |
| `qwen-token-plan-individual-cn` | `deepseek-v4-flash-0731` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-individual-cn` | `deepseek-v4-pro` | `high=high,max=max` | `off=,high=high,max=max` |
| `qwen-token-plan-individual-cn` | `deepseek-v4-pro-0813` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-individual-cn` | `deepseek-v4.1-flash` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-individual-cn` | `deepseek-v4.1-flash-1017` | `low=low,high=high,max=max` | `off=,low=low,high=high,max=max` |
| `qwen-token-plan-individual-cn` | `qwen3.8-flash` | `low=low,medium=medium,xhigh=xhigh` | `off=,low=low,medium=medium,xhigh=xhigh` |
| `qwen-token-plan-individual-cn` | `qwen3.8-max` | `low=low,medium=medium,xhigh=xhigh` | `off=,low=low,medium=medium,xhigh=xhigh` |
| `radius` | `mistral-large-4` | `off=none,high=high` | `high=high` |

## 名称变化

共 10 个模型。

| Provider | 模型 | 旧名称 | 新名称 |
|---|---|---|---|
| `fireworks` | `accounts/fireworks/models/ultramarine-1-flash-us` | Ultramarine 1 Flash | Ultramarine 1 Flash (legacy -us ID) |
| `kimi-coding` | `kimi-for-coding` | kimi-for-coding | Kimi K2.8 Preview |
| `opencode` | `deepseek-v4.1-flash` | DeepSeek V4.1 Flash 1017 | DeepSeek V4.1 Flash 1214 |
| `opencode` | `deepseek-v4.1-flash-free` | DeepSeek V4.1 Flash Free | DeepSeek V4.1 Flash 1214 Free |
| `opencode` | `deepseek-v4.1-flash-ultra-fast` | DeepSeek V4.1 Flash Ultra Fast | DeepSeek V4.1 Flash 1214 Ultra Fast |
| `opencode-go` | `deepseek-v4.1-flash` | DeepSeek V4.1 Flash 1017 | DeepSeek V4.1 Flash 1214 |
| `radius` | `recursive/flint` | Flint (free, trains on data) | (Free) Flint (trains on data) |
| `google-ai-ultra` | `gemini-4-carbon` | Gemini 4 Carbon | Gemini Carbon |
| `google-ai-ultra` | `gemini-4-hydrogen` | Gemini 4 Hydrogen | Gemini Hydrogen |
| `google-ai-ultra` | `gemini-4-neon` | Gemini 4 Neon | Gemini Neon |

## 其他字段变化

- thinkingFormat: 0 个模型
- supportsLongCacheRetention: 0 个模型
- headers: 0 个模型
- requiresNonNullAssistantContent: 0 个模型
- requiresToolsWithToolHistory: 0 个模型
- protocol: 0 个模型
- input: 2 个模型（明细见 JSON）
- promptCacheKeyMode: 0 个模型
- thinkingConfig: 48 个模型（明细见 JSON）
- requiresToolCallId: 48 个模型（明细见 JSON）
- cost: 127 个模型（明细见 JSON）
- inputLimits: 2 个模型（明细见 JSON）
- supportsStrictMode: 48 个模型（明细见 JSON）
- thinkingTokenBudgetField: 14 个模型（明细见 JSON）

## 未进入目录表的上游字段（仅报告，未同步）

下列上游字段有变化，但 DSH-N 的目录表 / 线协议并未消费，因此不写入 `provider_catalog_table.cpp`；本报告将它们记入 `changed`，明细见 JSON：

- `cost`: 127 个模型
- `inputLimits`: 2 个模型
- `compat.supportsStrictMode`: 48 个模型
- `compat.thinkingTokenBudgetField`: 14 个模型

## 新增的 Google compat 声明

pi-ai 1.11.0 的 Google 协议模型在目录中显式声明 `thinkingConfig` 与 `requiresToolCallId`。DSH-N 将这两列保存进目录表并用于 Gemini 请求序列化。

- thinkingConfig: budget=5, level=45
- requiresToolCallId: true=43, false=7

共 50 条模型级声明，逐条见 JSON `google_compat`。
