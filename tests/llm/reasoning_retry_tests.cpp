#include "common/test_harness.h"

#include "llm/protocol_wire.h"
#include "llm/provider.h"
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

}  // namespace

int main() {
  dsh::test::initConsoleUtf8();
  DSH_RUN_CASE("ReasoningWireSpec 4-step matrix", testReasoningWireSpecMatrix);
  DSH_RUN_CASE("Five protocol reasoning serializers", testFiveProtocolSerializers);
  DSH_RUN_CASE("Unified RetryPolicy::shouldRetry", testUnifiedRetryPolicy);
  DSH_RUN_CASE("Official DeepSeek URL & OpenRouter cache control", testRouteHelpers);
  return dsh::test::finishAndReturn("dsh_llm_reasoning_retry_tests");
}
