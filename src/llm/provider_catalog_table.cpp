// 由 rc.4 的 provider-data.generated.ts 与锁定的 pi-ai 1.9.0 模型快照离线生成的只读目录表（前半）。
#include "llm/provider_catalog_internal.h"

namespace dsh::llm::detail {

extern const char* const kCatalogTablePart1 = R"DSHCAT(
amazon-bedrock	Amazon Bedrock	bedrock-converse-stream		AWS_BEARER_TOKEN_BEDROCK,AWS_PROFILE,AWS_ACCESS_KEY_ID,AWS_SECRET_ACCESS_KEY,AWS_CONTAINER_CREDENTIALS_RELATIVE_URI,AWS_CONTAINER_CREDENTIALS_FULL_URI,AWS_WEB_IDENTITY_TOKEN_FILE	AWS_REGION,AWS_DEFAULT_REGION	aws-bedrock	AWS_BEARER_TOKEN_BEDROCK,AWS_ACCESS_KEY_ID,AWS_SECRET_ACCESS_KEY,AWS_SESSION_TOKEN	211
bedrock-converse-stream	amazon.nova-2-lite-v1:0	Nova 2 Lite	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	amazon.nova-lite-v1:0	Nova Lite	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	amazon.nova-micro-v1:0	Nova Micro	128000	10000	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	amazon.nova-pro-v1:0	Nova Pro	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-fable-5-1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-fable-5-2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-haiku-4-5-20251001-v1:0	Claude Haiku 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-opus-4-1-20250805-v1:0	Claude Opus 4.1	200000	32000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-opus-4-5-20251101-v1:0	Claude Opus 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-opus-4-6-v1	Claude Opus 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-opus-4-7	Claude Opus 4.7	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-opus-4-8	Claude Opus 4.8	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-opus-5-5	Claude Opus 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-sonnet-4-5-20250929-v1:0	Claude Sonnet 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-sonnet-4-6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	anthropic.claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	apac.amazon.nova-lite-v1:0	Nova Lite (APAC)	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	apac.amazon.nova-micro-v1:0	Nova Micro (APAC)	128000	10000	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	apac.amazon.nova-pro-v1:0	Nova Pro (APAC)	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-haiku-4-5-20251001-v1:0	Claude Haiku 4.5 (AU)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-haiku-5-5	Claude Haiku 5.5 (AU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-opus-4-6-v1	AU Anthropic Claude Opus 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-opus-4-7	Claude Opus 4.7 (AU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-opus-4-8	Claude Opus 4.8 (AU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-opus-5	Claude Opus 5 (AU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-opus-5-5	Claude Opus 5.5 (AU)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-sonnet-4-5-20250929-v1:0	Claude Sonnet 4.5 (AU)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-sonnet-4-6	AU Anthropic Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-sonnet-5	Claude Sonnet 5 (AU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	au.anthropic.claude-sonnet-5-5	Claude Sonnet 5.5 (AU)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	ca.amazon.nova-lite-v1:0	Nova Lite (CA)	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	ca.anthropic.claude-haiku-5-5	Claude Haiku 5.5 (Canada)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	ca.anthropic.claude-sonnet-5-5	Claude Sonnet 5.5 (Canada)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	deepseek.v3-v1:0	DeepSeek-V3.1	163840	81920	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	deepseek.v3.2	DeepSeek V3.2	163840	81920	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	eu.amazon.nova-2-lite-v1:0	Nova 2 Lite (EU)	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.amazon.nova-lite-v1:0	Nova Lite (EU)	300000	10000	text,image		https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.amazon.nova-micro-v1:0	Nova Micro (EU)	128000	10000	text		https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.amazon.nova-pro-v1:0	Nova Pro (EU)	300000	10000	text,image		https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-haiku-4-5-20251001-v1:0	Claude Haiku 4.5 (EU)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-haiku-5-5	Claude Haiku 5.5 (EU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-opus-4-5-20251101-v1:0	Claude Opus 4.5 (EU)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-opus-4-6-v1	Claude Opus 4.6 (EU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-opus-4-7	Claude Opus 4.7 (EU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-opus-4-8	Claude Opus 4.8 (EU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-opus-5	Claude Opus 5 (EU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-opus-5-5	Claude Opus 5.5 (EU)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-sonnet-4-5-20250929-v1:0	Claude Sonnet 4.5 (EU)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-sonnet-4-6	Claude Sonnet 4.6 (EU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-sonnet-5	Claude Sonnet 5 (EU)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.anthropic.claude-sonnet-5-5	Claude Sonnet 5.5 (EU)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	eu.mistral.pixtral-large-2502-v1:0	Pixtral Large (25.02) (EU)	128000	8192	text,image		https://bedrock-runtime.eu-central-1.amazonaws.com						1
bedrock-converse-stream	global.amazon.ergo-1.0	Ergo 1.0 (Global)	1048576	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.amazon.nova-2-lite-v1:0	Nova 2 Lite (Global)	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-fable-5	Claude Fable 5 (Global)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-fable-5-1	Claude Fable 5.1 (Global)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-fable-5-2	Claude Fable 5.2 (Global)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-haiku-4-5-20251001-v1:0	Claude Haiku 4.5 (Global)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-haiku-5-5	Claude Haiku 5.5 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-opus-4-5-20251101-v1:0	Claude Opus 4.5 (Global)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-opus-4-6-v1	Claude Opus 4.6 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-opus-4-7	Claude Opus 4.7 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-opus-4-8	Claude Opus 4.8 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-opus-5	Claude Opus 5 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-opus-5-5	Claude Opus 5.5 (Global)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-sonnet-4-5-20250929-v1:0	Claude Sonnet 4.5 (Global)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-sonnet-4-6	Claude Sonnet 4.6 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-sonnet-5	Claude Sonnet 5 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.anthropic.claude-sonnet-5-5	Claude Sonnet 5.5 (Global)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.moonshotai.kimi-k3	Kimi K3 (Global)	1048576	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.moonshotai.kimi-k3.1	Kimi K3.1 Pro Highspeed (Global)	1048576	1048576	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-5.6-luna	GPT-5.6 Luna (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-5.6-sol	GPT-5.6 Sol (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-5.6-terra	GPT-5.6 Terra (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-6-astra	GPT-6 Astra (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-6-luna	GPT-6 Luna (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-6-sol	GPT-6 Sol (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-6.1-sol	GPT-6.1 Sol (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-6.1-terra	GPT-6.1 Terra (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-6.2-astra	GPT-6.2 Astra (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.openai.gpt-6.2-sol	GPT-6.2 Sol (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.xai.grok-4.6	Grok 4.6 (Global)	500000	500000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.xai.grok-4.7	Grok 4.7 (Global)	524288	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.zai.glm-5.3	GLM-5.3 (Global)	1000000	128000	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	global.zai.glm-5.4	GLM-5.4 (Global)	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	google.gemma-4-26b-a4b	Gemma 4 26B A4B IT	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	google.gemma-4-31b	Gemma 4 31B IT	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	google.gemma-4-e2b	Gemma 4 E2B IT	131072	8192	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	in.anthropic.claude-haiku-4-5-20251001-v1:0	Claude Haiku 4.5 (India)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	in.anthropic.claude-opus-5	Claude Opus 5 (India)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	in.anthropic.claude-sonnet-5	Claude Sonnet 5 (India)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	in.moonshotai.kimi-k3	Kimi K3 (India)	1048576	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	in.moonshotai.kimi-k3.1	Kimi K3.1 Pro Highspeed (India)	1048576	1048576	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	in.openai.gpt-5.6-luna	GPT-5.6 Luna (India)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	in.openai.gpt-5.6-terra	GPT-5.6 Terra (India)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.amazon.nova-2-lite-v1:0	Nova 2 Lite (JP)	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.anthropic.claude-haiku-4-5-20251001-v1:0	Claude Haiku 4.5 (JP)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.anthropic.claude-haiku-5-5	Claude Haiku 5.5 (JP)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.anthropic.claude-opus-4-7	Claude Opus 4.7 (JP)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.anthropic.claude-opus-4-8	Claude Opus 4.8 (JP)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.anthropic.claude-opus-5-5	Claude Opus 5.5 (JP)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.anthropic.claude-sonnet-4-5-20250929-v1:0	Claude Sonnet 4.5 (JP)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.anthropic.claude-sonnet-4-6	Claude Sonnet 4.6 (JP)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	jp.anthropic.claude-sonnet-5-5	Claude Sonnet 5.5 (JP)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	meta.llama3-1-70b-instruct-v1:0	Llama 3.1 70B Instruct	128000	4096	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	meta.llama3-1-8b-instruct-v1:0	Llama 3.1 8B Instruct	128000	4096	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	meta.llama3-3-70b-instruct-v1:0	Llama 3.3 70B Instruct	128000	4096	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	meta.llama4-maverick-17b-instruct-v1:0	Llama 4 Maverick 17B Instruct	1000000	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	meta.llama4-scout-17b-instruct-v1:0	Llama 4 Scout 17B Instruct	10000000	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	minimax.minimax-m2	MiniMax-M2	204608	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	minimax.minimax-m2.1	MiniMax-M2.1	196608	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	minimax.minimax-m2.5	MiniMax-M2.5	196608	98304	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.devstral-2-123b	Devstral 2 123B	262144	8192	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.magistral-small-2509	Magistral Small 1.2	128000	40000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.ministral-3-14b-instruct	Ministral 14B 3.0	128000	4096	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.ministral-3-3b-instruct	Ministral 3 3B	256000	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.ministral-3-8b-instruct	Ministral 3 8B	128000	4096	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.mistral-large-3-675b-instruct	Mistral Large 3	262144	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.pixtral-large-2502-v1:0	Pixtral Large (25.02)	128000	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.voxtral-mini-3b-2507	Voxtral Mini 3B 2507	32768	4096	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	mistral.voxtral-small-24b-2507	Voxtral Small 24B 2507	32768	8192	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	moonshot.kimi-k2-thinking	Kimi K2 Thinking	262144	16000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	moonshotai.kimi-k2.5	Kimi K2.5	262144	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	nvidia.nemotron-nano-12b-v2	NVIDIA Nemotron Nano 12B v2 VL BF16	131072	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	nvidia.nemotron-nano-3-30b	NVIDIA Nemotron Nano 3 30B	262144	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	nvidia.nemotron-nano-9b-v2	NVIDIA Nemotron Nano 9B v2	131072	8192	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	nvidia.nemotron-super-3-120b	NVIDIA Nemotron 3 Super 120B A12B	262144	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-5.4	GPT-5.4	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-5.5	GPT-5.5	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-5.6-luna	GPT-5.6 Luna	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-5.6-sol	GPT-5.6 Sol	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-5.6-terra	GPT-5.6 Terra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-6-astra	GPT-6 Astra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-6-luna	GPT-6 Luna	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-6-sol	GPT-6 Sol	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-6.1-sol	GPT-6.1 Sol	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-6.1-terra	GPT-6.1 Terra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-6.2-astra	GPT-6.2 Astra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-6.2-sol	GPT-6.2 Sol	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-oss-120b	gpt-oss-120b	131072	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-oss-120b-1:0	gpt-oss-120b	131072	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-oss-20b	gpt-oss-20b	131072	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-oss-20b-1:0	gpt-oss-20b	131072	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-oss-safeguard-120b	GPT OSS Safeguard 120B	128000	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	openai.gpt-oss-safeguard-20b	GPT OSS Safeguard 20B	128000	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	qwen.qwen3-235b-a22b-2507-v1:0	Qwen3 235B-A22B Instruct 2507	262144	131072	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	qwen.qwen3-32b-v1:0	Qwen3 32B	32768	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	qwen.qwen3-coder-30b-a3b-v1:0	Qwen3-Coder 30B-A3B Instruct	262144	131072	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	qwen.qwen3-coder-480b-a35b-v1:0	Qwen3-Coder 480B-A35B Instruct	131072	65536	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	qwen.qwen3-coder-next	Qwen3 Coder Next	262144	65536	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	qwen.qwen3-next-80b-a3b	Qwen3-Next 80B-A3B Instruct	262144	262000	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	qwen.qwen3-vl-235b-a22b	Qwen3 VL 235B A22B Instruct	262144	262000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us-gov.openai.gpt-oss-120b-1:0	gpt-oss-120b (GovCloud)	128000	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us-gov.openai.gpt-oss-20b-1:0	gpt-oss-20b (GovCloud)	128000	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.amazon.ergo-1.0	Ergo 1.0 (US)	1048576	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.amazon.nova-2-lite-v1:0	Nova 2 Lite (US)	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.amazon.nova-lite-v1:0	Nova Lite (US)	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.amazon.nova-micro-v1:0	Nova Micro (US)	128000	10000	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.amazon.nova-pro-v1:0	Nova Pro (US)	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-fable-5	Claude Fable 5 (US)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-fable-5-1	Claude Fable 5.1 (US)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-fable-5-2	Claude Fable 5.2 (US)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-haiku-4-5-20251001-v1:0	Claude Haiku 4.5 (US)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-haiku-5-5	Claude Haiku 5.5 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-opus-4-1-20250805-v1:0	Claude Opus 4.1 (US)	200000	32000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-opus-4-5-20251101-v1:0	Claude Opus 4.5 (US)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-opus-4-6-v1	Claude Opus 4.6 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-opus-4-7	Claude Opus 4.7 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-opus-4-8	Claude Opus 4.8 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-opus-5	Claude Opus 5 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-opus-5-5	Claude Opus 5.5 (US)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-sonnet-4-5-20250929-v1:0	Claude Sonnet 4.5 (US)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-sonnet-4-6	Claude Sonnet 4.6 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-sonnet-5	Claude Sonnet 5 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.anthropic.claude-sonnet-5-5	Claude Sonnet 5.5 (US)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.meta.llama3-1-70b-instruct-v1:0	Llama 3.1 70B Instruct (US)	128000	4096	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.meta.llama3-1-8b-instruct-v1:0	Llama 3.1 8B Instruct (US)	128000	4096	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.meta.llama3-3-70b-instruct-v1:0	Llama 3.3 70B Instruct (US)	128000	4096	text		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.meta.llama4-maverick-17b-instruct-v1:0	Llama 4 Maverick 17B Instruct (US)	1000000	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.meta.llama4-scout-17b-instruct-v1:0	Llama 4 Scout 17B Instruct (US)	10000000	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.mistral.pixtral-large-2502-v1:0	Pixtral Large (25.02) (US)	128000	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.moonshotai.kimi-k3	Kimi K3 (US)	1048576	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.moonshotai.kimi-k3.1	Kimi K3.1 Pro Highspeed (US)	1048576	1048576	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-5.4	GPT-5.4 (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-5.5	GPT-5.5 (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-5.6-luna	GPT-5.6 Luna (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-5.6-sol	GPT-5.6 Sol (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-5.6-terra	GPT-5.6 Terra (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-6-astra	GPT-6 Astra (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-6-luna	GPT-6 Luna (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-6-sol	GPT-6 Sol (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-6.1-sol	GPT-6.1 Sol (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-6.1-terra	GPT-6.1 Terra (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-6.2-astra	GPT-6.2 Astra (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.openai.gpt-6.2-sol	GPT-6.2 Sol (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.writer.palmyra-x4-v1:0	Palmyra X4 (US)	122880	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.writer.palmyra-x5-v1:0	Palmyra X5 (US)	1040000	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.xai.grok-4.6	Grok 4.6 (US)	500000	500000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.xai.grok-4.7	Grok 4.7 (US)	524288	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.zai.glm-5.3	GLM-5.3 (US)	1000000	128000	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	us.zai.glm-5.4	GLM-5.4 (US)	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	writer.palmyra-x4-v1:0	Palmyra X4	122880	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	writer.palmyra-x5-v1:0	Palmyra X5	1040000	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	xai.grok-4.3	Grok 4.3	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	xai.grok-4.6	Grok 4.6	500000	500000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	zai.glm-4.7	GLM-4.7	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	zai.glm-4.7-flash	GLM-4.7-Flash	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
bedrock-converse-stream	zai.glm-5	GLM-5	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1
ant-ling	Ant Ling	openai-completions	https://api.ant-ling.com/v1	ANT_LING_API_KEY		by-protocol	ANT_LING_API_KEY	5
openai-completions	Ling-3.0-flash	Ling 3.0 Flash	262144	32768	text	off=off,high=high	https://api.ant-ling.com/v1	deepseek					0
openai-completions	Ling-3.0-flash-VL	Ling 3.0 Flash VL	262144	32768	text,image	off=off,high=high	https://api.ant-ling.com/v1	deepseek					0
openai-completions	Ling-3.0-tiny	Ling 3.0 Tiny	131072	32768	text	off=off,high=high	https://api.ant-ling.com/v1	deepseek					0
openai-completions	Ling-3.1-flash	Ling 3.1 Flash	1000000	32768	text	off=off,high=high	https://api.ant-ling.com/v1	deepseek					0
openai-completions	Ling-3.2-flash	Ling 3.2 Flash	1000000	32768	text,image	off=off,high=high	https://api.ant-ling.com/v1	deepseek					0
anthropic	Anthropic	anthropic-messages	https://api.anthropic.com	ANTHROPIC_AUTH_TOKEN,ANTHROPIC_OAUTH_TOKEN,ANTHROPIC_API_KEY,ANTHROPIC_FEDERATION_RULE_ID,ANTHROPIC_ORGANIZATION_ID,ANTHROPIC_IDENTITY_TOKEN_FILE,ANTHROPIC_SERVICE_ACCOUNT_ID,ANTHROPIC_WORKSPACE_ID		anthropic-token-aware	ANTHROPIC_AUTH_TOKEN,ANTHROPIC_OAUTH_TOKEN,ANTHROPIC_API_KEY	16
anthropic-messages	claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-fable-5-1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-fable-5-2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-haiku-4-5	Claude Haiku 4.5 (latest)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.anthropic.com						1
anthropic-messages	claude-haiku-4-5-20251001	Claude Haiku 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.anthropic.com						1
anthropic-messages	claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-opus-4-5	Claude Opus 4.5 (latest)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.anthropic.com						1
anthropic-messages	claude-opus-4-5-20251101	Claude Opus 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.anthropic.com						1
anthropic-messages	claude-opus-4-6	Claude Opus 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://api.anthropic.com						1
anthropic-messages	claude-opus-4-7	Claude Opus 4.7	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-opus-4-8	Claude Opus 4.8	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-opus-5	Claude Opus 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-opus-5-5	Claude Opus 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-sonnet-4-6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://api.anthropic.com						1
anthropic-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
anthropic-messages	claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1
azure	Azure	azure-openai-responses		AZURE_OPENAI_API_KEY	AZURE_OPENAI_BASE_URL,AZURE_OPENAI_RESOURCE_NAME	azure	AZURE_OPENAI_API_KEY	42
azure-openai-responses	chat-latest	Chat Latest	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	gpt-4.1	GPT-4.1	1047576	32768	text,image								1
azure-openai-responses	gpt-4.1-mini	GPT-4.1 mini	1047576	32768	text,image								1
azure-openai-responses	gpt-4o	GPT-4o	128000	16384	text,image								1
azure-openai-responses	gpt-4o-2024-08-06	GPT-4o (2024-08-06)	128000	16384	text,image								1
azure-openai-responses	gpt-4o-2024-11-20	GPT-4o (2024-11-20)	128000	16384	text,image								1
azure-openai-responses	gpt-4o-mini	GPT-4o mini	128000	16384	text,image								1
azure-openai-responses	gpt-5	GPT-5	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	gpt-5-mini	GPT-5 Mini	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	gpt-5-nano	GPT-5 Nano	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	gpt-5-pro	GPT-5 Pro	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	gpt-5.1	GPT-5.1	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	gpt-5.2	GPT-5.2	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.2-pro	GPT-5.2 Pro	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.3-codex	GPT-5.3 Codex	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.4	GPT-5.4	1050000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.4-mini	GPT-5.4 mini	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.4-nano	GPT-5.4 nano	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.4-pro	GPT-5.4 Pro	1050000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.5	GPT-5.5	1050000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.5-pro	GPT-5.5 Pro	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh							1
azure-openai-responses	gpt-5.6-cyber	GPT-5.6 Cyber	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-5.6-luna	GPT-5.6 Luna	1050000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-5.6-sol	GPT-5.6 Sol	1050000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-5.6-terra	GPT-5.6 Terra	1050000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6-astra	GPT-6 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6-astra-healthcare	GPT-6 Astra Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6-cyber	GPT-6 Cyber	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6-luna	GPT-6 Luna	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6-sol	GPT-6 Sol	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6.1-sol	GPT-6.1 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6.1-sol-healthcare	GPT-6.1 Sol Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6.1-terra	GPT-6.1 Terra	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6.2-astra	GPT-6.2 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6.2-astra-healthcare	GPT-6.2 Astra Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6.2-sol	GPT-6.2 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-6.2-sol-healthcare	GPT-6.2 Sol Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1
azure-openai-responses	gpt-daybreak-blue-latest	Daybreak Blue	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	gpt-daybreak-red-latest	Daybreak Red	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	o3	o3	200000	100000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high							1
azure-openai-responses	o3-pro	o3-pro	200000	100000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high							1
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,low=low,medium=medium,high=high							0
baseten	Baseten	openai-completions	https://inference.baseten.co/v1	BASETEN_API_KEY		by-protocol	BASETEN_API_KEY	14
openai-completions	deepseek-ai/DeepSeek-V4-Pro-0813	DeepSeek V4 Pro 0813	1048576	262144	text	off=none,low=low,high=high,max=max	https://inference.baseten.co/v1						0
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017	DeepSeek V4.1 Flash 1017	1048576	262144	text,image	off=none,low=low,high=high,xhigh=xhigh,max=max	https://inference.baseten.co/v1						0
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017-Fast	DeepSeek V4.1 Flash 1017 Fast	1048576	262144	text,image	off=none,low=low,high=high,xhigh=xhigh,max=max	https://inference.baseten.co/v1						0
openai-completions	meta-models/muse-spark-open	Muse Spark Open	1048576	1048576	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://inference.baseten.co/v1						0
openai-completions	moonshotai/Kimi-K3	Kimi K3	1048576	262144	text,image	off=none,low=low,high=high,max=max	https://inference.baseten.co/v1						0
openai-completions	moonshotai/Kimi-K3.1-Pro	Kimi K3.1 Pro	1048576	1048576	text,image	off=none,low=low,medium=medium,high=high,max=max	https://inference.baseten.co/v1						0
openai-completions	nvidia/NVIDIA-Nemotron-3.5-Super-VL-120B-A12B	Nemotron 3.5 Super VL	1048576	1048576	text,image	off=off,high=high	https://inference.baseten.co/v1						0
openai-completions	openai/gpt-oss-120b	OpenAI GPT 120B	128072	128072	text	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://inference.baseten.co/v1						0
openai-completions	reflection/Beam-1.0	Beam	1048576	131072	text	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://inference.baseten.co/v1						0
openai-completions	zai-org/GLM-5.2	GLM 5.2	1048576	262144	text	off=none,high=high,max=max	https://inference.baseten.co/v1						0
openai-completions	zai-org/GLM-5.3	GLM 5.3	1048576	262144	text,image	low=low,high=high,max=max	https://inference.baseten.co/v1						0
openai-completions	zai-org/GLM-5.3-Fast	GLM 5.3 Fast	1048576	262144	text,image	low=low,high=high,max=max	https://inference.baseten.co/v1						0
openai-completions	zai-org/GLM-5.3-Flash	GLM 5.3 Flash	1048576	131072	text,image	low=low,high=high,max=max	https://inference.baseten.co/v1						0
openai-completions	zai-org/GLM-5.4	GLM 5.4	1048576	262144	text,image	low=low,high=high,max=max	https://inference.baseten.co/v1						0
cerebras	Cerebras	openai-completions	https://api.cerebras.ai/v1	CEREBRAS_API_KEY		by-protocol	CEREBRAS_API_KEY	2
openai-completions	gpt-oss-120b	GPT OSS 120B	131072	40960	text	low=low,medium=medium,high=high	https://api.cerebras.ai/v1						1
openai-completions	qwen-3.8-27b	Qwen3.8 27B	131072	40960	text,image	off=none,low=low,medium=medium,high=high	https://api.cerebras.ai/v1						1
cloudflare-ai-gateway	Cloudflare AI Gateway	openai-responses		CLOUDFLARE_API_KEY,CLOUDFLARE_ACCOUNT_ID,CLOUDFLARE_GATEWAY_ID	CLOUDFLARE_ACCOUNT_ID,CLOUDFLARE_GATEWAY_ID	cloudflare-gateway	CLOUDFLARE_API_KEY	56
anthropic-messages	claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-fable-5-1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-fable-5-2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-haiku-4-5	Claude Haiku 4.5 (latest)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-opus-4-5	Claude Opus 4.5 (latest)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-opus-4-6	Claude Opus 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-opus-4-7	Claude Opus 4.7	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-opus-4-8	Claude Opus 4.8	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-opus-5	Claude Opus 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-opus-5-5	Claude Opus 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-sonnet-4-5	Claude Sonnet 4.5 (latest)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-sonnet-4-6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
anthropic-messages	claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1
openai-completions	workers-ai/@cf/daily-co/phonellm-mini-alpha-2	PhoneLLM Mini Alpha 2	262140	262140	text		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/deepseek-ai/deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1048576	1048576	text,image	off=,high=high,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat	deepseek					0
openai-completions	workers-ai/@cf/google/gemma-4-26b-a4b-it	Gemma 4 26B A4B IT	256000	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/ibm-granite/granite-4.0-h-micro	Granite 4.0 H Micro	131000	131000	text		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/meta/llama-3.3-70b-instruct-fp8-fast	Llama 3.3 70B Instruct fp8 Fast	24000	24000	text		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/meta/llama-4-scout-17b-16e-instruct	Llama 4 Scout 17B 16E Instruct	131000	16384	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/mistralai/mistral-small-3.1-24b-instruct	Mistral Small 3.1 24B Instruct	128000	128000	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/openai/gpt-oss-120b	GPT OSS 120B	128000	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/openai/gpt-oss-20b	GPT OSS 20B	128000	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/qwen/qwen3.8-27b	Qwen3.8 27B	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/thinkingmachines/inkling-2-small	Inkling 2 Small	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/zai-org/glm-4.7-flash	GLM-4.7-Flash	131072	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-completions	workers-ai/@cf/zai-org/glm-5.3	Glm 5.3	1048576	1048576	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0
openai-responses	gpt-4.1	GPT-4.1	1047576	32768	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-4.1-mini	GPT-4.1 mini	1047576	32768	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-4.1-nano	GPT-4.1 nano	1000000	32768	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-4o	GPT-4o	128000	16384	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-4o-mini	GPT-4o mini	128000	16384	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5	GPT-5	128000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5-mini	GPT-5 Mini	128000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5-nano	GPT-5 Nano	128000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.1	GPT-5.1	128000	128000	text,image	low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.4	GPT-5.4	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.4-mini	GPT-5.4 mini	128000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.4-nano	GPT-5.4 nano	128000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.4-pro	GPT-5.4 Pro	1000000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.5	GPT-5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.5-pro	GPT-5.5 Pro	1000000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.6-luna	GPT-5.6 Luna	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.6-sol	GPT-5.6 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-5.6-terra	GPT-5.6 Terra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-6-astra	GPT-6 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-6-luna	GPT-6 Luna	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-6-sol	GPT-6 Sol	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-6.1-sol	GPT-6.1 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-6.1-terra	GPT-6.1 Terra	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-6.2-astra	GPT-6.2 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	gpt-6.2-sol	GPT-6.2 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	o3	o3	200000	100000	text,image	low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	o3-mini	o3-mini	200000	100000	text	low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
openai-responses	o4-mini	o4-mini	200000	100000	text,image	low=low,medium=medium,high=high	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1
cloudflare-workers-ai	Cloudflare Workers AI	openai-completions		CLOUDFLARE_API_KEY,CLOUDFLARE_ACCOUNT_ID	CLOUDFLARE_ACCOUNT_ID	by-protocol	CLOUDFLARE_API_KEY	13
openai-completions	@cf/daily-co/phonellm-mini-alpha-2	PhoneLLM Mini Alpha 2	262140	262140	text		https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0
openai-completions	@cf/deepseek-ai/deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1048576	1048576	text,image	off=,high=high,max=max	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1	deepseek					0
openai-completions	@cf/google/gemma-4-26b-a4b-it	Gemma 4 26B A4B IT	256000	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0
openai-completions	@cf/ibm-granite/granite-4.0-h-micro	Granite 4.0 H Micro	131000	131000	text		https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1			1			0
openai-completions	@cf/meta/llama-3.3-70b-instruct-fp8-fast	Llama 3.3 70B Instruct fp8 Fast	24000	24000	text		https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1			1			0
openai-completions	@cf/meta/llama-4-scout-17b-16e-instruct	Llama 4 Scout 17B 16E Instruct	131000	16384	text,image		https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0
openai-completions	@cf/mistralai/mistral-small-3.1-24b-instruct	Mistral Small 3.1 24B Instruct	128000	128000	text,image		https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0
openai-completions	@cf/openai/gpt-oss-120b	GPT OSS 120B	128000	16384	text	low=low,medium=medium,high=high	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1			1			0
openai-completions	@cf/openai/gpt-oss-20b	GPT OSS 20B	128000	16384	text	low=low,medium=medium,high=high	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1			1			0
openai-completions	@cf/qwen/qwen3.8-27b	Qwen3.8 27B	262144	262144	text,image	low=low,medium=medium,xhigh=xhigh	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0
openai-completions	@cf/thinkingmachines/inkling-2-small	Inkling 2 Small	1048576	1048576	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0
openai-completions	@cf/zai-org/glm-4.7-flash	GLM-4.7-Flash	131072	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0
openai-completions	@cf/zai-org/glm-5.3	Glm 5.3	1048576	1048576	text	low=low,high=high,max=max	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0
deepseek	DeepSeek	openai-completions	https://api.deepseek.com	DEEPSEEK_API_KEY		by-protocol	DEEPSEEK_API_KEY	2
openai-completions	deepseek-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	off=,low=low,high=high,max=max	https://api.deepseek.com	deepseek					1
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,high=high,max=max	https://api.deepseek.com	deepseek					1
fireworks	Fireworks	anthropic-messages	https://api.fireworks.ai/inference	FIREWORKS_API_KEY		by-protocol	FIREWORKS_API_KEY	45
anthropic-messages	accounts/fireworks/models/deepseek-v4p1-flash	DeepSeek V4.1 Flash	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/deepseek-v4p1-flash-1017	DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/ember-1	Ember-1	1048576	131072	text,image	off=none,low=low,medium=medium,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/hy4-flash	Hy4 flash	524288	65536	text,image	off=none,high=high	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/inkling-2-mini	Inkling 2 Mini	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/inkling-2-small	Inkling 2 Small	1048576	262144	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/minimax-m3	MiniMax-M3	512000	512000	text	low=low,medium=medium,high=high	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/minimax-m3p1-flash	MiniMax-M3.1-Flash	1048576	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/muse-spark-open	Muse Spark Open	1048576	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/nemotron-3-ultra-nvfp4	Nemotron 3 Ultra 550B A55B	262144	128000	text	off=none,medium=medium,high=high	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/nemotron-lightning-3p5-30b-a3b	Nemotron 3.5 Lightning 30B A3B	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/qwen3p8-2p4t-a95b	Qwen3.8 2.4T A95B	262144	131072	text	off=none,low=low,medium=medium,xhigh=xhigh	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/qwen3p8-max	Qwen3.8 Max	262144	131072	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/qwen4-max	Qwen4 Max	262144	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/models/ultramarine-1-flash-us	Ultramarine 1 Flash	1048576	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/deepseek-flash-latest	DeepSeek Flash Latest	1000000	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-flex	DeepSeek V4.1 Flash 1017 Flex	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-spot	DeepSeek V4.1 Flash 1017 Spot	1000000	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-ultrafast	DeepSeek V4.1 Flash 1017 Ultra-fast	1000000	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-us	DeepSeek V4.1 Flash 1017 (US)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-spot	DeepSeek V4.1 Flash Spot	1000000	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-us	DeepSeek V4.1 Flash (US)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/kimi-fast-latest	Kimi Fast Latest	1048576	1048576	text,image	off=none,low=low,medium=medium,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/kimi-latest	Kimi Latest (Kimi K3.1 Pro)	1048576	1048576	text,image	off=none,low=low,medium=medium,high=high,max=max	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/minimax-latest	MiniMax Latest	512000	512000	text	low=low,medium=medium,high=high	https://api.fireworks.ai/inference						0
anthropic-messages	accounts/fireworks/routers/qwen-max-latest	Qwen Max Latest (Qwen3.8 Max)	262144	131072	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://api.fireworks.ai/inference						0
openai-completions	accounts/fireworks/models/glm-5p3	GLM 5.3	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/models/glm-5p3-flash	GLM 5.3 Flash	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/models/kimi-k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/models/kimi-k3p1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-5p3-fast	GLM 5.3 Fast	1048572	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-5p3-flash-flex	GLM 5.3 Flash Flex	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-5p3-flash-us	GLM 5.3 Flash (US)	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-5p3-flex	GLM 5.3 Flex	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-5p3-flex-spot	GLM 5.3 Flex Spot	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-5p3-spot	GLM 5.3 Spot	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-5p3-us	GLM 5.3 (US)	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-fast-latest	GLM 5.3 Fast (Latest)	1048572	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-flash-latest	GLM Flash Latest (GLM 5.3 Flash)	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/glm-latest	GLM Latest	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/kimi-k3-fast	Kimi K3 Fast	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/kimi-k3-spot	Kimi K3 Spot	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/kimi-k3-us	Kimi K3 (US)	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/kimi-k3p1-pro-ultrafast	Kimi K3.1 Pro Ultra-fast	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
openai-completions	accounts/fireworks/routers/kimi-k3p1-pro-us	Kimi K3.1 Pro (US)	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0
github-copilot	GitHub Copilot	openai-responses	https://api.individual.githubcopilot.com	COPILOT_GITHUB_TOKEN		by-protocol	COPILOT_GITHUB_TOKEN	33
anthropic-messages	claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-fable-5.1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-fable-5.2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-haiku-4.5	Claude Haiku 4.5 (latest)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-haiku-5.5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-opus-4.8	Claude Opus 4.8	1000000	64000	text,image	off=,minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-opus-5.5	Claude Opus 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-sonnet-4.6	Claude Sonnet 4.6	1000000	32000	text,image	off=,minimal=low,low=low,medium=medium,high=high,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
anthropic-messages	claude-sonnet-5.5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-completions	gemini-3.8-flash	Gemini 3.8 Flash	1000000	64000	text,image	low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-completions	gemini-4-argon	Gemini 4 Argon	1048576	65536	text,image	low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-completions	gemini-4-carbon	Gemini 4 Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-completions	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-completions	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-completions	kimi-k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-5.3-codex	GPT-5.3 Codex	1000000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-5.4-nano	GPT-5.4 nano	400000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-5.6-luna	GPT-5.6 Luna	1050000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-5.6-sol	GPT-5.6 Sol	1050000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-6-astra	GPT-6 Astra	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-6-luna	GPT-6 Luna	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-6-sol	GPT-6 Sol	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-6.1-sol	GPT-6.1 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-6.1-terra	GPT-6.1 Terra	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-6.2-astra	GPT-6.2 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	gpt-6.2-sol	GPT-6.2 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	grok-4.5	Grok 4.5	500000	128000	text,image	low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	grok-4.6	Grok 4.6	500000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	grok-4.7	Grok 4.7	500000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	mai-code-1.1-flash	MAI-Code-1.1-Flash	256000	128000	text,image	low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	mai-code-2	MAI Code 2	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
openai-responses	mai-code-2-flash	MAI Code 2 Flash	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1
google	Google	google-generative-ai	https://generativelanguage.googleapis.com/v1beta	GEMINI_API_KEY		by-protocol	GEMINI_API_KEY	24
google-generative-ai	deep-research-max-preview-04-2026	Deep Research Max Preview (Apr-21-2026)	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	deep-research-preview-04-2026	Deep Research Preview (Apr-21-2026)	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-2.5-flash	Gemini 2.5 Flash	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-2.5-flash-lite	Gemini 2.5 Flash-Lite	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-2.5-pro	Gemini 2.5 Pro	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3-flash-preview	Gemini 3 Flash Preview	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3.1-flash-lite	Gemini 3.1 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3.1-pro-preview	Gemini 3.1 Pro Preview	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3.1-pro-preview-customtools	Gemini 3.1 Pro Preview Custom Tools	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3.5-flash	Gemini 3.5 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3.5-flash-lite	Gemini 3.5 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3.6-flash	Gemini 3.6 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3.7-flash	Gemini 3.7 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-3.8-flash	Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-4-argon	Gemini 4 Argon	1048576	32768	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-4-carbon	Gemini 4 Carbon	1048576	32768	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-flash-latest	Gemini Flash Latest	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-flash-lite-latest	Gemini Flash-Lite Latest	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-pro-latest	Gemini Pro Latest	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemini-robotics-er-2-preview	Gemini Robotics-ER 2 Preview	131072	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemma-4-26b-a4b-it	Gemma 4 26B A4B IT	262144	32768	text,image	minimal=MINIMAL,high=HIGH	https://generativelanguage.googleapis.com/v1beta						1
google-generative-ai	gemma-4-31b-it	Gemma 4 31B IT	262144	32768	text,image	minimal=MINIMAL,high=HIGH	https://generativelanguage.googleapis.com/v1beta						1
google-vertex	Google Vertex AI	google-vertex		GOOGLE_CLOUD_API_KEY,GOOGLE_APPLICATION_CREDENTIALS,GOOGLE_CLOUD_PROJECT,GCLOUD_PROJECT,GOOGLE_CLOUD_LOCATION	GOOGLE_CLOUD_PROJECT,GCLOUD_PROJECT,GOOGLE_CLOUD_LOCATION	google-cloud	GOOGLE_CLOUD_API_KEY	14
google-vertex	gemini-3-flash-preview	Gemini 3 Flash Preview	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-3.1-flash-lite	Gemini 3.1 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-3.1-pro-preview	Gemini 3.1 Pro Preview	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-3.1-pro-preview-customtools	Gemini 3.1 Pro Preview Custom Tools	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-3.5-flash	Gemini 3.5 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-3.5-flash-lite	Gemini 3.5 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-3.6-flash	Gemini 3.6 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-3.7-flash	Gemini 3.7 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-3.8-flash	Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-4-argon	Gemini 4 Argon	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-4-carbon	Gemini 4 Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://{location}-aiplatform.googleapis.com						1
google-vertex	gemini-robotics-er-2-preview	Gemini Robotics-ER 2 Preview	131072	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1
groq	Groq	openai-completions	https://api.groq.com/openai/v1	GROQ_API_KEY		by-protocol	GROQ_API_KEY	4
openai-completions	openai/gpt-oss-120b	GPT OSS 120B	131072	65536	text	low=low,medium=medium,high=high	https://api.groq.com/openai/v1						1
openai-completions	openai/gpt-oss-20b	GPT OSS 20B	131072	65536	text	low=low,medium=medium,high=high	https://api.groq.com/openai/v1						1
openai-completions	openai/gpt-oss-safeguard-20b	Safety GPT OSS 20B	131072	65536	text	low=low,medium=medium,high=high	https://api.groq.com/openai/v1						1
openai-completions	qwen/qwen3.8-27b	Qwen3.8 27B	131072	16384	text,image	off=none,low=low,medium=medium,high=high	https://api.groq.com/openai/v1						1
huggingface	Hugging Face	openai-completions	https://router.huggingface.co/v1	HF_TOKEN		by-protocol	HF_TOKEN	95
openai-completions	Amazon-FMR/Ergo	Ergo 1.0	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://router.huggingface.co/v1						1
openai-completions	CohereLabs/command-a-plus-05-2026-bf16	Command A Plus	192000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-R1-0528	DeepSeek-R1-0528	163840	32768	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V3	DeepSeek-V3	163840	8192	text		https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V3-0324	DeepSeek V3 0324	131072	131072	text		https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V3.1	DeepSeek-V3.1	163840	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V3.2	DeepSeek-V3.2	163840	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V4-Flash	DeepSeek V4 Flash	1048576	384000	text	off=none,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V4-Flash-0731	DeepSeek V4 Flash 0731	1048576	384000	text	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V4-Flash-Vision-Exp	DeepSeek V4 Flash Vision Exp	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V4-Pro	DeepSeek V4 Pro	1048576	393216	text	off=none,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V4-Pro-0813	DeepSeek V4 Pro 0813	1048576	384000	text	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash	DeepSeek V4.1 Flash	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017	DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	google/gemma-3-12b-it	Gemma 3 12B IT	131072	131072	text,image		https://router.huggingface.co/v1						1
openai-completions	google/gemma-3-27b-it	Gemma 3 27B IT	131072	131072	text,image		https://router.huggingface.co/v1						1
openai-completions	google/gemma-3-4b-it	Gemma 3 4B IT	131072	131072	text,image		https://router.huggingface.co/v1						1
openai-completions	google/gemma-4-26B-A4B-it	Gemma 4 26B A4B IT	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	google/gemma-4-31B-it	Gemma 4 31B IT	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	ibm-granite/granite-4.2-8b	Granite 4.2 8B	131072	117964	text	off=none,low=low,high=high	https://router.huggingface.co/v1						1
openai-completions	inclusionAI/Ling-3.0-flash	Ling 3.0 Flash	131072	32768	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	inclusionAI/Ling-3.0-flash-VL	Ling 3.0 Flash VL	131072	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	inclusionAI/LingSante-3.1-air-VL	LingSante 3.1 Air VL	131072	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	LiquidAI/LFM2.5-24B-A2B	LFM2.5-24B-A2B	128000	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	LiquidAI/LFM3-1.7B	LFM3-1.7B	262144	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	meta-llama/Llama-3.1-70B-Instruct	Llama-3.1-70B-Instruct	131072	4096	text		https://router.huggingface.co/v1						1
openai-completions	meta-llama/Llama-3.1-8B-Instruct	Llama-3.1-8B-Instruct	131072	4096	text		https://router.huggingface.co/v1						1
openai-completions	meta-llama/Llama-3.2-3B-Instruct	Llama 3.2 3B Instruct	131072	131072	text		https://router.huggingface.co/v1						1
openai-completions	meta-llama/Llama-3.3-70B-Instruct	Llama-3.3-70B-Instruct	131072	128000	text		https://router.huggingface.co/v1						1
openai-completions	meta-llama/Llama-4-Maverick-17B-128E-Instruct	Llama 4 Maverick 17B Instruct	524288	16384	text,image		https://router.huggingface.co/v1						1
openai-completions	meta-llama/Llama-4-Scout-17B-16E-Instruct	Llama 4 Scout 17B Instruct	327680	16384	text,image		https://router.huggingface.co/v1						1
openai-completions	meta-models/Muse-Glimmer-30B	Muse Glimmer 30B	131072	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	meta-models/Muse-Spark-Open-816B-A42B	Muse Spark Open	1048576	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	MiniMaxAI/MiniMax-M2.5	MiniMax-M2.5	65536	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	MiniMaxAI/MiniMax-M2.7	MiniMax-M2.7	196608	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	MiniMaxAI/MiniMax-M3	MiniMax-M3	1048576	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	MiniMaxAI/MiniMax-M3.1-Flash	MiniMax-M3.1-Flash	1048576	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://router.huggingface.co/v1						1
openai-completions	mistralai/Mistral-Large-4-1T-A52B	Mistral Large 4	1048576	262144	text,image	low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	moonshotai/Kimi-K2.5	Kimi-K2.5	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	moonshotai/Kimi-K2.6	Kimi-K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	moonshotai/Kimi-K2.7-Code	Kimi K2.7 Code	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	moonshotai/Kimi-K3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	moonshotai/Kimi-K3.1-Pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	nvidia/NVIDIA-Nemotron-3-Nano-30B-A3B-BF16	Nemotron 3 Nano 30B A3B	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	nvidia/NVIDIA-Nemotron-3-Super-120B-A12B-FP8	Nemotron 3 Super 120B A12B	262144	262144	text	off=none,low=low,medium=medium	https://router.huggingface.co/v1						1
openai-completions	nvidia/NVIDIA-Nemotron-3-Ultra-550B-A55B-BF16	Nemotron 3 Ultra 550B A55B	262144	128000	text	off=none,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	nvidia/NVIDIA-Nemotron-3.5-Lightning-30B-A3B-BF16	Nemotron 3.5 Lightning 30B A3B	1048576	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	nvidia/NVIDIA-Nemotron-3.5-Super-VL-120B-A12B-BF16	Nemotron 3.5 Super VL 120B A12B	1048576	8192	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	openai/gpt-oss-120b	GPT OSS 120B	131072	131072	text	low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	openai/gpt-oss-20b	GPT OSS 20B	131072	131072	text	low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	openai/gpt-oss-safeguard-20b	GPT OSS Safeguard 20B	131072	131072	text	low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen2.5-72B-Instruct	Qwen2.5 72B Instruct	32768	8192	text		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen2.5-Coder-32B-Instruct	Qwen2.5-Coder-32B-Instruct	32768	8192	text		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen2.5-VL-72B-Instruct	Qwen2.5-VL 72B Instruct	128000	8192	text,image		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-14B	Qwen3 14B	40960	32768	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-235B-A22B-Instruct-2507	Qwen3 235B-A22B Instruct 2507	262144	16384	text		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-30B-A3B	Qwen3 30B A3B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-30B-A3B-Instruct-2507	Qwen3 30B-A3B Instruct 2507	262144	16384	text		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-32B	Qwen3 32B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-Coder-30B-A3B-Instruct	Qwen3-Coder 30B-A3B Instruct	262144	65536	text		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-Coder-480B-A35B-Instruct	Qwen3-Coder 480B-A35B Instruct	262144	65536	text		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-Coder-Next	Qwen3-Coder-Next	262144	65536	text		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-Next-80B-A3B-Instruct	Qwen3-Next-80B-A3B-Instruct	262144	32768	text		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-VL-235B-A22B-Instruct	Qwen3 VL 235B A22B Instruct	262144	32768	text,image		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-VL-30B-A3B-Instruct	Qwen3 VL 30B A3B Instruct	262144	32768	text,image		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3-VL-8B-Instruct	Qwen3 VL 8B Instruct	262144	32768	text,image		https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.5-27B	Qwen3.5 27B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.5-35B-A3B	Qwen3.5 35B-A3B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.5-397B-A17B	Qwen3.5-397B-A17B	262144	32768	text,image	off=none,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.5-9B	Qwen3.5 9B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.6-27B	Qwen3.6 27B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.6-35B-A3B	Qwen3.6 35B-A3B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.8-2.4T-A95B	Qwen3.8 2.4T A95B	1000000	131072	text	low=low,medium=medium,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.8-27B	Qwen3.8 27B	1000000	131072	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen3.8-Flash-Next	Qwen3.8 Flash Next	262144	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	Qwen/Qwen4-35B-A3B	Qwen4 35B-A3B	1048576	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	RadixArk/DaisyRose-27B	DaisyRose-27B	262144	262144	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	reflection/Beam-1.0-501B-A23B	Beam 1.0 501B A23B	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://router.huggingface.co/v1						1
openai-completions	RekaAI/reka-edge-2603	Reka Edge	16384	14745	text,image		https://router.huggingface.co/v1						1
openai-completions	tencent/Hy4	Hy4	1048576	65536	text,image	off=none,high=high	https://router.huggingface.co/v1						1
openai-completions	tencent/Hy4-flash	Hy4 flash	1048576	65536	text,image	off=none,high=high	https://router.huggingface.co/v1						1
openai-completions	thinkingmachines/Inkling	Inkling	1048576	1048576	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	thinkingmachines/Inkling-2-Mini	Inkling 2 Mini	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	thinkingmachines/Inkling-2-Small	Inkling 2 Small	1048576	262144	text,image	minimal=minimal,low=low,medium=medium,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	thinkingmachines/Inkling-Small	Inkling Small	524288	524288	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	XiaomiMiMo/MiMo-V2.6-Flash-MOPD	MiMo-V2.6-Flash-MOPD	1048576	131072	text	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	XiaomiMiMo/MiMo-V2.6-Flash-RL	MiMo-V2.6-Flash	1048576	131072	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	XiaomiMiMo/MiMo-V2.6-Pro-RL	MiMo-V2.6-Pro	1048576	131072	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	zai-org/GLM-4.6	GLM-4.6	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	zai-org/GLM-4.7	GLM-4.7	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	zai-org/GLM-4.7-Flash	GLM-4.7-Flash	131072	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	zai-org/GLM-5	GLM-5	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1
openai-completions	zai-org/GLM-5.2	GLM-5.2	1048576	131072	text	off=none,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1
openai-completions	zai-org/GLM-5.3	GLM-5.3	1048576	131072	text	low=low,high=high,max=max	https://router.huggingface.co/v1						1
openai-completions	zai-org/GLM-5.3-Flash	GLM-5.3-Flash	1048576	131072	text,image	low=low,high=high,max=max	https://router.huggingface.co/v1						1
kimi-coding	Kimi For Coding	openai-completions	https://api.kimi.com/coding/v1	KIMI_API_KEY		by-protocol	KIMI_API_KEY	6
openai-completions	k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1
openai-completions	k3-256k	Kimi K3-256K	262144	262144	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1
openai-completions	k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1
openai-completions	k3.1-pro-highspeed	Kimi K3.1 Pro Highspeed	1048576	1048576	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1
openai-completions	kimi-for-coding	kimi-for-coding	1048576	32768	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1
openai-completions	kimi-for-coding-highspeed	Kimi For Coding HighSpeed	262144	32768	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.kimi.com/coding/v1	deepseek					1
meta	Meta	openai-responses	https://api.meta.ai/v1	META_API_KEY		by-protocol	META_API_KEY	8
openai-responses	muse-ember-1.0	Muse Ember	1048576	524288	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.meta.ai/v1						1
openai-responses	muse-ember-1.1	Muse Ember 1.1	1048576	524288	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.meta.ai/v1						1
openai-responses	muse-spark-1.1	Muse Spark 1.1	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://api.meta.ai/v1						1
openai-responses	muse-spark-1.2	Muse Spark 1.2	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://api.meta.ai/v1						1
openai-responses	muse-spark-1.2-contributor	Muse Spark 1.2 Contributor	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://api.meta.ai/v1						1
openai-responses	muse-spark-1.3	Muse Spark 1.3	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.meta.ai/v1						1
openai-responses	muse-spark-1.3-contributor	Muse Spark 1.3 Contributor	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://api.meta.ai/v1						1
openai-responses	muse-wonder-1.0	Muse Wonder	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.meta.ai/v1						1
minimax	MiniMax	anthropic-messages	https://api.minimax.io/anthropic	MINIMAX_API_KEY		by-protocol	MINIMAX_API_KEY	5
anthropic-messages	MiniMax-M2.7	MiniMax-M2.7	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimax.io/anthropic						1
anthropic-messages	MiniMax-M2.7-highspeed	MiniMax-M2.7-highspeed	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimax.io/anthropic						1
anthropic-messages	MiniMax-M3	MiniMax-M3	1000000	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimax.io/anthropic						1
anthropic-messages	MiniMax-M3.1-Flash	MiniMax-M3.1-Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimax.io/anthropic						1
anthropic-messages	MiniMax-M4	MiniMax-M4	1000000	262144	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimax.io/anthropic						1
minimax-cn	MiniMax CN	anthropic-messages	https://api.minimaxi.com/anthropic	MINIMAX_CN_API_KEY		by-protocol	MINIMAX_CN_API_KEY	5
anthropic-messages	MiniMax-M2.7	MiniMax-M2.7	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimaxi.com/anthropic						1
anthropic-messages	MiniMax-M2.7-highspeed	MiniMax-M2.7-highspeed	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimaxi.com/anthropic						1
anthropic-messages	MiniMax-M3	MiniMax-M3	1000000	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimaxi.com/anthropic						1
anthropic-messages	MiniMax-M3.1-Flash	MiniMax-M3.1-Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimaxi.com/anthropic						1
anthropic-messages	MiniMax-M4	MiniMax-M4	1000000	262144	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimaxi.com/anthropic						1
mistral	Mistral	mistral-conversations	https://api.mistral.ai	MISTRAL_API_KEY		by-protocol	MISTRAL_API_KEY	22
mistral-conversations	codestral-2508	Codestral 25.08	256000	8192	text		https://api.mistral.ai						1
mistral-conversations	codestral-latest	Codestral (latest)	256000	4096	text		https://api.mistral.ai						1
mistral-conversations	deepseek-v4-1-flash-1017	DeepSeek V4.1 Flash 1017	1048576	128000	text,image	off=none,low=low,high=high,max=max	https://api.mistral.ai						1
mistral-conversations	magistral-medium-latest	Magistral Medium (latest)	262144	262144	text,image	off=none,high=high	https://api.mistral.ai						1
mistral-conversations	ministral-14b-2512	Ministral 3 14B	262144	262144	text,image		https://api.mistral.ai						1
mistral-conversations	ministral-14b-latest	Ministral 3 14B (latest)	262144	262144	text,image		https://api.mistral.ai						1
mistral-conversations	ministral-3b-2512	Ministral 3 3B	131072	131072	text,image		https://api.mistral.ai						1
mistral-conversations	ministral-3b-latest	Ministral 3 3B (latest)	131072	131072	text,image		https://api.mistral.ai						1
mistral-conversations	ministral-8b-2512	Ministral 3 8B	262144	262144	text,image		https://api.mistral.ai						1
mistral-conversations	ministral-8b-latest	Ministral 3 8B (latest)	262144	262144	text,image		https://api.mistral.ai						1
mistral-conversations	mistral-large-2512	Mistral Large 3	262144	262144	text,image		https://api.mistral.ai						1
mistral-conversations	mistral-large-4	Mistral Large 4	1048576	262144	text,image	low=low,medium=medium,high=high	https://api.mistral.ai						1
mistral-conversations	mistral-large-latest	Mistral Large (latest)	1048576	262144	text,image	low=low,medium=medium,high=high	https://api.mistral.ai						1
mistral-conversations	mistral-medium-2604	Mistral Medium 3.5	262144	262144	text,image	off=none,high=high	https://api.mistral.ai						1
mistral-conversations	mistral-medium-latest	Mistral Medium (latest)	262144	262144	text,image	off=none,high=high	https://api.mistral.ai						1
mistral-conversations	mistral-small-2603	Mistral Small 4	262144	256000	text,image	off=none,high=high	https://api.mistral.ai						1
mistral-conversations	mistral-small-latest	Mistral Small (latest)	262144	256000	text,image	off=none,high=high	https://api.mistral.ai						1
mistral-conversations	voxtral-small-2507	Voxtral Small	32768	32000	text		https://api.mistral.ai						1
mistral-conversations	voxtral-small-latest	Voxtral Small (latest)	32768	32000	text		https://api.mistral.ai						1
mistral-conversations	zai-glm-5-3	GLM-5.3	1048576	131072	text	low=low,high=high,max=max	https://api.mistral.ai						1
mistral-conversations	zai-glm-5-3-flash	GLM-5.3-Flash	1048576	131072	text,image	low=low,high=high,max=max	https://api.mistral.ai						1
mistral-conversations	zai-glm-5-4	GLM-5.4	1048576	128000	text,image	low=low,high=high,max=max	https://api.mistral.ai						1
moonshotai	Moonshot AI	openai-completions	https://api.moonshot.ai/v1	MOONSHOT_API_KEY		by-protocol	MOONSHOT_API_KEY	6
openai-completions	kimi-k2.6	Kimi K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.moonshot.ai/v1	deepseek					1
openai-completions	kimi-k2.7-code	Kimi K2.7 Code	262144	262144	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.moonshot.ai/v1	deepseek					1
openai-completions	kimi-k2.7-code-highspeed	Kimi K2.7 Code HighSpeed	262144	262144	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.moonshot.ai/v1	deepseek					1
openai-completions	kimi-k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://api.moonshot.ai/v1						1
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://api.moonshot.ai/v1						1
openai-completions	kimi-k3.1-pro-highspeed	Kimi K3.1 Pro Highspeed	1048576	1048576	text,image	low=low,high=high,max=max	https://api.moonshot.ai/v1						1
moonshotai-cn	Moonshot AI CN	openai-completions	https://api.moonshot.cn/v1	MOONSHOT_API_KEY		by-protocol	MOONSHOT_API_KEY	6
openai-completions	kimi-k2.6	Kimi K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.moonshot.cn/v1	deepseek					1
openai-completions	kimi-k2.7-code	Kimi K2.7 Code	262144	262144	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.moonshot.cn/v1	deepseek					1
openai-completions	kimi-k2.7-code-highspeed	Kimi K2.7 Code HighSpeed	262144	262144	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.moonshot.cn/v1	deepseek					1
openai-completions	kimi-k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://api.moonshot.cn/v1						1
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://api.moonshot.cn/v1						1
openai-completions	kimi-k3.1-pro-highspeed	Kimi K3.1 Pro Highspeed	1048576	1048576	text,image	low=low,high=high,max=max	https://api.moonshot.cn/v1						1
nvidia	NVIDIA	openai-completions	https://integrate.api.nvidia.com/v1	NVIDIA_API_KEY		by-protocol	NVIDIA_API_KEY	12
openai-completions	minimaxai/minimax-m3.1-flash	MiniMax-M3.1-Flash	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	mistralai/mistral-large-4-1t-a52b	Mistral Large 4	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	moonshotai/kimi-k3.1-pro	Kimi K3.1 Pro	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	nvidia/nemotron-3-nano-omni-30b-a3b-reasoning	Nemotron 3 Nano Omni	256000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	nvidia/nemotron-3-ultra-550b-a55b	Nemotron 3 Ultra 550B A55B	1000000	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	nvidia/nemotron-3.5-bolt-e4b	Nemotron 3.5 Bolt E4B	65536	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	nvidia/nemotron-3.5-lightning-30b-a3b	Nemotron 3.5 Lightning 30B A3B	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	nvidia/nemotron-3.5-super-vl-120b-a12b	Nemotron 3.5 Super VL 120B A12B	1048576	8192	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	poolside/laguna-xs-2.1	Laguna XS 2.1	262144	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	stepfun-ai/step-5-preview	Step 5 Preview	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	thinkingmachines/inkling-2-small	Inkling 2 Small	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai-completions	z-ai/glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0
openai	OpenAI	openai-responses	https://api.openai.com/v1	OPENAI_API_KEY		by-protocol	OPENAI_API_KEY	41
openai-responses	chat-latest	Chat Latest	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.openai.com/v1						1
openai-responses	gpt-4.1	GPT-4.1	1047576	32768	text,image		https://api.openai.com/v1						1
openai-responses	gpt-4.1-mini	GPT-4.1 mini	1047576	32768	text,image		https://api.openai.com/v1						1
openai-responses	gpt-4o	GPT-4o	128000	16384	text,image		https://api.openai.com/v1						1
openai-responses	gpt-4o-2024-08-06	GPT-4o (2024-08-06)	128000	16384	text,image		https://api.openai.com/v1						1
openai-responses	gpt-4o-2024-11-20	GPT-4o (2024-11-20)	128000	16384	text,image		https://api.openai.com/v1						1
openai-responses	gpt-4o-mini	GPT-4o mini	128000	16384	text,image		https://api.openai.com/v1						1
openai-responses	gpt-5	GPT-5	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.openai.com/v1						1
openai-responses	gpt-5-mini	GPT-5 Mini	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.openai.com/v1						1
openai-responses	gpt-5-nano	GPT-5 Nano	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.openai.com/v1						1
openai-responses	gpt-5-pro	GPT-5 Pro	400000	128000	text,image	high=high	https://api.openai.com/v1						1
openai-responses	gpt-5.1	GPT-5.1	400000	128000	text,image	off=none,low=low,medium=medium,high=high	https://api.openai.com/v1						1
openai-responses	gpt-5.2	GPT-5.2	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.2-pro	GPT-5.2 Pro	400000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.3-codex	GPT-5.3 Codex	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.4	GPT-5.4	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.4-mini	GPT-5.4 mini	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.4-nano	GPT-5.4 nano	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.4-pro	GPT-5.4 Pro	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.5	GPT-5.5	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.5-pro	GPT-5.5 Pro	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://api.openai.com/v1						1
openai-responses	gpt-5.6-cyber	GPT-5.6 Cyber	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-5.6-luna	GPT-5.6 Luna	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-5.6-sol	GPT-5.6 Sol	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-5.6-terra	GPT-5.6 Terra	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6-astra	GPT-6 Astra	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6-astra-healthcare	GPT-6 Astra Healthcare	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6-cyber	GPT-6 Cyber	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6-luna	GPT-6 Luna	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6-sol	GPT-6 Sol	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6.1-sol	GPT-6.1 Sol	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6.1-sol-healthcare	GPT-6.1 Sol Healthcare	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6.1-terra	GPT-6.1 Terra	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6.2-astra	GPT-6.2 Astra	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6.2-astra-healthcare	GPT-6.2 Astra Healthcare	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6.2-sol	GPT-6.2 Sol	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-6.2-sol-healthcare	GPT-6.2 Sol Healthcare	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-daybreak-blue-latest	Daybreak Blue	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	gpt-daybreak-red-latest	Daybreak Red	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1
openai-responses	o3	o3	200000	100000	text,image	low=low,medium=medium,high=high	https://api.openai.com/v1						1
openai-responses	o3-pro	o3-pro	200000	100000	text,image	low=low,medium=medium,high=high	https://api.openai.com/v1						1
openai-codex	OpenAI Codex	openai-codex-responses	https://chatgpt.com/backend-api			oauth-only	OPENAI_CODEX_ACCESS_TOKEN	10
openai-codex-responses	gpt-5.6-luna	GPT-5.6 Luna	272000	128000	text,image	off=,minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-5.6-sol	GPT-5.6 Sol	272000	128000	text,image	off=,minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-5.6-terra	GPT-5.6 Terra	272000	128000	text,image	off=,minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-6-astra	GPT-6 Astra	272000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-6-luna	GPT-6 Luna	272000	128000	text,image	off=none,minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-6-sol	GPT-6 Sol	272000	128000	text,image	off=none,minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-6.1-sol	GPT-6.1 Sol	500000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-6.1-terra	GPT-6.1 Terra	500000	128000	text,image	off=none,minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-6.2-astra	GPT-6.2 Astra	272000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
openai-codex-responses	gpt-6.2-sol	GPT-6.2 Sol	500000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1
opencode	OpenCode Zen	openai-responses		OPENCODE_API_KEY		by-protocol	OPENCODE_API_KEY	86
anthropic-messages	claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-fable-5-1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-fable-5-2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-haiku-4-5	Claude Haiku 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-opus-4-5	Claude Opus 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-opus-4-6	Claude Opus 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-opus-4-7	Claude Opus 4.7	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-opus-4-8	Claude Opus 4.8	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-opus-5	Claude Opus 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-opus-5-5	Claude Opus 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-sonnet-4-6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1
anthropic-messages	qwen3.5-plus	Qwen3.5 Plus	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/anthropic						1
anthropic-messages	qwen3.6-plus	Qwen3.6 Plus	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/anthropic						1
anthropic-messages	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/anthropic						1
google-generative-ai	gemini-3.5-flash	Gemini 3.5 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1
google-generative-ai	gemini-3.5-flash-lite	Gemini 3.5 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1
google-generative-ai	gemini-3.6-flash	Gemini 3.6 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1
google-generative-ai	gemini-3.7-flash	Gemini 3.7 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1
google-generative-ai	gemini-3.8-flash	Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1
google-generative-ai	gemini-4-argon	Gemini 4 Argon	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1
google-generative-ai	gemini-4-carbon	Gemini 4 Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1
google-generative-ai	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/google/v1beta						1
google-generative-ai	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/google/v1beta						1
openai-completions	amazon-ergo-1.0	Amazon Ergo 1.0	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	big-pickle	Big Pickle	200000	32000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	high=high,max=max	https://opencode.ai/inference/openai/v1						0
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						0
openai-completions	deepseek-v4.1-flash-free	DeepSeek V4.1 Flash Free	200000	32000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	deepseek-v4.1-flash-ultra-fast	DeepSeek V4.1 Flash Ultra Fast	1000000	384000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	flint-40b-free	Flint 40B Free	262144	65536	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	hy4-flash-free	Hy4 flash Free	1048576	65536	text,image	off=none,high=high	https://opencode.ai/inference/openai/v1						1
openai-completions	iceman-free	Iceman Free	262144	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-completions	kimi-k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	mimo-v2.6-flash-free	MiMo-V2.6-Flash Free	200000	32000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-completions	minimax-m2.5	MiniMax-M2.5	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-completions	minimax-m2.7	MiniMax-M2.7	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						0
openai-completions	minimax-m3	MiniMax-M3	512000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-completions	mistral-large-4	Mistral Large 4	524288	262144	text,image	off=none,high=high	https://opencode.ai/inference/openai/v1						1
openai-completions	nemotron-3.5-lightning-free	Nemotron 3.5 Lightning Free	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-completions	nemotron-3.5-super-vl-free	Nemotron 3.5 Super VL Free	1048576	131072	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-completions	qwen3.8-max	Qwen3.8 Max	262144	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-completions	qwen3.8-omni-flash	Qwen3.8 Omni Flash	1000000	131072	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-completions	seaglass-alpha-free	Seaglass Alpha Free	1048576	131072	text	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-completions	tidepool-alpha-free	Tidepool Alpha Free	1048576	131072	text	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5	GPT-5	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5-codex	GPT-5 Codex	400000	128000	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5-nano	GPT-5 Nano	400000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.1	GPT-5.1	400000	128000	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.1-codex	GPT-5.1 Codex	400000	128000	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.1-codex-max	GPT-5.1 Codex Max	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.1-codex-mini	GPT-5.1 Codex Mini	400000	128000	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.2	GPT-5.2	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.2-codex	GPT-5.2 Codex	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.3-codex	GPT-5.3 Codex	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.4	GPT-5.4	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.4-mini	GPT-5.4 Mini	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.4-nano	GPT-5.4 Nano	400000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.4-pro	GPT-5.4 Pro	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.5	GPT-5.5	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.5-pro	GPT-5.5 Pro	1050000	128000	text,image	medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.6-luna	GPT-5.6 Luna	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.6-sol	GPT-5.6 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-5.6-terra	GPT-5.6 Terra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-6-astra	GPT-6 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-6-luna	GPT-6 Luna	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-6-sol	GPT-6 Sol	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-6.1-sol	GPT-6.1 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-6.2-astra	GPT-6.2 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	gpt-6.2-sol	GPT-6.2 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	grok-4.5	Grok 4.5	500000	500000	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1
openai-responses	grok-4.6	Grok 4.6	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	grok-4.7	Grok 4.7	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	grok-build-0.1	Grok Build 0.1	256000	256000	text,image	high=high	https://opencode.ai/inference/openai/v1						1
openai-responses	muse-ember-1.0	Muse Ember 1.0	1048576	270000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	muse-ember-1.1-free	Muse Ember 1.1 Free	1048576	270000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	muse-spark-1.2	Muse Spark 1.2	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	muse-spark-1.3	Muse Spark 1.3	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1
openai-responses	muse-wonder-1.0	Muse Wonder	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	subq-savant-1.4-free	SubQ Savant 1.4 Free	4194304	4194304	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1
openai-responses	tinsel-alpha-free	Tinsel Alpha Free	1048576	524288	text,image	max=max	https://opencode.ai/inference/openai/v1						1
opencode-go	OpenCode Go	openai-completions		OPENCODE_API_KEY		by-protocol	OPENCODE_API_KEY	31
anthropic-messages	claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/anthropic						1
anthropic-messages	minimax-m3	MiniMax-M3	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1
anthropic-messages	minimax-m4	MiniMax M4	1000000	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1
anthropic-messages	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1
anthropic-messages	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1
anthropic-messages	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1
anthropic-messages	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1
google-generative-ai	gemini-4-argon	Gemini 4 Argon	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/go/google/v1beta						1
openai-completions	beam-contributor	Beam Contributor	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,high=high,max=max	https://opencode.ai/inference/go/openai/v1	deepseek					1
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1	deepseek					1
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-completions	glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-completions	glm-5.4	GLM-5.4	1000000	131072	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-completions	hy4	Hy4	1048576	65536	text,image	off=none,high=high	https://opencode.ai/inference/go/openai/v1						1
openai-completions	hy4-flash	Hy4 flash	1048576	65536	text,image	off=none,high=high	https://opencode.ai/inference/go/openai/v1						1
openai-completions	iceman-contributor-free	Iceman Contributor Free	262144	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1
openai-completions	kimi-k3	Kimi K3	1048576	1048576	text,image	max=max	https://opencode.ai/inference/go/openai/v1						1
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-completions	longcat-2.5	LongCat-2.5	1000000	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1
openai-completions	mimo-v2.6-flash	MiMo-V2.6-Flash	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1
openai-completions	mimo-v2.6-pro	MiMo-V2.6-Pro	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1
openai-completions	minimax-m3.1-flash	MiniMax M3.1 Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-completions	step-5	Step 5	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1
openai-responses	gpt-5.6-luna	GPT-5.6 Luna	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-responses	gpt-6-luna	GPT-6 Luna	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-responses	grok-4.7	Grok 4.7	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/go/openai/v1						1
openai-responses	muse-ember-1.1-free	Muse Ember 1.1 Free	1048576	270000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1
openai-responses	muse-spark-1.2-contributor	Muse Spark 1.2 Contributor	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/go/openai/v1						1
openai-responses	muse-spark-1.3-contributor	Muse Spark 1.3 Contributor	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/go/openai/v1						1
openai-responses	subq-savant-1.4-free	SubQ Savant 1.4 Free	4194304	4194304	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1
openrouter	OpenRouter	openai-completions	https://openrouter.ai/api/v1	OPENROUTER_API_KEY		by-protocol	OPENROUTER_API_KEY	420
anthropic-messages	~anthropic/claude-fable-latest	Anthropic: Claude Fable Latest	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	~anthropic/claude-haiku-latest	Anthropic: Claude Haiku Latest	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	~anthropic/claude-opus-latest	Anthropic: Claude Opus Latest	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	~anthropic/claude-sonnet-latest	Anthropic: Claude Sonnet Latest	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-fable-5	Anthropic: Claude Fable 5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-fable-5.1	Anthropic: Claude Fable 5.1	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-fable-5.2	Anthropic: Claude Fable 5.2	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-haiku-4.5	Anthropic: Claude Haiku 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-haiku-5.5	Anthropic: Claude Haiku 5.5	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-mythos-5	Anthropic: Claude Mythos 5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-mythos-5.1	Anthropic: Claude Mythos 5.1	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-mythos-5.2	Anthropic: Claude Mythos 5.2	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-opus-4.1	Anthropic: Claude Opus 4.1	200000	32000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-opus-4.5	Anthropic: Claude Opus 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-opus-4.6	Anthropic: Claude Opus 4.6	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-opus-4.7	Anthropic: Claude Opus 4.7	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-opus-4.8	Anthropic: Claude Opus 4.8	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-opus-5	Anthropic: Claude Opus 5	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-opus-5.5	Anthropic: Claude Opus 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-sonnet-4.5	Anthropic: Claude Sonnet 4.5	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-sonnet-4.6	Anthropic: Claude Sonnet 4.6	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-sonnet-5	Anthropic: Claude Sonnet 5	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
anthropic-messages	anthropic/claude-sonnet-5.5	Anthropic: Claude Sonnet 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1
openai-completions	~deepseek/deepseek-flash-latest	DeepSeek: DeepSeek Flash Latest	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~deepseek/deepseek-flash-latest:tee	DeepSeek: DeepSeek Flash Latest (TEE)	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~deepseek/deepseek-pro-latest	DeepSeek: DeepSeek Pro Latest	1048576	393216	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~deepseek/deepseek-v4-flash-latest	DeepSeek: DeepSeek V4 Flash Latest	1048576	943718	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~google/gemini-carbon-latest	Google: Gemini Carbon Latest	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~google/gemini-flash-latest	Google: Gemini Flash Latest	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~google/gemini-hydrogen-latest	Google: Gemini Hydrogen Latest	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~google/gemini-neon-latest	Google: Gemini Neon Latest	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~google/gemini-pro-latest	Google: Gemini Pro Latest	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~moonshotai/kimi-latest	MoonshotAI: Kimi Latest	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~moonshotai/kimi-pro-latest	MoonshotAI: Kimi Pro Latest	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~openai/gpt-astra-latest	OpenAI: GPT Astra Latest	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~openai/gpt-luna-latest	OpenAI: GPT Luna Latest	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~openai/gpt-mini-latest	OpenAI: GPT Mini Latest	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~openai/gpt-sol-latest	OpenAI: GPT Sol Latest	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~openai/gpt-terra-latest	OpenAI: GPT Terra Latest	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~recursive/flint-latest:free	Recursive: Flint Latest (free)	262144	235929	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~x-ai/grok-latest	xAI: Grok Latest	500000	450000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~z-ai/glm-flash-latest	Z.ai: GLM Flash Latest	1048576	131072	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~z-ai/glm-flash-latest:tee	Z.ai: GLM Flash Latest (TEE)	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	~z-ai/glm-latest	Z.ai: GLM Latest	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	aion-labs/aion-2.0	AionLabs: Aion-2.0	131072	32768	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	aion-labs/aion-3.0	AionLabs: Aion-3.0	131072	32768	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	aion-labs/aion-3.0-mini	AionLabs: Aion-3.0-Mini	131072	32768	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	aion-labs/aion-3.5	AionLabs: Aion 3.5	262144	32768	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	aion-labs/aion-3.5-mini	AionLabs: Aion 3.5 Mini	262144	32768	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	amazon/ergo-1.0	Amazon Ergo	1048568	131072	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	amazon/ergo-1.0:tee	Amazon Ergo (TEE)	1048576	131072	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	amazon/nova-2-lite-v1	Amazon: Nova 2 Lite	1000000	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	amazon/nova-lite-v1	Amazon: Nova Lite 1.0	300000	5120	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	amazon/nova-micro-v1	Amazon: Nova Micro 1.0	128000	5120	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	amazon/nova-pro-v1	Amazon: Nova Pro 1.0	300000	5120	text,image		https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-fable-5:batch	Anthropic: Claude Fable 5 (batch)	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-fable-5.1:batch	Anthropic: Claude Fable 5.1 (batch)	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-fable-5.2:batch	Anthropic: Claude Fable 5.2 (batch)	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-haiku-4.5:batch	Anthropic: Claude Haiku 4.5 (batch)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-haiku-5.5:batch	Anthropic: Claude Haiku 5.5 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-opus-4.1:batch	Anthropic: Claude Opus 4.1 (batch)	200000	32000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-opus-4.5:batch	Anthropic: Claude Opus 4.5 (batch)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-opus-4.6:batch	Anthropic: Claude Opus 4.6 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-opus-4.7:batch	Anthropic: Claude Opus 4.7 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-opus-4.8:batch	Anthropic: Claude Opus 4.8 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-opus-5:batch	Anthropic: Claude Opus 5 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-opus-5.5:batch	Anthropic: Claude Opus 5.5 (batch)	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-sonnet-4.6:batch	Anthropic: Claude Sonnet 4.6 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-sonnet-5:batch	Anthropic: Claude Sonnet 5 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	anthropic/claude-sonnet-5.5:batch	Anthropic: Claude Sonnet 5.5 (batch)	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	auto	Auto	2000000	30000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	baidu/ernie-5.5-flash-preview	Baidu: ERNIE-5.5-Flash-Preview	1024000	921600	text	off=none,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	baidu/ernie-light-dt-1.0-intl	Baidu: ERNIE-Light-DT-1.0	1024000	131072	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	bytedance-seed/seed-2-1-turbo	ByteDance Seed: Seed 2.1 Turbo	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	bytedance-seed/seed-2.0-lite	ByteDance Seed: Seed-2.0-Lite	262144	131072	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	bytedance-seed/seed-2.0-mini	ByteDance Seed: Seed-2.0-Mini	262144	131072	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	cohere/command-a	Cohere: Command A	256000	8192	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	cohere/command-a-plus	Cohere: Command A+	192000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	cohere/command-r-08-2024	Cohere: Command R (08-2024)	128000	4000	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	cohere/command-r-plus-08-2024	Cohere: Command R+ (08-2024)	128000	4000	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	cohere/command-r7b-12-2024	Cohere: Command R7B (12-2024)	128000	4000	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-chat	DeepSeek: DeepSeek V3	163840	16384	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-chat-v3-0324	DeepSeek: DeepSeek V3 0324	163840	147456	text		https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-chat-v3.1	DeepSeek: DeepSeek V3.1	163840	147456	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-r1-0528	DeepSeek: R1 0528	163840	32768	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v3.1-terminus	DeepSeek: DeepSeek V3.1 Terminus	163840	147456	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v3.2	DeepSeek: DeepSeek V3.2	131072	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v3.2-exp	DeepSeek: DeepSeek V3.2 Exp	163840	147456	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4-flash	DeepSeek: DeepSeek V4 Flash 0423	1048576	393216	text	off=none,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4-flash-0731	DeepSeek: DeepSeek V4 Flash 0731	1048576	384000	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4-flash-0731:batch	DeepSeek: DeepSeek V4 Flash 0731 (batch)	1048576	384000	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4-flash-vision-exp	DeepSeek: DeepSeek V4 Flash Vision Exp	1048576	262144	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4-pro	DeepSeek: DeepSeek V4 Pro 0423	1048576	393216	text	off=none,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4-pro-0813	DeepSeek: DeepSeek V4 Pro 0813	1048576	393216	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4.1-flash	DeepSeek: DeepSeek V4.1 Flash	1048576	393216	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4.1-flash-1017	DeepSeek: DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4.1-flash-1017:batch	DeepSeek: DeepSeek V4.1 Flash 1017 (batch)	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4.1-flash-1017:tee	DeepSeek: DeepSeek V4.1 Flash 1017 (TEE)	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	deepseek/deepseek-v4.1-flash:batch	DeepSeek: DeepSeek V4.1 Flash (batch)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	elorian/glimpse	Elorian: Glimpse	262144	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	fireworks/ember-1	Fireworks: Ember-1	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-2.5-flash-lite	Google: Gemini 2.5 Flash Lite	1048576	65535	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-2.5-pro-preview	Google: Gemini 2.5 Pro Preview 06-05	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3-flash-preview	Google: Gemini 3 Flash Preview	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3-flash-preview:batch	Google: Gemini 3 Flash Preview (batch)	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3-pro-image	Google: Nano Banana Pro (Gemini 3 Pro Image)	65536	32768	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.1-flash-lite	Google: Gemini 3.1 Flash Lite	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.1-flash-lite-preview	Google: Gemini 3.1 Flash Lite Preview	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.1-flash-lite:batch	Google: Gemini 3.1 Flash Lite (batch)	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.1-pro-preview	Google: Gemini 3.1 Pro Preview	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.1-pro-preview-customtools	Google: Gemini 3.1 Pro Preview Custom Tools	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.1-pro-preview:batch	Google: Gemini 3.1 Pro Preview (batch)	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.5-flash	Google: Gemini 3.5 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.5-flash-lite	Google: Gemini 3.5 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.5-flash-lite:batch	Google: Gemini 3.5 Flash Lite (batch)	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.5-flash:batch	Google: Gemini 3.5 Flash (batch)	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.6-flash	Google: Gemini 3.6 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
openai-completions	google/gemini-3.6-flash:batch	Google: Gemini 3.6 Flash (batch)	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1
)DSHCAT";

}  // namespace dsh::llm::detail
