// 由 rc.4 的 provider-data.generated.ts 与锁定的 pi-ai 1.9.0 模型快照离线生成的只读目录表。
// 数据行格式见下方注释，请勿手工编辑。
#include "llm/provider_catalog.h"
#include "llm/provider_catalog_internal.h"

#include <stdexcept>
#include <string>
#include <string_view>

namespace dsh::llm {

namespace {

// 每个 provider 一行（TAB 分隔）：
//   id  display_name  protocol  default_base_url  env_csv  base_url_env_csv  auth  credential_envs_csv  model_count
// 紧随其后的 model_count 行模型（TAB 分隔）：
//   protocol  id  name  context_window  max_tokens  input_csv  effort_pairs  base_url  thinking_format
//   prompt_cache_key_mode  req_non_null  req_tools_history  headers  supports_long_cache_retention(0|1)
// effort_pairs 为 level=wire 逗号串；wire 为空表示 off 由协议自行决定；模型行按此顺序连续排列。
constexpr const char* kCatalogTableTail = R"DSHCAT(openai-completions	google/gemini-3.7-flash	Google: Gemini 3.7 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.7-flash:batch	Google: Gemini 3.7 Flash (batch)	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.8-flash	Google: Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.8-flash:batch	Google: Gemini 3.8 Flash (batch)	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-4-argon	Google: Gemini 4 Argon	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-4-argon:batch	Google: Gemini 4 Argon (batch)	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-4-carbon	Google: Gemini 4 Carbon	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-4-carbon:batch	Google: Gemini 4 Carbon (batch)	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-4-hydrogen	Google: Gemini 4 Hydrogen	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-4-hydrogen:batch	Google: Gemini 4 Hydrogen (batch)	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-4-neon	Google: Gemini 4 Neon	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-4-neon:batch	Google: Gemini 4 Neon (batch)	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-nano-banana-2.1	Google: Nano Banana 2.1	65536	58982	text,image	off=none,minimal=minimal,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-nano-banana-2.1:batch	Google: Nano Banana 2.1 (batch)	65536	58982	text,image	off=none,minimal=minimal,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-nano-banana-3	Google: Nano Banana 3	131072	65536	text,image	off=none,minimal=minimal,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemma-3-12b-it	Google: Gemma 3 12B	131072	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemma-3-27b-it	Google: Gemma 3 27B	131072	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemma-4-26b-a4b-it	Google: Gemma 4 26B A4B 	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemma-4-26b-a4b-it:free	Google: Gemma 4 26B A4B  (free)	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemma-4-26b-a4b-it:tee	Google: Gemma 4 26B A4B  (TEE)	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemma-4-31b-it	Google: Gemma 4 31B	262144	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemma-4-31b-it:free	Google: Gemma 4 31B (free)	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemma-4-31b-it:tee	Google: Gemma 4 31B (TEE)	131072	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	ibm-granite/granite-4.2-8b	IBM: Granite 4.2 8B	131072	117964	text	off=none,low=low,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	inclusionai/ling-3.0-flash	inclusionAI: Ling 3.0 Flash	262144	32768	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	inclusionai/ling-3.0-flash-vl	inclusionAI: Ling 3.0 Flash VL	131072	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	inclusionai/ling-3.1-flash	inclusionAI: Ling 3.1 Flash	1048576	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	inclusionai/ling-3.2-air	inclusionAI: Ling 3.2 Air	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	inclusionai/ling-3.2-flash	inclusionAI: Ling 3.2 Flash	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	inclusionai/lingsante-3.1-air-vl	inclusionAI: LingSante 3.1 Air VL	131072	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	kt/midm-k-3.0-pro	KT: Mi:dm K 3.0 Pro	261795	235615	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	liquid/lfm-2.5-24b-a2b	LiquidAI: LFM2.5-24B-A2B	128000	8192	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	liquid/lfm-3-1.7b	LiquidAI: LFM3-1.7B	262144	8192	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	liquid/lfm-3-1.7b:free	LiquidAI: LFM3-1.7B (free)	262144	8192	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta-llama/llama-3.1-70b-instruct	Meta: Llama 3.1 70B Instruct	131072	8192	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta-llama/llama-3.1-8b-instruct	Meta: Llama 3.1 8B Instruct	131072	117964	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta-llama/llama-3.3-70b-instruct	Meta: Llama 3.3 70B Instruct	131072	32768	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta-llama/llama-4-maverick	Meta: Llama 4 Maverick	524288	32768	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta-llama/llama-4-scout	Meta: Llama 4 Scout	327680	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-ember	Meta: Muse Ember	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-ember-1.1:free	Meta: Muse Ember 1.1 (free)	1048576	524288	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-glimmer-30b	Meta: Muse Glimmer 30B	131072	16384	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-glimmer-30b:batch	Meta: Muse Glimmer 30B (batch)	131072	16384	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-spark-1.1	Meta: Muse Spark 1.1	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-spark-1.2	Meta: Muse Spark 1.2	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-spark-1.2-contributor	Meta: Muse Spark 1.2 Contributor	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-spark-1.3	Meta: Muse Spark 1.3	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-spark-1.3-contributor	Meta: Muse Spark 1.3 Contributor	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-spark-open	Meta: Muse Spark Open	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	meta/muse-wonder	Meta: Muse Wonder	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	minimax/minimax-m2.5	MiniMax: MiniMax M2.5	65536	58982	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	minimax/minimax-m2.7	MiniMax: MiniMax M2.7	196608	131072	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	minimax/minimax-m3	MiniMax: MiniMax M3	524288	512000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	minimax/minimax-m3:batch	MiniMax: MiniMax M3 (batch)	524288	512000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	minimax/minimax-m3.1-flash	MiniMax: MiniMax M3.1 Flash	1048576	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	minimax/minimax-m4	MiniMax: MiniMax M4	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/codestral-2508	Mistral: Codestral 2508	256000	204800	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/codestral-2508:batch	Mistral: Codestral 2508 (batch)	256000	204800	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/ministral-14b-2512	Mistral: Ministral 3 14B 2512	262144	209715	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/ministral-3b-2512	Mistral: Ministral 3 3B 2512	131072	104857	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/ministral-8b-2512	Mistral: Ministral 3 8B 2512	262144	209715	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/ministral-8b-2512:batch	Mistral: Ministral 3 8B 2512 (batch)	262144	209715	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-large-2512	Mistral: Mistral Large 3 2512	262144	209715	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-large-2512:batch	Mistral: Mistral Large 3 2512 (batch)	262144	209715	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-large-4-0	Mistral: Mistral Large 4	1048576	262144	text,image	off=none,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-medium-3-5	Mistral: Mistral Medium 3.5	262144	209715	text,image	off=none,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-medium-3-5:batch	Mistral: Mistral Medium 3.5 (batch)	262144	209715	text,image	off=none,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-nemo	Mistral: Mistral Nemo	131072	16384	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-small-2603	Mistral: Mistral Small 4	262144	209715	text,image	off=none,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-small-2603:batch	Mistral: Mistral Small 4 (batch)	262144	209715	text,image	off=none,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-small-3.1-24b-instruct	Mistral: Mistral Small 3.1 24B	128000	102400	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/mistral-small-3.2-24b-instruct	Mistral: Mistral Small 3.2 24B	128000	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	mistralai/voxtral-small-24b-2507	Mistral: Voxtral Small 24B 2507	32768	26214	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	moonshotai/kimi-k2.5	MoonshotAI: Kimi K2.5	262144	4096	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	moonshotai/kimi-k2.6	MoonshotAI: Kimi K2.6	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	moonshotai/kimi-k2.7-code	MoonshotAI: Kimi K2.7 Code	262144	235929	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	moonshotai/kimi-k3	MoonshotAI: Kimi K3	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	moonshotai/kimi-k3:batch	MoonshotAI: Kimi K3 (batch)	1048576	16384	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	moonshotai/kimi-k3.1-pro	MoonshotAI: Kimi K3.1 Pro	770000	131072	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	moonshotai/kimi-k3.1-pro:batch	MoonshotAI: Kimi K3.1 Pro (batch)	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	motif-technologies/motif-3	Motif Technologies: Motif 3	262144	235929	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3-nano-30b-a3b	NVIDIA: Nemotron 3 Nano 30B A3B	262144	235929	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3-nano-omni-30b-a3b-reasoning:free	NVIDIA: Nemotron 3 Nano Omni (free)	256000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3-super-120b-a12b	NVIDIA: Nemotron 3 Super	262144	16384	text	off=none,low=low,medium=medium	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3-ultra-550b-a55b	NVIDIA: Nemotron 3 Ultra	262144	235929	text	off=none,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3-ultra-550b-a55b:free	NVIDIA: Nemotron 3 Ultra (free)	1000000	65536	text	off=none,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3.5-lightning	NVIDIA: Nemotron 3.5 Lightning	262144	32768	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3.5-lightning:free	NVIDIA: Nemotron 3.5 Lightning (free)	1000000	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3.5-super-vl	NVIDIA: Nemotron 3.5 Super VL	1048576	943718	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	nvidia/nemotron-3.5-super-vl:free	NVIDIA: Nemotron 3.5 Super VL (free)	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4.1	OpenAI: GPT-4.1	1047576	32768	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4.1-mini	OpenAI: GPT-4.1 Mini	1047576	32768	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4.1-mini:batch	OpenAI: GPT-4.1 Mini (batch)	1047576	32768	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4.1-nano	OpenAI: GPT-4.1 Nano	1047576	942818	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4.1:batch	OpenAI: GPT-4.1 (batch)	1047576	32768	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4o	OpenAI: GPT-4o	128000	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4o-2024-05-13	OpenAI: GPT-4o (2024-05-13)	128000	4096	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4o-2024-08-06	OpenAI: GPT-4o (2024-08-06)	128000	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4o-2024-11-20	OpenAI: GPT-4o (2024-11-20)	128000	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4o-mini	OpenAI: GPT-4o-mini	128000	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4o-mini-2024-07-18	OpenAI: GPT-4o-mini (2024-07-18)	128000	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4o-mini:batch	OpenAI: GPT-4o-mini (batch)	128000	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-4o:batch	OpenAI: GPT-4o (batch)	128000	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5	OpenAI: GPT-5	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5-mini	OpenAI: GPT-5 Mini	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5-mini:batch	OpenAI: GPT-5 Mini (batch)	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5-nano	OpenAI: GPT-5 Nano	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5-nano:batch	OpenAI: GPT-5 Nano (batch)	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5-pro	OpenAI: GPT-5 Pro	400000	128000	text,image	high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5-pro:batch	OpenAI: GPT-5 Pro (batch)	400000	128000	text,image	high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5:batch	OpenAI: GPT-5 (batch)	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.1	OpenAI: GPT-5.1	400000	128000	text,image	off=none,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.1-codex	OpenAI: GPT-5.1-Codex	400000	128000	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.1-codex-max	OpenAI: GPT-5.1-Codex-Max	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.1-codex-mini	OpenAI: GPT-5.1-Codex-Mini	400000	128000	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.1:batch	OpenAI: GPT-5.1 (batch)	400000	128000	text,image	off=none,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.2	OpenAI: GPT-5.2	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.2-chat	OpenAI: GPT-5.2 Chat	128000	32000	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.2-codex	OpenAI: GPT-5.2-Codex	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.2-pro	OpenAI: GPT-5.2 Pro	400000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.2-pro:batch	OpenAI: GPT-5.2 Pro (batch)	400000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.2:batch	OpenAI: GPT-5.2 (batch)	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.3-codex	OpenAI: GPT-5.3-Codex	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.4	OpenAI: GPT-5.4	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.4-mini	OpenAI: GPT-5.4 Mini	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.4-mini:batch	OpenAI: GPT-5.4 Mini (batch)	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.4-nano	OpenAI: GPT-5.4 Nano	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.4-nano:batch	OpenAI: GPT-5.4 Nano (batch)	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.4-pro	OpenAI: GPT-5.4 Pro	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.4-pro:batch	OpenAI: GPT-5.4 Pro (batch)	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.4:batch	OpenAI: GPT-5.4 (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.5	OpenAI: GPT-5.5	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.5-pro	OpenAI: GPT-5.5 Pro	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.5-pro:batch	OpenAI: GPT-5.5 Pro (batch)	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.5:batch	OpenAI: GPT-5.5 (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-cyber	OpenAI: GPT-5.6 Cyber	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-luna	OpenAI: GPT-5.6 Luna	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-luna-pro	OpenAI: GPT-5.6 Luna Pro	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-luna-pro:batch	OpenAI: GPT-5.6 Luna Pro (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-luna:batch	OpenAI: GPT-5.6 Luna (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-sol	OpenAI: GPT-5.6 Sol	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-sol-pro	OpenAI: GPT-5.6 Sol Pro	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-sol-pro:batch	OpenAI: GPT-5.6 Sol Pro (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-sol:batch	OpenAI: GPT-5.6 Sol (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-terra	OpenAI: GPT-5.6 Terra	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-terra-pro	OpenAI: GPT-5.6 Terra Pro	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-terra-pro:batch	OpenAI: GPT-5.6 Terra Pro (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-5.6-terra:batch	OpenAI: GPT-5.6 Terra (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-astra	OpenAI: GPT-6 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-astra-pro	OpenAI: GPT-6 Astra Pro	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-astra-pro:batch	OpenAI: GPT-6 Astra Pro (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-astra:batch	OpenAI: GPT-6 Astra (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-luna	OpenAI: GPT-6 Luna	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-luna-pro	OpenAI: GPT-6 Luna Pro	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-luna-pro:batch	OpenAI: GPT-6 Luna Pro (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-luna:batch	OpenAI: GPT-6 Luna (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-sol	OpenAI: GPT-6 Sol	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-sol-pro	OpenAI: GPT-6 Sol Pro	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-sol-pro:batch	OpenAI: GPT-6 Sol Pro (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6-sol:batch	OpenAI: GPT-6 Sol (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.1-sol	OpenAI: GPT-6.1 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.1-sol-pro	OpenAI: GPT-6.1 Sol Pro	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.1-sol-pro:batch	OpenAI: GPT-6.1 Sol Pro (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.1-sol:batch	OpenAI: GPT-6.1 Sol (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.1-terra	OpenAI: GPT-6.1 Terra	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.1-terra-pro	OpenAI: GPT-6.1 Terra Pro	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.1-terra-pro:batch	OpenAI: GPT-6.1 Terra Pro (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.1-terra:batch	OpenAI: GPT-6.1 Terra (batch)	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.2-astra	OpenAI: GPT-6.2 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.2-astra-pro	OpenAI: GPT-6.2 Astra Pro	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.2-astra-pro:batch	OpenAI: GPT-6.2 Astra Pro (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.2-astra:batch	OpenAI: GPT-6.2 Astra (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.2-sol	OpenAI: GPT-6.2 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.2-sol-pro	OpenAI: GPT-6.2 Sol Pro	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.2-sol-pro:batch	OpenAI: GPT-6.2 Sol Pro (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-6.2-sol:batch	OpenAI: GPT-6.2 Sol (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-audio	OpenAI: GPT Audio	128000	16384	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-audio-mini	OpenAI: GPT Audio Mini	128000	16384	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-chat-latest	OpenAI: GPT Chat Latest	400000	128000	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-oss-120b	OpenAI: gpt-oss-120b	131072	117964	text	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-oss-120b:batch	OpenAI: gpt-oss-120b (batch)	131072	117964	text	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-oss-20b	OpenAI: gpt-oss-20b	131072	117964	text	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-oss-20b:batch	OpenAI: gpt-oss-20b (batch)	131072	117964	text	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/gpt-oss-safeguard-20b	OpenAI: gpt-oss-safeguard-20b	131072	65536	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/o3	OpenAI: o3	200000	100000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/o3-pro	OpenAI: o3 Pro	200000	100000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openai/o3:batch	OpenAI: o3 (batch)	200000	100000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openrouter/auto	Auto Router	2000000	4096	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openrouter/auto-beta	Auto Router (Beta)	2000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openrouter/auto-code	Auto Code	2000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openrouter/free	Free Models Router	200000	4096	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openrouter/fusion	OpenRouter: Fusion	1000000	30000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	openrouter/pareto-code	Pareto Code Router	2000000	4096	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	particle-ai/particle-1	Particle AI: Particle-1	1048576	943718	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	particle-ai/particle-1:free	Particle AI: Particle-1 (free)	1048576	943718	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	perceptron/perceptron-mk1.5	Perceptron: Perceptron Mk1.5	36864	8192	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	prism-ml/ternary-bonsai-2-27b	PrismML: Ternary Bonsai 2 27B	262144	32768	text,image	off=none,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	prism-ml/ternary-bonsai-2-9b	PrismML: Ternary Bonsai 2 9B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen-2.5-72b-instruct	Qwen2.5 72B Instruct	32768	16384	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen-plus	Qwen: Qwen-Plus	1000000	32768	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-14b	Qwen: Qwen3 14B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-235b-a22b-2507	Qwen: Qwen3 235B A22B Instruct 2507	262144	16384	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-30b-a3b	Qwen: Qwen3 30B A3B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-30b-a3b-instruct-2507	Qwen: Qwen3 30B A3B Instruct 2507	262144	235929	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-32b	Qwen: Qwen3 32B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-coder	Qwen: Qwen3 Coder 480B A35B	262144	65536	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-coder-30b-a3b-instruct	Qwen: Qwen3 Coder 30B A3B Instruct	262144	235929	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-coder-flash	Qwen: Qwen3 Coder Flash	1000000	65536	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-coder-next	Qwen: Qwen3 Coder Next	262144	235929	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-next-80b-a3b-instruct	Qwen: Qwen3 Next 80B A3B Instruct	262144	235929	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-vl-235b-a22b-instruct	Qwen: Qwen3 VL 235B A22B Instruct	131072	32768	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-vl-30b-a3b-instruct	Qwen: Qwen3 VL 30B A3B Instruct	262144	16384	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3-vl-8b-instruct	Qwen: Qwen3 VL 8B Instruct	262144	235929	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-122b-a10b	Qwen: Qwen3.5-122B-A10B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-27b	Qwen: Qwen3.5-27B	262144	81920	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-27b:tee	Qwen: Qwen3.5-27B (TEE)	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-35b-a3b	Qwen: Qwen3.5-35B-A3B	262144	81920	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-397b-a17b	Qwen: Qwen3.5 397B A17B	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-9b	Qwen: Qwen3.5-9B	262144	40960	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-flash-02-23	Qwen: Qwen3.5-Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-plus-02-15	Qwen: Qwen3.5 Plus 2026-02-15	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.5-plus-20260420	Qwen: Qwen3.5 Plus 2026-04-20	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.6-27b	Qwen: Qwen3.6 27B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.6-27b:tee	Qwen: Qwen3.6 27B (TEE)	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.6-35b-a3b	Qwen: Qwen3.6 35B A3B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.6-flash	Qwen: Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.6-plus	Qwen: Qwen3.6 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.7-flash	Qwen: Qwen3.7 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.7-max	Qwen: Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.7-plus	Qwen: Qwen3.7 Plus	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.7-plus:batch	Qwen: Qwen3.7 Plus (batch)	262144	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-2.4t-a95b	Qwen: Qwen3.8 2.4T A95B	1000000	900000	text	low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-27b	Qwen: Qwen3.8 27B	262144	235929	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-27b:batch	Qwen: Qwen3.8 27B (batch)	262144	235929	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-27b:tee	Qwen: Qwen3.8 27B (TEE)	262144	65536	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-flash	Qwen: Qwen3.8 Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-max-0902	Qwen: Qwen3.8 Max (0902)	1000000	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-max-0902:batch	Qwen: Qwen3.8 Max (0902) (batch)	262144	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-max-prime	Qwen: Qwen3.8 Max Prime	1000000	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen3.8-omni-flash	Qwen: Qwen3.8 Omni Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen4-35b-a3b	Qwen: Qwen4 35B A3B	1048576	65536	text,image	off=none,low=low,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen4-35b-a3b:tee	Qwen: Qwen4 35B A3B (TEE)	1048576	65536	text,image	off=none,low=low,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	qwen/qwen4-max	Qwen: Qwen4 Max	1000000	131072	text,image	off=none,low=low,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	radixark/daisyrose-27b	RadixArk: DaisyRose 27B	262144	235929	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	recursive/flint-v1.1:free	Recursive: Flint 1.1 (free)	262144	235929	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	reflection/beam-1.0-501b-a23b	Reflection: Beam 1.0 501B A23B	1048576	943718	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	rekaai/reka-edge	Reka Edge	16384	14745	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	relace/relace-search	Relace: Relace Search	256000	128000	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	sakana/fugu-max	Sakana: Fugu Max	1000000	128000	text,image	high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	sakana/fugu-ultra	Sakana: Fugu Ultra	1000000	128000	text,image	high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	sakana/fugu-ultra-v2	Sakana: Fugu Ultra v2	1000000	128000	text,image	high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	sakana/sakana-namazu	Sakana: Sakana Namazu	262144	65536	text,image	off=none,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	scaledown/toolcall:free	ScaleDown: Toolcall (free)	1000000	900000	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	stepfun/step-3.7-flash	StepFun: Step 3.7 Flash	256000	230400	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	stepfun/step-5	StepFun: Step 5	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	tencent/hy3	Tencent: Hy3	262144	128000	text	off=none,low=low,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	tencent/hy4	Tencent: Hy4	1048576	943718	text,image	off=none,low=low,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	tencent/hy4-flash	Tencent: Hy4 flash	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	thinkingmachines/inkling	Thinking Machines: Inkling	524288	471859	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	thinkingmachines/inkling-2-mini	Thinking Machines: Inkling 2 Mini	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	thinkingmachines/inkling-2-mini:tee	Thinking Machines: Inkling 2 Mini (TEE)	262144	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	thinkingmachines/inkling-2-small	Thinking Machines: Inkling 2 Small	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	thinkingmachines/inkling-small	Thinking Machines: Inkling Small	524288	262144	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	thinkingmachines/inkling-small:batch	Thinking Machines: Inkling Small (batch)	524288	262144	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	typesafe/jev-router	TypeSafe: Jev Router	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	upstage/solar-mini-4-5	Upstage: Solar Mini 4.5	524288	131072	text	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	upstage/solar-pro-4-contributor	Upstage: Solar Pro 4 Contributor	524288	131072	text	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	upstage/solar-pro4	Upstage: Solar Pro 4	524288	131072	text	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	x-ai/grok-4.20	SpaceXSI: Grok 4.20	2000000	1800000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	x-ai/grok-4.3	SpaceXSI: Grok 4.3	1000000	900000	text,image	off=none,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	x-ai/grok-4.3:batch	SpaceXSI: Grok 4.3 (batch)	1000000	900000	text,image	off=none,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	x-ai/grok-4.5	SpaceXSI: Grok 4.5	500000	450000	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	x-ai/grok-4.6	SpaceXSI: Grok 4.6	500000	450000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	x-ai/grok-4.6:batch	SpaceXSI: Grok 4.6 (batch)	500000	450000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	x-ai/grok-4.7	SpaceXSI: Grok 4.7	500000	450000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	x-ai/grok-4.7:batch	SpaceXSI: Grok 4.7 (batch)	500000	450000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	xiaomi/mimo-v2.6-flash	Xiaomi: MiMo-V2.6-Flash	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	xiaomi/mimo-v2.6-flash-mopd	Xiaomi: MiMo-V2.6-Flash-MOPD	1048576	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	xiaomi/mimo-v2.6-pro	Xiaomi: MiMo-V2.6-Pro	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	xiaomi/mimo-v2.6-pro-ultraspeed	Xiaomi: MiMo-V2.6-Pro-UltraSpeed	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-4.5	Z.ai: GLM 4.5	131072	98304	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-4.5-air	Z.ai: GLM 4.5 Air	131072	98304	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-4.5v	Z.ai: GLM 4.5V	65536	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-4.6	Z.ai: GLM 4.6	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-4.6v	Z.ai: GLM 4.6V	131072	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-4.7	Z.ai: GLM 4.7	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-4.7-flash	Z.ai: GLM 4.7 Flash	131072	117964	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5	Z.ai: GLM 5	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5-turbo	Z.ai: GLM 5 Turbo	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.1	Z.ai: GLM 5.1	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.1:tee	Z.ai: GLM 5.1 (TEE)	202752	65535	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.2	Z.ai: GLM 5.2	1048576	943718	text	off=none,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.3	Z.ai: GLM 5.3	1048576	943718	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.3-flash	Z.ai: GLM 5.3 Flash	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.3-flash:batch	Z.ai: GLM 5.3 Flash (batch)	1048575	943717	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.3-flash:tee	Z.ai: GLM 5.3 Flash (TEE)	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.3-flashx	Z.ai: GLM 5.3 FlashX	1048576	131072	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.3-flashx-legal	Z.ai: GLM 5.3 FlashX Legal	1048576	131072	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.3-prime	Z.ai: GLM 5.3 Prime	1000000	131072	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.3:batch	Z.ai: GLM 5.3 (batch)	1048575	943717	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5.4	Z.ai: GLM 5.4	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	z-ai/glm-5v-turbo	Z.ai: GLM 5V Turbo	202752	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
qwen-token-plan	Qwen Token Plan Team	openai-completions	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	QWEN_TOKEN_PLAN_TEAM_API_KEY,QWEN_TOKEN_PLAN_API_KEY		by-protocol	QWEN_TOKEN_PLAN_TEAM_API_KEY,QWEN_TOKEN_PLAN_API_KEY	19
openai-completions	deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1000000	384000	text	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.1	GLM-5.1	202752	128000	text	off=,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.4	GLM-5.4	1048576	131072	text,image	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	kimi-k2.6	Kimi K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	kimi-k2.7-code	Kimi K2.7 Code	262144	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,medium=medium,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.6-flash	Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.6-plus	Qwen3.6 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.7-max	Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
qwen-token-plan-cn	Qwen Token Plan Team CN	openai-completions	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	QWEN_TOKEN_PLAN_TEAM_CN_API_KEY,QWEN_TOKEN_PLAN_CN_API_KEY		by-protocol	QWEN_TOKEN_PLAN_TEAM_CN_API_KEY,QWEN_TOKEN_PLAN_CN_API_KEY	19
openai-completions	deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1000000	384000	text	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.1	GLM-5.1	202752	128000	text	off=,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.4	GLM-5.4	1048576	131072	text,image	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	kimi-k2.6	Kimi K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	kimi-k2.7-code	Kimi K2.7 Code	262144	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,medium=medium,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.6-flash	Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.6-plus	Qwen3.6 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.7-max	Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
qwen-token-plan-individual	Qwen Token Plan Individual	openai-completions	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	QWEN_TOKEN_PLAN_INDIVIDUAL_API_KEY,QWEN_TOKEN_PLAN_API_KEY		by-protocol	QWEN_TOKEN_PLAN_INDIVIDUAL_API_KEY,QWEN_TOKEN_PLAN_API_KEY	13
openai-completions	deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1000000	384000	text	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.6-flash	Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.7-max	Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1
qwen-token-plan-individual-cn	Qwen Token Plan Individual CN	openai-completions	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	QWEN_TOKEN_PLAN_INDIVIDUAL_CN_API_KEY,QWEN_TOKEN_PLAN_CN_API_KEY		by-protocol	QWEN_TOKEN_PLAN_INDIVIDUAL_CN_API_KEY,QWEN_TOKEN_PLAN_CN_API_KEY	13
openai-completions	deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1000000	384000	text	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.6-flash	Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.7-max	Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
openai-completions	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1
radius	Radius	pi-messages	https://radius.pi.dev/v1	RADIUS_API_KEY		by-protocol	RADIUS_API_KEY	40
pi-messages	balanced	Balanced	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1
pi-messages	cheap	Cheap	1000000	131072	text,image	off=none,low=low,high=high,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-fable-5-1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-fable-5-2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-haiku-4-5	Claude Haiku 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://radius.pi.dev/v1						1
pi-messages	claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-opus-4-5	Claude Opus 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://radius.pi.dev/v1						1
pi-messages	claude-opus-4-8	Claude Opus 4.8	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-opus-5	Claude Opus 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-opus-5-5	Claude Opus 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	131072	text,image	off=none,low=low,high=high,max=max	https://radius.pi.dev/v1						1
pi-messages	gemini-3.8-flash	Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://radius.pi.dev/v1						1
pi-messages	gemini-4-argon	Gemini 4 Argon	1048576	32768	text,image	low=low,medium=medium,high=high	https://radius.pi.dev/v1						1
pi-messages	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1
pi-messages	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1
pi-messages	gemini-4-neon-fast	Gemini 4 Neon Fast	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1
pi-messages	glm-5.3	GLM-5.3	1048576	128000	text	low=low,high=high,max=max	https://radius.pi.dev/v1						1
pi-messages	glm-5.3-flash	GLM-5.3 Flash	1048576	131072	text,image	low=low,high=high,max=max	https://radius.pi.dev/v1						1
pi-messages	glm-5.4	GLM-5.4	1048576	131072	text,image	low=low,high=high,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-5.6-luna	GPT 5.6 Luna	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-5.6-sol	GPT 5.6 Sol	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-5.6-terra	GPT 5.6 Terra	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-6-astra	GPT 6 Astra	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-6-luna	GPT 6 Luna	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-6-sol	GPT 6 Sol	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-6.1-sol	GPT 6.1 Sol	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-6.1-terra	GPT 6.1 Terra	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-6.2-astra	GPT 6.2 Astra	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	gpt-6.2-sol	GPT 6.2 Sol	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	grok-4.7	Grok 4.7	500000	450000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1
pi-messages	kimi-k3	Kimi K3	1048576	262144	text,image	low=low,high=high,max=max	https://radius.pi.dev/v1						1
pi-messages	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://radius.pi.dev/v1						1
pi-messages	minimax-m3	MiniMax M3	524288	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://radius.pi.dev/v1						1
pi-messages	minimax-m3.1-flash	MiniMax M3.1 Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	mistral-large-4	Mistral Large 4	1048576	262144	text,image	off=none,high=high	https://radius.pi.dev/v1						1
pi-messages	precise	Precise	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1
pi-messages	recursive/flint	Flint (free, trains on data)	262144	235929	text	low=low,medium=medium,high=high	https://radius.pi.dev/v1						1
together	Together	openai-completions	https://api.together.ai/v1	TOGETHER_API_KEY		by-protocol	TOGETHER_API_KEY	23
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash	DeepSeek V4.1 Flash	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017	DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017-fast	DeepSeek V4.1 Flash 1017 Fast	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	elorian-labs/glimpse-1.0	Glimpse 1.0	262144	256000	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	meta-models/Muse-Glimmer-30B	Muse Glimmer 30B	131072	131072	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	meta-models/Muse-Spark-Open-816B-A42B	Muse Spark Open	1048576	131072	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	MiniMaxAI/MiniMax-M3.1-Flash	MiniMax-M3.1-Flash	1048576	524288	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	moonshotai/Kimi-K3	Kimi K3	1048576	1048576	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	moonshotai/Kimi-K3.1-Pro	Kimi K3.1 Pro	1048576	1048576	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	nvidia/NVIDIA-Nemotron-3.5-Super-VL	Nemotron 3.5 Super VL 120B A12B	262144	262144	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	Qwen/Qwen3.5-9B	Qwen3.5 9B	262144	65536	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	Qwen/Qwen3.6-Plus	Qwen3.6 Plus	1000000	65536	text	off=,high=high	https://api.together.ai/v1						0
openai-completions	Qwen/Qwen3.7-Max	Qwen3.7 Max	1000000	131072	text	off=,high=high	https://api.together.ai/v1						0
openai-completions	Qwen/Qwen3.7-Plus	Qwen3.7 Plus	1000000	131072	text	off=,high=high	https://api.together.ai/v1						0
openai-completions	Qwen/Qwen3.8-Flash	Qwen3.8 Flash	1000000	131072	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	Qwen/Qwen4-Max	Qwen4 Max	1000000	262144	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	ricursive-ai/Ripple-65B-Preview	Ripple 65B Preview	131072	131072	text	off=,high=high	https://api.together.ai/v1						0
openai-completions	stepfun-ai/Step-5	Step 5	1048576	65536	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	tencent/Hy4	Hy4	1048576	65536	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	thinkingmachines/Inkling-2-Small	Inkling 2 Small	1048576	262144	text,image	off=,high=high	https://api.together.ai/v1						0
openai-completions	zai-org/GLM-5.2	GLM-5.2	1048575	164000	text	off=,high=high	https://api.together.ai/v1						0
openai-completions	zai-org/GLM-5.3	GLM-5.3	1048575	262144	text	off=,high=high	https://api.together.ai/v1						0
openai-completions	zai-org/GLM-5.3-Flash	GLM-5.3-Flash	1048575	400000	text,image	off=,high=high	https://api.together.ai/v1						0
typesafe	TypeSafe	typesafe-system-one		TYPESAFE_API_KEY		by-protocol	TYPESAFE_API_KEY	0
vercel-ai-gateway	Vercel AI Gateway	anthropic-messages	https://ai-gateway.vercel.sh	AI_GATEWAY_API_KEY		by-protocol	AI_GATEWAY_API_KEY	311
anthropic-messages	alibaba/qwen-3-14b	Qwen3-14B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen-3-30b	Qwen3-30B-A3B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen-3-32b	Qwen 3 32B	128000	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3-coder-30b-a3b	Qwen 3 Coder 30B A3B Instruct	262144	8192	text		https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3-coder-next	Qwen3 Coder Next	256000	256000	text		https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3-next-80b-a3b-instruct	Qwen3 Next 80B A3B Instruct	262144	32768	text		https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3-vl-instruct	Qwen3 VL 235B A22B Instruct	262144	262144	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.5-flash	Qwen 3.5 Flash	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.5-plus	Qwen 3.5 Plus	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.6-27b	Qwen 3.6 27B	256000	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.6-35b-a3b	Qwen 3.6 35B A3B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.6-plus	Qwen 3.6 Plus	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.7-flash	Qwen 3.7 Flash	991000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.7-max	Qwen 3.7 Max	991000	64000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.7-plus	Qwen 3.7 Plus	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.8-2.4t-a95b	Qwen3.8 2.4T A95B	262144	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.8-27b	Qwen3.8 27B	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.8-flash	Qwen 3.8 Flash	991000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.8-max	Qwen 3.8 Max	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.8-max-0902	Qwen3.8 Max 0902	991000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.8-max-prime	Qwen 3.8 Max Prime	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen3.8-omni-flash	Qwen 3.8 Omni Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen4-35b-a3b	Qwen 4 35B A3B	1000000	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	alibaba/qwen4-max	Qwen 4 Max	1000000	384000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	amazon/ergo-1.0	Ergo 1.0	1048576	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	amazon/nova-2-lite	Nova 2 Lite	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	amazon/nova-lite	Nova Lite	300000	8192	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	amazon/nova-micro	Nova Micro	128000	8192	text		https://ai-gateway.vercel.sh						1
anthropic-messages	amazon/nova-pro	Nova Pro	300000	8192	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-fable-5-batch	Claude Fable 5 (Batch)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-fable-5.1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-fable-5.1-batch	Claude Fable 5.1 (Batch)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-fable-5.2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-fable-5.2-batch	Claude Fable 5.2 (Batch)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-fable-5.2-fast	Claude Fable 5.2 (Fast)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-haiku-4.5	Claude Haiku 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-haiku-4.5-batch	Claude Haiku 4.5 (Batch)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-haiku-5.5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-haiku-5.5-batch	Claude Haiku 5.5 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.5	Claude Opus 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.5-batch	Claude Opus 4.5 (Batch)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.6	Claude Opus 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.6-batch	Claude Opus 4.6 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.7	Claude Opus 4.7	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.7-batch	Claude Opus 4.7 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.8	Claude Opus 4.8	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.8-batch	Claude Opus 4.8 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-4.8-fast	Claude Opus 4.8 (Fast)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-5	Claude Opus 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-5-batch	Claude Opus 5 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-5-fast	Claude Opus 5 (Fast)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-5.5	Claude Opus 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-5.5-batch	Claude Opus 5.5 (Batch)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-opus-5.5-fast	Claude Opus 5.5 (Fast)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-sonnet-4.5	Claude Sonnet 4.5	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-sonnet-4.6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-sonnet-4.6-batch	Claude Sonnet 4.6 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-sonnet-5-batch	Claude Sonnet 5 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-sonnet-5.5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	anthropic/claude-sonnet-5.5-batch	Claude Sonnet 5.5 (Batch)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1
anthropic-messages	bytedance/seed-2.1-turbo	Seed 2.1 Turbo	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	callstack/apex	Apex	262144	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	cohere/command-a	Command A	256000	8000	text		https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-r1	DeepSeek-R1	128000	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v3.1	DeepSeek V3.1	163840	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v3.2	DeepSeek V3.2	128000	8000	text		https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v3.2-thinking	DeepSeek V3.2 Thinking	128000	8000	text		https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4-flash	DeepSeek V4 Flash	1000000	384000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4-flash-vision-exp	DeepSeek V4 Flash Vision Exp	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4-pro	DeepSeek V4 Pro	1048600	1048600	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1048600	1048600	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4.1-flash	DeepSeek V4.1 Flash	1048576	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4.1-flash-1017-fast	DeepSeek V4.1 Flash 1017 Fast	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4.1-flash-1017-ultrafast	DeepSeek V4.1 Flash 1017 Ultrafast	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	deepseek/deepseek-v4.1-flash-fast	DeepSeek V4.1 Flash Fast	1048576	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	fireworks/ember-1	Ember-1	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-2.5-flash	Gemini 2.5 Flash	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-2.5-flash-lite	Gemini 2.5 Flash Lite	1048576	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-2.5-flash-lite-batch	Gemini 2.5 Flash Lite (Batch)	1048576	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-2.5-pro	Gemini 2.5 Pro	1048576	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3-flash	Gemini 3 Flash	1000000	65000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3-flash-batch	Gemini 3 Flash (Batch)	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.1-flash-lite	Gemini 3.1 Flash Lite	1000000	65000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.1-flash-lite-batch	Gemini 3.1 Flash Lite (Batch)	1000000	65000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.1-pro-preview	Gemini 3.1 Pro Preview	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.1-pro-preview-batch	Gemini 3.1 Pro Preview (Batch)	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.5-flash	Gemini 3.5 Flash	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.5-flash-lite	Gemini 3.5 Flash Lite	1000000	65000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.5-flash-lite-batch	Gemini 3.5 Flash Lite (Batch)	1000000	65000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.6-flash	Gemini 3.6 Flash	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.6-flash-batch	Gemini 3.6 Flash (Batch)	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.7-flash	Gemini 3.7 Flash	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-3.8-flash	Gemini 3.8 Flash	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-4-argon	Gemini 4 Argon	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-4-carbon	Gemini 4 Carbon	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-4-hydrogen	Gemini 4 Hydrogen	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-4-neon	Gemini 4 Neon	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemini-4-neon-fast	Gemini 4 Neon (Fast)	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemma-4-26b-a4b-it	Gemma 4 26B A4B IT	262144	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	google/gemma-4-31b-it	Gemma 4 31B IT	262144	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	humansand/ampersand-v0.1	Ampersand v0.1	1000000	32768	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	inception/mercury-3	Mercury 3	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	inclusionai/ling-3.0-flash	Ling 3.0 Flash	256000	32000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	inclusionai/ling-3.0-flash-fin	Ling 3.0 Flash Fin	256000	32000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	inclusionai/ling-3.0-flash-sante	Ling 3.0 Flash Sante	256000	32000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	inclusionai/ling-3.0-flash-vl	Ling 3.0 Flash VL	256000	32000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	inclusionai/ling-3.1-flash	Ling 3.1 Flash	262144	32768	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	inclusionai/ling-3.1-flash-1019	Ling 3.1 Flash 1019	1000000	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	interfaze/interfaze-beta	Interfaze Beta	1000000	32000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	liquid/lfm2.5-24b-a2b	LFM2.5-24B-A2B	128000	8200	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meituan/longcat-2.5	LongCat 2.5	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/llama-3.1-70b	Llama 3.1 70B Instruct	128000	8192	text		https://ai-gateway.vercel.sh						1
anthropic-messages	meta/llama-3.1-8b	Llama 3.1 8B Instruct	128000	8192	text		https://ai-gateway.vercel.sh						1
anthropic-messages	meta/llama-3.3-70b	Llama 3.3 70B Instruct	128000	8192	text		https://ai-gateway.vercel.sh						1
anthropic-messages	meta/llama-4-maverick	Llama 4 Maverick 17B Instruct	128000	8192	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	meta/llama-4-scout	Llama 4 Scout 17B Instruct	128000	8192	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-ember	Muse Ember	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-ember-1.1	Muse Ember 1.1	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-glimmer-30b	Muse Glimmer 30B	131072	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-spark-1.1	Muse Spark 1.1	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-spark-1.2	Muse Spark 1.2	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-spark-1.2-contributor	Muse Spark 1.2 Contributor	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-spark-1.3	Muse Spark 1.3	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-spark-1.3-contributor	Muse Spark 1.3 Contributor	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-spark-open	Muse Spark Open	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	meta/muse-wonder-1.0	Muse Wonder	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	minimax/minimax-m2.1	MiniMax M2.1	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	minimax/minimax-m2.5	MiniMax M2.5	1000000	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	minimax/minimax-m2.7	MiniMax M2.7	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	minimax/minimax-m3	MiniMax M3	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	minimax/minimax-m3.1-flash	MiniMax-M3.1-Flash	1000000	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	minimax/minimax-m4	MiniMax M4	1000000	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/codestral	Mistral Codestral	128000	4000	text		https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/ministral-14b	Ministral 14B	262144	256000	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/ministral-3b	Ministral 3B	131072	4000	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/ministral-8b	Ministral 8B	262144	4000	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/mistral-large-3	Mistral Large 3	262144	256000	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/mistral-large-4	Mistral Large 4	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/mistral-medium-3.5	Mistral Medium Latest	262144	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/mistral-nemo	Mistral Nemo 12B	131072	131072	text		https://ai-gateway.vercel.sh						1
anthropic-messages	mistral/mistral-small	Mistral Small	262144	4000	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	mixedbread/toast-1	Toast 1	131000	4000	text		https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k2	Kimi K2 Instruct	131072	131072	text		https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k2.5	Kimi K2.5	256000	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k2.6	Kimi K2.6	262000	262000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k2.7-code	Kimi K2.7 Code	256000	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k2.7-code-highspeed	Kimi K2.7 Code High Speed	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k3	Kimi K3	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k3-fast	Kimi K3 Fast	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k3.1-pro	Kimi K3.1 Pro	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	moonshotai/kimi-k3.1-pro-highspeed	Kimi K3.1 Pro Highspeed	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	nvidia/nemotron-3-super-120b-a12b	NVIDIA Nemotron 3 Super 120B A12B	256000	32000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	nvidia/nemotron-3-ultra-550b-a55b	Nemotron 3 Ultra	1000000	65000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	nvidia/nemotron-3.5-lightning	Nemotron 3.5 Lightning 30B	262144	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	nvidia/nemotron-3.5-lightning-free	Nemotron 3.5 Lightning Free	1000000	65000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	nvidia/nemotron-3.5-super-vl	NVIDIA Nemotron 3.5 Super VL	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	nvidia/nemotron-nano-12b-v2-vl	Nvidia Nemotron Nano 12B V2 VL	131072	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	nvidia/nemotron-nano-9b-v2	Nvidia Nemotron Nano 9B V2	131072	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4.1	GPT-4.1	1047576	32768	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4.1-batch	GPT-4.1 (Batch)	1047576	32768	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4.1-fast	GPT-4.1 (Fast)	1047576	32768	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4.1-mini	GPT-4.1 mini	1047576	32768	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4.1-mini-batch	GPT-4.1 mini (Batch)	1047576	32768	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4.1-mini-fast	GPT-4.1 mini (Fast)	1047576	32768	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4.1-nano	GPT-4.1 nano	1047576	32768	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4o	GPT-4o	128000	16384	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4o-batch	GPT-4o (Batch)	128000	16384	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4o-fast	GPT-4o (Fast)	128000	16384	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4o-mini	GPT-4o mini	128000	16384	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4o-mini-batch	GPT-4o mini (Batch)	128000	16384	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-4o-mini-fast	GPT-4o mini (Fast)	128000	16384	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5	GPT-5	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-batch	GPT-5 (Batch)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-codex	GPT-5-Codex	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-fast	GPT-5 (Fast)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-mini	GPT-5 mini	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-mini-batch	GPT-5 mini (Batch)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-mini-fast	GPT-5 mini (Fast)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-nano	GPT-5 nano	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-nano-batch	GPT-5 nano (Batch)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-pro	GPT-5 pro	400000	272000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5-pro-batch	GPT-5 pro (Batch)	400000	272000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.1-codex	GPT-5.1-Codex	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.1-codex-max	GPT 5.1 Codex Max	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.1-codex-mini	GPT 5.1 Codex Mini	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.1-thinking	GPT 5.1 Thinking	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.1-thinking-fast	GPT 5.1 Thinking (Fast)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.2	GPT 5.2	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.2-batch	GPT 5.2 (Batch)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.2-codex	GPT 5.2 Codex	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.2-fast	GPT 5.2 (Fast)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.2-pro	GPT 5.2 	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.3-codex	GPT 5.3 Codex	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.3-codex-fast	GPT 5.3 Codex (Fast)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4	GPT 5.4	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4-batch	GPT 5.4 (Batch)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4-fast	GPT 5.4 (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4-mini	GPT 5.4 Mini	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4-mini-batch	GPT 5.4 Mini (Batch)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4-mini-fast	GPT 5.4 Mini (Fast)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4-nano	GPT 5.4 Nano	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4-nano-batch	GPT 5.4 Nano (Batch)	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.4-pro	GPT 5.4 Pro	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.5	GPT 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.5-batch	GPT 5.5 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.5-fast	GPT 5.5 (Fast)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.5-pro	GPT 5.5 Pro	1000000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.5-pro-batch	GPT 5.5 Pro (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-luna	GPT 5.6 Luna	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-luna-batch	GPT 5.6 Luna (Batch)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-luna-fast	GPT 5.6 Luna (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-sol	GPT 5.6 Sol	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-sol-batch	GPT 5.6 Sol (Batch)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-sol-fast	GPT 5.6 Sol (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-terra	GPT 5.6 Terra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-terra-batch	GPT 5.6 Terra (Batch)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-5.6-terra-fast	GPT 5.6 Terra (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-astra	GPT-6 Astra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-astra-batch	GPT-6 Astra (Batch)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-astra-fast	GPT-6 Astra (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-luna	GPT-6 Luna	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-luna-batch	GPT-6 Luna (Batch)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-luna-fast	GPT-6 Luna (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-sol	GPT-6 Sol	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-sol-batch	GPT-6 Sol (Batch)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6-sol-fast	GPT-6 Sol (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.1-sol	GPT-6.1 Sol	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.1-sol-batch	GPT-6.1 Sol (Batch)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.1-sol-fast	GPT-6.1 Sol (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.1-terra	GPT-6.1 Terra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.1-terra-fast	GPT-6.1 Terra (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.2-astra	GPT-6.2 Astra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.2-astra-fast	GPT-6.2 Astra (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.2-sol	GPT-6.2 Sol	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-6.2-sol-fast	GPT-6.2 Sol (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-oss-120b	GPT OSS 120B	131072	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-oss-20b	GPT OSS 20B	131072	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-oss-safeguard-120b	GPT OSS Safeguard 120B	128000	16000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/gpt-oss-safeguard-20b	GPT OSS Safeguard 20B	128000	16000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/o1	o1	200000	100000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/o3	o3	200000	100000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/o3-fast	o3 (Fast)	200000	100000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/o3-mini	o3-mini	200000	100000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/o3-pro	o3 Pro	200000	100000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	openai/o4-mini	o4-mini	200000	100000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	paperinstruments/ultramarine-1-flash	Ultramarine 1 Flash	1048576	131000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	particle/particle-1	Particle-1	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	quiverai/arrow-2	Arrow 2	131072	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	quiverai/arrow-2-telos	Arrow 2 Telos	131072	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	recursive/flint-v1.1	Flint v1.1	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	reflection/beam	Beam 1.0	1048576	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	reflection/beam-contributor	Beam 1.0 Contributor	1048576	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	sakana/fugu-max	Fugu Max	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	sakana/fugu-ultra	Fugu Ultra	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	sakana/fugu-ultra-v2	Fugu Ultra v2	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	sakana/namazu	Sakana Namazu	256000	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	scaledown/toolcall	Toolcall	1000000	4096	text		https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-multi-agent	Grok 4.20 Multi-Agent	2000000	2000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-multi-agent-batch	Grok 4.20 Multi-Agent (Batch)	2000000	2000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-multi-agent-beta	Grok 4.20 Multi Agent Beta	2000000	2000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-non-reasoning	Grok 4.20 Non-Reasoning	2000000	2000000	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-non-reasoning-batch	Grok 4.20 Non-Reasoning (Batch)	2000000	2000000	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-non-reasoning-beta	Grok 4.20 Beta Non-Reasoning	2000000	2000000	text,image		https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-reasoning	Grok 4.20 Reasoning	2000000	2000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-reasoning-batch	Grok 4.20 Reasoning (Batch)	2000000	2000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.20-reasoning-beta	Grok 4.20 Beta Reasoning	2000000	2000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.3	Grok 4.3	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.3-batch	Grok 4.3 (Batch)	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.5	Grok 4.5	500000	500000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.6	Grok 4.6	500000	500000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-4.7	Grok 4.7	500000	500000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	spacexai/grok-voice-3.0	Grok Voice 3.0	4096	4096	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	stealth/glyph-cluster	Glyph Cluster	256000	256000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	stepfun/step-3.7-flash	Step 3.7 Flash	256000	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	stepfun/step-5	Step 5	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	stepfun/step-5-preview	Step 5 Preview	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	subquadratic/subq-savant-1.4	SubQ Savant 1.4	4194304	4194304	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	tencent/hy3	Tencent Hy3	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	tencent/hy4	Tencent Hy4	1024000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	tencent/hy4-flash	Hy4 Flash	1024000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	tencent/hy4-preview	Tencent Hy4 Preview	1024000	64000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	thinkingmachines/inkling	Inkling	256000	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	thinkingmachines/inkling-2-mini	Inkling 2 Mini	1048576	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	thinkingmachines/inkling-2-small	Inkling 2 Small	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	thinkingmachines/inkling-small	Inkling Small	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	xiaomi/mimo-v2.6-flash	MiMo V2.6 Flash	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	xiaomi/mimo-v2.6-pro	MiMo V2.6 Pro	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	xiaomi/mimo-v2.6-pro-ultraspeed	MiMo V2.6 Pro UltraSpeed	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-4.5	GLM 4.5	128000	96000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-4.5-air	GLM 4.5 Air	128000	96000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-4.5v	GLM 4.5V	66000	16000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-4.6	GLM 4.6	200000	96000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-4.7	GLM 4.7	200000	120000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-4.7-flash	GLM 4.7 Flash	200000	131000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-4.7-flashx	GLM 4.7 FlashX	200000	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5	GLM 5	202800	131100	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5-turbo	GLM 5 Turbo	202800	131100	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.1	GLM 5.1	202800	64000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.2	GLM 5.2	1000000	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.2-fast	GLM 5.2 Fast	1000000	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.3	GLM 5.3	1000000	1000000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.3-fast	GLM 5.3 Fast	1048576	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.3-flash	GLM 5.3 Flash	1000000	131000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.3-flashx	GLM 5.3 FlashX	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.3-flashx-legal	GLM 5.3 FlashX Legal	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5.4	GLM 5.4	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
anthropic-messages	zai/glm-5v-turbo	GLM 5V Turbo	200000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1
xai	xAI	openai-responses	https://api.x.ai/v1	XAI_API_KEY		by-protocol	XAI_API_KEY	4
openai-responses	grok-4.3	Grok 4.3	1000000	30000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://api.x.ai/v1						0
openai-responses	grok-4.5	Grok 4.5	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.x.ai/v1						0
openai-responses	grok-4.6	Grok 4.6	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.x.ai/v1						0
openai-responses	grok-4.7	Grok 4.7	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.x.ai/v1						0
xiaomi	Xiaomi	openai-completions	https://api.xiaomimimo.com/v1	XIAOMI_API_KEY		by-protocol	XIAOMI_API_KEY	3
openai-completions	mimo-v2.6-flash	MiMo-V2.6-Flash	1048576	131072	text,image	off=off,high=high	https://api.xiaomimimo.com/v1	deepseek					1
openai-completions	mimo-v2.6-pro	MiMo-V2.6-Pro	1048576	131072	text,image	off=off,high=high	https://api.xiaomimimo.com/v1	deepseek					1
openai-completions	mimo-v2.6-pro-ultraspeed	MiMo-V2.6-Pro-UltraSpeed	1048576	131072	text,image	off=off,high=high	https://api.xiaomimimo.com/v1	deepseek					1
xiaomi-token-plan-ams	Xiaomi Token Plan AMS	openai-completions	https://token-plan-ams.xiaomimimo.com/v1	XIAOMI_TOKEN_PLAN_AMS_API_KEY		by-protocol	XIAOMI_TOKEN_PLAN_AMS_API_KEY	3
openai-completions	mimo-v2.6-flash	MiMo-V2.6-Flash	1048576	131072	text,image	off=off,high=high	https://token-plan-ams.xiaomimimo.com/v1	deepseek					1
openai-completions	mimo-v2.6-pro	MiMo-V2.6-Pro	1048576	131072	text,image	off=off,high=high	https://token-plan-ams.xiaomimimo.com/v1	deepseek					1
openai-completions	mimo-v2.6-pro-ultraspeed	MiMo-V2.6-Pro-UltraSpeed	1048576	131072	text,image	off=off,high=high	https://token-plan-ams.xiaomimimo.com/v1	deepseek					1
xiaomi-token-plan-cn	Xiaomi Token Plan CN	openai-completions	https://token-plan-cn.xiaomimimo.com/v1	XIAOMI_TOKEN_PLAN_CN_API_KEY		by-protocol	XIAOMI_TOKEN_PLAN_CN_API_KEY	3
openai-completions	mimo-v2.6-flash	MiMo-V2.6-Flash	1048576	131072	text,image	off=off,high=high	https://token-plan-cn.xiaomimimo.com/v1	deepseek					1
openai-completions	mimo-v2.6-pro	MiMo-V2.6-Pro	1048576	131072	text,image	off=off,high=high	https://token-plan-cn.xiaomimimo.com/v1	deepseek					1
openai-completions	mimo-v2.6-pro-ultraspeed	MiMo-V2.6-Pro-UltraSpeed	1048576	131072	text,image	off=off,high=high	https://token-plan-cn.xiaomimimo.com/v1	deepseek					1
xiaomi-token-plan-sgp	Xiaomi Token Plan SGP	openai-completions	https://token-plan-sgp.xiaomimimo.com/v1	XIAOMI_TOKEN_PLAN_SGP_API_KEY		by-protocol	XIAOMI_TOKEN_PLAN_SGP_API_KEY	3
openai-completions	mimo-v2.6-flash	MiMo-V2.6-Flash	1048576	131072	text,image	off=off,high=high	https://token-plan-sgp.xiaomimimo.com/v1	deepseek					1
openai-completions	mimo-v2.6-pro	MiMo-V2.6-Pro	1048576	131072	text,image	off=off,high=high	https://token-plan-sgp.xiaomimimo.com/v1	deepseek					1
openai-completions	mimo-v2.6-pro-ultraspeed	MiMo-V2.6-Pro-UltraSpeed	1048576	131072	text,image	off=off,high=high	https://token-plan-sgp.xiaomimimo.com/v1	deepseek					1
zai	Z.AI	openai-completions	https://api.z.ai/api/coding/paas/v4	ZAI_API_KEY		by-protocol	ZAI_API_KEY	8
openai-completions	glm-4.7	GLM-4.7	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.z.ai/api/coding/paas/v4	zai					1
openai-completions	glm-5-turbo	GLM-5-Turbo	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.z.ai/api/coding/paas/v4	zai					1
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	off=none,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1
openai-completions	glm-5.2-highspeed	GLM-5.2 Highspeed	1000000	131072	text	off=none,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1
openai-completions	glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	low=low,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1
openai-completions	glm-5.3-highspeed	GLM-5.3 Highspeed	1000000	131072	text	low=low,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1
openai-completions	glm-5.4	GLM-5.4	1000000	131072	text,image	low=low,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1
zai-coding-cn	Z.AI Coding CN	openai-completions	https://open.bigmodel.cn/api/coding/paas/v4	ZAI_CODING_CN_API_KEY		by-protocol	ZAI_CODING_CN_API_KEY	3
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://open.bigmodel.cn/api/coding/paas/v4	zai					1
openai-completions	glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	low=low,high=high,max=max	https://open.bigmodel.cn/api/coding/paas/v4	zai					1
openai-completions	glm-5.4	GLM-5.4	1000000	131072	text,image	low=low,high=high,max=max	https://open.bigmodel.cn/api/coding/paas/v4	zai					1
google-ai-ultra	Google AI Ultra plan	google-interactions	https://generativelanguage.googleapis.com/v1beta			oauth-only	GOOGLE_AI_ULTRA_ACCESS_TOKEN	4
google-interactions	gemini-3.5-flash-lite	Gemini 3.5 Flash-Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-interactions	gemini-4-carbon	Gemini 4 Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-interactions	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1
google-interactions	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1
)DSHCAT";

std::vector<std::string_view> splitTabs(std::string_view line) {
  std::vector<std::string_view> out;
  size_t start = 0;
  while (true) {
    const size_t pos = line.find('\t', start);
    if (pos == std::string_view::npos) {
      out.push_back(line.substr(start));
      return out;
    }
    out.push_back(line.substr(start, pos - start));
    start = pos + 1;
  }
}

std::vector<std::string> splitCsv(std::string_view raw) {
  std::vector<std::string> out;
  if (raw.empty()) return out;
  size_t start = 0;
  while (true) {
    const size_t pos = raw.find(',', start);
    out.emplace_back(raw.substr(start, pos == std::string_view::npos ? pos : pos - start));
    if (pos == std::string_view::npos) return out;
    start = pos + 1;
  }
}

bool parsePositive(std::string_view raw, int64_t& out) {
  if (raw.empty()) return false;
  int64_t value = 0;
  for (char c : raw) {
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
  }
  out = value;
  return true;
}

CatalogAuth parseAuthKind(std::string_view s) {
  if (s == "anthropic-token-aware") return CatalogAuth::AnthropicTokenAware;
  if (s == "azure") return CatalogAuth::Azure;
  if (s == "cloudflare-gateway") return CatalogAuth::CloudflareGateway;
  if (s == "aws-bedrock") return CatalogAuth::AwsBedrock;
  if (s == "google-cloud") return CatalogAuth::GoogleCloud;
  if (s == "oauth-only") return CatalogAuth::OAuthOnly;
  return CatalogAuth::ByProtocol;
}

std::vector<std::pair<std::string, std::string>> parseEfforts(std::string_view raw) {
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& item : splitCsv(raw)) {
    const size_t eq = item.find('=');
    if (eq != std::string::npos) out.emplace_back(item.substr(0, eq), item.substr(eq + 1));
  }
  return out;
}

std::vector<std::pair<std::string, std::string>> parseHeaders(std::string_view raw) {
  std::vector<std::pair<std::string, std::string>> out;
  if (raw.empty()) return out;
  size_t start = 0;
  while (start <= raw.size()) {
    const size_t pos = raw.find('|', start);
    const std::string_view item = raw.substr(start, pos == std::string_view::npos ? pos : pos - start);
    const size_t colon = item.find(':');
    if (colon != std::string_view::npos) {
      std::string_view value = item.substr(colon + 1);
      while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
      out.emplace_back(std::string(item.substr(0, colon)), std::string(value));
    }
    if (pos == std::string_view::npos) break;
    start = pos + 1;
  }
  return out;
}

std::vector<CatalogProviderSpec> parseCatalogTable() {
  std::vector<CatalogProviderSpec> out;
  const std::string table_storage = std::string(detail::kCatalogTablePart1) + kCatalogTableTail;
  const std::string_view all(table_storage);
  size_t pos = 0;
  auto nextLine = [&]() -> std::string_view {
    if (pos >= all.size()) return {};
    const size_t eol = all.find('\n', pos);
    const std::string_view line = eol == std::string_view::npos ? all.substr(pos) : all.substr(pos, eol - pos);
    pos = eol == std::string_view::npos ? all.size() : eol + 1;
    return line;
  };
  while (pos < all.size()) {
    const std::string_view line = nextLine();
    if (line.empty()) continue;  // kCatalogTable 首尾换行
    const auto f = splitTabs(line);
    if (f.size() != 9) throw std::runtime_error("provider_catalog: malformed provider row");
    CatalogProviderSpec p;
    p.id = std::string(f[0]);
    p.display_name = std::string(f[1]);
    p.protocol = std::string(f[2]);
    p.default_base_url = std::string(f[3]);
    p.env = splitCsv(f[4]);
    p.base_url_env = splitCsv(f[5]);
    p.auth = parseAuthKind(f[6]);
    p.credential_envs = splitCsv(f[7]);
    int64_t model_count = 0;
    if (!parsePositive(f[8], model_count)) continue;
    p.models.reserve(static_cast<size_t>(model_count));
    for (int64_t i = 0; i < model_count; ++i) {
      const auto mf = splitTabs(nextLine());
      if (mf.size() != 14) throw std::runtime_error("provider_catalog: malformed model row");
      CatalogModelSpec m;
      m.protocol = std::string(mf[0]);
      m.id = std::string(mf[1]);
      m.name = std::string(mf[2]);
      int64_t ctx = 0, max_tok = 0;
      parsePositive(mf[3], ctx);
      parsePositive(mf[4], max_tok);
      m.context_window = ctx;
      m.max_tokens = static_cast<int>(max_tok);
      for (auto& mod : splitCsv(mf[5])) {
        if (mod == "image") m.input_image = true;
        if (mod == "text") m.input_text = true;
      }
      m.reasoning_efforts = parseEfforts(mf[6]);
      m.reasoning_efforts_specified = true;
      m.has_reasoning_efforts = !m.reasoning_efforts.empty();
      m.base_url = std::string(mf[7]);
      m.thinking_format = std::string(mf[8]);
      m.prompt_cache_key_mode = std::string(mf[9]);
      m.requires_non_null_assistant_content = (mf[10] == "1");
      m.requires_tools_with_tool_history = (mf[11] == "1");
      m.headers = parseHeaders(mf[12]);
      m.supports_long_cache_retention = (mf[13] == "1");
      p.models.push_back(std::move(m));
    }
    out.push_back(std::move(p));
  }
  return out;
}

}  // namespace

const std::vector<CatalogProviderSpec>& builtinProviderCatalog() {
  static const std::vector<CatalogProviderSpec> kCatalog = parseCatalogTable();
  return kCatalog;
}

const CatalogProviderSpec* findBuiltinProviderSpec(std::string_view id) {
  for (const auto& p : builtinProviderCatalog()) {
    if (p.id == id) return &p;
  }
  return nullptr;
}

bool isSupportedCatalogProtocol(std::string_view protocol) noexcept {
  return protocol == "anthropic-messages" || protocol == "openai-completions" ||
         protocol == "openai-responses" || protocol == "azure-openai-responses" ||
         protocol == "google-generative-ai" || protocol == "google-vertex" ||
         protocol == "deepseek-messages" || protocol == "bedrock-converse-stream" ||
         protocol == "mistral-conversations" || protocol == "openai-codex-responses" ||
         protocol == "pi-messages" || protocol == "google-interactions";
}

const CatalogModelSpec* findBuiltinModelSpec(const CatalogProviderSpec& provider, std::string_view model_id) {
  for (const auto& m : provider.models) {
    if (m.id == model_id) return &m;
  }
  return nullptr;
}

compat::ModelDefinition builtinModelToDefinition(const CatalogModelSpec& model) {
  compat::ModelDefinition def;
  def.id = model.id;
  def.name = model.name;
  def.context_window = model.context_window;
  def.max_tokens = model.max_tokens;
  if (model.input_text) def.input_modalities.push_back("text");
  if (model.input_image) def.input_modalities.push_back("image");
  if (def.input_modalities.empty()) def.input_modalities.push_back("text");
  def.reasoning_efforts_specified = model.reasoning_efforts_specified;
  def.has_reasoning_efforts = model.has_reasoning_efforts;
  def.reasoning_efforts = model.reasoning_efforts;
  return def;
}

}  // namespace dsh::llm
