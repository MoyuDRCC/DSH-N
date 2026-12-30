#include "common/test_harness.h"

#include "llm/protocol_wire.h"
#include "llm/auxiliary_model.h"
#include "llm/provider.h"
#include "llm/provider_internal.h"
#include "llm/provider_catalog.h"
#include "llm/provider_route_utils.h"
#include "llm/output_cap.h"
#include "compat/config_store.h"
#include "account/deepseek_account.h"
#include "net/http_transport.h"

#include <string>

namespace {

using namespace dsh;
using namespace dsh::llm;
using dsh::llm::detail::ReasoningWireSpec;

GenerateRequest makeSimpleReq(std::string model, std::string effort) {
  GenerateRequest req;
  req.selection.provider = "test";
  req.selection.model = std::move(model);
  req.selection.reasoning_effort = std::move(effort);
  req.selection.max_tokens = 2048;
  req.messages.push_back({Message::Role::User, {}, nullptr, {{ContentBlock::Type::Text, "hello"}}});
  return req;
}

// 1) 覆盖 ReasoningWireSpec 4 步解析矩阵（reasoningEfforts: false / {} / 映射表 / 无表模型）
void testReasoningWireSpecMatrix() {
  compat::ModelDefinition disabled_model;
  disabled_model.id = "non-reasoning";
  disabled_model.reasoning_efforts_specified = true;
  disabled_model.has_reasoning_efforts = false;
  for (std::string_view proto : {"deepseek-messages", "openai-completions", "openai-responses",
                                 "anthropic-messages", "google-generative-ai"}) {
    auto s_off = detail::resolveReasoningWireSpec(proto, "deepseek", &disabled_model, "off");
    auto s_hi = detail::resolveReasoningWireSpec(proto, "deepseek", &disabled_model, "high");
    DSH_CHECK(s_off.mode == ReasoningWireSpec::Mode::Omit);
    DSH_CHECK(s_hi.mode == ReasoningWireSpec::Mode::Omit);
  }

  // 空映射表 reasoningEfforts: {} —— 绝不误发推理字段
  compat::ModelDefinition empty_map_model;
  empty_map_model.id = "empty-map";
  empty_map_model.reasoning_efforts_specified = true;
  empty_map_model.has_reasoning_efforts = true;
  auto empty_off = detail::resolveReasoningWireSpec("openai-completions", "", &empty_map_model, "off");
  auto empty_hi = detail::resolveReasoningWireSpec("openai-completions", "", &empty_map_model, "high");
  DSH_CHECK(empty_off.mode == ReasoningWireSpec::Mode::Omit);
  DSH_CHECK(empty_hi.mode == ReasoningWireSpec::Mode::Omit);

  // 显式映射表：包含 off=""、off="0" 与自定义别名 medium->high / xhigh->max
  compat::ModelDefinition mapped;
  mapped.id = "mapped-model";
  mapped.reasoning_efforts_specified = true;
  mapped.has_reasoning_efforts = true;
  mapped.reasoning_efforts = {{"off", ""}, {"medium", "high"}, {"xhigh", "max"}};
  auto m_off = detail::resolveReasoningWireSpec("deepseek-messages", "deepseek", &mapped, "off");
  auto m_empty = detail::resolveReasoningWireSpec("deepseek-messages", "deepseek", &mapped, "");
  auto m_med = detail::resolveReasoningWireSpec("deepseek-messages", "deepseek", &mapped, "medium");
  auto m_xh = detail::resolveReasoningWireSpec("deepseek-messages", "deepseek", &mapped, "xhigh");
  auto m_unmapped = detail::resolveReasoningWireSpec("deepseek-messages", "deepseek", &mapped, "low");
  DSH_CHECK(m_off.mode == ReasoningWireSpec::Mode::Disable);
  DSH_CHECK(m_empty.mode == ReasoningWireSpec::Mode::Disable);
  DSH_CHECK(m_med.mode == ReasoningWireSpec::Mode::Enable && m_med.wire_effort == "high");
  DSH_CHECK(m_xh.mode == ReasoningWireSpec::Mode::Enable && m_xh.wire_effort == "max");
  DSH_CHECK(m_unmapped.mode == ReasoningWireSpec::Mode::Omit);

  // 通用 openai-completions 未声明 reasoningEfforts：off 省略字段，high 透传 wire_effort="high"
  auto gen_off = detail::resolveReasoningWireSpec("openai-completions", "", nullptr, "off");
  auto gen_hi = detail::resolveReasoningWireSpec("openai-completions", "", nullptr, "high");
  DSH_CHECK(gen_off.mode == ReasoningWireSpec::Mode::Omit);
  DSH_CHECK(gen_hi.mode == ReasoningWireSpec::Mode::Enable && gen_hi.wire_effort == "high");

  // 布尔 thinking_format（deepseek/zai/qwen/qwen-chat-template）：空档位或 off 均解析为 Disable
  for (std::string_view fmt : {"deepseek", "zai", "qwen", "qwen-chat-template"}) {
    DSH_CHECK(detail::isBooleanThinkingFormat(fmt));
    auto b_empty = detail::resolveReasoningWireSpec("openai-completions", fmt, nullptr, "");
    auto b_off = detail::resolveReasoningWireSpec("openai-completions", fmt, nullptr, "off");
    auto b_hi = detail::resolveReasoningWireSpec("openai-completions", fmt, nullptr, "high");
    DSH_CHECK(b_empty.mode == ReasoningWireSpec::Mode::Disable);
    DSH_CHECK(b_off.mode == ReasoningWireSpec::Mode::Disable);
    DSH_CHECK(b_hi.mode == ReasoningWireSpec::Mode::Enable);
  }
}

// 2) 覆盖 5 协议序列化：qwen-chat-template / deepseek wire_effort / Gemini 0&MINIMAL&XHIGH / Responses cache key
void testFiveProtocolSerializers() {
  // 2a) OpenAI Completions: qwen vs qwen-chat-template vs deepseek vs openrouter vs generic
  {
    OpenAiWireOptions qct_opts;
    qct_opts.thinking_format = "qwen-chat-template";
    qct_opts.can_disable_reasoning = true;
    auto on_body = ProviderRegistry::serializeOpenAiCompletionsBody(makeSimpleReq("qwen3", "high"), "", qct_opts);
    auto off_body = ProviderRegistry::serializeOpenAiCompletionsBody(makeSimpleReq("qwen3", ""), "", qct_opts);
    DSH_CHECK(on_body.contains("chat_template_kwargs") && on_body["chat_template_kwargs"]["enable_thinking"] == true);
    DSH_CHECK(off_body.contains("chat_template_kwargs") && off_body["chat_template_kwargs"]["enable_thinking"] == false);
    DSH_CHECK(!on_body.contains("enable_thinking"));

    OpenAiWireOptions qwen_opts;
    qwen_opts.thinking_format = "qwen";
    qwen_opts.can_disable_reasoning = true;
    auto q_off = ProviderRegistry::serializeOpenAiCompletionsBody(makeSimpleReq("qwen3", ""), "", qwen_opts);
    DSH_CHECK(q_off.contains("enable_thinking") && q_off["enable_thinking"] == false);

    OpenAiWireOptions or_opts;
    or_opts.thinking_format = "openrouter";
    or_opts.can_disable_reasoning = true;
    auto or_off = ProviderRegistry::serializeOpenAiCompletionsBody(makeSimpleReq("or-model", "off"), "", or_opts);
    DSH_CHECK(or_off.contains("reasoning") && or_off["reasoning"]["enabled"] == false);
  }

  // 2b) DeepSeek Messages: wire_effort 优先于 canonical_effort，且仅输出 low | high | max
  {
    detail::MessagesWireOptions mw;
    mw.is_deepseek_protocol = true;
    mw.reasoning.mode = ReasoningWireSpec::Mode::Enable;
    mw.reasoning.canonical_effort = "medium";
    mw.reasoning.wire_effort = "high";
    auto body = detail::serializeDeepSeekMessagesBodyEx(makeSimpleReq("deepseek-v4.1-flash", "medium"), nullptr, mw);
    DSH_CHECK(body["thinking"]["type"] == "enabled");
    DSH_CHECK(body.contains("output_config") && body["output_config"]["effort"] == "high");

    mw.reasoning.canonical_effort = "xhigh";
    mw.reasoning.wire_effort = "max";
    auto body_max = detail::serializeDeepSeekMessagesBodyEx(makeSimpleReq("deepseek-v4.1-flash", "xhigh"), nullptr, mw);
    DSH_CHECK(body_max.contains("output_config") && body_max["output_config"]["effort"] == "max");

    mw.reasoning.mode = ReasoningWireSpec::Mode::Disable;
    auto body_off = detail::serializeDeepSeekMessagesBodyEx(makeSimpleReq("deepseek-v4.1-flash", "off"), nullptr, mw);
    DSH_CHECK(body_off["thinking"]["type"] == "disabled");
    DSH_CHECK(!body_off.contains("output_config"));
  }

  // 2c) OpenAI Responses: Enable 附带 encrypted_content；Disable 输出 effort="none" 且不含 include；prompt_cache_key 限长 64
  {
    auto req = makeSimpleReq("gpt-5", "off");
    req.deepseek_ext.session_id = std::string(80, 's');
    OpenAiWireOptions opts;
    opts.can_disable_reasoning = true;
    auto body_off = ProviderRegistry::serializeOpenAiResponsesBody(req, "", opts);
    DSH_CHECK(body_off["reasoning"]["effort"] == "none");
    DSH_CHECK(!body_off.contains("include"));
    DSH_CHECK(body_off.contains("prompt_cache_key") && body_off["prompt_cache_key"].get<std::string>().size() == 64);

    opts.prompt_cache_key_mode = "disabled";
    auto body_nocache = ProviderRegistry::serializeOpenAiResponsesBody(req, "", opts);
    DSH_CHECK(!body_nocache.contains("prompt_cache_key"));
  }

  // 2d) Gemini: explicit_off + wire_effort="0" 不误当成 Enable，正确生成 thinkingBudget=0；MINIMAL 与 XHIGH 映射正确
  {
    auto g_off = ProviderRegistry::serializeGeminiBody(makeSimpleReq("gemini-2.5-flash", "off"), "0", true);
    DSH_CHECK(g_off.contains("generationConfig") && g_off["generationConfig"].contains("thinkingConfig"));
    DSH_CHECK(g_off["generationConfig"]["thinkingConfig"]["thinkingBudget"] == 0);

    auto g_min = ProviderRegistry::serializeGeminiBody(makeSimpleReq("gemini-3-pro", "minimal"), "minimal", true);
    DSH_CHECK(g_min["generationConfig"]["thinkingConfig"]["thinkingLevel"] == "MINIMAL");

    auto g_xh = ProviderRegistry::serializeGeminiBody(makeSimpleReq("gemini-3-pro", "xhigh"), "xhigh", true);
    DSH_CHECK(g_xh["generationConfig"]["thinkingConfig"]["thinkingLevel"] == "XHIGH");
  }
}

// 3) 统一 RetryPolicy::shouldRetry(Error)：402 QUOTA 默认不重试、TIMEOUT/TRANSPORT 归一、off/always/Cancelled 语义
void testUnifiedRetryPolicy() {
  RetryPolicy def_rp;
  // HTTP 402 / insufficient_quota 虽标记 retryable=true，但未列入默认 retryable_codes，绝不应默认重试
  const Error quota_err = detail::classifyHttpError(402, R"({"error":"insufficient_quota"})");
  DSH_CHECK(quota_err.code == "QUOTA");
  DSH_CHECK(!def_rp.shouldRetry(quota_err));

  // 显式加入 QUOTA 后才允许重试
  RetryPolicy with_quota = def_rp;
  with_quota.retryable_codes.push_back("QUOTA");
  DSH_CHECK(with_quota.shouldRetry(quota_err));

  // 细分超时与网络错误自动归一为 TIMEOUT / TRANSPORT
  DSH_CHECK(def_rp.shouldRetry(Error::make(ErrorDomain::Llm, "CONNECT_TIMEOUT", "timeout", true)));
  DSH_CHECK(def_rp.shouldRetry(Error::make(ErrorDomain::Network, "RESET_BY_PEER", "reset", true)));
  DSH_CHECK(def_rp.shouldRetry(Error::make(ErrorDomain::Llm, "STREAM_CLOSED", "eof", true)));

  // 定制 retryable_codes 严格生效，不再被 err.retryable=true 兜底穿透
  RetryPolicy rate_only = def_rp;
  rate_only.retryable_codes = {"RATE_LIMIT"};
  DSH_CHECK(rate_only.shouldRetry(detail::classifyHttpError(429, "rate limited")));
  DSH_CHECK(!rate_only.shouldRetry(detail::classifyHttpError(503, "unavailable")));
  DSH_CHECK(!rate_only.shouldRetry(Error::make(ErrorDomain::Llm, "TIMEOUT", "timeout", true)));

  // mode="off" 全拒；mode="always" 即使 max_retries=0 也重试非取消错误；Cancelled 任何模式永不重试
  RetryPolicy off_rp = def_rp;
  off_rp.mode = "off";
  DSH_CHECK(!off_rp.shouldRetry(detail::classifyHttpError(429, "rate limited")));

  RetryPolicy zero_normal = def_rp;
  zero_normal.max_retries = 0;
  DSH_CHECK(!zero_normal.shouldRetry(detail::classifyHttpError(429, "rate limited")));

  RetryPolicy always_rp = def_rp;
  always_rp.mode = "always";
  always_rp.max_retries = 0;
  DSH_CHECK(always_rp.shouldRetry(Error::make(ErrorDomain::Llm, "HTTP_400", "bad req", false)));
  DSH_CHECK(!always_rp.shouldRetry(Error::make(ErrorDomain::Cancelled, "ABORTED", "stop", false)));
}

// 4) 官方 DeepSeek HTTPS 域名严格校验 & OpenRouter Anthropic 缓存断点注入
void testRouteHelpers() {
  DSH_CHECK(detail::isOfficialDeepSeekHttpsUrl("https://api.deepseek.com/v1/messages"));
  DSH_CHECK(detail::isOfficialDeepSeekHttpsUrl("https://sub.deepseek.com/v1"));
  DSH_CHECK(!detail::isOfficialDeepSeekHttpsUrl("http://api.deepseek.com/v1"));
  DSH_CHECK(!detail::isOfficialDeepSeekHttpsUrl("https://api.deepseek.com.evil.example/v1"));
  DSH_CHECK(!detail::isOfficialDeepSeekHttpsUrl("https://evil.example/?next=api.deepseek.com"));

  nlohmann::json body = {
      {"messages", nlohmann::json::array({
          {{"role", "system"}, {"content", "sys"}},
          {{"role", "user"}, {"content", "u1"}},
          {{"role", "assistant"}, {"content", "a1"}},
          {{"role", "user"}, {"content", "u2"}},
      })},
      {"tools", nlohmann::json::array({{{"type", "function"}, {"function", {{"name", "read"}}}}})},
  };
  detail::applyOpenRouterAnthropicCacheControl(body);
  DSH_CHECK(body["tools"][0].contains("cache_control"));
  DSH_CHECK(body["messages"][0]["content"].is_array() &&
            body["messages"][0]["content"][0].contains("cache_control"));
  DSH_CHECK(body["messages"][3]["content"].is_array() &&
            body["messages"][3]["content"][0].contains("cache_control"));
}

// 5) pi-ai 1.12 目录：Google compat 声明、删除/新增模型、modelOverrides 诊断与 Gemini/Claude 线缆行为
void testPiAi112CatalogAndCompat() {
  const auto& catalog = builtinProviderCatalog();
  size_t model_total = 0;
  for (const auto& provider : catalog) model_total += provider.models.size();
  DSH_CHECK(catalog.size() == 44);
  DSH_CHECK(model_total == 1767);

  const CatalogProviderSpec* google = findBuiltinProviderSpec("google");
  DSH_CHECK(google != nullptr);
  if (google != nullptr) {
    DSH_CHECK(google->models.size() == 25);
    const CatalogModelSpec* gemini25 = findBuiltinModelSpec(*google, "gemini-2.5-pro");
    DSH_CHECK(gemini25 != nullptr && gemini25->thinking_config == "budget" && gemini25->requires_tool_call_id == 0);
    const CatalogModelSpec* gemini3 = findBuiltinModelSpec(*google, "gemini-3.5-flash");
    DSH_CHECK(gemini3 != nullptr && gemini3->thinking_config == "level" && gemini3->requires_tool_call_id == 1);
    const CatalogModelSpec* gemma4 = findBuiltinModelSpec(*google, "gemma-4-31b-it");
    DSH_CHECK(gemma4 != nullptr && gemma4->thinking_config == "level" && gemma4->requires_tool_call_id == 0);
    const CatalogModelSpec* research = findBuiltinModelSpec(*google, "deep-research-preview-04-2026");
    DSH_CHECK(research != nullptr && research->thinking_config == "budget");
    const CatalogModelSpec* flash_latest = findBuiltinModelSpec(*google, "gemini-flash-latest");
    DSH_CHECK(flash_latest != nullptr && flash_latest->reasoning_efforts_specified &&
              !flash_latest->reasoning_efforts.empty() && flash_latest->reasoning_efforts.front().first == "low");
  }
  const CatalogProviderSpec* openai = findBuiltinProviderSpec("openai");
  DSH_CHECK(openai != nullptr);
  if (openai != nullptr) {
    DSH_CHECK(findBuiltinModelSpec(*openai, "gpt-5") == nullptr);
    DSH_CHECK(findBuiltinModelSpec(*openai, "gpt-6.3-astra") != nullptr);
    DSH_CHECK(modelOverrideCatalogError(*openai, "gpt-6.3-astra").empty());
    const std::string stale = modelOverrideCatalogError(*openai, "gpt-5");
    DSH_CHECK(stale.find("modelOverrides names \"gpt-5\"") != std::string::npos);
  }
  const CatalogProviderSpec* anthropic = findBuiltinProviderSpec("anthropic");
  DSH_CHECK(anthropic != nullptr && findBuiltinModelSpec(*anthropic, "claude-opus-5-6") != nullptr);
  const CatalogProviderSpec* baseten = findBuiltinProviderSpec("baseten");
  if (baseten != nullptr) {
    const CatalogModelSpec* gpt_oss = findBuiltinModelSpec(*baseten, "openai/gpt-oss-120b");
    DSH_CHECK(gpt_oss != nullptr && gpt_oss->context_window == 131072);
  }
  // 1.12：容量下降与纯文本模型按新目录生效；被移除的 ID 不再可选。
  const CatalogProviderSpec* huggingface = findBuiltinProviderSpec("huggingface");
  if (huggingface != nullptr) {
    const CatalogModelSpec* qwen = findBuiltinModelSpec(*huggingface, "Qwen/Qwen3.8-27B");
    DSH_CHECK(qwen != nullptr && qwen->context_window == 262144);
    DSH_CHECK(findBuiltinModelSpec(*huggingface, "deepseek-ai/DeepSeek-R1-0528") == nullptr);
  }
  const CatalogProviderSpec* opencode = findBuiltinProviderSpec("opencode");
  if (opencode != nullptr) {
    const CatalogModelSpec* nemotron = findBuiltinModelSpec(*opencode, "nemotron-3.5-super-vl-free");
    DSH_CHECK(nemotron != nullptr && nemotron->input_text && !nemotron->input_image);
  }

  // 已保存的失效覆盖只产生诊断并保留配置：既不应用、也不会被当成新模型加入。
  {
    compat::NativeUiConfig cfg;
    compat::ModelRouteProfile prof;
    prof.provider_id = "openai";
    compat::ModelOverride stale_ov;
    stale_ov.name = "Should Not Appear";
    compat::ModelOverride live_ov;
    live_ov.name = "Overridden Astra";
    prof.model_overrides.emplace_back("gpt-5", stale_ov);
    prof.model_overrides.emplace_back("gpt-6.3-astra", live_ov);
    cfg.custom_providers.push_back(std::move(prof));
    ProviderRegistry registry(nullptr, nullptr);
    registry.loadFromConfig(cfg);
    bool found_openai = false;
    for (const auto& info : registry.listProviders()) {
      if (info.id != "openai") continue;
      found_openai = true;
      DSH_CHECK(info.diagnostics.size() == 1);
      DSH_CHECK(!info.diagnostics.empty() && info.diagnostics[0].find("gpt-5") != std::string::npos);
      bool stale_present = false;
      bool live_overridden = false;
      for (const auto& model : info.models) {
        if (model.id == "gpt-5") stale_present = true;
        if (model.id == "gpt-6.3-astra" && model.name == "Overridden Astra") live_overridden = true;
      }
      DSH_CHECK(!stale_present);
      DSH_CHECK(live_overridden);
    }
    DSH_CHECK(found_openai);
  }

  // Gemini 线缆：目录 compat.thinkingConfig 决定 thinkingLevel / thinkingBudget，自定义预算与动态预算均生效。
  {
    const auto high = detail::makeLegacyReasoningSpec("high", "high", true);
    detail::GeminiWireOptions budget_opts;
    budget_opts.uses_thinking_level = false;
    const auto budget_body = detail::serializeGeminiBodyEx(makeSimpleReq("gemini-2.5-pro", "high"), high, budget_opts);
    const auto& budget_tc = budget_body["generationConfig"]["thinkingConfig"];
    DSH_CHECK(budget_tc["thinkingBudget"] == 32768);
    DSH_CHECK(budget_tc["includeThoughts"] == true && !budget_tc.contains("thinkingLevel"));
    compat::ThinkingBudgets custom_budget;
    custom_budget.high = 4096;
    budget_opts.thinking_budgets = &custom_budget;
    const auto custom_body = detail::serializeGeminiBodyEx(makeSimpleReq("gemini-2.5-pro", "high"), high, budget_opts);
    DSH_CHECK(custom_body["generationConfig"]["thinkingConfig"]["thinkingBudget"] == 4096);
    budget_opts.thinking_budgets = nullptr;
    const auto dynamic_body =
        detail::serializeGeminiBodyEx(makeSimpleReq("deep-research-preview-04-2026", "high"), high, budget_opts);
    DSH_CHECK(dynamic_body["generationConfig"]["thinkingConfig"]["thinkingBudget"] == -1);
    detail::GeminiWireOptions level_opts;
    level_opts.uses_thinking_level = true;
    const auto level_body = detail::serializeGeminiBodyEx(makeSimpleReq("gemini-pro-latest", "high"), high, level_opts);
    DSH_CHECK(level_body["generationConfig"]["thinkingConfig"]["thinkingLevel"] == "HIGH");
    // 旧入口按 pi-ai 1.12 的 ID 回退：Gemini 3 仍走 thinkingLevel；2.5-pro 关闭走 budget 0。
    const auto legacy_level = ProviderRegistry::serializeGeminiBody(makeSimpleReq("gemini-3.1-pro-preview", "high"), "high", true);
    DSH_CHECK(legacy_level["generationConfig"]["thinkingConfig"]["thinkingLevel"] == "HIGH");
    const auto off = detail::makeLegacyReasoningSpec("off", "0", true);
    const auto off_budget = detail::serializeGeminiBodyEx(makeSimpleReq("gemini-2.5-pro", "off"), off, budget_opts);
    DSH_CHECK(off_budget["generationConfig"]["thinkingConfig"]["thinkingBudget"] == 0);
    const auto off_level = detail::serializeGeminiBodyEx(makeSimpleReq("gemini-3.5-flash", "off"),
                                                         detail::makeLegacyReasoningSpec("off", "", true), level_opts);
    DSH_CHECK(off_level["generationConfig"]["thinkingConfig"]["thinkingBudget"] == 0);
  }

  // Gemini functionCall / functionResponse id：requiresToolCallId=true 时规范化为 [A-Za-z0-9_-] 且最长 64；false 时省略。
  {
    const auto high = detail::makeLegacyReasoningSpec("high", "high", true);
    GenerateRequest call_req = makeSimpleReq("gemini-3.5-flash", "high");
    const std::string raw_id = "call/1?bad" + std::string(80, 'x');
    Message assistant;
    assistant.role = Message::Role::Assistant;
    ContentBlock tool_call;
    tool_call.type = ContentBlock::Type::ToolCall;
    tool_call.tool_call_id = raw_id;
    tool_call.tool_name = "lookup";
    tool_call.tool_arguments = "{}";
    assistant.content.push_back(tool_call);
    call_req.messages.push_back(assistant);
    Message tool_result;
    tool_result.role = Message::Role::Tool;
    tool_result.tool_call_id = raw_id;
    ContentBlock result_text;
    result_text.type = ContentBlock::Type::Text;
    result_text.text = "ok";
    tool_result.content.push_back(result_text);
    call_req.messages.push_back(tool_result);

    detail::GeminiWireOptions id_opts;
    id_opts.uses_thinking_level = true;
    id_opts.requires_tool_call_id = true;
    const auto with_id = detail::serializeGeminiBodyEx(call_req, high, id_opts);
    const std::string expected_id = "call_1_bad" + std::string(54, 'x');
    DSH_CHECK(with_id["contents"][1]["parts"][0]["functionCall"]["id"] == expected_id);
    DSH_CHECK(with_id["contents"][2]["parts"][0]["functionResponse"]["id"] == expected_id);
    id_opts.requires_tool_call_id = false;
    const auto without_id = detail::serializeGeminiBodyEx(call_req, high, id_opts);
    DSH_CHECK(!without_id["contents"][1]["parts"][0]["functionCall"].contains("id"));
    DSH_CHECK(!without_id["contents"][2]["parts"][0]["functionResponse"].contains("id"));
  }

  // Claude schema_enforcement_failed：终止原因和无状态 SSE 文本都应归为可重试的 SERVER。
  {
    std::vector<std::string> finish_reasons;
    auto on_chunk = [&](const StreamChunk& chunk) {
      if (chunk.kind == StreamChunk::Kind::FinishReason) finish_reasons.push_back(chunk.finish_reason);
    };
    net::SseEvent ev;
    ev.data = R"({"type":"message_delta","delta":{"stop_reason":"schema_enforcement_failed"}})";
    TokenUsage usage;
    std::optional<Error> sse_error;
    detail::handleMessagesSseEvent(ev, on_chunk, usage, sse_error);
    DSH_CHECK(finish_reasons.size() == 1 && finish_reasons[0] == "schema_enforcement_failed");
    DSH_CHECK(sse_error.has_value());
    if (sse_error.has_value()) {
      DSH_CHECK(sse_error->code == "SERVER" && sse_error->retryable && RetryPolicy{}.shouldRetry(*sse_error));
    }
    const Error text_err = classifySseStreamError(
        "", "Claude's output did not match a strict schema (schema_enforcement_failed); the request can be sent again");
    DSH_CHECK(text_err.code == "SERVER" && text_err.retryable);
    const Error invalid_err = classifySseStreamError("invalid_request_error", "schema_enforcement_failed");
    DSH_CHECK(invalid_err.code == "INVALID_REQUEST" && !invalid_err.retryable);
  }
}

class TimeoutCaptureTransport final : public dsh::net::IHttpTransport {
public:
  int64_t seen_total_timeout_ms = -1;
  int64_t seen_idle_timeout_ms = -1;
  int calls = 0;

  dsh::Result<dsh::net::HttpResponseMeta> sendStream(const dsh::net::HttpRequest& req, dsh::net::ByteSink,
                                                     std::stop_token) override {
    ++calls;
    seen_total_timeout_ms = req.total_timeout_ms;
    seen_idle_timeout_ms = req.idle_timeout_ms;
    return dsh::Error::make(dsh::ErrorDomain::Network, "MOCK_STOP", "captured by timeout test");
  }
};

// 捕获真实 HTTP 请求体，并返回测试提供的 SSE 响应。
class CapCaptureTransport final : public dsh::net::IHttpTransport {
public:
  std::vector<nlohmann::json> bodies;
  std::string response_body;
  int calls = 0;

  dsh::Result<dsh::net::HttpResponseMeta> sendStream(const dsh::net::HttpRequest& req, dsh::net::ByteSink on_chunk,
                                                     std::stop_token) override {
    ++calls;
    bodies.push_back(nlohmann::json::parse(req.body));
    if (!response_body.empty() && on_chunk) on_chunk(response_body);
    dsh::net::HttpResponseMeta meta;
    meta.status_code = 200;
    return meta;
  }
};

// 6) 辅助模型共享选择器：默认策略、automatic 回退、previewAutomatic、effort 发前阻断与配置读写。
void testAuxiliaryModelSelectionAndConfig() {
  using namespace dsh::compat;
  using namespace dsh::test;
  DSH_CHECK(auxiliaryTaskDescriptors().size() == 4);
  const auto* title = findAuxiliaryTaskDescriptor("session-title");
  const auto* timeline_desc = findAuxiliaryTaskDescriptor("timeline-report");
  const auto* translation_desc = findAuxiliaryTaskDescriptor("translation");
  const auto* review = findAuxiliaryTaskDescriptor("auto-review");
  DSH_CHECK(title && title->default_auxiliary && title->default_lowest);
  DSH_CHECK(translation_desc && translation_desc->default_auxiliary && translation_desc->default_lowest);
  DSH_CHECK(timeline_desc && timeline_desc->default_auxiliary && !timeline_desc->default_lowest);
  DSH_CHECK(review && !review->default_auxiliary && !review->default_lowest);
  DSH_CHECK(defaultAuxiliaryCandidates().size() == 2 &&
            defaultAuxiliaryCandidates()[0].provider == "deepseek-account" &&
            defaultAuxiliaryCandidates()[0].model == "deepseek-flash" &&
            defaultAuxiliaryCandidates()[1].provider == "deepseek-official" &&
            defaultAuxiliaryCandidates()[1].model == "deepseek-flash");

  // previewAutomatic 仅依据传入目录快照：缺失提供方继续下一候选，查询失败(nullopt)报 blocked，耗尽回退 primary。
  AuxiliaryModelSharedConfig shared;
  DSH_CHECK(shared.model.kind == AuxiliaryModelChoiceKind::Automatic);
  AuxiliaryCatalog catalog;
  DSH_CHECK(previewAutomaticRoute(shared, catalog).kind == AutomaticPreview::Kind::Primary);
  catalog["deepseek-account"] = std::vector<std::string>{"deepseek-chat"};
  DSH_CHECK(previewAutomaticRoute(shared, catalog).kind == AutomaticPreview::Kind::Primary);
  catalog["deepseek-account"] = std::vector<std::string>{"deepseek-flash"};
  auto preview = previewAutomaticRoute(shared, catalog);
  DSH_CHECK(preview.kind == AutomaticPreview::Kind::Route && preview.provider == "deepseek-account" &&
            preview.model == "deepseek-flash");
  catalog["deepseek-official"] = std::vector<std::string>{"deepseek-flash"};
  preview = previewAutomaticRoute(shared, catalog);
  DSH_CHECK(preview.kind == AutomaticPreview::Kind::Route && preview.provider == "deepseek-account");
  catalog["deepseek-account"] = std::nullopt;
  DSH_CHECK(previewAutomaticRoute(shared, catalog).kind == AutomaticPreview::Kind::Blocked);
  // 显式候选顺序优先；目录仍可访问的官方账号候选先命中。
  shared.candidates_configured = true;
  shared.candidates = {{"deepseek-official", "deepseek-flash"}, {"deepseek-account", "deepseek-flash"}};
  catalog["deepseek-account"] = std::vector<std::string>{"deepseek-flash"};
  catalog.erase("deepseek-official");
  preview = previewAutomaticRoute(shared, catalog);
  DSH_CHECK(preview.kind == AutomaticPreview::Kind::Route && preview.provider == "deepseek-account");
  catalog["deepseek-official"] = std::vector<std::string>{"deepseek-flash"};
  preview = previewAutomaticRoute(shared, catalog);
  DSH_CHECK(preview.kind == AutomaticPreview::Kind::Route && preview.provider == "deepseek-official");
  shared.candidates_configured = false;
  shared.candidates.clear();

  // 仅 API Key：官方 API 候选可用，账号候选因无账号令牌被跳过；automatic 选 official。
  const AuxiliaryModelRoute primary{"deepseek-official", "deepseek-flash"};
  {
  ScopedEnvVar key_env("DEEPSEEK_API_KEY", "test-key-for-auxiliary-selection");
  ScopedTempDir home("dsh_aux_");
  auto credentials = std::make_shared<CredentialStore>(home.path);
  ProviderRegistry registry(nullptr, credentials, nullptr, nullptr, {});
  DSH_CHECK(registry.findModelDefinition("deepseek-account", "deepseek-flash").has_value());
  DSH_CHECK(registry.providerHasCredentials("deepseek-official"));
  DSH_CHECK(!registry.providerHasCredentials("deepseek-account"));
  const AuxiliaryModelRoute alternate_primary{"custom", "local-model"};
  auto api_only_sel = resolveAuxiliaryTask(shared, nullptr, *title, alternate_primary, &registry);
  DSH_CHECK(api_only_sel.ok() && api_only_sel.value().provider == "deepseek-official" &&
            api_only_sel.value().model == "deepseek-flash" &&
            api_only_sel.value().reasoning_effort == std::optional<std::string>("off"));

  // Title 默认 auxiliary + lowest：首个可用候选 official 在目录/凭据可用时直接选中，等级取模型最低档 off。
  auto title_sel = resolveAuxiliaryTask(shared, nullptr, *title, primary, &registry);
  DSH_CHECK(title_sel.ok() && title_sel.value().provider == "deepseek-official" &&
            title_sel.value().model == "deepseek-flash");
  DSH_CHECK(title_sel.ok() && title_sel.value().reasoning_effort.has_value() &&
            *title_sel.value().reasoning_effort == "off");

  // Timeline 默认 auxiliary + inherit：共享等级未配置时不由任务强制指定；inherit 读取共享等级并在不支持时告警回退。
  auto timeline_sel = resolveAuxiliaryTask(shared, nullptr, *timeline_desc, primary, &registry);
  DSH_CHECK(timeline_sel.ok() && timeline_sel.value().provider == "deepseek-official" &&
            !timeline_sel.value().reasoning_effort.has_value());
  auto shared_hi = shared;
  shared_hi.reasoning_effort = "high";
  timeline_sel = resolveAuxiliaryTask(shared_hi, nullptr, *timeline_desc, primary, &registry);
  DSH_CHECK(timeline_sel.ok() && timeline_sel.value().reasoning_effort == std::optional<std::string>("high"));
  auto shared_bad = shared;
  shared_bad.reasoning_effort = "xhigh";
  std::string inherited_warning;
  timeline_sel = resolveAuxiliaryTask(shared_bad, nullptr, *timeline_desc, primary, &registry,
                                      [&](const std::string& message) { inherited_warning = message; });
  DSH_CHECK(timeline_sel.ok() && !timeline_sel.value().reasoning_effort.has_value());
  DSH_CHECK(inherited_warning.find("does not support reasoning effort") != std::string::npos &&
            inherited_warning.find("xhigh") != std::string::npos);

  // 显式任务等级不支持 -> 发前 UNSUPPORTED_REASONING_EFFORT；支持则覆盖默认选择。
  AuxiliaryModelTaskConfig unsupported_task;
  unsupported_task.model = {AuxiliaryModelChoiceKind::Exact, "deepseek-official", "deepseek-flash"};
  unsupported_task.reasoning_effort = "medium";
  auto bad_effort = resolveAuxiliaryTask(shared, &unsupported_task, *title, primary, &registry);
  DSH_CHECK(!bad_effort.ok() && bad_effort.error().code == "UNSUPPORTED_REASONING_EFFORT" &&
            bad_effort.error().message.find("medium") != std::string::npos);
  unsupported_task.reasoning_effort = "high";
  auto good_effort = resolveAuxiliaryTask(shared, &unsupported_task, *title, primary, &registry);
  DSH_CHECK(good_effort.ok() && good_effort.value().provider == "deepseek-official" &&
            good_effort.value().reasoning_effort == std::optional<std::string>("high"));
  // v4-pro 的 enabled-thinking 档位包含 low（off/low/high/max），显式 low 必须通过发前校验。
  AuxiliaryModelTaskConfig pro_low_task;
  pro_low_task.model = {AuxiliaryModelChoiceKind::Exact, "deepseek-official", "deepseek-v4-pro"};
  pro_low_task.reasoning_effort = "low";
  auto pro_low = resolveAuxiliaryTask(shared, &pro_low_task, *title, primary, &registry);
  DSH_CHECK(pro_low.ok() && pro_low.value().model == "deepseek-v4-pro" &&
            pro_low.value().reasoning_effort == std::optional<std::string>("low"));

  // Auto-review 默认 primary + inherit：无显式等级时不继承共享辅助等级。
  shared_hi.reasoning_effort = "high";
  auto review_sel = resolveAuxiliaryTask(shared_hi, nullptr, *review, primary, &registry);
  DSH_CHECK(review_sel.ok() && review_sel.value().provider == "deepseek-official" &&
            review_sel.value().model == "deepseek-flash" && !review_sel.value().reasoning_effort.has_value());

  // Automatic 候选全部不可用（显式空候选）时回退 primary；完全无 primary 则 AUXILIARY_MODEL_UNAVAILABLE。
  shared.candidates_configured = true;
  shared.candidates.clear();
  auto fallback = resolveAuxiliaryTask(shared, nullptr, *title, primary, &registry);
  DSH_CHECK(fallback.ok() && fallback.value().provider == "deepseek-official" &&
            fallback.value().model == "deepseek-flash" &&
            fallback.value().reasoning_effort == std::optional<std::string>("off"));
  auto no_primary = resolveAuxiliaryTask(shared, nullptr, *title, std::nullopt, &registry);
  DSH_CHECK(!no_primary.ok() && no_primary.error().code == "AUXILIARY_MODEL_UNAVAILABLE");
  shared.candidates_configured = false;
  }

  // 仅账号令牌：account 候选可用，official 不因账号令牌被判可用；automatic 选 account。
  {
    ScopedEnvVar no_key("DEEPSEEK_API_KEY", "");
    ScopedTempDir acct_home("dsh_aux_acct_");
    auto acct_creds = std::make_shared<CredentialStore>(acct_home.path);
    auto grant = acct_creds->writeGrantRecord(
        std::string(account::kAccountGrantKey),
        {{"version", "1"}, {"issuer", std::string(account::kDefaultPlatformOrigin)}, {"token", "test-account-token"}});
    DSH_CHECK(grant.ok());
    auto acct_service = std::make_shared<account::DeepSeekAccountService>(nullptr, acct_creds);
    auto token = acct_service->resolveAccountToken();
    DSH_CHECK(token.ok() && token.value().has_value());
    ProviderRegistry acct_registry(nullptr, acct_creds, acct_service, nullptr, {});
    DSH_CHECK(acct_registry.providerHasCredentials("deepseek-account"));
    DSH_CHECK(!acct_registry.providerHasCredentials("deepseek-official"));
    AuxiliaryModelSharedConfig auto_shared;
    auto acct_sel = resolveAuxiliaryTask(auto_shared, nullptr, *title, primary, &acct_registry);
    DSH_CHECK(acct_sel.ok() && acct_sel.value().provider == "deepseek-account" &&
              acct_sel.value().model == "deepseek-flash" &&
              acct_sel.value().reasoning_effort == std::optional<std::string>("off"));
  }

  // 无凭据：两个默认候选均不可用，automatic 回退到调用方 primary。
  {
    ScopedEnvVar no_key("DEEPSEEK_API_KEY", "");
    ScopedTempDir none_home("dsh_aux_none_");
    auto none_creds = std::make_shared<CredentialStore>(none_home.path);
    ProviderRegistry none_registry(nullptr, none_creds, nullptr, nullptr, {});
    DSH_CHECK(!none_registry.providerHasCredentials("deepseek-account"));
    DSH_CHECK(!none_registry.providerHasCredentials("deepseek-official"));
    AuxiliaryModelSharedConfig auto_shared;
    const AuxiliaryModelRoute custom_primary{"custom", "local-model"};
    auto none_sel = resolveAuxiliaryTask(auto_shared, nullptr, *title, custom_primary, &none_registry);
    DSH_CHECK(none_sel.ok() && none_sel.value().provider == "custom" && none_sel.value().model == "local-model" &&
              !none_sel.value().reasoning_effort.has_value());
  }

  // 配置加载：auxiliary-model / auxiliary-model-* / translator 行被识别；退役字段仅保留进对应插件配置，不在加载期报错。
  ScopedTempDir cfg_home("dsh_aux_cfg_");
  cfg_home.writeText(
      "profiles/desktop/cordis.patch.yml",
      "- id: auxiliary-model\n"
      "  config:\n"
      "    model: automatic\n"
      "    reasoningEffort: high\n"
      "    candidates:\n"
      "      - provider: deepseek-official\n"
      "        model: deepseek-flash\n"
      "      - provider: deepseek-account\n"
      "        model: deepseek-flash\n"
      "- id: auxiliary-model-session-title\n"
      "  config:\n"
      "    model: primary\n"
      "    reasoningEffort: low\n"
      "- id: auxiliary-model-timeline-report\n"
      "  config:\n"
      "    model: auxiliary\n"
      "- id: auxiliary-model-translation\n"
      "  config:\n"
      "    model:\n"
      "      provider: deepseek-official\n"
      "      model: deepseek-flash\n"
      "    reasoningEffort: 'off'\n"
      "- id: auxiliary-model-auto-review\n"
      "  config:\n"
      "    model: primary\n"
      "- id: timeline-experimental\n"
      "  config:\n"
      "    reportsEnabled: false\n"
      "    reportReasoningEffort: high\n"
      "- id: translator\n"
      "  config:\n"
      "    provider: deepseek-account\n"
      "    deepseekTimeoutMs: 120000\n"
      "    llmTimeoutMs: 90000\n"
      "    llmMaxOutputTokens: 4096\n"
      "- id: cot-translation\n"
      "  config:\n"
      "    provider: deepseek-account\n"
      "    targetLanguage: ja\n"
      "- id: unknown-section\n"
      "  config:\n"
      "    foo: bar\n");
  ConfigStore cs(cfg_home.path);
  auto loaded = cs.load();
  DSH_CHECK(loaded.ok());
  auto cfg = loaded.value();
  DSH_CHECK(cfg.auxiliary_model.model.kind == AuxiliaryModelChoiceKind::Automatic);
  DSH_CHECK(cfg.auxiliary_model.reasoning_effort == std::optional<std::string>("high"));
  DSH_CHECK(cfg.auxiliary_model.candidates_configured && cfg.auxiliary_model.candidates.size() == 2 &&
            cfg.auxiliary_model.candidates[0].provider == "deepseek-official" &&
            cfg.auxiliary_model.candidates[1].provider == "deepseek-account");
  const auto title_it = cfg.auxiliary_tasks.find("session-title");
  DSH_CHECK(title_it != cfg.auxiliary_tasks.end() && title_it->second.model.kind == AuxiliaryModelChoiceKind::Primary &&
            title_it->second.reasoning_effort == std::optional<std::string>("low"));
  const auto translation_it = cfg.auxiliary_tasks.find("translation");
  DSH_CHECK(translation_it != cfg.auxiliary_tasks.end() &&
            translation_it->second.model.kind == AuxiliaryModelChoiceKind::Exact &&
            translation_it->second.model.provider == "deepseek-official" &&
            translation_it->second.model.model == "deepseek-flash" &&
            translation_it->second.reasoning_effort == std::optional<std::string>("off"));
  const auto review_it = cfg.auxiliary_tasks.find("auto-review");
  DSH_CHECK(review_it != cfg.auxiliary_tasks.end() && review_it->second.model.kind == AuxiliaryModelChoiceKind::Primary);
  DSH_CHECK(cfg.plugins.at("timeline").config.value("report_reasoning_effort", std::string{}) == "high");
  const auto& trans_cfg = cfg.plugins.at("cot-translation").config;
  DSH_CHECK(trans_cfg.value("provider", std::string{}) == "deepseek-account");
  DSH_CHECK(trans_cfg.value("target_language", std::string{}) == "ja");
  DSH_CHECK(trans_cfg.value("deepseek_timeout_ms", 0) == 120000);
  DSH_CHECK(trans_cfg.value("llm_timeout_ms", 0) == 90000);
  DSH_CHECK(trans_cfg.value("llm_max_output_tokens", 0) == 4096);
  const auto res = cs.lastResolution();
  DSH_CHECK(res.hasDiagnostic(kConfigDiagUnsupportedSection, "unknown-section"));
  DSH_CHECK(!res.hasDiagnostic(kConfigDiagUnsupportedSection, "auxiliary-model"));
  bool retired_diag = false;
  for (const auto& d : res.diagnostics) {
    if (d.path.find("reportReasoningEffort") != std::string::npos ||
        d.path.find("deepseekTimeoutMs") != std::string::npos ||
        d.path.find("deepseekMaxOutputTokens") != std::string::npos) {
      retired_diag = true;
    }
  }
  DSH_CHECK(!retired_diag);

  // 配置写回：脏辅助行原位更新 cordis.patch.yml，未知段保留；保存后运行期快照立即生效。
  cfg.auxiliary_model.model = {AuxiliaryModelChoiceKind::Exact, "deepseek-official", "deepseek-flash"};
  cfg.auxiliary_model.reasoning_effort = "max";
  cfg.auxiliary_model.candidates = {{"deepseek-account", "deepseek-flash"}};
  cfg.auxiliary_model.candidates_configured = true;
  cfg.auxiliary_tasks["auto-review"].model = {AuxiliaryModelChoiceKind::Auxiliary, {}, {}};
  cfg.auxiliary_tasks["auto-review"].reasoning_effort = "low";
  DSH_CHECK(cs.save(cfg).ok());
  const auto saved_settings = cs.auxiliarySettings();
  DSH_CHECK(saved_settings.shared.model.kind == AuxiliaryModelChoiceKind::Exact &&
            saved_settings.shared.reasoning_effort == std::optional<std::string>("max") &&
            saved_settings.shared.candidates.size() == 1);
  DSH_CHECK(saved_settings.tasks.at("auto-review").model.kind == AuxiliaryModelChoiceKind::Auxiliary &&
            saved_settings.tasks.at("auto-review").reasoning_effort == std::optional<std::string>("low"));
  {
    std::ifstream in(cs.cordisPatchPath(), std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    DSH_CHECK(text.find("unknown-section") != std::string::npos);
    DSH_CHECK(text.find("auxiliary-model-auto-review") != std::string::npos);
    DSH_CHECK(text.find("max") != std::string::npos);
  }
  ConfigStore cs2(cfg_home.path);
  auto loaded2 = cs2.load();
  DSH_CHECK(loaded2.ok());
  auto cfg2 = loaded2.value();
  DSH_CHECK(cfg2.auxiliary_model.model.kind == AuxiliaryModelChoiceKind::Exact &&
            cfg2.auxiliary_model.model.provider == "deepseek-official" &&
            cfg2.auxiliary_model.model.model == "deepseek-flash" &&
            cfg2.auxiliary_model.reasoning_effort == std::optional<std::string>("max") &&
            cfg2.auxiliary_model.candidates_configured && cfg2.auxiliary_model.candidates.size() == 1);
  const auto review_it2 = cfg2.auxiliary_tasks.find("auto-review");
  DSH_CHECK(review_it2 != cfg2.auxiliary_tasks.end() &&
            review_it2->second.model.kind == AuxiliaryModelChoiceKind::Auxiliary &&
            review_it2->second.reasoning_effort == std::optional<std::string>("low"));
  DSH_CHECK(cfg2.plugins.at("timeline").config.value("report_reasoning_effort", std::string{}) == "high");
  DSH_CHECK(cfg2.plugins.at("cot-translation").config.value("provider", std::string{}) == "deepseek-account");

  // 恢复默认：任务覆盖键删除、空段清理，不再出现在重新加载的任务表中。
  cfg2.auxiliary_model = AuxiliaryModelSharedConfig{};
  cfg2.auxiliary_tasks.erase("auto-review");
  DSH_CHECK(cs2.save(cfg2).ok());
  ConfigStore cs3(cfg_home.path);
  auto loaded3 = cs3.load();
  DSH_CHECK(loaded3.ok());
  const auto& cfg3 = loaded3.value();
  DSH_CHECK(cfg3.auxiliary_model.model.kind == AuxiliaryModelChoiceKind::Automatic &&
            !cfg3.auxiliary_model.reasoning_effort.has_value() && !cfg3.auxiliary_model.candidates_configured);
  DSH_CHECK(!cfg3.auxiliary_tasks.contains("auto-review"));
  DSH_CHECK(cfg3.plugins.at("timeline").config.value("report_reasoning_effort", std::string{}) == "high");
  DSH_CHECK(cfg3.plugins.at("cot-translation").config.value("provider", std::string{}) == "deepseek-account");

  // 仅修改翻译限额也必须触发脏写回；恢复默认后移除新增键并重载成功。
  {
    ScopedTempDir lim_home("dsh_aux_limits_");
    lim_home.writeText("profiles/desktop/cordis.patch.yml",
                       "- id: cot-translation\n"
                       "  config:\n"
                       "    provider: llm\n");
    ConfigStore lim_cs(lim_home.path);
    auto lim_loaded = lim_cs.load();
    DSH_CHECK(lim_loaded.ok());
    auto lim_cfg = lim_loaded.value();
    lim_cfg.plugins["cot-translation"].config["llm_timeout_ms"] = 90000;
    lim_cfg.plugins["cot-translation"].config["llm_max_output_tokens"] = 4096;
    DSH_CHECK(lim_cs.save(lim_cfg).ok());
    {
      std::ifstream in(lim_cs.cordisPatchPath(), std::ios::binary);
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      DSH_CHECK(text.find("llmTimeoutMs: 90000") != std::string::npos);
      DSH_CHECK(text.find("llmMaxOutputTokens: 4096") != std::string::npos);
    }
    ConfigStore lim_cs2(lim_home.path);
    auto lim_loaded2 = lim_cs2.load();
    DSH_CHECK(lim_loaded2.ok());
    auto lim_cfg2 = lim_loaded2.value();
    DSH_CHECK(lim_cfg2.plugins.at("cot-translation").config.value("provider", std::string{}) == "llm");
    DSH_CHECK(lim_cfg2.plugins.at("cot-translation").config.value("llm_timeout_ms", 0) == 90000);
    DSH_CHECK(lim_cfg2.plugins.at("cot-translation").config.value("llm_max_output_tokens", 0) == 4096);
    lim_cfg2.plugins.at("cot-translation").config["llm_timeout_ms"] = 60000;
    lim_cfg2.plugins.at("cot-translation").config["llm_max_output_tokens"] = 8192;
    DSH_CHECK(lim_cs2.save(lim_cfg2).ok());
    {
      std::ifstream in(lim_cs2.cordisPatchPath(), std::ios::binary);
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      DSH_CHECK(text.find("llmTimeoutMs") == std::string::npos);
      DSH_CHECK(text.find("llmMaxOutputTokens") == std::string::npos);
    }
    ConfigStore lim_cs3(lim_home.path);
    auto lim_loaded3 = lim_cs3.load();
    DSH_CHECK(lim_loaded3.ok());
    const auto& lim_cfg3 = lim_loaded3.value();
    DSH_CHECK(!lim_cfg3.plugins.at("cot-translation").config.contains("llm_timeout_ms"));
    DSH_CHECK(!lim_cfg3.plugins.at("cot-translation").config.contains("llm_max_output_tokens"));
  }

  // WP2.3A compaction-basic：默认、严格校验、模型政策继承/精确路由、JSON→store→sync→读回幂等。
  {
    using compat::CompactionBasicConfig;
    using compat::CompactionModelPolicyConfig;
    using compat::CompactionToolResultLimitsConfig;
    const CompactionBasicConfig raw;
    DSH_CHECK(compat::validateCompactionBasicConfig(raw).empty());
    const auto defaults_res = compat::resolveCompactionBasicConfig(raw);
    DSH_CHECK(defaults_res.ok());
    const auto& d = defaults_res.value().defaults;
    DSH_CHECK(d.threshold_ratio == 0.9 && d.headroom_tokens == 32768 && !d.retain_tail);
    DSH_CHECK(d.retain_ratio && *d.retain_ratio == 0.16 && !d.retain_tokens.has_value());
    DSH_CHECK(d.quote_ratio == 0.16 && d.quote_tokens == 32768 && !d.quote_before_summary && !d.include_failed_tool_calls);
    DSH_CHECK(d.summarization_provider.empty() && d.summarization_model.empty());
    DSH_CHECK(d.max_tokens == 65536 && d.min_summary_tokens == 16384 && d.max_summary_omissions == 3);
    DSH_CHECK(d.summary_limit_threshold_chars == 2048 && d.summary_limit_head_chars == 1536 && d.summary_limit_tail_chars == 448);
    DSH_CHECK(d.max_pressure_failures == 3 && d.max_overflow_retries == 1);
    DSH_CHECK(defaults_res.value().auto_enabled && defaults_res.value().model_policies.empty());
    DSH_CHECK(std::string(kConfigDiagUnsupportedField) == "UNSUPPORTED_CONFIG_FIELD");
    auto hasIssue = [](const CompactionBasicConfig& c, const std::string& key) {
      for (const auto& issue : compat::validateCompactionBasicConfig(c)) if (issue.key == key) return true;
      return false;
    };
    auto bad = [&](auto mutate, const char* key) {
      auto c = raw;
      mutate(c);
      DSH_CHECK(hasIssue(c, key));
      DSH_CHECK(!compat::resolveCompactionBasicConfig(c).ok());
    };
    bad([](CompactionBasicConfig& c) { c.threshold_ratio = 0.0; }, "thresholdRatio");
    bad([](CompactionBasicConfig& c) { c.threshold_ratio = 1.01; }, "thresholdRatio");
    bad([](CompactionBasicConfig& c) { c.headroom_tokens = -1; }, "headroomTokens");
    bad([](CompactionBasicConfig& c) { c.retain_ratio = 0.0; }, "retainRatio");
    bad([](CompactionBasicConfig& c) { c.retain_tokens = -1; }, "retainTokens");
    bad([](CompactionBasicConfig& c) { c.retain_ratio = 0.2; c.retain_tokens = 5; }, "retainRatio");
    bad([](CompactionBasicConfig& c) { c.quote_ratio = 0.0; }, "quoteRatio");
    bad([](CompactionBasicConfig& c) { c.quote_tokens = -1; }, "quoteTokens");
    bad([](CompactionBasicConfig& c) { c.max_tokens = 0; }, "maxTokens");
    bad([](CompactionBasicConfig& c) { c.min_summary_tokens = 0; }, "minSummaryTokens");
    bad([](CompactionBasicConfig& c) { c.max_summary_omissions = -1; }, "maxSummaryOmissions");
    bad([](CompactionBasicConfig& c) { c.max_pressure_failures = 0; }, "maxPressureFailures");
    bad([](CompactionBasicConfig& c) { c.max_overflow_retries = -1; }, "maxOverflowRetries");
    bad([](CompactionBasicConfig& c) { CompactionToolResultLimitsConfig l; l.threshold_chars = 0; c.summary_tool_result_limits = l; }, "summaryToolResultLimits.thresholdChars");
    bad([](CompactionBasicConfig& c) { CompactionToolResultLimitsConfig l; l.head_chars = -1; c.summary_tool_result_limits = l; }, "summaryToolResultLimits.headChars");
    bad([](CompactionBasicConfig& c) { CompactionToolResultLimitsConfig l; l.tail_chars = -1; c.summary_tool_result_limits = l; }, "summaryToolResultLimits.tailChars");
    bad([](CompactionBasicConfig& c) { CompactionToolResultLimitsConfig l; l.head_chars = 2000; c.summary_tool_result_limits = l; }, "summaryToolResultLimits");
    bad([](CompactionBasicConfig& c) { c.summarization_provider = "p"; }, "summarizationModel");
    bad([](CompactionBasicConfig& c) { c.summarization_model = "m"; }, "summarizationProvider");
    bad([](CompactionBasicConfig& c) { c.summarization_provider = "p"; c.summarization_model = ""; }, "summarizationModel");
    bad([](CompactionBasicConfig& c) { c.summarization_provider = ""; c.summarization_model = "m"; }, "summarizationProvider");
    bad([](CompactionBasicConfig& c) { c.retain_tail = true; c.retain_ratio = 0.9; }, "retainRatio");
    bad([](CompactionBasicConfig& c) { c.threshold_ratio = 0.1; c.retain_tail = true; c.retain_ratio = 0.16; }, "retainRatio");
    bad([](CompactionBasicConfig& c) { c.min_summary_tokens = 70000; }, "minSummaryTokens");
    bad([](CompactionBasicConfig& c) { c.headroom_tokens = 0; }, "maxTokens");
    bad([](CompactionBasicConfig& c) { c.headroom_tokens = 4000; c.min_summary_tokens = 5000; }, "minSummaryTokens");

    CompactionBasicConfig explicit_cfg = raw;
    explicit_cfg.threshold_ratio = 0.6;
    explicit_cfg.headroom_tokens = 10000;
    explicit_cfg.retain_ratio = 0.2;
    explicit_cfg.quote_ratio = 0.1;
    explicit_cfg.quote_tokens = 1000;
    explicit_cfg.quote_before_summary = true;
    explicit_cfg.include_failed_tool_calls = true;
    explicit_cfg.summarization_provider = "deepseek-official";
    explicit_cfg.summarization_model = "deepseek-flash";
    explicit_cfg.max_tokens = 12000;
    explicit_cfg.min_summary_tokens = 5000;
    explicit_cfg.max_summary_omissions = 5;
    CompactionToolResultLimitsConfig explicit_limits;
    explicit_limits.threshold_chars = 1000;
    explicit_limits.head_chars = 500;
    explicit_limits.tail_chars = 100;
    explicit_cfg.summary_tool_result_limits = explicit_limits;
    explicit_cfg.max_pressure_failures = 4;
    explicit_cfg.max_overflow_retries = 2;
    explicit_cfg.auto_enabled = false;
    CompactionModelPolicyConfig flash_policy;
    flash_policy.provider = "deepseek-official";
    flash_policy.model = "deepseek-flash";
    flash_policy.threshold_ratio = 0.7;
    flash_policy.headroom_tokens = 2000;
    flash_policy.retain_tail = true;
    flash_policy.retain_tokens = 1000;
    flash_policy.quote_ratio = 0.2;
    flash_policy.quote_tokens = 500;
    flash_policy.quote_before_summary = false;
    flash_policy.summarization_provider = "p2";
    flash_policy.summarization_model = "m2";
    flash_policy.max_summary_omissions = 1;
    CompactionToolResultLimitsConfig flash_limits;
    flash_limits.threshold_chars = 800;
    flash_limits.tail_chars = 200;
    flash_policy.summary_tool_result_limits = flash_limits;
    flash_policy.max_pressure_failures = 1;
    flash_policy.max_overflow_retries = 0;
    explicit_cfg.model_policies.push_back(flash_policy);
    const auto explicit_res = compat::resolveCompactionBasicConfig(explicit_cfg);
    DSH_CHECK(explicit_res.ok());
    const auto& er = explicit_res.value();
    DSH_CHECK(er.defaults.threshold_ratio == 0.6 && er.defaults.headroom_tokens == 10000 &&
              er.defaults.max_tokens == 12000 && er.defaults.min_summary_tokens == 5000 &&
              er.defaults.quote_before_summary && er.defaults.include_failed_tool_calls);
    DSH_CHECK(!er.auto_enabled && er.model_policies.size() == 1);
    const auto& mp = er.model_policies[0];
    DSH_CHECK(mp.provider == "deepseek-official" && mp.model == "deepseek-flash");
    DSH_CHECK(mp.policy.threshold_ratio == 0.7 && mp.policy.headroom_tokens == 2000 && mp.policy.retain_tail);
    DSH_CHECK(mp.policy.max_tokens == 12000 && mp.policy.min_summary_tokens == 5000);  // 全局显式 maxTokens 优先于模型 headroom
    DSH_CHECK(!mp.policy.retain_ratio.has_value() && mp.policy.retain_tokens == 1000);
    DSH_CHECK(mp.policy.quote_ratio == 0.2 && mp.policy.quote_tokens == 500 && !mp.policy.quote_before_summary);
    DSH_CHECK(mp.policy.include_failed_tool_calls && mp.policy.summarization_provider == "p2" && mp.policy.summarization_model == "m2");
    DSH_CHECK(mp.policy.max_summary_omissions == 1 && mp.policy.max_pressure_failures == 1 && mp.policy.max_overflow_retries == 0);
    DSH_CHECK(mp.policy.summary_limit_threshold_chars == 800 && mp.policy.summary_limit_head_chars == 500 &&
              mp.policy.summary_limit_tail_chars == 200);
    DSH_CHECK(compat::resolveCompactionTargetPolicy(er, "deepseek-official", "deepseek-flash") == mp.policy);
    DSH_CHECK(compat::resolveCompactionTargetPolicy(er, "deepseek-official", "deepseek-v4-pro") == er.defaults);
    DSH_CHECK(compat::resolveCompactionTargetPolicy(er, "other", "deepseek-flash") == er.defaults);

    CompactionBasicConfig headroom_follow = raw;
    headroom_follow.headroom_tokens = 10000;
    CompactionModelPolicyConfig follow_policy;
    follow_policy.provider = "p";
    follow_policy.model = "m";
    follow_policy.headroom_tokens = 4000;
    headroom_follow.model_policies.push_back(follow_policy);
    const auto follow_res = compat::resolveCompactionBasicConfig(headroom_follow);
    DSH_CHECK(follow_res.ok());
    DSH_CHECK(follow_res.value().defaults.max_tokens == 10000 && follow_res.value().defaults.min_summary_tokens == 10000);
    DSH_CHECK(follow_res.value().model_policies[0].policy.max_tokens == 4000 &&
              follow_res.value().model_policies[0].policy.min_summary_tokens == 4000);

    auto bad_model_min = raw;
    bad_model_min.max_tokens = 12000;
    CompactionModelPolicyConfig bad_model_policy;
    bad_model_policy.provider = "p";
    bad_model_policy.model = "m";
    bad_model_policy.max_tokens = 5000;
    bad_model_policy.min_summary_tokens = 6000;
    bad_model_min.model_policies.push_back(bad_model_policy);
    DSH_CHECK(hasIssue(bad_model_min, "modelPolicies[0].minSummaryTokens"));
    auto bad_dup = raw;
    bad_dup.model_policies.push_back(follow_policy);
    bad_dup.model_policies.push_back(follow_policy);
    DSH_CHECK(hasIssue(bad_dup, "modelPolicies[1].provider"));
    auto bad_model_tail = raw;
    auto ratio_policy = follow_policy;
    ratio_policy.retain_tail = true;
    ratio_policy.retain_ratio = 0.9;
    bad_model_tail.model_policies.push_back(ratio_policy);
    DSH_CHECK(hasIssue(bad_model_tail, "modelPolicies[0].retainRatio"));
    auto bad_model_limit = raw;
    CompactionModelPolicyConfig bad_limit_policy;
    bad_limit_policy.provider = "p";
    bad_limit_policy.model = "m";
    CompactionToolResultLimitsConfig bad_limit;
    bad_limit.threshold_chars = 500;
    bad_limit.head_chars = 500;
    bad_limit_policy.summary_tool_result_limits = bad_limit;
    bad_model_limit.model_policies.push_back(bad_limit_policy);
    DSH_CHECK(hasIssue(bad_model_limit, "modelPolicies[0].summaryToolResultLimits"));

    ScopedTempDir comp_home("dsh_comp_cfg_");
    comp_home.writeText("profiles/desktop/cordis.patch.yml",
        "- id: compaction-basic\n"
        "  config:\n"
        "    thresholdRatio: 0.7\n"
        "    headroomTokens: 9000\n"
        "    retainTail: true\n"
        "    retainTokens: 1200\n"
        "    quoteTokens: 4096\n"
        "    quoteBeforeSummary: true\n"
        "    includeFailedToolCalls: true\n"
        "    summarizationProvider: deepseek-official\n"
        "    summarizationModel: deepseek-flash\n"
        "    maxTokens: 10000\n"
        "    minSummaryTokens: 2000\n"
        "    maxSummaryOmissions: 2\n"
        "    summaryToolResultLimits:\n"
        "      thresholdChars: 1000\n"
        "      headChars: 600\n"
        "      tailChars: 300\n"
        "    maxPressureFailures: 2\n"
        "    maxOverflowRetries: 0\n"
        "    auto: false\n"
        "    modelPolicies:\n"
        "      - provider: deepseek-official\n"
        "        model: deepseek-flash\n"
        "        quoteTokens: 2048\n"
        "        summaryToolResultLimits:\n"
        "          tailChars: 200\n"
        "- id: unknown-section\n"
        "  config:\n"
        "    foo: bar\n");
    ConfigStore comp_store(comp_home.path);
    auto comp_loaded = comp_store.load();
    DSH_CHECK(comp_loaded.ok());
    auto comp_cfg = comp_loaded.value();
    const auto& cr = comp_cfg.compaction_basic;
    DSH_CHECK(comp_cfg.compaction_basic_valid && comp_cfg.compaction_basic_error.empty());
    DSH_CHECK(cr.threshold_ratio == 0.7 && cr.headroom_tokens == 9000 && cr.retain_tail == true && cr.retain_tokens == 1200);
    DSH_CHECK(!cr.retain_ratio.has_value() && cr.quote_tokens == 4096 && cr.quote_before_summary == true && cr.include_failed_tool_calls == true);
    DSH_CHECK(cr.summarization_provider == std::optional<std::string>("deepseek-official") &&
              cr.summarization_model == std::optional<std::string>("deepseek-flash"));
    DSH_CHECK(cr.max_tokens == 10000 && cr.min_summary_tokens == 2000 && cr.max_summary_omissions == 2);
    DSH_CHECK(cr.summary_tool_result_limits && cr.summary_tool_result_limits->threshold_chars == 1000 &&
              cr.summary_tool_result_limits->head_chars == 600 && cr.summary_tool_result_limits->tail_chars == 300);
    DSH_CHECK(cr.max_pressure_failures == 2 && cr.max_overflow_retries == 0 && cr.auto_enabled == false);
    DSH_CHECK(cr.model_policies.size() == 1 && cr.model_policies[0].provider == "deepseek-official" &&
              cr.model_policies[0].model == "deepseek-flash" && cr.model_policies[0].quote_tokens == 2048);
    DSH_CHECK(cr.model_policies[0].summary_tool_result_limits && cr.model_policies[0].summary_tool_result_limits->tail_chars == 200 &&
              !cr.model_policies[0].summary_tool_result_limits->head_chars.has_value());
    DSH_CHECK(compat::validateCompactionBasicConfig(cr).empty());
    bool comp_diag = false;
    for (const auto& diag : comp_store.lastResolution().diagnostics) if (diag.path.starts_with("compaction-basic")) comp_diag = true;
    DSH_CHECK(!comp_diag);
    DSH_CHECK(comp_store.lastResolution().sourceOf("compaction-basic.thresholdRatio") != nullptr);

    comp_cfg.compaction_basic.threshold_ratio = 0.65;
    comp_cfg.compaction_basic.retain_tail = false;
    comp_cfg.compaction_basic.retain_ratio = 0.25;
    comp_cfg.compaction_basic.retain_tokens.reset();
    comp_cfg.compaction_basic.model_policies[0].quote_tokens = 3072;
    comp_cfg.compaction_basic.model_policies[0].summary_tool_result_limits->threshold_chars = 800;
    comp_cfg.compaction_basic.model_policies[0].summary_tool_result_limits->tail_chars = 150;
    comp_cfg.compaction_basic.max_summary_omissions.reset();
    DSH_CHECK(comp_store.save(comp_cfg).ok());
    {
      std::ifstream in(comp_store.cordisPatchPath(), std::ios::binary);
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      DSH_CHECK(text.find("unknown-section") != std::string::npos);
      DSH_CHECK(text.find("thresholdRatio: 0.65") != std::string::npos);
      DSH_CHECK(text.find("retainRatio: 0.25") != std::string::npos);
      DSH_CHECK(text.find("retainTokens") == std::string::npos);
      DSH_CHECK(text.find("quoteTokens: 3072") != std::string::npos);
      DSH_CHECK(text.find("autoCompactTokens") == std::string::npos);
      DSH_CHECK(text.find("compactionRetries") == std::string::npos);
    }
    ConfigStore comp_store2(comp_home.path);
    auto comp_loaded2 = comp_store2.load();
    DSH_CHECK(comp_loaded2.ok());
    const auto cr2 = comp_loaded2.value().compaction_basic;
    DSH_CHECK(cr2.threshold_ratio == 0.65 && cr2.retain_tail == false && cr2.retain_ratio == 0.25 && !cr2.retain_tokens.has_value());
    DSH_CHECK(!cr2.max_summary_omissions.has_value());
    DSH_CHECK(cr2.model_policies[0].quote_tokens == 3072 && cr2.model_policies[0].summary_tool_result_limits &&
              cr2.model_policies[0].summary_tool_result_limits->threshold_chars == 800 &&
              cr2.model_policies[0].summary_tool_result_limits->tail_chars == 150);
    comp_cfg = comp_loaded2.value();
    comp_cfg.compaction_basic = CompactionBasicConfig{};
    DSH_CHECK(comp_store2.save(comp_cfg).ok());
    ConfigStore comp_store3(comp_home.path);
    auto comp_loaded3 = comp_store3.load();
    DSH_CHECK(comp_loaded3.ok());
    DSH_CHECK(comp_loaded3.value().compaction_basic_valid && comp_loaded3.value().compaction_basic == CompactionBasicConfig{});
    {
      std::ifstream in(comp_store3.cordisPatchPath(), std::ios::binary);
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      DSH_CHECK(text.find("unknown-section") != std::string::npos);
      DSH_CHECK(text.find("thresholdRatio") == std::string::npos);
      DSH_CHECK(text.find("modelPolicies") == std::string::npos);
    }

    // 未知/退役键、类型/互斥/模型 min 错误：error 诊断带 compaction-basic.<key>，整行不生效。
    ScopedTempDir comp_bad_home("dsh_comp_bad_");
    comp_bad_home.writeText("profiles/desktop/cordis.patch.yml",
        "- id: compaction-basic\n"
        "  config:\n"
        "    thresholdRatio: 0.7\n"
        "    headroomTokens: 1234\n"
        "    compactionRetries: 2\n");
    ConfigStore comp_bad_store(comp_bad_home.path);
    auto bad_loaded = comp_bad_store.load();
    DSH_CHECK(bad_loaded.ok());
    DSH_CHECK(!bad_loaded.value().compaction_basic_valid && bad_loaded.value().compaction_basic == CompactionBasicConfig{});
    DSH_CHECK(bad_loaded.value().compaction_basic_error.find("invalid") != std::string::npos);
    DSH_CHECK(comp_bad_store.lastResolution().hasDiagnostic(kConfigDiagUnsupportedField, "compaction-basic.compactionRetries"));
    DSH_CHECK(comp_bad_store.lastResolution().sourceOf("compaction-basic.thresholdRatio") == nullptr);
    auto bad_cfg = bad_loaded.value();
    bad_cfg.language = "en";
    DSH_CHECK(comp_bad_store.save(bad_cfg).ok());
    {
      std::ifstream in(comp_bad_store.cordisPatchPath(), std::ios::binary);
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      DSH_CHECK(text.find("compactionRetries: 2") != std::string::npos);
      DSH_CHECK(text.find("thresholdRatio: 0.7") != std::string::npos);
    }
    // 保存无关字段并未修复磁盘上的未知键行：刷新后仍保持 invalid，不把默认 raw 误判为 valid。
    DSH_CHECK(!comp_bad_store.lastResolution().config.compaction_basic_valid);
    DSH_CHECK(!comp_bad_store.lastResolution().config.compaction_basic_error.empty());
    DSH_CHECK(comp_bad_store.lastResolution().sourceOf("compaction-basic.thresholdRatio") == nullptr);
    ConfigStore comp_bad_reload(comp_bad_home.path);
    auto bad_reloaded = comp_bad_reload.load();
    DSH_CHECK(bad_reloaded.ok());
    DSH_CHECK(!bad_reloaded.value().compaction_basic_valid &&
              bad_reloaded.value().compaction_basic == CompactionBasicConfig{});
    DSH_CHECK(comp_bad_reload.lastResolution().hasDiagnostic(kConfigDiagUnsupportedField, "compaction-basic.compactionRetries"));

    auto loadInvalid = [&](const std::string& patch, const std::string& code, const std::string& path) {
      ScopedTempDir home("dsh_comp_inv_");
      home.writeText("profiles/desktop/cordis.patch.yml", patch);
      ConfigStore store(home.path);
      auto loaded_inv = store.load();
      DSH_CHECK(loaded_inv.ok());
      DSH_CHECK(!loaded_inv.value().compaction_basic_valid);
      DSH_CHECK(loaded_inv.value().compaction_basic == CompactionBasicConfig{});
      DSH_CHECK(store.lastResolution().hasDiagnostic(code, path));
      DSH_CHECK(store.lastResolution().sourceOf("compaction-basic.headroomTokens") == nullptr);
    };
    loadInvalid("- id: compaction-basic\n  config:\n    headroomTokens: 1234\n    summaryToolResultLimits:\n      foo: 1\n",
                std::string(kConfigDiagUnsupportedField), "compaction-basic.summaryToolResultLimits.foo");
    loadInvalid("- id: compaction-basic\n  config:\n    headroomTokens: 1234\n    thresholdRatio: wide\n",
                std::string(kConfigDiagInvalidValue), "compaction-basic.thresholdRatio");
    loadInvalid("- id: compaction-basic\n  config:\n    headroomTokens: 1234\n    thresholdRatio: 1.5\n",
                std::string(kConfigDiagInvalidValue), "compaction-basic.thresholdRatio");
    loadInvalid("- id: compaction-basic\n  config:\n    headroomTokens: 1234\n    retainRatio: 0.2\n    retainTokens: 100\n",
                std::string(kConfigDiagInvalidValue), "compaction-basic.retainRatio");
    loadInvalid("- id: compaction-basic\n  config:\n    headroomTokens: 1234\n    retainTail: true\n    thresholdRatio: 0.5\n    retainRatio: 0.5\n",
                std::string(kConfigDiagInvalidValue), "compaction-basic.retainRatio");
    loadInvalid("- id: compaction-basic\n  config:\n    headroomTokens: 1234\n    maxTokens: 10000\n    modelPolicies:\n      - provider: p\n        model: m\n        maxTokens: 5000\n        minSummaryTokens: 6000\n",
                std::string(kConfigDiagInvalidValue), "compaction-basic.modelPolicies[0].minSummaryTokens");
    loadInvalid("- id: compaction-basic\n  config:\n    headroomTokens: 1234\n    modelPolicies:\n      - provider: p\n        model: m\n        unknownPolicyKey: 1\n",
                std::string(kConfigDiagUnsupportedField), "compaction-basic.modelPolicies[0].unknownPolicyKey");
    // disabled:true 等价插件停用：整行配置不生效，valid=false/auto=false；随后保存合法配置必须刷新 stale valid/error。
    {
      ScopedTempDir disabled_home("dsh_comp_disabled_");
      disabled_home.writeText("profiles/desktop/cordis.patch.yml",
          "- id: compaction-basic\n"
          "  disabled: true\n"
          "  config:\n"
          "    thresholdRatio: 0.7\n"
          "    headroomTokens: 9000\n");
      ConfigStore disabled_store(disabled_home.path);
      auto disabled_loaded = disabled_store.load();
      DSH_CHECK(disabled_loaded.ok());
      DSH_CHECK(!disabled_loaded.value().compaction_basic_valid);
      DSH_CHECK(disabled_loaded.value().compaction_basic == CompactionBasicConfig{});
      DSH_CHECK(disabled_loaded.value().compaction_basic_error.find("disabled") != std::string::npos);
      DSH_CHECK(disabled_store.lastResolution().sourceOf("compaction-basic.thresholdRatio") == nullptr);
    }

    // 从非法取值行修成合法 raw 后保存：valid/error 瞬态字段保持加载时的陈旧值，save 必须按写后配置刷新
    // last_resolution_ / shared_baseline_，重新载入也应恢复 valid=true 且无旧 error。
    {
      ScopedTempDir fixed_home("dsh_comp_save_refresh_");
      fixed_home.writeText("profiles/desktop/cordis.patch.yml",
          "- id: compaction-basic\n"
          "  config:\n"
          "    thresholdRatio: wide\n"
          "    headroomTokens: 1234\n");
      ConfigStore fixed_store(fixed_home.path);
      auto refresh_bad_loaded = fixed_store.load();
      DSH_CHECK(refresh_bad_loaded.ok());
      DSH_CHECK(!refresh_bad_loaded.value().compaction_basic_valid);
      DSH_CHECK(!refresh_bad_loaded.value().compaction_basic_error.empty());
      auto fixed_cfg = refresh_bad_loaded.value();
      fixed_cfg.compaction_basic.threshold_ratio = 0.72;
      fixed_cfg.compaction_basic.headroom_tokens = 9100;
      // 调用方保留 stale valid=false/error；save 必须重新校验写后的 raw 配置。
      DSH_CHECK(!fixed_cfg.compaction_basic_valid && !fixed_cfg.compaction_basic_error.empty());
      DSH_CHECK(fixed_store.save(fixed_cfg).ok());
      const auto fixed_res = fixed_store.lastResolution();
      DSH_CHECK(fixed_res.config.compaction_basic_valid && fixed_res.config.compaction_basic_error.empty());
      DSH_CHECK(fixed_res.config.compaction_basic.threshold_ratio == 0.72 &&
                fixed_res.config.compaction_basic.headroom_tokens == 9100);
      ConfigStore fixed_reload(fixed_home.path);
      auto fixed_loaded = fixed_reload.load();
      DSH_CHECK(fixed_loaded.ok());
      DSH_CHECK(fixed_loaded.value().compaction_basic_valid && fixed_loaded.value().compaction_basic_error.empty());
      DSH_CHECK(fixed_loaded.value().compaction_basic.threshold_ratio == 0.72 &&
                fixed_loaded.value().compaction_basic.headroom_tokens == 9100);
      DSH_CHECK(fixed_reload.lastResolution().sourceOf("compaction-basic.thresholdRatio") != nullptr);
    }

    // base 合法 + overlay/home 非法、未知键或 !!js：粘性 taint 清零整行，不部分生效、无残留 sources。
    auto stickyInvalid = [&](const std::string& overlay, const std::string& code, const std::string& path) {
      ScopedTempDir home("dsh_comp_sticky_");
      home.writeText("profiles/desktop/cordis.patch.yml",
          "- id: compaction-basic\n"
          "  config:\n"
          "    thresholdRatio: 0.7\n"
          "    headroomTokens: 9000\n");
      home.writeText("cordis.patch.yml", overlay);
      ConfigStore store(home.path);
      auto loaded_sticky = store.load();
      DSH_CHECK(loaded_sticky.ok());
      DSH_CHECK(!loaded_sticky.value().compaction_basic_valid);
      DSH_CHECK(loaded_sticky.value().compaction_basic == CompactionBasicConfig{});
      DSH_CHECK(loaded_sticky.value().compaction_basic_error.find("invalid") != std::string::npos ||
                loaded_sticky.value().compaction_basic_error.find("disabled") != std::string::npos);
      DSH_CHECK(store.lastResolution().hasDiagnostic(code, path));
      DSH_CHECK(store.lastResolution().sourceOf("compaction-basic.thresholdRatio") == nullptr);
      DSH_CHECK(store.lastResolution().sourceOf("compaction-basic.headroomTokens") == nullptr);
    };
    stickyInvalid("- id: compaction-basic\n  config:\n    compactionRetries: 2\n",
                  std::string(kConfigDiagUnsupportedField), "compaction-basic.compactionRetries");
    stickyInvalid("- id: compaction-basic\n  config:\n    thresholdRatio: 1.5\n",
                  std::string(kConfigDiagInvalidValue), "compaction-basic.thresholdRatio");
    stickyInvalid("- id: compaction-basic\n  config:\n    thresholdRatio: !!js 0.7\n",
                  std::string(kConfigDiagUnsupportedJs), "compaction-basic.thresholdRatio");
  }


  // 请求级总时限：GenerateRequest.total_timeout_ms 原样落到 HTTP 传输层（与提供方 timeoutMs 取更紧者），idle 不舍入。
  {
    ScopedEnvVar key_env("DEEPSEEK_API_KEY", "test-key-for-timeout-capture");
    ScopedTempDir timeout_home("dsh_aux_timeout_");
    auto timeout_creds = std::make_shared<CredentialStore>(timeout_home.path);
    auto http = std::make_shared<TimeoutCaptureTransport>();
    ProviderRegistry timeout_registry(http, timeout_creds);
    auto provider = timeout_registry.find("deepseek-official");
    DSH_CHECK(provider != nullptr);
    if (provider) {
      auto req = makeSimpleReq("deepseek-flash", "off");
      req.idle_timeout_ms = 7000;
      req.total_timeout_ms = 9000;
      req.disable_internal_retry = true;
      auto res = provider->generateStream(req, [](const StreamChunk&) {}, std::stop_token{});
      DSH_CHECK(!res.ok());
      DSH_CHECK(http->calls == 1);
      DSH_CHECK(http->seen_total_timeout_ms == 9000);
      DSH_CHECK(http->seen_idle_timeout_ms == 7000);
    }
  }

  // 设置页行级 revision：锁内读-比-写-重读；单行编辑不影响其他行，冲突不落盘，恢复默认值省略。
  {
    DSH_CHECK(findAuxiliaryTaskDescriptor("session-title")->owner_plugin == "session-titles");
    DSH_CHECK(findAuxiliaryTaskDescriptor("timeline-report")->owner_plugin == "timeline");
    DSH_CHECK(findAuxiliaryTaskDescriptor("translation")->owner_plugin == "cot-translation");
    DSH_CHECK(findAuxiliaryTaskDescriptor("auto-review")->owner_plugin == "auto-review");

    ScopedTempDir ui_home("dsh_aux_ui_");
    ui_home.writeText(
        "profiles/desktop/cordis.patch.yml",
        "- id: auxiliary-model\n"
        "  config:\n"
        "    unknownKey: keep-me\n"
        "    candidates:\n"
        "      - provider: deepseek-account\n"
        "        model: deepseek-flash\n"
        "- id: auxiliary-model-auto-review\n"
        "  config:\n"
        "    model: primary\n"
        "    reasoningEffort: low\n"
        "- id: auxiliary-model-translation\n"
        "  config:\n"
        "    model: auxiliary\n"
        "- id: unknown-section\n"
        "  config:\n"
        "    foo: bar\n");
    ConfigStore ui_cs(ui_home.path);
    DSH_CHECK(ui_cs.load().ok());
    const auto initial = ui_cs.auxiliaryRowsSnapshot();
    DSH_CHECK(initial.shared_revision.size() == 64);
    DSH_CHECK(initial.task_revisions.contains("auto-review"));
    DSH_CHECK(initial.task_revisions.contains("translation"));
    const std::string initial_review_rev = initial.task_revisions.at("auto-review");
    const std::string initial_translation_rev = initial.task_revisions.at("translation");

    AuxiliaryRowEdit shared_edit;
    shared_edit.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Exact, "deepseek-official", "deepseek-flash"};
    shared_edit.clear_reasoning_effort = true;
    auto shared_write = ui_cs.mutateAuxiliaryRow("auxiliary-model", shared_edit, initial.shared_revision);
    DSH_CHECK(shared_write.ok());
    if (shared_write.ok()) {
      DSH_CHECK(shared_write.value().row.model.kind == AuxiliaryModelChoiceKind::Exact &&
                shared_write.value().row.model.provider == "deepseek-official" &&
                shared_write.value().row.model.model == "deepseek-flash" &&
                !shared_write.value().row.reasoning_effort.has_value());
      DSH_CHECK(shared_write.value().row.revision != initial.shared_revision);
    }
    const auto after_shared = ui_cs.auxiliaryRowsSnapshot();
    DSH_CHECK(after_shared.shared_revision != initial.shared_revision);
    DSH_CHECK(after_shared.task_revisions.at("auto-review") == initial_review_rev);
    DSH_CHECK(after_shared.task_revisions.at("translation") == initial_translation_rev);

    std::string file_before_conflict;
    {
      std::ifstream in(ui_cs.cordisPatchPath(), std::ios::binary);
      file_before_conflict.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }
    AuxiliaryRowEdit conflict_edit;
    conflict_edit.reasoning_effort = "low";
    auto conflict = ui_cs.mutateAuxiliaryRow("auxiliary-model", conflict_edit, initial.shared_revision);
    DSH_CHECK(!conflict.ok() && conflict.error().code == "CONFLICT");
    {
      std::ifstream in(ui_cs.cordisPatchPath(), std::ios::binary);
      const std::string file_after_conflict((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      DSH_CHECK(file_after_conflict == file_before_conflict);
    }
    DSH_CHECK(ui_cs.auxiliaryRowsSnapshot().shared_revision == after_shared.shared_revision);

    // 换模型必须同时清掉该行等级；只改等级保留模型。
    AuxiliaryRowEdit review_model;
    review_model.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Auxiliary, {}, {}};
    review_model.clear_reasoning_effort = true;
    auto review_write = ui_cs.mutateAuxiliaryRow("auxiliary-model-auto-review", review_model, initial_review_rev);
    DSH_CHECK(review_write.ok());
    if (review_write.ok()) {
      DSH_CHECK(review_write.value().row.model.kind == AuxiliaryModelChoiceKind::Auxiliary);
      DSH_CHECK(!review_write.value().row.reasoning_effort.has_value());
      DSH_CHECK(review_write.value().row.revision != initial_review_rev);
      DSH_CHECK(review_write.value().settings.shared.model.kind == AuxiliaryModelChoiceKind::Exact);
    }
    const std::string review_model_rev = review_write.value().row.revision;
    DSH_CHECK(ui_cs.auxiliaryRowsSnapshot().shared_revision == after_shared.shared_revision);
    DSH_CHECK(ui_cs.auxiliaryRowsSnapshot().task_revisions.at("translation") == initial_translation_rev);

    AuxiliaryRowEdit review_effort;
    review_effort.reasoning_effort = "high";
    auto effort_write = ui_cs.mutateAuxiliaryRow("auxiliary-model-auto-review", review_effort, review_model_rev);
    DSH_CHECK(effort_write.ok());
    if (effort_write.ok()) {
      DSH_CHECK(effort_write.value().row.model.kind == AuxiliaryModelChoiceKind::Auxiliary);
      DSH_CHECK(effort_write.value().row.reasoning_effort == std::optional<std::string>("high"));
    }
    const std::string review_effort_rev = effort_write.value().row.revision;

    // 只改模型（未显式写 clear）也应自动清等级，防止旧等级约束新模型。
    AuxiliaryRowEdit review_to_primary;
    review_to_primary.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Primary, {}, {}};
    auto primary_write = ui_cs.mutateAuxiliaryRow("auxiliary-model-auto-review", review_to_primary, review_effort_rev);
    DSH_CHECK(primary_write.ok());
    if (primary_write.ok()) {
      DSH_CHECK(primary_write.value().row.model.kind == AuxiliaryModelChoiceKind::Primary);
      DSH_CHECK(!primary_write.value().row.reasoning_effort.has_value());
    }
    const std::string review_primary_rev = primary_write.value().row.revision;

    AuxiliaryRowEdit reset_task;
    reset_task.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Default, {}, {}};
    reset_task.clear_reasoning_effort = true;
    auto reset_write = ui_cs.mutateAuxiliaryRow("auxiliary-model-auto-review", reset_task, review_primary_rev);
    DSH_CHECK(reset_write.ok());
    if (reset_write.ok()) {
      DSH_CHECK(reset_write.value().row.model.kind == AuxiliaryModelChoiceKind::Default);
      DSH_CHECK(!reset_write.value().row.reasoning_effort.has_value());
      DSH_CHECK(!reset_write.value().settings.tasks.contains("auto-review"));
      DSH_CHECK(reset_write.value().row.revision ==
                auxiliaryRowRevision("auxiliary-model-auto-review", reset_write.value().settings.shared, nullptr));
    }

    // 共享行恢复 Automatic：model/reasoningEffort 默认值省略，candidates 与未知键保留。
    const auto before_auto = ui_cs.auxiliaryRowsSnapshot();
    AuxiliaryRowEdit shared_automatic;
    shared_automatic.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Automatic, {}, {}};
    shared_automatic.clear_reasoning_effort = true;
    auto automatic_write = ui_cs.mutateAuxiliaryRow("auxiliary-model", shared_automatic, before_auto.shared_revision);
    DSH_CHECK(automatic_write.ok());
    if (automatic_write.ok()) {
      DSH_CHECK(automatic_write.value().row.model.kind == AuxiliaryModelChoiceKind::Automatic);
      DSH_CHECK(!automatic_write.value().row.reasoning_effort.has_value());
      DSH_CHECK(automatic_write.value().row.revision == initial.shared_revision);
      DSH_CHECK(automatic_write.value().settings.shared.candidates_configured &&
                automatic_write.value().settings.shared.candidates.size() == 1 &&
                automatic_write.value().settings.shared.candidates[0].provider == "deepseek-account");
    }
    {
      std::ifstream in(ui_cs.cordisPatchPath(), std::ios::binary);
      const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      DSH_CHECK(text.find("model: automatic") == std::string::npos);
      DSH_CHECK(text.find("unknownKey: keep-me") != std::string::npos);
      DSH_CHECK(text.find("unknown-section") != std::string::npos);
      DSH_CHECK(text.find("deepseek-account") != std::string::npos);
      DSH_CHECK(text.find("reasoningEffort") == std::string::npos);
    }

    // 校验失败返回拒绝文案，不接触文件；重新加载后的视图与 revision 保持一致。
    AuxiliaryRowEdit invalid_review;
    invalid_review.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Automatic, {}, {}};
    auto invalid = ui_cs.mutateAuxiliaryRow("auxiliary-model-auto-review", invalid_review,
                                            ui_cs.auxiliaryRowsSnapshot().task_revisions.contains("auto-review")
                                                ? ui_cs.auxiliaryRowsSnapshot().task_revisions.at("auto-review")
                                                : std::string());
    DSH_CHECK(!invalid.ok() && invalid.error().code == "INVALID_AUXILIARY_EDIT");
    ConfigStore ui_cs_reloaded(ui_home.path);
    DSH_CHECK(ui_cs_reloaded.load().ok());
    const auto final_rows = ui_cs.auxiliaryRowsSnapshot();
    const auto reloaded_rows = ui_cs_reloaded.auxiliaryRowsSnapshot();
    DSH_CHECK(reloaded_rows.shared_revision == final_rows.shared_revision);
    DSH_CHECK(reloaded_rows.settings.shared.model.kind == AuxiliaryModelChoiceKind::Automatic);
    DSH_CHECK(!reloaded_rows.settings.tasks.contains("auto-review"));
    DSH_CHECK(reloaded_rows.settings.tasks.at("translation").model.kind == AuxiliaryModelChoiceKind::Auxiliary);
  }
}
// 7) HTTP 共同层 fitted output cap：真实请求副本调低、原 selection 不变、finish_max_tokens 仅在调低后回传。
void testHttpFittedOutputCapAcrossProtocols() {
  using namespace dsh::test;
  using namespace dsh::compat;
  ScopedEnvVar cap_key("DSH_HTTP_CAP_KEY", "test-key-for-http-cap");
  ScopedTempDir cap_home("dsh_http_cap_");
  auto creds = std::make_shared<CredentialStore>(cap_home.path);
  auto transport = std::make_shared<CapCaptureTransport>();

  auto make_provider = [&](std::string protocol, std::string base_url, std::string thinking_format) {
    ModelRouteProfile profile;
    profile.provider_id = "http-cap";
    profile.display_name = "HTTP cap test";
    profile.protocol = std::move(protocol);
    profile.api_explicit = true;
    profile.base_url = std::move(base_url);
    profile.api_key_env = "DSH_HTTP_CAP_KEY";
    profile.thinking_format = std::move(thinking_format);
    ModelDefinition model;
    model.id = "cap-model";
    model.name = "Cap Model";
    model.context_window = 20000;
    model.max_tokens = 4096;
    profile.models.push_back(model);
    return detail::createHttpLlmProvider(std::move(profile), transport, creds);
  };
  auto body_cap = [](const nlohmann::json& body) -> int {
    if (body.contains("max_tokens") && body["max_tokens"].is_number_integer()) {
      return body["max_tokens"].get<int>();
    }
    if (body.contains("max_completion_tokens") && body["max_completion_tokens"].is_number_integer()) {
      return body["max_completion_tokens"].get<int>();
    }
    return -1;
  };
  struct FinishCapture {
    std::string reason;
    std::optional<int64_t> max_tokens;
    int count = 0;
  };
  auto make_finish_callback = [](FinishCapture& out) {
    return [&out](const StreamChunk& chunk) {
      if (chunk.kind == StreamChunk::Kind::FinishReason) {
        out.reason = chunk.finish_reason;
        out.max_tokens = chunk.finish_max_tokens;
        ++out.count;
      }
    };
  };

  const std::string deepseek_sse =
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"ok\"}}\n\n"
      "event: message_delta\n"
      "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"max_tokens\"}}\n\n";
  const std::string openai_sse =
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,\"delta\":{\"content\":\"ok\"},\"finish_reason\":null}]}\n\n"
      "data: {\"id\":\"c1\",\"object\":\"chat.completion.chunk\",\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"length\"}]}\n\n"
      "data: [DONE]\n\n";

  auto deepseek = make_provider("deepseek-messages", "https://api.deepseek.com/anthropic", "deepseek");
  auto openai = make_provider("openai-completions", "https://cap.example.test/v1", "");

  GenerateRequest large = makeSimpleReq("cap-model", "off");
  large.selection.provider = "http-cap";
  large.selection.max_tokens = 4096;
  int attempt_started_calls = 0;
  large.on_attempt_started = [&]() { ++attempt_started_calls; };
  large.messages.push_back({Message::Role::User, {}, nullptr, {{ContentBlock::Type::Text, std::string(60000, 'a')}}});
  const int64_t input_tokens = estimateRequestInputTokens(large);
  const int64_t expected_cap = fittedRequestCap(4096, 20000, input_tokens);
  DSH_CHECK(expected_cap < 4096 && expected_cap >= 1024);

  // DeepSeek Messages 普通请求：发 wire 的副本调低；原 selection 不变；length 类 finish 回传调低后的 cap。
  transport->response_body = deepseek_sse;
  FinishCapture ds_finish;
  auto ds_res = deepseek->generateStream(large, make_finish_callback(ds_finish), std::stop_token{});
  DSH_CHECK(ds_res.ok());
  DSH_CHECK(transport->bodies.size() == 1);
  DSH_CHECK(body_cap(transport->bodies.back()) == expected_cap);
  DSH_CHECK(large.selection.max_tokens == 4096);
  DSH_CHECK(ds_finish.count == 1);
  DSH_CHECK(ds_finish.reason == "max_tokens");
  DSH_CHECK(ds_finish.max_tokens.has_value() && *ds_finish.max_tokens == expected_cap);
  DSH_CHECK(attempt_started_calls == 1);

  // compaction 摘要请求同样经过共同层，不能被摘要 cap 绕过。
  GenerateRequest compact_req = large;
  compact_req.deepseek_ext.is_compact = true;
  transport->bodies.clear();
  FinishCapture summary_finish;
  auto summary_res = deepseek->generateStream(compact_req, make_finish_callback(summary_finish), std::stop_token{});
  DSH_CHECK(summary_res.ok());
  DSH_CHECK(transport->bodies.size() == 1 && body_cap(transport->bodies.back()) == expected_cap);
  DSH_CHECK(summary_finish.count == 1 && summary_finish.max_tokens.has_value() &&
            *summary_finish.max_tokens == expected_cap);
  DSH_CHECK(compact_req.selection.max_tokens == 4096);
  DSH_CHECK(attempt_started_calls == 2);

  // 未调低（拟合值仍为配置值）：finish max_tokens 不携带 provider 调低标记。
  GenerateRequest small = makeSimpleReq("cap-model", "off");
  small.selection.provider = "http-cap";
  small.selection.max_tokens = 4096;
  DSH_CHECK(fittedRequestCap(4096, 20000, estimateRequestInputTokens(small)) == 4096);
  transport->bodies.clear();
  FinishCapture small_finish;
  auto small_res = deepseek->generateStream(small, make_finish_callback(small_finish), std::stop_token{});
  DSH_CHECK(small_res.ok());
  DSH_CHECK(transport->bodies.size() == 1 && body_cap(transport->bodies.back()) == 4096);
  DSH_CHECK(small_finish.count == 1 && small_finish.reason == "max_tokens" && !small_finish.max_tokens.has_value());

  // 配置的 max_tokens 低于 1024 不抬升；拟合值不低于配置值时不下调、不标记。
  small.selection.max_tokens = 512;
  DSH_CHECK(fittedRequestCap(512, 20000, estimateRequestInputTokens(small)) == 512);
  transport->bodies.clear();
  FinishCapture low_finish;
  auto low_res = deepseek->generateStream(small, make_finish_callback(low_finish), std::stop_token{});
  DSH_CHECK(low_res.ok());
  DSH_CHECK(transport->bodies.size() == 1 && body_cap(transport->bodies.back()) == 512);
  DSH_CHECK(low_finish.count == 1 && !low_finish.max_tokens.has_value());

  // 另一个协议（OpenAI Chat Completions）走同一共同层：副本 max_tokens 被调低，finish 标记同一 cap。
  transport->bodies.clear();
  transport->response_body = openai_sse;
  FinishCapture oa_finish;
  auto oa_res = openai->generateStream(large, make_finish_callback(oa_finish), std::stop_token{});
  DSH_CHECK(oa_res.ok());
  DSH_CHECK(transport->bodies.size() == 1 && body_cap(transport->bodies.back()) == expected_cap);
  DSH_CHECK(large.selection.max_tokens == 4096);
  DSH_CHECK(oa_finish.count == 1 && oa_finish.reason == "length");
  DSH_CHECK(oa_finish.max_tokens.has_value() && *oa_finish.max_tokens == expected_cap);
  DSH_CHECK(attempt_started_calls == 3);

  // 协议预检失败尚未进入推理传输：不回调 on_attempt_started，不产生请求体，直接返回 UNSUPPORTED_PROTOCOL。
  auto unsupported = make_provider("unsupported-test-protocol", "https://cap.example.test/v1", "");
  GenerateRequest preflight = makeSimpleReq("cap-model", "off");
  preflight.selection.provider = "http-cap";
  int preflight_started = 0;
  preflight.on_attempt_started = [&]() { ++preflight_started; };
  transport->bodies.clear();
  const int calls_before = transport->calls;
  transport->response_body = deepseek_sse;
  FinishCapture preflight_finish;
  auto preflight_res = unsupported->generateStream(preflight, make_finish_callback(preflight_finish), std::stop_token{});
  DSH_CHECK(!preflight_res.ok() && preflight_res.error().code == "UNSUPPORTED_PROTOCOL");
  DSH_CHECK(preflight_started == 0 && transport->calls == calls_before && transport->bodies.empty() &&
            preflight_finish.count == 0);
}
}  // namespace

int main() {
  dsh::test::initConsoleUtf8();
  DSH_RUN_CASE("ReasoningWireSpec 4-step matrix", testReasoningWireSpecMatrix);
  DSH_RUN_CASE("Five protocol reasoning serializers", testFiveProtocolSerializers);
  DSH_RUN_CASE("Unified RetryPolicy::shouldRetry", testUnifiedRetryPolicy);
  DSH_RUN_CASE("Official DeepSeek URL & OpenRouter cache control", testRouteHelpers);
  DSH_RUN_CASE("pi-ai 1.12 catalog, Gemini compat, schema retry", testPiAi112CatalogAndCompat);
  DSH_RUN_CASE("Auxiliary model selector, preview, effort and config", testAuxiliaryModelSelectionAndConfig);
  DSH_RUN_CASE("HTTP fitted output cap & finish maxTokens across protocols", testHttpFittedOutputCapAcrossProtocols);
  return dsh::test::finishAndReturn("dsh_llm_reasoning_retry_tests");
}
