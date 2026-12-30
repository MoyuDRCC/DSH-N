// 由 tools/pi_ai_catalog/generate_provider_catalog.py 从锁定的 @earendil-works/pi-ai@1.12.0 快照生成。
// 数据行格式见 llm/provider_catalog.cpp 的 parseCatalogTable；请勿手工编辑。
#include "llm/provider_catalog_internal.h"

namespace dsh::llm::detail {

extern const char* const kCatalogTablePart1 = R"DSHCAT(
amazon-bedrock	Amazon Bedrock	bedrock-converse-stream		AWS_BEARER_TOKEN_BEDROCK,AWS_PROFILE,AWS_ACCESS_KEY_ID,AWS_SECRET_ACCESS_KEY,AWS_CONTAINER_CREDENTIALS_RELATIVE_URI,AWS_CONTAINER_CREDENTIALS_FULL_URI,AWS_WEB_IDENTITY_TOKEN_FILE	AWS_REGION,AWS_DEFAULT_REGION	aws-bedrock	AWS_BEARER_TOKEN_BEDROCK,AWS_ACCESS_KEY_ID,AWS_SECRET_ACCESS_KEY,AWS_SESSION_TOKEN	209
bedrock-converse-stream	amazon.nova-lite-v1:0	Nova Lite	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	amazon.nova-micro-v1:0	Nova Micro	128000	10000	text		https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	amazon.nova-pro-v1:0	Nova Pro	300000	10000	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	anthropic.claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	anthropic.claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	anthropic.claude-opus-4-6-v1	Claude Opus 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	anthropic.claude-opus-4-7	Claude Opus 4.7	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	anthropic.claude-opus-4-8	Claude Opus 4.8	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	anthropic.claude-opus-5-5	Claude Opus 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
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
bedrock-converse-stream	eu.anthropic.claude-fable-5-2	Claude Fable 5.2 (EU)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.eu-central-1.amazonaws.com						1		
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
bedrock-converse-stream	global.anthropic.claude-opus-5-6	Claude Opus 5.6 (Global)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.anthropic.claude-sonnet-4-5-20250929-v1:0	Claude Sonnet 4.5 (Global)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.anthropic.claude-sonnet-4-6	Claude Sonnet 4.6 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.anthropic.claude-sonnet-5	Claude Sonnet 5 (Global)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.anthropic.claude-sonnet-5-5	Claude Sonnet 5.5 (Global)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.anthropic.claude-sonnet-5-6	Claude Sonnet 5.6 (Global)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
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
bedrock-converse-stream	global.openai.gpt-6.3-astra	GPT-6.3 Astra (Global)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.xai.grok-4.6	Grok 4.6 (Global)	500000	500000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.xai.grok-4.7	Grok 4.7 (Global)	524288	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.zai.glm-5.3	GLM-5.3 (Global)	1000000	128000	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	global.zai.glm-5.4	GLM-5.4 (Global)	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	google.gemma-4-26b-a4b	Gemma 4 26B A4B IT	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	google.gemma-4-31b	Gemma 4 31B IT	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	google.gemma-4-e2b	Gemma 4 E2B IT	131072	8192	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	in.anthropic.claude-haiku-4-5-20251001-v1:0	Claude Haiku 4.5 (India)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	in.anthropic.claude-haiku-5-5	Claude Haiku 5.5 (India)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	in.anthropic.claude-opus-5	Claude Opus 5 (India)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	in.anthropic.claude-sonnet-5	Claude Sonnet 5 (India)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	in.anthropic.claude-sonnet-5-6	Claude Sonnet 5.6 (India)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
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
bedrock-converse-stream	minimax.minimax-m2	MiniMax-M2	204608	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	minimax.minimax-m2.1	MiniMax-M2.1	196608	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	minimax.minimax-m2.5	MiniMax-M2.5	196608	98304	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	mistral.devstral-2-123b	Devstral 2 123B	262144	8192	text		https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	mistral.magistral-small-2509	Magistral Small 1.2	128000	40000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	mistral.ministral-3-14b-instruct	Ministral 14B 3.0	128000	4096	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	mistral.ministral-3-3b-instruct	Ministral 3 3B	256000	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	mistral.ministral-3-8b-instruct	Ministral 3 8B	128000	4096	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	mistral.mistral-large-3-675b-instruct	Mistral Large 3	262144	8192	text,image		https://bedrock-runtime.us-east-1.amazonaws.com						1		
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
bedrock-converse-stream	openai.gpt-6.3-astra	GPT-6.3 Astra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1		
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
bedrock-converse-stream	us.anthropic.claude-opus-5-6	Claude Opus 5.6 (US)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.anthropic.claude-sonnet-4-5-20250929-v1:0	Claude Sonnet 4.5 (US)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.anthropic.claude-sonnet-4-6	Claude Sonnet 4.6 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.anthropic.claude-sonnet-5	Claude Sonnet 5 (US)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.anthropic.claude-sonnet-5-5	Claude Sonnet 5.5 (US)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.anthropic.claude-sonnet-5-6	Claude Sonnet 5.6 (US)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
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
bedrock-converse-stream	us.openai.gpt-6.3-astra	GPT-6.3 Astra (US)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.writer.palmyra-x4-v1:0	Palmyra X4 (US)	122880	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.writer.palmyra-x5-v1:0	Palmyra X5 (US)	1040000	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.xai.grok-4.6	Grok 4.6 (US)	500000	500000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.xai.grok-4.7	Grok 4.7 (US)	524288	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.zai.glm-5.3	GLM-5.3 (US)	1000000	128000	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://bedrock-runtime.us-east-1.amazonaws.com						1		
bedrock-converse-stream	us.zai.glm-5.4	GLM-5.4 (US)	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://bedrock-runtime.us-east-1.amazonaws.com						1		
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
anthropic	Anthropic	anthropic-messages	https://api.anthropic.com	ANTHROPIC_AUTH_TOKEN,ANTHROPIC_OAUTH_TOKEN,ANTHROPIC_API_KEY,ANTHROPIC_FEDERATION_RULE_ID,ANTHROPIC_ORGANIZATION_ID,ANTHROPIC_IDENTITY_TOKEN_FILE,ANTHROPIC_SERVICE_ACCOUNT_ID,ANTHROPIC_WORKSPACE_ID		anthropic-token-aware	ANTHROPIC_AUTH_TOKEN,ANTHROPIC_OAUTH_TOKEN,ANTHROPIC_API_KEY	18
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
anthropic-messages	claude-opus-5-6	Claude Opus 5.6	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1		
anthropic-messages	claude-sonnet-4-6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://api.anthropic.com						1		
anthropic-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1		
anthropic-messages	claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1		
anthropic-messages	claude-sonnet-5-6	Claude Sonnet 5.6	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.anthropic.com						1		
azure	Azure	azure-openai-responses		AZURE_OPENAI_API_KEY	AZURE_OPENAI_BASE_URL,AZURE_OPENAI_RESOURCE_NAME	azure	AZURE_OPENAI_API_KEY	40
azure-openai-responses	chat-latest	Chat Latest	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high							1		
azure-openai-responses	gpt-4.1	GPT-4.1	1047576	32768	text,image								1		
azure-openai-responses	gpt-4.1-mini	GPT-4.1 mini	1047576	32768	text,image								1		
azure-openai-responses	gpt-4o	GPT-4o	128000	16384	text,image								1		
azure-openai-responses	gpt-4o-2024-08-06	GPT-4o (2024-08-06)	128000	16384	text,image								1		
azure-openai-responses	gpt-4o-2024-11-20	GPT-4o (2024-11-20)	128000	16384	text,image								1		
azure-openai-responses	gpt-4o-mini	GPT-4o mini	128000	16384	text,image								1		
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
azure-openai-responses	gpt-6-luna-healthcare	GPT-6 Luna Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6-sol	GPT-6 Sol	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.1-sol	GPT-6.1 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.1-sol-healthcare	GPT-6.1 Sol Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.1-terra	GPT-6.1 Terra	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.1-terra-healthcare	GPT-6.1 Terra Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.2-astra	GPT-6.2 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.2-astra-healthcare	GPT-6.2 Astra Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.2-sol	GPT-6.2 Sol	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.2-sol-healthcare	GPT-6.2 Sol Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.3-astra	GPT-6.3 Astra	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-6.3-astra-healthcare	GPT-6.3 Astra Healthcare	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max							1		
azure-openai-responses	gpt-daybreak-blue-latest	Daybreak Blue	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high							1		
azure-openai-responses	gpt-daybreak-red-latest	Daybreak Red	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high							1		
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,low=low,medium=medium,high=high							0		
baseten	Baseten	openai-completions	https://inference.baseten.co/v1	BASETEN_API_KEY		by-protocol	BASETEN_API_KEY	16
openai-completions	deepseek-ai/DeepSeek-V4-Pro-0813	DeepSeek V4 Pro 0813	1048576	384000	text	off=none,low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017	DeepSeek V4.1 Flash 1017	1048576	262144	text,image	off=none,low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017-Fast	DeepSeek V4.1 Flash 1017 Fast	1048576	262144	text,image	off=none,low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1214	DeepSeek V4.1 Flash 1214	1048576	262144	text,image	off=none,low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1214-Fast	DeepSeek V4.1 Flash 1214 Fast	1048576	262144	text,image	off=none,low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	meta-models/muse-spark-open	Muse Spark Open	1048576	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://inference.baseten.co/v1						0		
openai-completions	moonshotai/Kimi-K3	Kimi K3	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	moonshotai/Kimi-K3.1-Pro	Kimi K3.1 Pro	1048576	131072	text,image	off=none,low=low,medium=medium,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	nvidia/NVIDIA-Nemotron-3.5-Super-VL-120B-A12B	Nemotron 3.5 Super VL	1048576	1048576	text,image	off=off,high=high	https://inference.baseten.co/v1						0		
openai-completions	openai/gpt-oss-120b	OpenAI GPT 120B	131072	131072	text	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://inference.baseten.co/v1						0		
openai-completions	reflection/Beam-1.0	Beam	1048576	131072	text	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://inference.baseten.co/v1						0		
openai-completions	zai-org/GLM-5.2	GLM 5.2	1048576	131072	text	off=none,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	zai-org/GLM-5.3	GLM 5.3	1048576	131072	text,image	low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	zai-org/GLM-5.3-Fast	GLM 5.3 Fast	1048576	131072	text,image	low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	zai-org/GLM-5.3-Flash	GLM 5.3 Flash	1048576	524288	text,image	low=low,high=high,max=max	https://inference.baseten.co/v1						0		
openai-completions	zai-org/GLM-5.4	GLM 5.4	1048576	131072	text,image	low=low,high=high,max=max	https://inference.baseten.co/v1						0		
cerebras	Cerebras	openai-completions	https://api.cerebras.ai/v1	CEREBRAS_API_KEY		by-protocol	CEREBRAS_API_KEY	3
openai-completions	gpt-oss-120b	GPT OSS 120B	131072	40960	text	low=low,medium=medium,high=high	https://api.cerebras.ai/v1						1		
openai-completions	inkling-2-small	Inkling 2 Small	262144	40960	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.cerebras.ai/v1						1		
openai-completions	qwen-3.8-27b	Qwen3.8 27B	131072	40960	text,image	off=none,low=low,medium=medium,high=high	https://api.cerebras.ai/v1						1		
cloudflare-ai-gateway	Cloudflare AI Gateway	openai-responses		CLOUDFLARE_API_KEY,CLOUDFLARE_ACCOUNT_ID,CLOUDFLARE_GATEWAY_ID	CLOUDFLARE_ACCOUNT_ID,CLOUDFLARE_GATEWAY_ID	cloudflare-gateway	CLOUDFLARE_API_KEY	52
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
anthropic-messages	claude-opus-5-6	Claude Opus 5.6	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1		
anthropic-messages	claude-sonnet-4-6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1		
anthropic-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1		
anthropic-messages	claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1		
anthropic-messages	claude-sonnet-5-6	Claude Sonnet 5.6	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/anthropic						1		
openai-completions	workers-ai/@cf/daily-co/phonellm-mini-alpha-2	PhoneLLM Mini Alpha 2	262140	262140	text		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat						0		
openai-completions	workers-ai/@cf/deepseek-ai/deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=,high=high,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat	deepseek					0		
openai-completions	workers-ai/@cf/deepseek-ai/deepseek-v4.1-flash-1214	DeepSeek V4.1 Flash 1214	1048576	384000	text,image	off=,high=high,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/compat	deepseek					0		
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
openai-responses	gpt-4o	GPT-4o	128000	16384	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1		
openai-responses	gpt-4o-mini	GPT-4o mini	128000	16384	text,image		https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1		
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
openai-responses	gpt-6.3-astra	GPT-6.3 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://gateway.ai.cloudflare.com/v1/{CLOUDFLARE_ACCOUNT_ID}/{CLOUDFLARE_GATEWAY_ID}/openai						1		
cloudflare-workers-ai	Cloudflare Workers AI	openai-completions		CLOUDFLARE_API_KEY,CLOUDFLARE_ACCOUNT_ID	CLOUDFLARE_ACCOUNT_ID	by-protocol	CLOUDFLARE_API_KEY	14
openai-completions	@cf/daily-co/phonellm-mini-alpha-2	PhoneLLM Mini Alpha 2	262140	262140	text		https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1						0		
openai-completions	@cf/deepseek-ai/deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=,high=high,max=max	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1	deepseek					0		
openai-completions	@cf/deepseek-ai/deepseek-v4.1-flash-1214	DeepSeek V4.1 Flash 1214	1048576	384000	text,image	off=,high=high,max=max	https://api.cloudflare.com/client/v4/accounts/{CLOUDFLARE_ACCOUNT_ID}/ai/v1	deepseek					0		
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
fireworks	Fireworks	anthropic-messages	https://api.fireworks.ai/inference	FIREWORKS_API_KEY		by-protocol	FIREWORKS_API_KEY	75
anthropic-messages	accounts/fireworks/models/deepseek-v4p1-flash	DeepSeek V4.1 Flash	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/deepseek-v4p1-flash-1017	DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/deepseek-v4p1-flash-1214	DeepSeek V4.1 Flash 1214	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/ember-1	Ember-1	1048576	131072	text,image	off=none,low=low,medium=medium,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/hy4-flash	Hy4 flash	524288	65536	text,image	off=none,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/hy4p1-flash	Hy4.1 flash	524283	65536	text,image	off=none,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/inkling-2-mini	Inkling 2 Mini	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/inkling-2-small	Inkling 2 Small	1048576	262144	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/minimax-m3	MiniMax-M3	512000	512000	text,image	low=low,medium=medium,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/minimax-m3p1-flash	MiniMax-M3.1-Flash	1048576	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/minimax-m4	MiniMax-M4	1048576	262144	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/muse-spark-open	Muse Spark Open	1048576	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/nemotron-3-ultra-nvfp4	Nemotron 3 Ultra 550B A55B	262144	128000	text	off=none,medium=medium,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/nemotron-lightning-3p5-30b-a3b	Nemotron 3.5 Lightning 30B A3B	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/qwen3p8-2p4t-a95b	Qwen3.8 2.4T A95B	262144	131072	text	off=none,low=low,medium=medium,xhigh=xhigh	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/qwen3p8-max	Qwen3.8 Max	262144	131072	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/qwen4-max	Qwen4 Max	1048573	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/ultramarine-1-flash	Ultramarine 1 Flash	1048576	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/models/ultramarine-1-flash-us	Ultramarine 1 Flash (legacy -us ID)	1048576	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-flash-latest	DeepSeek Flash Latest	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-flex	DeepSeek V4.1 Flash 1017 Flex	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-flex-spot	DeepSeek V4.1 Flash 1017 Flex Spot	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-spot	DeepSeek V4.1 Flash 1017 Spot	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-ultrafast	DeepSeek V4.1 Flash 1017 Ultra-fast	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-us	DeepSeek V4.1 Flash 1017 (US)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1017-us-spot	DeepSeek V4.1 Flash 1017 Spot (US)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1214-flex	DeepSeek V4.1 Flash 1214 Flex	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1214-flex-spot	DeepSeek V4.1 Flash 1214 Flex Spot	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1214-spot	DeepSeek V4.1 Flash 1214 Spot	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1214-ultrafast	DeepSeek V4.1 Flash 1214 Ultra-fast	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1214-us	DeepSeek V4.1 Flash 1214 (US)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-1214-us-spot	DeepSeek V4.1 Flash 1214 Spot (US)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-spot	DeepSeek V4.1 Flash Spot	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-us	DeepSeek V4.1 Flash (US)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/deepseek-v4p1-flash-us-spot	DeepSeek V4.1 Flash Spot (US)	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/ember-1-spot	Ember-1 Spot	1048576	131072	text,image	off=none,low=low,medium=medium,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/hy4-flash-spot	Hy4 flash Spot	524288	65536	text,image	off=none,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/inkling-2-mini-spot	Inkling 2 Mini Spot	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/kimi-fast-latest	Kimi Fast Latest	1048576	1048576	text,image	off=none,low=low,medium=medium,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/kimi-latest	Kimi Latest (Kimi K3.1 Pro)	1048576	1048576	text,image	off=none,low=low,medium=medium,high=high,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/minimax-latest	MiniMax Latest	512000	512000	text,image	low=low,medium=medium,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/minimax-m3p1-flash-spot	MiniMax-M3.1-Flash Spot	1048576	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/muse-spark-open-spot	Muse Spark Open Spot	1048576	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/nemotron-3-ultra-nvfp4-spot	Nemotron 3 Ultra 550B A55B Spot	262144	128000	text	off=none,medium=medium,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/nemotron-lightning-3p5-30b-a3b-spot	Nemotron 3.5 Lightning 30B A3B Spot	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/qwen-max-latest	Qwen Max Latest (Qwen3.8 Max)	262144	131072	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://api.fireworks.ai/inference						0		
anthropic-messages	accounts/fireworks/routers/qwen4-max-spot	Qwen4 Max Spot	1048573	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://api.fireworks.ai/inference						0		
openai-completions	accounts/fireworks/models/glm-5p3	GLM 5.3	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/models/glm-5p3-flash	GLM 5.3 Flash	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/models/glm-5p4	GLM-5.4	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/models/kimi-k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/models/kimi-k3p1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-fast	GLM 5.3 Fast	1048572	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-flash-flex	GLM 5.3 Flash Flex	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-flash-flex-spot	GLM 5.3 Flash Flex Spot	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-flash-spot	GLM 5.3 Flash Spot	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-flash-ultrafast	GLM 5.3 Flash Ultra-fast	1048576	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-flash-us	GLM 5.3 Flash (US)	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-flash-us-spot	GLM 5.3 Flash Spot (US)	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-flex	GLM 5.3 Flex	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-flex-spot	GLM 5.3 Flex Spot	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-spot	GLM 5.3 Spot	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-us	GLM 5.3 (US)	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-5p3-us-spot	GLM 5.3 Spot (US)	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-fast-latest	GLM 5.3 Fast (Latest)	1048572	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-flash-latest	GLM Flash Latest (GLM 5.3 Flash)	1048573	131072	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/glm-latest	GLM Latest	1048573	262144	text	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/kimi-k3-fast	Kimi K3 Fast	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/kimi-k3-spot	Kimi K3 Spot	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/kimi-k3-us	Kimi K3 (US)	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/kimi-k3-us-spot	Kimi K3 Spot (US)	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/kimi-k3p1-pro-spot	Kimi K3.1 Pro Spot	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/kimi-k3p1-pro-ultrafast	Kimi K3.1 Pro Ultra-fast	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/kimi-k3p1-pro-us	Kimi K3.1 Pro (US)	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
openai-completions	accounts/fireworks/routers/kimi-k3p1-pro-us-spot	Kimi K3.1 Pro Spot (US)	1048576	1048576	text,image	low=low,high=high,max=max	https://api.fireworks.ai/inference/v1						0		
github-copilot	GitHub Copilot	openai-responses	https://api.individual.githubcopilot.com	COPILOT_GITHUB_TOKEN		by-protocol	COPILOT_GITHUB_TOKEN	32
anthropic-messages	claude-fable-5.1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-fable-5.2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-haiku-4.5	Claude Haiku 4.5 (latest)	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-haiku-5.5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-opus-4.8	Claude Opus 4.8	1000000	64000	text,image	off=,minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-opus-5.5	Claude Opus 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-opus-5.6	Claude Opus 5.6	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-sonnet-4.6	Claude Sonnet 4.6	1000000	32000	text,image	off=,minimal=low,low=low,medium=medium,high=high,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-sonnet-5.5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
anthropic-messages	claude-sonnet-5.6	Claude Sonnet 5.6	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-completions	gemini-4-carbon	Gemini 4 Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-completions	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-completions	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-completions	gemini-helium	Gemini Helium	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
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
openai-responses	gpt-6.3-astra	GPT-6.3 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-responses	grok-4.5	Grok 4.5	500000	128000	text,image	low=low,medium=medium,high=high	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-responses	grok-4.7	Grok 4.7	500000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-responses	mai-code-2	MAI Code 2	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
openai-responses	mai-code-2-flash	MAI Code 2 Flash	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.individual.githubcopilot.com					User-Agent: GitHubCopilotChat/0.35.0|Editor-Version: vscode/1.107.0|Editor-Plugin-Version: copilot-chat/0.35.0|Copilot-Integration-Id: vscode-chat	1		
google	Google	google-generative-ai	https://generativelanguage.googleapis.com/v1beta	GEMINI_API_KEY		by-protocol	GEMINI_API_KEY	25
google-generative-ai	deep-research-max-preview-04-2026	Deep Research Max Preview (Apr-21-2026)	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	budget	0
google-generative-ai	deep-research-preview-04-2026	Deep Research Preview (Apr-21-2026)	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	budget	0
google-generative-ai	gemini-2.5-flash	Gemini 2.5 Flash	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	budget	0
google-generative-ai	gemini-2.5-flash-lite	Gemini 2.5 Flash-Lite	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	budget	0
google-generative-ai	gemini-2.5-pro	Gemini 2.5 Pro	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	budget	0
google-generative-ai	gemini-3-flash-preview	Gemini 3 Flash Preview	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-3.1-flash-lite	Gemini 3.1 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-3.1-pro-preview	Gemini 3.1 Pro Preview	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-3.1-pro-preview-customtools	Gemini 3.1 Pro Preview Custom Tools	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-3.5-flash	Gemini 3.5 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-3.5-flash-lite	Gemini 3.5 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-3.6-flash	Gemini 3.6 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-3.7-flash	Gemini 3.7 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-3.8-flash	Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-4-argon	Gemini 4 Argon	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-4-carbon	Gemini 4 Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-flash-latest	Gemini Flash Latest	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-flash-lite-latest	Gemini Flash-Lite Latest	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-helium	Gemini Helium	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-pro-latest	Gemini Pro Latest	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemini-robotics-er-2-preview	Gemini Robotics-ER 2 Preview	131072	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1	level	1
google-generative-ai	gemma-4-26b-a4b-it	Gemma 4 26B A4B IT	262144	32768	text,image	minimal=MINIMAL,high=HIGH	https://generativelanguage.googleapis.com/v1beta						1	level	0
google-generative-ai	gemma-4-31b-it	Gemma 4 31B IT	262144	32768	text,image	minimal=MINIMAL,high=HIGH	https://generativelanguage.googleapis.com/v1beta						1	level	0
google-vertex	Google Vertex AI	google-vertex		GOOGLE_CLOUD_API_KEY,GOOGLE_APPLICATION_CREDENTIALS,GOOGLE_CLOUD_PROJECT,GCLOUD_PROJECT,GOOGLE_CLOUD_LOCATION	GOOGLE_CLOUD_PROJECT,GCLOUD_PROJECT,GOOGLE_CLOUD_LOCATION	google-cloud	GOOGLE_CLOUD_API_KEY	14
google-vertex	gemini-3-flash-preview	Gemini 3 Flash Preview	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-3.1-flash-lite	Gemini 3.1 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-3.1-pro-preview	Gemini 3.1 Pro Preview	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-3.1-pro-preview-customtools	Gemini 3.1 Pro Preview Custom Tools	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-3.5-flash	Gemini 3.5 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-3.5-flash-lite	Gemini 3.5 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-3.6-flash	Gemini 3.6 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-3.7-flash	Gemini 3.7 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-3.8-flash	Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-4-argon	Gemini 4 Argon	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-4-carbon	Gemini 4 Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://{location}-aiplatform.googleapis.com						1	level	1
google-vertex	gemini-robotics-er-2-preview	Gemini Robotics-ER 2 Preview	131072	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://{location}-aiplatform.googleapis.com						1	level	1
groq	Groq	openai-completions	https://api.groq.com/openai/v1	GROQ_API_KEY		by-protocol	GROQ_API_KEY	4
openai-completions	openai/gpt-oss-120b	GPT OSS 120B	131072	65536	text	low=low,medium=medium,high=high	https://api.groq.com/openai/v1						1		
openai-completions	openai/gpt-oss-20b	GPT OSS 20B	131072	65536	text	low=low,medium=medium,high=high	https://api.groq.com/openai/v1						1		
openai-completions	openai/gpt-oss-safeguard-20b	Safety GPT OSS 20B	131072	65536	text	low=low,medium=medium,high=high	https://api.groq.com/openai/v1						1		
openai-completions	qwen/qwen3.8-27b	Qwen3.8 27B	131072	16384	text,image	off=none,low=low,medium=medium,high=high	https://api.groq.com/openai/v1						1		
huggingface	Hugging Face	openai-completions	https://router.huggingface.co/v1	HF_TOKEN		by-protocol	HF_TOKEN	95
openai-completions	Amazon-FMR/Ergo	Ergo 1.0	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://router.huggingface.co/v1						1		
openai-completions	CohereLabs/c4ai-command-a-03-2025	Command A	256000	8192	text		https://router.huggingface.co/v1						1		
openai-completions	CohereLabs/c4ai-command-r-08-2024	Command R	128000	4000	text		https://router.huggingface.co/v1						1		
openai-completions	CohereLabs/c4ai-command-r-plus-08-2024	Command R+	128000	4000	text		https://router.huggingface.co/v1						1		
openai-completions	CohereLabs/c4ai-command-r7b-12-2024	Command R7B	128000	4000	text		https://router.huggingface.co/v1						1		
openai-completions	CohereLabs/command-a-plus-05-2026-bf16	Command A Plus	192000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V3	DeepSeek-V3	163840	8192	text		https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V3.1	DeepSeek-V3.1	163840	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V3.2	DeepSeek-V3.2	163840	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V4-Flash	DeepSeek V4 Flash	1048576	384000	text	off=none,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V4-Flash-0731	DeepSeek V4 Flash 0731	1048576	384000	text	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V4-Flash-Vision-Exp	DeepSeek V4 Flash Vision Exp	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V4-Pro	DeepSeek V4 Pro	1048576	393216	text	off=none,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V4-Pro-0813	DeepSeek V4 Pro 0813	1048576	384000	text	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash	DeepSeek V4.1 Flash	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017	DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1214	DeepSeek V4.1 Flash 1214	1048576	384000	text,image	off=none,low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	google/gemma-3-12b-it	Gemma 3 12B IT	131072	131072	text,image		https://router.huggingface.co/v1						1		
openai-completions	google/gemma-3-27b-it	Gemma 3 27B IT	131072	131072	text,image		https://router.huggingface.co/v1						1		
openai-completions	google/gemma-4-26B-A4B-it	Gemma 4 26B A4B IT	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	google/gemma-4-31B-it	Gemma 4 31B IT	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	ibm-granite/granite-4.2-8b	Granite 4.2 8B	131072	117964	text	off=none,low=low,high=high	https://router.huggingface.co/v1						1		
openai-completions	inclusionAI/LingSante-3.1-air-VL	LingSante 3.1 Air VL	131072	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	LiquidAI/LFM2.5-24B-A2B	LFM2.5-24B-A2B	128000	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	LiquidAI/LFM3-1.7B	LFM3-1.7B	262144	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	meta-llama/Llama-3.1-70B-Instruct	Llama-3.1-70B-Instruct	131072	4096	text		https://router.huggingface.co/v1						1		
openai-completions	meta-llama/Llama-3.1-8B-Instruct	Llama-3.1-8B-Instruct	131072	4096	text		https://router.huggingface.co/v1						1		
openai-completions	meta-llama/Llama-3.3-70B-Instruct	Llama-3.3-70B-Instruct	131072	128000	text		https://router.huggingface.co/v1						1		
openai-completions	meta-llama/Llama-4-Maverick-17B-128E-Instruct	Llama 4 Maverick 17B Instruct	524288	16384	text,image		https://router.huggingface.co/v1						1		
openai-completions	meta-models/Muse-Glimmer-1.5-30B	Muse Glimmer 1.5	1048576	1048576	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1		
openai-completions	meta-models/Muse-Glimmer-30B	Muse Glimmer 30B	131072	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1		
openai-completions	meta-models/Muse-Spark-Open-816B-A42B	Muse Spark Open	1048576	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1		
openai-completions	MiniMaxAI/MiniMax-M2.5	MiniMax-M2.5	65536	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	MiniMaxAI/MiniMax-M2.7	MiniMax-M2.7	196608	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	MiniMaxAI/MiniMax-M3	MiniMax-M3	1048576	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	MiniMaxAI/MiniMax-M3.1-Flash	MiniMax-M3.1-Flash	1048576	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://router.huggingface.co/v1						1		
openai-completions	mistralai/Mistral-Large-4-1T-A52B	Mistral Large 4	1048576	262144	text,image	low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	mistralai/NemoChonk-Flash-422B-A24B-Preview	Mistral 5 Flash	1048576	262144	text,image	low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	mistralai/NemoChonk-Nano-95B-A7B-Preview	Mistral 5 Nano	1048576	262144	text,image	low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	moonshotai/Kimi-K2.5	Kimi-K2.5	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	moonshotai/Kimi-K2.6	Kimi-K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	moonshotai/Kimi-K2.7-Code	Kimi K2.7 Code	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	moonshotai/Kimi-K3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	moonshotai/Kimi-K3.1-Pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	Motif-Technologies/Motif-3	Motif 3	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	nvidia/NVIDIA-Nemotron-3-Super-120B-A12B-FP8	Nemotron 3 Super 120B A12B	262144	262144	text	off=none,low=low,medium=medium	https://router.huggingface.co/v1						1		
openai-completions	nvidia/NVIDIA-Nemotron-3-Ultra-550B-A55B-BF16	Nemotron 3 Ultra 550B A55B	262144	128000	text	off=none,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	nvidia/NVIDIA-Nemotron-3.5-Lightning-30B-A3B-BF16	Nemotron 3.5 Lightning 30B A3B	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	nvidia/NVIDIA-Nemotron-3.5-Super-VL-120B-A12B-BF16	Nemotron 3.5 Super VL 120B A12B	1048576	8192	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	openai/gpt-oss-120b	GPT OSS 120B	131072	131072	text	low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	openai/gpt-oss-20b	GPT OSS 20B	131072	131072	text	low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	openai/gpt-oss-safeguard-20b	GPT OSS Safeguard 20B	131072	131072	text	low=low,medium=medium,high=high	https://router.huggingface.co/v1						1		
openai-completions	PrimeIntellect/INTELLECT-4	INTELLECT-4	1048576	131072	text	low=low,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	Qwen/Qwen2.5-72B-Instruct	Qwen2.5 72B Instruct	32768	8192	text		https://router.huggingface.co/v1						1		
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
openai-completions	Qwen/Qwen3.8-27B	Qwen3.8 27B	262144	131072	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://router.huggingface.co/v1						1		
openai-completions	Qwen/Qwen4-35B-A3B	Qwen4 35B-A3B	1048576	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://router.huggingface.co/v1						1		
openai-completions	RadixArk/DaisyRose-27B	DaisyRose-27B	262144	262144	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://router.huggingface.co/v1						1		
openai-completions	reflection/Beam-1.0-501B-A23B	Beam 1.0 501B A23B	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://router.huggingface.co/v1						1		
openai-completions	RekaAI/reka-edge-2603	Reka Edge	16384	14745	text,image		https://router.huggingface.co/v1						1		
openai-completions	tencent/Hy4	Hy4	1048576	65536	text,image	off=none,high=high	https://router.huggingface.co/v1						1		
openai-completions	tencent/Hy4-flash	Hy4 flash	1048576	65536	text,image	off=none,high=high	https://router.huggingface.co/v1						1		
openai-completions	tencent/Hy4.1-flash	Hy4.1 flash	1048576	65536	text,image	off=none,high=high	https://router.huggingface.co/v1						1		
openai-completions	thinkingmachines/Inkling	Inkling	1048576	1048576	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	thinkingmachines/Inkling-2-Mini	Inkling 2 Mini	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://router.huggingface.co/v1						1		
openai-completions	thinkingmachines/Inkling-2-Small	Inkling 2 Small	1048576	262144	text,image	minimal=minimal,low=low,medium=medium,high=high,max=max	https://router.huggingface.co/v1						1		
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
openai-completions	zai-org/GLM-5.4	GLM-5.4	1048576	131072	text	low=low,high=high,max=max	https://router.huggingface.co/v1						1		
kimi-coding	Kimi For Coding	openai-completions	https://api.kimi.com/coding/v1	KIMI_API_KEY		by-protocol	KIMI_API_KEY	7
openai-completions	k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1		
openai-completions	k3-256k	Kimi K3-256K	262144	262144	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1		
openai-completions	k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1		
openai-completions	k3.1-pro-highspeed	Kimi K3.1 Pro Highspeed	1048576	1048576	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1		
openai-completions	k3.2-flash	Kimi K3.2 Flash	1048576	1048576	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1		
openai-completions	kimi-for-coding	Kimi K2.8 Preview	1048576	32768	text,image	low=low,high=high,max=max	https://api.kimi.com/coding/v1						1		
openai-completions	kimi-for-coding-highspeed	Kimi For Coding HighSpeed	262144	32768	text,image	minimal=minimal,low=low,medium=medium,high=high	https://api.kimi.com/coding/v1	deepseek					1		
meta	Meta	openai-responses	https://api.meta.ai/v1	META_API_KEY		by-protocol	META_API_KEY	6
openai-responses	muse-ember-1.0	Muse Ember	1048576	524288	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.meta.ai/v1						1		
openai-responses	muse-ember-1.1	Muse Ember 1.1	1048576	524288	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.meta.ai/v1						1		
openai-responses	muse-spark-1.1	Muse Spark 1.1	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://api.meta.ai/v1						1		
openai-responses	muse-spark-1.2	Muse Spark 1.2	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://api.meta.ai/v1						1		
openai-responses	muse-spark-1.3	Muse Spark 1.3	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.meta.ai/v1						1		
openai-responses	muse-wonder-1.0	Muse Wonder	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.meta.ai/v1						1		
minimax	MiniMax	anthropic-messages	https://api.minimax.io/anthropic	MINIMAX_API_KEY		by-protocol	MINIMAX_API_KEY	7
anthropic-messages	DeepSeek-Flash	DeepSeek V4.1 Flash 1214	1000000	393216	text,image	low=low,high=high,max=max	https://api.minimax.io/anthropic						1		
anthropic-messages	MiniMax-M2.7	MiniMax-M2.7	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimax.io/anthropic						1		
anthropic-messages	MiniMax-M2.7-highspeed	MiniMax-M2.7-highspeed	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimax.io/anthropic						1		
anthropic-messages	MiniMax-M3	MiniMax-M3	1000000	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimax.io/anthropic						1		
anthropic-messages	MiniMax-M3.1-Flash	MiniMax-M3.1-Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimax.io/anthropic						1		
anthropic-messages	MiniMax-M4	MiniMax-M4	1000000	262144	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimax.io/anthropic						1		
anthropic-messages	MiniMax-M4-Highspeed	MiniMax-M4-Highspeed	1000000	262144	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimax.io/anthropic						1		
minimax-cn	MiniMax CN	anthropic-messages	https://api.minimaxi.com/anthropic	MINIMAX_CN_API_KEY		by-protocol	MINIMAX_CN_API_KEY	7
anthropic-messages	DeepSeek-Flash	DeepSeek V4.1 Flash 1214	1000000	393216	text,image	low=low,high=high,max=max	https://api.minimaxi.com/anthropic						1		
anthropic-messages	MiniMax-M2.7	MiniMax-M2.7	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimaxi.com/anthropic						1		
anthropic-messages	MiniMax-M2.7-highspeed	MiniMax-M2.7-highspeed	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimaxi.com/anthropic						1		
anthropic-messages	MiniMax-M3	MiniMax-M3	1000000	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.minimaxi.com/anthropic						1		
anthropic-messages	MiniMax-M3.1-Flash	MiniMax-M3.1-Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimaxi.com/anthropic						1		
anthropic-messages	MiniMax-M4	MiniMax-M4	1000000	262144	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimaxi.com/anthropic						1		
anthropic-messages	MiniMax-M4-Highspeed	MiniMax-M4-Highspeed	1000000	262144	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.minimaxi.com/anthropic						1		
mistral	Mistral	mistral-conversations	https://api.mistral.ai	MISTRAL_API_KEY		by-protocol	MISTRAL_API_KEY	24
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
mistral-conversations	mistral-5-flash	Mistral 5 Flash	1048576	256000	text,image	low=low,high=high,max=max	https://api.mistral.ai						1		
mistral-conversations	mistral-5-nano	Mistral 5 Nano	1048576	256000	text,image	low=low,high=high,max=max	https://api.mistral.ai						1		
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
nvidia	NVIDIA	openai-completions	https://integrate.api.nvidia.com/v1	NVIDIA_API_KEY		by-protocol	NVIDIA_API_KEY	13
openai-completions	minimaxai/minimax-m3.1-flash	MiniMax-M3.1-Flash	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	moonshotai/kimi-k3.1-pro	Kimi K3.1 Pro	1048576	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	nvidia/nemotron-3-nano-omni-30b-a3b-reasoning	Nemotron 3 Nano Omni	256000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	nvidia/nemotron-3-ultra-550b-a55b	Nemotron 3 Ultra 550B A55B	1000000	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	nvidia/nemotron-3.5-bolt-e4b	Nemotron 3.5 Bolt E4B	65536	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	nvidia/nemotron-3.5-lightning-30b-a3b	Nemotron 3.5 Lightning 30B A3B	1048576	1048576	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	nvidia/nemotron-3.5-super-vl-120b-a12b	Nemotron 3.5 Super VL 120B A12B	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	poolside/laguna-xs-2.1	Laguna XS 2.1	262144	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	qwen/qwen4-35b-a3b	Qwen4 35B-A3B	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	stepfun-ai/step-5-preview	Step 5 Preview	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	thinkingmachines/inkling-2-mini	Inkling 2 Mini	1048576	65536	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	thinkingmachines/inkling-2-small	Inkling 2 Small	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai-completions	z-ai/glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://integrate.api.nvidia.com/v1					NVCF-POLL-SECONDS: 3600	0		
openai	OpenAI	openai-responses	https://api.openai.com/v1	OPENAI_API_KEY		by-protocol	OPENAI_API_KEY	39
openai-responses	chat-latest	Chat Latest	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://api.openai.com/v1						1		
openai-responses	gpt-4.1	GPT-4.1	1047576	32768	text,image		https://api.openai.com/v1						1		
openai-responses	gpt-4.1-mini	GPT-4.1 mini	1047576	32768	text,image		https://api.openai.com/v1						1		
openai-responses	gpt-4o	GPT-4o	128000	16384	text,image		https://api.openai.com/v1						1		
openai-responses	gpt-4o-2024-08-06	GPT-4o (2024-08-06)	128000	16384	text,image		https://api.openai.com/v1						1		
openai-responses	gpt-4o-2024-11-20	GPT-4o (2024-11-20)	128000	16384	text,image		https://api.openai.com/v1						1		
openai-responses	gpt-4o-mini	GPT-4o mini	128000	16384	text,image		https://api.openai.com/v1						1		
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
openai-responses	gpt-6-luna-healthcare	GPT-6 Luna Healthcare	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6-sol	GPT-6 Sol	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.1-sol	GPT-6.1 Sol	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.1-sol-healthcare	GPT-6.1 Sol Healthcare	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.1-terra	GPT-6.1 Terra	272000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.1-terra-healthcare	GPT-6.1 Terra Healthcare	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.2-astra	GPT-6.2 Astra	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.2-astra-healthcare	GPT-6.2 Astra Healthcare	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.2-sol	GPT-6.2 Sol	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.2-sol-healthcare	GPT-6.2 Sol Healthcare	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.3-astra	GPT-6.3 Astra	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-6.3-astra-healthcare	GPT-6.3 Astra Healthcare	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-daybreak-blue-latest	Daybreak Blue	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-responses	gpt-daybreak-red-latest	Daybreak Red	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://api.openai.com/v1						1		
openai-codex	OpenAI Codex	openai-codex-responses	https://chatgpt.com/backend-api			oauth-only	OPENAI_CODEX_ACCESS_TOKEN	11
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
openai-codex-responses	gpt-6.3-astra	GPT-6.3 Astra	272000	128000	text,image	minimal=low,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://chatgpt.com/backend-api						1		
opencode	OpenCode Zen	openai-responses		OPENCODE_API_KEY		by-protocol	OPENCODE_API_KEY	95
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
anthropic-messages	claude-opus-5-6	Claude Opus 5.6	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1		
anthropic-messages	claude-sonnet-4-6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://opencode.ai/inference/anthropic						1		
anthropic-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1		
anthropic-messages	claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1		
anthropic-messages	claude-sonnet-5-6	Claude Sonnet 5.6	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/anthropic						1		
anthropic-messages	qwen3.5-plus	Qwen3.5 Plus	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/anthropic						1		
anthropic-messages	qwen3.6-plus	Qwen3.6 Plus	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/anthropic						1		
anthropic-messages	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/anthropic						1		
google-generative-ai	gemini-3.5-flash	Gemini 3.5 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-3.5-flash-lite	Gemini 3.5 Flash Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-3.6-flash	Gemini 3.6 Flash	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-3.7-flash	Gemini 3.7 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-3.8-flash	Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-4-argon	Gemini 4 Argon	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-4-carbon	Gemini 4 Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/google/v1beta						1	level	1
google-generative-ai	gemini-helium	Gemini Helium	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/google/v1beta						1	level	1
openai-completions	amazon-ergo-1.0	Amazon Ergo 1.0	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	big-pickle	Big Pickle	200000	32000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	high=high,max=max	https://opencode.ai/inference/openai/v1						0		
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash 1214	1000000	384000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						0		
openai-completions	deepseek-v4.1-flash-fast	DeepSeek V4.1 Flash 1214 Fast	1000000	384000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	deepseek-v4.1-flash-free	DeepSeek V4.1 Flash 1214 Free	200000	32000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	deepseek-v4.1-flash-ultra-fast	DeepSeek V4.1 Flash 1214 Ultra Fast	1000000	384000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	flint-v1.1-free	Flint 1.1 Free	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	glm-5.3-fast	GLM-5.3 Fast	1000000	131072	text	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	hy4	Hy4	1048576	65536	text,image	off=none,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	hy4-flash-free	Hy4.1 flash Free	1048576	65536	text,image	off=none,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	iceman-free	Iceman Free	262144	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	kimi-k3	Kimi K3	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	kimi-k3.1-pro-fast	Kimi K3.1 Pro Fast	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	mimo-v2.6-flash-free	MiMo-V2.6-Flash Free	200000	32000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	minimax-m2.5	MiniMax-M2.5	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	minimax-m2.7	MiniMax-M2.7	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						0		
openai-completions	minimax-m3	MiniMax-M3	512000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	minimax-m3.1-flash	MiniMax M3.1 Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1		
openai-completions	mistral-large-4	Mistral Large 4	524288	262144	text,image	off=none,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	nemotron-3.5-lightning-free	Nemotron 3.5 Lightning Free	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	nemotron-3.5-super-vl	Nemotron 3.5 Super VL	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-completions	nemotron-3.5-super-vl-free	Nemotron 3.5 Super VL Free	1048576	131072	text	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1		
openai-completions	qwen3.8-max	Qwen3.8 Max	262144	131072	text,image	low=low,medium=medium,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1		
openai-completions	qwen3.8-omni-flash	Qwen3.8 Omni Flash	1000000	131072	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1		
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
openai-responses	gpt-6.3-astra	GPT-6.3 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1		
openai-responses	grok-4.5	Grok 4.5	500000	500000	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/openai/v1						1		
openai-responses	grok-4.6	Grok 4.6	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1		
openai-responses	grok-4.7	Grok 4.7	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1		
openai-responses	grok-build-0.1	Grok Build 0.1	256000	256000	text,image	high=high	https://opencode.ai/inference/openai/v1						1		
openai-responses	muse-ember-1.0	Muse Ember 1.0	1048576	270000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1		
openai-responses	muse-ember-1.1	Muse Ember 1.1	1048576	270000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1		
openai-responses	muse-ember-1.1-free	Muse Ember 1.1 Free	1048576	270000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1		
openai-responses	muse-spark-1.2	Muse Spark 1.2	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1		
openai-responses	muse-spark-1.3	Muse Spark 1.3	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/openai/v1						1		
openai-responses	muse-wonder-1.0	Muse Wonder	1048576	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/openai/v1						1		
openai-responses	subq-savant-1.4	SubQ Savant 1.4	4194304	4194304	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
openai-responses	subq-savant-1.5	SubQ Savant 1.5	4194304	4194304	text,image	low=low,high=high,max=max	https://opencode.ai/inference/openai/v1						1		
opencode-go	OpenCode Go	openai-completions		OPENCODE_API_KEY		by-protocol	OPENCODE_API_KEY	34
anthropic-messages	claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/anthropic						1		
anthropic-messages	minimax-m3	MiniMax-M3	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1		
anthropic-messages	minimax-m4	MiniMax M4	1000000	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1		
anthropic-messages	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1		
anthropic-messages	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1		
anthropic-messages	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1		
anthropic-messages	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/anthropic						1		
google-generative-ai	gemini-4-argon	Gemini 4 Argon	1048576	65536	text,image	low=low,medium=medium,high=high	https://opencode.ai/inference/go/google/v1beta						1	level	1
openai-completions	beam-contributor	Beam Contributor	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,high=high,max=max	https://opencode.ai/inference/go/openai/v1	deepseek					1		
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash 1214	1000000	384000	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1	deepseek					1		
openai-completions	deepseek-v4.1-flash-fast	DeepSeek V4.1 Flash 1214 Fast	1000000	384000	text,image	off=,high=high,max=max	https://opencode.ai/inference/go/openai/v1	deepseek					1		
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	glm-5.3-fast	GLM-5.3 Fast	1000000	131072	text	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	glm-5.4	GLM-5.4	1000000	131072	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	hy4	Hy4	1048576	65536	text,image	off=none,high=high	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	hy4-flash	Hy4.1 flash	1048576	65536	text,image	off=none,high=high	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	iceman-contributor-free	Iceman Contributor Free	1048576	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	kimi-k3	Kimi K3	1048576	1048576	text,image	max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	kimi-k3.1-pro-fast	Kimi K3.1 Pro Fast	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	kimi-k3.2-flash	Kimi K3.2 Flash	1048576	1048576	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	longcat-2.5	LongCat-2.5	1000000	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	mimo-v2.6-flash	MiMo-V2.6-Flash	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	mimo-v2.6-pro	MiMo-V2.6-Pro	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	minimax-m3.1-flash	MiniMax M3.1 Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-completions	step-5	Step 5	1000000	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-responses	gpt-5.6-luna	GPT-5.6 Luna	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-responses	gpt-6-luna	GPT-6 Luna	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-responses	grok-4.7	Grok 4.7	500000	500000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://opencode.ai/inference/go/openai/v1						1		
openai-responses	muse-ember-1.1	Muse Ember 1.1	1048576	270000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-responses	subq-savant-1.4	SubQ Savant 1.4	4194304	4194304	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openai-responses	subq-savant-1.5	SubQ Savant 1.5	4194304	4194304	text,image	low=low,high=high,max=max	https://opencode.ai/inference/go/openai/v1						1		
openrouter	OpenRouter	openai-completions	https://openrouter.ai/api/v1	OPENROUTER_API_KEY		by-protocol	OPENROUTER_API_KEY	435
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
anthropic-messages	anthropic/claude-opus-5.6	Anthropic: Claude Opus 5.6	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1		
anthropic-messages	anthropic/claude-sonnet-4.5	Anthropic: Claude Sonnet 4.5	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api						1		
anthropic-messages	anthropic/claude-sonnet-4.6	Anthropic: Claude Sonnet 4.6	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api						1		
anthropic-messages	anthropic/claude-sonnet-5	Anthropic: Claude Sonnet 5	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1		
anthropic-messages	anthropic/claude-sonnet-5.5	Anthropic: Claude Sonnet 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1		
anthropic-messages	anthropic/claude-sonnet-5.6	Anthropic: Claude Sonnet 5.6	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api						1		
openai-completions	~deepseek/deepseek-flash-latest	DeepSeek: DeepSeek Flash Latest	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~deepseek/deepseek-flash-latest:tee	DeepSeek: DeepSeek Flash Latest (TEE)	1048576	65536	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~deepseek/deepseek-pro-latest	DeepSeek: DeepSeek Pro Latest	1048576	393216	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~deepseek/deepseek-v4-flash-latest	DeepSeek: DeepSeek V4 Flash Latest	1048576	384000	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~google/gemini-carbon-latest	Google: Gemini Carbon Latest	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~google/gemini-flash-latest	Google: Gemini Flash Latest	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~google/gemini-helium-latest	Google: Gemini Helium Latest	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~google/gemini-neon-latest	Google: Gemini Neon Latest	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~google/gemini-pro-latest	Google: Gemini Pro Latest	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~moonshotai/kimi-latest	MoonshotAI: Kimi Latest	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~moonshotai/kimi-latest:tee	MoonshotAI: Kimi Latest (TEE)	1048576	65535	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~moonshotai/kimi-pro-latest	MoonshotAI: Kimi Pro Latest	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~moonshotai/kimi-pro-latest:tee	MoonshotAI: Kimi Pro Latest (TEE)	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~openai/gpt-astra-latest	OpenAI: GPT Astra Latest	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~openai/gpt-luna-latest	OpenAI: GPT Luna Latest	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~openai/gpt-mini-latest	OpenAI: GPT Mini Latest	400000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~openai/gpt-sol-latest	OpenAI: GPT Sol Latest	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~openai/gpt-terra-latest	OpenAI: GPT Terra Latest	1050000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~recursive/flint-latest:free	Recursive: Flint Latest (free)	262144	235929	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~x-ai/grok-latest	xAI: Grok Latest	500000	450000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~z-ai/glm-flash-latest	Z.ai: GLM Flash Latest	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~z-ai/glm-flash-latest:tee	Z.ai: GLM Flash Latest (TEE)	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~z-ai/glm-latest	Z.ai: GLM Latest	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~z-ai/glm-latest:free	Z.ai: GLM Latest (free)	1048576	943718	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	~z-ai/glm-latest:tee	Z.ai: GLM Latest (TEE)	1048576	943718	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	aion-labs/aion-2.0	AionLabs: Aion-2.0	131072	32768	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	aion-labs/aion-3.0	AionLabs: Aion-3.0	131072	32768	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	aion-labs/aion-3.0-mini	AionLabs: Aion-3.0-Mini	131072	32768	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	aion-labs/aion-3.5	AionLabs: Aion 3.5	262144	32768	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	aion-labs/aion-3.5-mini	AionLabs: Aion 3.5 Mini	262144	32768	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	amazon/ergo-1.0	Amazon Ergo	1048568	131072	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	amazon/ergo-1.0:batch	Amazon Ergo (batch)	1048576	131072	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	anthropic/claude-opus-5.6:batch	Anthropic: Claude Opus 5.6 (batch)	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	anthropic/claude-sonnet-4.6:batch	Anthropic: Claude Sonnet 4.6 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	anthropic/claude-sonnet-5:batch	Anthropic: Claude Sonnet 5 (batch)	1000000	128000	text,image	off=none,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	anthropic/claude-sonnet-5.5:batch	Anthropic: Claude Sonnet 5.5 (batch)	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	anthropic/claude-sonnet-5.6:batch	Anthropic: Claude Sonnet 5.6 (batch)	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	deepseek/deepseek-chat	DeepSeek: DeepSeek V3	128000	16000	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-chat-v3-0324	DeepSeek: DeepSeek V3 0324	163840	147456	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-chat-v3.1	DeepSeek: DeepSeek V3.1	163840	147456	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-r1-0528	DeepSeek: R1 0528	163840	32768	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v3.1-terminus	DeepSeek: DeepSeek V3.1 Terminus	163840	147456	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v3.2	DeepSeek: DeepSeek V3.2	163840	147456	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v3.2-exp	DeepSeek: DeepSeek V3.2 Exp	163840	147456	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4-flash	DeepSeek: DeepSeek V4 Flash 0423	1048576	393216	text	off=none,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4-flash-0731	DeepSeek: DeepSeek V4 Flash 0731	1048576	384000	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4-flash-0731:batch	DeepSeek: DeepSeek V4 Flash 0731 (batch)	1048576	384000	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4-flash-vision-exp	DeepSeek: DeepSeek V4 Flash Vision Exp	1048576	262144	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4-pro	DeepSeek: DeepSeek V4 Pro 0423	1048576	393216	text	off=none,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4-pro-0813	DeepSeek: DeepSeek V4 Pro 0813	1048576	393216	text	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4.1-flash	DeepSeek: DeepSeek V4.1 Flash	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4.1-flash-1017	DeepSeek: DeepSeek V4.1 Flash 1017	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4.1-flash-1017:batch	DeepSeek: DeepSeek V4.1 Flash 1017 (batch)	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4.1-flash-1017:tee	DeepSeek: DeepSeek V4.1 Flash 1017 (TEE)	1048576	65536	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4.1-flash-1214	DeepSeek: DeepSeek V4.1 Flash 1214	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4.1-flash-1214:batch	DeepSeek: DeepSeek V4.1 Flash 1214 (batch)	1048576	943718	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	deepseek/deepseek-v4.1-flash-1214:tee	DeepSeek: DeepSeek V4.1 Flash 1214 (TEE)	1048576	65536	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	google/gemini-3.7-flash	Google: Gemini 3.7 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-3.7-flash:batch	Google: Gemini 3.7 Flash (batch)	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-3.8-flash	Google: Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-3.8-flash:batch	Google: Gemini 3.8 Flash (batch)	1048576	65536	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-4-argon	Google: Gemini 4 Argon	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-4-argon:batch	Google: Gemini 4 Argon (batch)	1048576	32768	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-4-carbon	Google: Gemini 4 Carbon	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-4-carbon:batch	Google: Gemini 4 Carbon (batch)	1048576	943718	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-4-hydrogen	Google: Gemini 4 Hydrogen	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-4-hydrogen:batch	Google: Gemini 4 Hydrogen (batch)	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-4-neon	Google: Gemini 4 Neon	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-4-neon:batch	Google: Gemini 4 Neon (batch)	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-helium	Google: Gemini Helium	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-helium:batch	Google: Gemini Helium (batch)	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-nano-banana-2.1	Google: Nano Banana 2.1	65536	58982	text,image	off=none,minimal=minimal,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-nano-banana-2.1:batch	Google: Nano Banana 2.1 (batch)	65536	58982	text,image	off=none,minimal=minimal,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-nano-banana-3	Google: Nano Banana 3	131072	65536	text,image	off=none,minimal=minimal,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemini-nano-banana-3:batch	Google: Nano Banana 3 (batch)	131072	65536	text,image	off=none,minimal=minimal,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemma-3-12b-it	Google: Gemma 3 12B	131072	16384	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemma-3-27b-it	Google: Gemma 3 27B	131072	16384	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemma-4-26b-a4b-it	Google: Gemma 4 26B A4B 	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemma-4-26b-a4b-it:free	Google: Gemma 4 26B A4B  (free)	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemma-4-26b-a4b-it:tee	Google: Gemma 4 26B A4B  (TEE)	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemma-4-31b-it	Google: Gemma 4 31B	262144	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemma-4-31b-it:free	Google: Gemma 4 31B (free)	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	google/gemma-4-31b-it:tee	Google: Gemma 4 31B (TEE)	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	ibm-granite/granite-4.2-8b	IBM: Granite 4.2 8B	131072	117964	text	off=none,low=low,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	inclusionai/ling-3.1-flash	inclusionAI: Ling 3.1 Flash	1048576	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	inclusionai/ling-3.2-air	inclusionAI: Ling 3.2 Air	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	inclusionai/ling-3.2-flash	inclusionAI: Ling 3.2 Flash	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	inclusionai/lingsante-3.1-air-vl	inclusionAI: LingSante 3.1 Air VL	131072	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	kt/midm-k-3.0-pro	KT: Mi:dm K 3.0 Pro	261795	235615	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	liquid/lfm-2.5-24b-a2b	LiquidAI: LFM2.5-24B-A2B	128000	8192	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	liquid/lfm-3-1.7b	LiquidAI: LFM3-1.7B	262144	8192	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	liquid/lfm-3-1.7b:free	LiquidAI: LFM3-1.7B (free)	262144	8192	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta-llama/llama-3.1-70b-instruct	Meta: Llama 3.1 70B Instruct	131072	8192	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta-llama/llama-3.1-8b-instruct	Meta: Llama 3.1 8B Instruct	131072	16384	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta-llama/llama-3.3-70b-instruct	Meta: Llama 3.3 70B Instruct	131072	32768	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta-llama/llama-4-maverick	Meta: Llama 4 Maverick	524288	32768	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta-llama/llama-4-scout	Meta: Llama 4 Scout	327680	16384	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-ember	Meta: Muse Ember	1048576	524288	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-ember-1.1	Meta: Muse Ember 1.1	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-glimmer-1.5	Meta: Muse Glimmer 1.5	1048576	943718	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-glimmer-30b	Meta: Muse Glimmer 30B	131072	16384	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-glimmer-30b:batch	Meta: Muse Glimmer 30B (batch)	131072	16384	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-spark-1.1	Meta: Muse Spark 1.1	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-spark-1.2	Meta: Muse Spark 1.2	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-spark-1.3	Meta: Muse Spark 1.3	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	meta/muse-spark-open	Meta: Muse Spark Open	1000000	262144	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	mistralai/mistral-5-flash	Mistral: Mistral 5 Flash	1048576	262144	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	mistralai/mistral-5-nano	Mistral: Mistral 5 Nano	1048576	262144	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	moonshotai/kimi-k3:tee	MoonshotAI: Kimi K3 (TEE)	1048576	65535	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	moonshotai/kimi-k3.1-pro	MoonshotAI: Kimi K3.1 Pro	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	moonshotai/kimi-k3.1-pro:batch	MoonshotAI: Kimi K3.1 Pro (batch)	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	moonshotai/kimi-k3.1-pro:tee	MoonshotAI: Kimi K3.1 Pro (TEE)	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	moonshotai/kimi-k3.2-flash	MoonshotAI: Kimi K3.2 Flash	1048576	131072	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	motif-technologies/motif-3	Motif Technologies: Motif 3	262144	235929	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	nex-agi/nex-ic	Nex AGI: Nex-IC	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	nvidia/nemotron-3-nano-omni-30b-a3b-reasoning:free	NVIDIA: Nemotron 3 Nano Omni (free)	256000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	nvidia/nemotron-3-super-120b-a12b	NVIDIA: Nemotron 3 Super	262144	16384	text	off=none,low=low,medium=medium	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	nvidia/nemotron-3-ultra-550b-a55b	NVIDIA: Nemotron 3 Ultra	262144	235929	text	off=none,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	nvidia/nemotron-3-ultra-550b-a55b:free	NVIDIA: Nemotron 3 Ultra (free)	1000000	65536	text	off=none,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	nvidia/nemotron-3.5-lightning	NVIDIA: Nemotron 3.5 Lightning	262144	235929	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	openai/gpt-5-mini	OpenAI: GPT-5 Mini	400000	360000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-5-nano	OpenAI: GPT-5 Nano	400000	360000	text,image	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	openai/gpt-6.3-astra	OpenAI: GPT-6.3 Astra	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-6.3-astra:batch	OpenAI: GPT-6.3 Astra (batch)	1050000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-audio	OpenAI: GPT Audio	128000	16384	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-audio-mini	OpenAI: GPT Audio Mini	128000	16384	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-chat-latest	OpenAI: GPT Chat Latest	400000	128000	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-oss-120b	OpenAI: gpt-oss-120b	131072	117964	text	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-oss-120b:batch	OpenAI: gpt-oss-120b (batch)	131072	117964	text	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-oss-20b	OpenAI: gpt-oss-20b	131072	117964	text	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-oss-20b:batch	OpenAI: gpt-oss-20b (batch)	131072	117964	text	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openai/gpt-oss-safeguard-20b	OpenAI: gpt-oss-safeguard-20b	131072	65536	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openrouter/auto	Auto Router	2000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openrouter/auto-beta	Auto Router (Beta)	2000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openrouter/auto-code	Auto Code	2000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openrouter/free	Free Models Router	200000	4096	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openrouter/fusion	OpenRouter: Fusion	1000000	30000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	openrouter/pareto-code	Pareto Code Router	2000000	4096	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	particle-ai/particle-1	Particle AI: Particle-1	1048576	943718	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	particle-ai/particle-1:free	Particle AI: Particle-1 (free)	1048576	943718	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	perceptron/perceptron-mk1.5	Perceptron: Perceptron Mk1.5	36864	8192	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	prime-intellect/intellect-4	Prime Intellect: INTELLECT-4	1048576	131072	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	prime-intellect/intellect-4:free	Prime Intellect: INTELLECT-4 (free)	1048576	131072	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	prism-ml/ternary-bonsai-2-27b	PrismML: Ternary Bonsai 2 27B	262144	32768	text,image	off=none,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	prism-ml/ternary-bonsai-2-9b	PrismML: Ternary Bonsai 2 9B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen-2.5-72b-instruct	Qwen2.5 72B Instruct	32768	16384	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen-plus	Qwen: Qwen-Plus	1000000	32768	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-14b	Qwen: Qwen3 14B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-235b-a22b-2507	Qwen: Qwen3 235B A22B Instruct 2507	262144	235929	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-30b-a3b	Qwen: Qwen3 30B A3B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-30b-a3b-instruct-2507	Qwen: Qwen3 30B A3B Instruct 2507	262144	235929	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-32b	Qwen: Qwen3 32B	40960	16384	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-coder	Qwen: Qwen3 Coder 480B A35B	262144	65536	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-coder-30b-a3b-instruct	Qwen: Qwen3 Coder 30B A3B Instruct	262144	235929	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-coder-flash	Qwen: Qwen3 Coder Flash	1000000	65536	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-coder-next	Qwen: Qwen3 Coder Next	262144	235929	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-next-80b-a3b-instruct	Qwen: Qwen3 Next 80B A3B Instruct	262144	16384	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-vl-235b-a22b-instruct	Qwen: Qwen3 VL 235B A22B Instruct	262144	235929	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-vl-30b-a3b-instruct	Qwen: Qwen3 VL 30B A3B Instruct	262144	16384	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3-vl-8b-instruct	Qwen: Qwen3 VL 8B Instruct	262144	235929	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-122b-a10b	Qwen: Qwen3.5-122B-A10B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-27b	Qwen: Qwen3.5-27B	262144	81920	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-27b:tee	Qwen: Qwen3.5-27B (TEE)	262144	235929	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-35b-a3b	Qwen: Qwen3.5-35B-A3B	262144	81920	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-397b-a17b	Qwen: Qwen3.5 397B A17B	262144	81920	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-9b	Qwen: Qwen3.5-9B	262144	40960	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-flash-02-23	Qwen: Qwen3.5-Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-plus-02-15	Qwen: Qwen3.5 Plus 2026-02-15	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.5-plus-20260420	Qwen: Qwen3.5 Plus 2026-04-20	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.6-27b	Qwen: Qwen3.6 27B	262144	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.6-27b:tee	Qwen: Qwen3.6 27B (TEE)	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.6-35b-a3b	Qwen: Qwen3.6 35B A3B	262144	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.6-flash	Qwen: Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.6-plus	Qwen: Qwen3.6 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.7-flash	Qwen: Qwen3.7 Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.7-max	Qwen: Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.7-plus	Qwen: Qwen3.7 Plus	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.7-plus:batch	Qwen: Qwen3.7 Plus (batch)	262144	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-2.4t-a95b	Qwen: Qwen3.8 2.4T A95B	1000000	900000	text	low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-27b	Qwen: Qwen3.8 27B	262144	235929	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-27b:batch	Qwen: Qwen3.8 27B (batch)	262144	235929	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-27b:tee	Qwen: Qwen3.8 27B (TEE)	262144	235929	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-flash	Qwen: Qwen3.8 Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-max-0902	Qwen: Qwen3.8 Max (0902)	1000000	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-max-0902:batch	Qwen: Qwen3.8 Max (0902) (batch)	262144	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-max-prime	Qwen: Qwen3.8 Max Prime	1000000	131072	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen3.8-omni-flash	Qwen: Qwen3.8 Omni Flash	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen4-35b-a3b	Qwen: Qwen4 35B A3B	500000	65536	text,image	off=none,low=low,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen4-35b-a3b:batch	Qwen: Qwen4 35B A3B (batch)	1048576	131072	text,image	off=none,low=low,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen4-35b-a3b:tee	Qwen: Qwen4 35B A3B (TEE)	262144	235929	text,image	off=none,low=low,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	qwen/qwen4-max	Qwen: Qwen4 Max	1000000	131072	text,image	off=none,low=low,high=high,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	radixark/daisyrose-27b	RadixArk: DaisyRose 27B	262144	235929	text,image	off=none,low=low,medium=medium,xhigh=xhigh	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	recursive/flint-v1.1:free	Recursive: Flint 1.1 (free)	262144	235929	text	minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	reflection/beam-1.0-501b-a23b	Reflection: Beam 1.0 501B A23B	1048576	131072	text	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	rekaai/reka-edge	Reka Edge	16384	14745	text,image		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	relace/relace-search	Relace: Relace Search	256000	128000	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	sakana/fugu-max	Sakana: Fugu Max	1000000	128000	text,image	high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	sakana/fugu-ultra	Sakana: Fugu Ultra	1000000	128000	text,image	high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	sakana/fugu-ultra-v2	Sakana: Fugu Ultra v2	1000000	128000	text,image	high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	sakana/sakana-namazu	Sakana: Sakana Namazu	262144	65536	text,image	off=none,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	scaledown/toolcall-fast	ScaleDown: Toolcall Fast	100000	90000	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	scaledown/toolcall:free	ScaleDown: Toolcall (free)	1000000	900000	text		https://openrouter.ai/api/v1	openrouter					1		
openai-completions	stepfun/step-3.7-flash	StepFun: Step 3.7 Flash	256000	230400	text,image	low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	stepfun/step-5	StepFun: Step 5	1000000	64000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	subquadratic/subq-savant-1.5	Subquadratic: SubQ Savant 1.5	4194304	32768	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	tencent/hy4	Tencent: Hy4	1048576	65536	text,image	off=none,low=low,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	tencent/hy4-flash	Tencent: Hy4 flash	524288	471859	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	tencent/hy4.1-flash	Tencent: Hy4.1 flash	1048576	65536	text,image	off=none,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	thinkingmachines/inkling	Thinking Machines: Inkling	1048576	262144	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	thinkingmachines/inkling-2-mini	Thinking Machines: Inkling 2 Mini	1048576	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	thinkingmachines/inkling-2-mini:tee	Thinking Machines: Inkling 2 Mini (TEE)	262144	65536	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	thinkingmachines/inkling-2-small	Thinking Machines: Inkling 2 Small	1048576	943718	text,image	minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	thinkingmachines/inkling-2-small:tee	Thinking Machines: Inkling 2 Small (TEE)	524288	471859	text,image	minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	thinkingmachines/inkling-small:batch	Thinking Machines: Inkling Small (batch)	524288	262144	text,image	off=none,minimal=minimal,low=low,medium=medium,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	typesafe/jev-router	TypeSafe: Jev Router	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	z-ai/glm-4.5-air	Z.ai: GLM 4.5 Air	131072	98304	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-4.6	Z.ai: GLM 4.6	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-4.6v	Z.ai: GLM 4.6V	131072	32768	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-4.7	Z.ai: GLM 4.7	202752	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-4.7-flash	Z.ai: GLM 4.7 Flash	131072	117964	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-5	Z.ai: GLM 5	198000	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-5.1	Z.ai: GLM 5.1	200000	128000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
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
openai-completions	z-ai/glm-5.3:free	Z.ai: GLM 5.3 (free)	1048576	943718	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-5.3:tee	Z.ai: GLM 5.3 (TEE)	1048576	943718	text	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-5.4	Z.ai: GLM 5.4	1048576	943718	text,image	low=low,high=high,max=max	https://openrouter.ai/api/v1	openrouter					1		
openai-completions	z-ai/glm-5v-turbo	Z.ai: GLM 5V Turbo	202752	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://openrouter.ai/api/v1	openrouter					1		
qwen-token-plan	Qwen Token Plan Team	openai-completions	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	QWEN_TOKEN_PLAN_TEAM_API_KEY,QWEN_TOKEN_PLAN_API_KEY		by-protocol	QWEN_TOKEN_PLAN_TEAM_API_KEY,QWEN_TOKEN_PLAN_API_KEY	21
openai-completions	deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1000000	384000	text	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash-1214	DeepSeek V4.1 Flash 1214	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.1	GLM-5.1	202752	128000	text	off=,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.4	GLM-5.4	1048576	131072	text,image	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	kimi-k2.6	Kimi K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	kimi-k2.7-code	Kimi K2.7 Code	262144	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	off=,low=low,medium=medium,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.6-flash	Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.6-plus	Qwen3.6 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.7-max	Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	off=,low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	off=,low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen4-35b-a3b	Qwen4 35B-A3B	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
qwen-token-plan-cn	Qwen Token Plan Team CN	openai-completions	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	QWEN_TOKEN_PLAN_TEAM_CN_API_KEY,QWEN_TOKEN_PLAN_CN_API_KEY		by-protocol	QWEN_TOKEN_PLAN_TEAM_CN_API_KEY,QWEN_TOKEN_PLAN_CN_API_KEY	21
openai-completions	deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1000000	384000	text	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash-1214	DeepSeek V4.1 Flash 1214	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.1	GLM-5.1	202752	128000	text	off=,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.4	GLM-5.4	1048576	131072	text,image	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	kimi-k2.6	Kimi K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	kimi-k2.7-code	Kimi K2.7 Code	262144	16384	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	1048576	text,image	off=,low=low,medium=medium,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.6-flash	Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.6-plus	Qwen3.6 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.7-max	Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	off=,low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	off=,low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen4-35b-a3b	Qwen4 35B-A3B	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
qwen-token-plan-individual	Qwen Token Plan Individual	openai-completions	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	QWEN_TOKEN_PLAN_INDIVIDUAL_API_KEY,QWEN_TOKEN_PLAN_API_KEY		by-protocol	QWEN_TOKEN_PLAN_INDIVIDUAL_API_KEY,QWEN_TOKEN_PLAN_API_KEY	13
openai-completions	deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1000000	384000	text	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.6-flash	Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.7-max	Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	off=,low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	off=,low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qwencloudapi.com/compatible-mode/v1	qwen					1		
qwen-token-plan-individual-cn	Qwen Token Plan Individual CN	openai-completions	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	QWEN_TOKEN_PLAN_INDIVIDUAL_CN_API_KEY,QWEN_TOKEN_PLAN_CN_API_KEY		by-protocol	QWEN_TOKEN_PLAN_INDIVIDUAL_CN_API_KEY,QWEN_TOKEN_PLAN_CN_API_KEY	13
openai-completions	deepseek-v4-flash-0731	DeepSeek V4 Flash 0731	1000000	384000	text	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4-pro	DeepSeek V4 Pro	1000000	384000	text	off=,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4-pro-0813	DeepSeek V4 Pro 0813	1000000	384000	text	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	deepseek-v4.1-flash-1017	DeepSeek V4.1 Flash 1017	1000000	384000	text,image	off=,low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.2	GLM-5.2	1000000	131072	text	high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.6-flash	Qwen3.6 Flash	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.7-max	Qwen3.7 Max	1000000	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.7-plus	Qwen3.7 Plus	1000000	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.8-flash	Qwen3.8 Flash	1000000	131072	text,image	off=,low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen3.8-max	Qwen3.8 Max	1000000	131072	text,image	off=,low=low,medium=medium,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
openai-completions	qwen4-max	Qwen4 Max	1000000	262144	text,image	off=none,low=low,high=high,xhigh=xhigh	https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1	qwen					1		
radius	Radius	pi-messages	https://radius.pi.dev/v1	RADIUS_API_KEY		by-protocol	RADIUS_API_KEY	43
pi-messages	claude-fable-5	Claude Fable 5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-fable-5-1	Claude Fable 5.1	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-fable-5-2	Claude Fable 5.2	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-haiku-4-5	Claude Haiku 4.5	200000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://radius.pi.dev/v1						1		
pi-messages	claude-haiku-5-5	Claude Haiku 5.5	1000000	128000	text,image	off=,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-opus-4-8	Claude Opus 4.8	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-opus-5	Claude Opus 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-opus-5-5	Claude Opus 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-opus-5-6	Claude Opus 5.6	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-sonnet-5-5	Claude Sonnet 5.5	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	claude-sonnet-5-6	Claude Sonnet 5.6	1000000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	deepseek-v4.1-flash	DeepSeek V4.1 Flash	1000000	131072	text,image	off=none,low=low,high=high,max=max	https://radius.pi.dev/v1						1		
pi-messages	deepseek-v4.1-flash-1214	DeepSeek V4.1 Flash 1214	1048576	393216	text,image	off=none,low=low,high=high,max=max	https://radius.pi.dev/v1						1		
pi-messages	gemini-3.8-flash	Gemini 3.8 Flash	1048576	65536	text,image	low=low,medium=medium,high=high	https://radius.pi.dev/v1						1		
pi-messages	gemini-4-carbon	Gemini 4 Carbon	1048576	32768	text,image	low=low,medium=medium,high=high	https://radius.pi.dev/v1						1		
pi-messages	gemini-4-hydrogen	Gemini 4 Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1		
pi-messages	gemini-4-neon	Gemini 4 Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1		
pi-messages	gemini-4-neon-fast	Gemini 4 Neon Fast	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1		
pi-messages	gemini-helium	Gemini Helium	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1		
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
pi-messages	gpt-6.3-astra	GPT 6.3 Astra	272000	128000	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	grok-4.7	Grok 4.7	500000	450000	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://radius.pi.dev/v1						1		
pi-messages	kimi-k3	Kimi K3	1048576	262144	text,image	low=low,high=high,max=max	https://radius.pi.dev/v1						1		
pi-messages	kimi-k3.1-pro	Kimi K3.1 Pro	1048576	131072	text,image	off=none,low=low,high=high,max=max	https://radius.pi.dev/v1						1		
pi-messages	minimax-m3	MiniMax M3	524288	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://radius.pi.dev/v1						1		
pi-messages	minimax-m3.1-flash	MiniMax M3.1 Flash	1000000	524288	text,image	low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://radius.pi.dev/v1						1		
pi-messages	mistral-5-flash	Mistral 5 Flash	1048576	262144	text,image	low=low,high=high,max=max	https://radius.pi.dev/v1						1		
pi-messages	mistral-5-nano	Mistral 5 Nano	1048576	262144	text,image	low=low,high=high,max=max	https://radius.pi.dev/v1						1		
pi-messages	mistral-large-4	Mistral Large 4	1048576	262144	text,image	high=high	https://radius.pi.dev/v1						1		
pi-messages	recursive/flint	(Free) Flint (trains on data)	262144	235929	text	low=low,medium=medium,high=high	https://radius.pi.dev/v1						1		
together	Together	openai-completions	https://api.together.ai/v1	TOGETHER_API_KEY		by-protocol	TOGETHER_API_KEY	22
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash	DeepSeek V4.1 Flash	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017	DeepSeek V4.1 Flash 1017	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017-fast	DeepSeek V4.1 Flash 1017 Fast	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1017-spot	DeepSeek V4.1 Flash 1017 Spot	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1214	DeepSeek V4.1 Flash 1214	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1214-fast	DeepSeek V4.1 Flash 1214 Fast	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	deepseek-ai/DeepSeek-V4.1-Flash-1214-spot	DeepSeek V4.1 Flash 1214 Spot	1048576	384000	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	elorian-labs/glimpse-1.0	Glimpse 1.0	262144	256000	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	meta-models/Muse-Glimmer-30B	Muse Glimmer 30B	131072	131072	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	meta-models/Muse-Spark-Open-816B-A42B	Muse Spark Open	1048576	131072	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	MiniMaxAI/MiniMax-M3.1-Flash	MiniMax-M3.1-Flash	1048576	524288	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	moonshotai/Kimi-K3	Kimi K3	1048576	1048576	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	moonshotai/Kimi-K3.1-Pro	Kimi K3.1 Pro	1048576	1048576	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	nvidia/NVIDIA-Nemotron-3.5-Super-VL	Nemotron 3.5 Super VL 120B A12B	262144	262144	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	Qwen/Qwen3.5-9B	Qwen3.5 9B	262144	65536	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	ricursive-ai/Ripple-65B-Preview	Ripple 65B Preview	131072	131072	text	off=,high=high	https://api.together.ai/v1						0		
openai-completions	stepfun-ai/Step-5	Step 5	1048576	65536	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	tencent/Hy4	Hy4	1048576	65536	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	thinkingmachines/Inkling-2-Small	Inkling 2 Small	1048576	262144	text,image	off=,high=high	https://api.together.ai/v1						0		
openai-completions	zai-org/GLM-5.2	GLM-5.2	1048575	164000	text	off=,high=high	https://api.together.ai/v1						0		
openai-completions	zai-org/GLM-5.3	GLM-5.3	1048575	262144	text	off=,high=high	https://api.together.ai/v1						0		
openai-completions	zai-org/GLM-5.3-Flash	GLM-5.3-Flash	1048575	400000	text,image	off=,high=high	https://api.together.ai/v1						0		
typesafe	TypeSafe	typesafe-system-one		TYPESAFE_API_KEY		by-protocol	TYPESAFE_API_KEY	0
vercel-ai-gateway	Vercel AI Gateway	anthropic-messages	https://ai-gateway.vercel.sh	AI_GATEWAY_API_KEY		by-protocol	AI_GATEWAY_API_KEY	313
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
anthropic-messages	alibaba/qwen4-35b-a3b	Qwen 4 35B A3B	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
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
anthropic-messages	anthropic/claude-opus-5.6	Claude Opus 5.6	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-opus-5.6-batch	Claude Opus 5.6 (Batch)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-4.5	Claude Sonnet 4.5	1000000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-4.6	Claude Sonnet 4.6	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-4.6-batch	Claude Sonnet 4.6 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-5	Claude Sonnet 5	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-5-batch	Claude Sonnet 5 (Batch)	1000000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-5.5	Claude Sonnet 5.5	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-5.5-batch	Claude Sonnet 5.5 (Batch)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-5.6	Claude Sonnet 5.6	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1		
anthropic-messages	anthropic/claude-sonnet-5.6-batch	Claude Sonnet 5.6 (Batch)	1000000	128000	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh,max=max	https://ai-gateway.vercel.sh						1		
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
anthropic-messages	deepseek/deepseek-v4.1-flash-1214	DeepSeek V4.1 Flash 1214	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	deepseek/deepseek-v4.1-flash-1214-fast	DeepSeek V4.1 Flash 1214 Fast	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	deepseek/deepseek-v4.1-flash-1214-ultrafast	DeepSeek V4.1 Flash 1214 Ultrafast	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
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
anthropic-messages	google/gemini-helium	Gemini Helium	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	google/gemma-4-26b-a4b-it	Gemma 4 26B A4B IT	262144	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	google/gemma-4-31b-it	Gemma 4 31B IT	256000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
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
anthropic-messages	meta/muse-glimmer-1.5	Muse Glimmer 1.5	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	meta/muse-glimmer-30b	Muse Glimmer 30B	131072	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	meta/muse-spark-1.1	Muse Spark 1.1	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	meta/muse-spark-1.2	Muse Spark 1.2	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	meta/muse-spark-1.3	Muse Spark 1.3	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	meta/muse-spark-open	Muse Spark Open	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	meta/muse-wonder-1.0	Muse Wonder	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	minimax/minimax-m2.1	MiniMax M2.1	204800	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	minimax/minimax-m2.5	MiniMax M2.5	1000000	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	minimax/minimax-m3	MiniMax M3	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	minimax/minimax-m3.1-flash	MiniMax-M3.1-Flash	1000000	524288	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	minimax/minimax-m4	MiniMax M4	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/codestral	Mistral Codestral	128000	4000	text		https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/ministral-14b	Ministral 14B	262144	256000	text,image		https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/ministral-3b	Ministral 3B	131072	4000	text,image		https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/ministral-8b	Ministral 8B	262144	4000	text,image		https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/mistral-5-flash	Mistral 5 Flash	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/mistral-5-nano	Mistral 5 Nano	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/mistral-large-3	Mistral Large 3	262144	256000	text,image		https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/mistral-large-4	Mistral Large 4	1048576	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/mistral-medium-3.5	Mistral Medium Latest	262144	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/mistral-nemo	Mistral Nemo 12B	131072	131072	text		https://ai-gateway.vercel.sh						1		
anthropic-messages	mistral/mistral-small	Mistral Small	262144	4000	text,image		https://ai-gateway.vercel.sh						1		
anthropic-messages	mixedbread/toast-1	Toast 1	131000	4000	text		https://ai-gateway.vercel.sh						1		
anthropic-messages	moonshotai/kimi-k2.5	Kimi K2.5	256000	256000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	moonshotai/kimi-k2.6	Kimi K2.6	262144	262144	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	moonshotai/kimi-k3	Kimi K3	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	moonshotai/kimi-k3-fast	Kimi K3 Fast	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	moonshotai/kimi-k3.1-pro	Kimi K3.1 Pro	1000000	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	moonshotai/kimi-k3.1-pro-highspeed	Kimi K3.1 Pro Highspeed	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	moonshotai/kimi-k3.2-flash	Kimi K3.2 Flash	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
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
anthropic-messages	openai/gpt-5-codex	GPT-5-Codex	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	openai/gpt-5-mini	GPT-5 mini	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	openai/gpt-5-nano	GPT-5 nano	400000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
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
anthropic-messages	openai/gpt-6.3-astra	GPT-6.3 Astra	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1		
anthropic-messages	openai/gpt-6.3-astra-fast	GPT-6.3 Astra (Fast)	1050000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://ai-gateway.vercel.sh						1		
anthropic-messages	openai/gpt-oss-120b	GPT OSS 120B	131072	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	openai/gpt-oss-20b	GPT OSS 20B	131072	8192	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	openai/gpt-oss-safeguard-120b	GPT OSS Safeguard 120B	128000	16000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	openai/gpt-oss-safeguard-20b	GPT OSS Safeguard 20B	128000	16000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	openai/o3-mini	o3-mini	200000	100000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	paperinstruments/ultramarine-1-flash	Ultramarine 1 Flash	1048576	131000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	particle/particle-1	Particle-1	1048576	1048576	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	quiverai/arrow-2	Arrow 2	131072	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	quiverai/arrow-2-telos	Arrow 2 Telos	131072	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	quiverai/arrow-2.5	Arrow 2.5	131072	65536	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	quiverai/arrow-2.5-telos	Arrow 2.5 Telos	131072	125000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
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
anthropic-messages	subquadratic/subq-savant-1.5	SubQ Savant 1.5	4194304	4194304	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	tencent/hy3	Tencent Hy3	262144	262144	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	tencent/hy4	Tencent Hy4	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	tencent/hy4-flash	Hy4 Flash	262144	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	tencent/hy4-preview	Tencent Hy4 Preview	1024000	64000	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	tencent/hy4.1-flash	Tencent Hy4.1 Flash	1024000	64000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	thinkingmachines/inkling-2-mini	Inkling 2 Mini	1048576	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	thinkingmachines/inkling-2-small	Inkling 2 Small	1048576	131072	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	thinkingmachines/inkling-small	Inkling Small	1000000	1000000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	upstage/solar-mini-4.5	Solar Mini 4.5	524288	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	upstage/solar-pro-4	Solar Pro 4	524288	131072	text	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
anthropic-messages	vercel/auto	Auto	872000	128000	text,image	off=,minimal=minimal,low=low,medium=medium,high=high	https://ai-gateway.vercel.sh						1		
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
)DSHCAT";

extern const char* const kCatalogTablePart2 = R"DSHCAT(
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
zai	Z.AI	openai-completions	https://api.z.ai/api/coding/paas/v4	ZAI_API_KEY		by-protocol	ZAI_API_KEY	3
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1		
openai-completions	glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	low=low,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1		
openai-completions	glm-5.4	GLM-5.4	1000000	131072	text,image	low=low,high=high,max=max	https://api.z.ai/api/coding/paas/v4	zai					1		
zai-coding-cn	Z.AI Coding CN	openai-completions	https://open.bigmodel.cn/api/coding/paas/v4	ZAI_CODING_CN_API_KEY		by-protocol	ZAI_CODING_CN_API_KEY	3
openai-completions	glm-5.3	GLM-5.3	1000000	131072	text	low=low,high=high,max=max	https://open.bigmodel.cn/api/coding/paas/v4	zai					1		
openai-completions	glm-5.3-flash	GLM-5.3-Flash	1000000	131072	text,image	low=low,high=high,max=max	https://open.bigmodel.cn/api/coding/paas/v4	zai					1		
openai-completions	glm-5.4	GLM-5.4	1000000	131072	text,image	low=low,high=high,max=max	https://open.bigmodel.cn/api/coding/paas/v4	zai					1		
google-ai-ultra	Google AI Ultra plan	google-interactions	https://generativelanguage.googleapis.com/v1beta			oauth-only	GOOGLE_AI_ULTRA_ACCESS_TOKEN	5
google-interactions	gemini-3.5-flash-lite	Gemini 3.5 Flash-Lite	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1		
google-interactions	gemini-4-carbon	Gemini Carbon	1048576	65536	text,image	low=low,medium=medium,high=high	https://generativelanguage.googleapis.com/v1beta						1		
google-interactions	gemini-4-hydrogen	Gemini Hydrogen	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1		
google-interactions	gemini-4-neon	Gemini Neon	1048576	65536	text,image	low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1		
google-interactions	gemini-helium	Gemini Helium	1048576	65536	text,image	minimal=minimal,low=low,medium=medium,high=high,xhigh=xhigh	https://generativelanguage.googleapis.com/v1beta						1		
)DSHCAT";

}  // namespace dsh::llm::detail
