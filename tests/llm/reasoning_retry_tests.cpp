#include "common/test_harness.h"

#include "llm/protocol_wire.h"
#include "llm/provider.h"
#include "llm/provider_catalog.h"
#include "llm/provider_route_utils.h"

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

// 5) pi-ai 1.11 目录：Google compat 声明、删除/新增模型、modelOverrides 诊断与 Gemini/Claude 线缆行为
void testPiAi111CatalogAndCompat() {
  const auto& catalog = builtinProviderCatalog();
  size_t model_total = 0;
  for (const auto& provider : catalog) model_total += provider.models.size();
  DSH_CHECK(catalog.size() == 44);
  DSH_CHECK(model_total == 1752);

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
    // 旧入口按 pi-ai 1.11 的 ID 回退：Gemini 3 仍走 thinkingLevel；2.5-pro 关闭走 budget 0。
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
}  // namespace

int main() {
  dsh::test::initConsoleUtf8();
  DSH_RUN_CASE("ReasoningWireSpec 4-step matrix", testReasoningWireSpecMatrix);
  DSH_RUN_CASE("Five protocol reasoning serializers", testFiveProtocolSerializers);
  DSH_RUN_CASE("Unified RetryPolicy::shouldRetry", testUnifiedRetryPolicy);
  DSH_RUN_CASE("Official DeepSeek URL & OpenRouter cache control", testRouteHelpers);
  DSH_RUN_CASE("pi-ai 1.11 catalog, Gemini compat, schema retry", testPiAi111CatalogAndCompat);
  return dsh::test::finishAndReturn("dsh_llm_reasoning_retry_tests");
}
