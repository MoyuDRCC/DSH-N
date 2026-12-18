#pragma once

#include "base/result.h"
#include "compat/config_store.h"
#include "llm/provider.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::llm::detail {

// 统一的推理档位线缆语义：由路由层一次解析完毕，各协议序列化器无歧义执行
struct ReasoningWireSpec {
  enum class Mode : uint8_t {
    Omit = 0,     // 不下发推理/思考控制字段（模型禁用推理，或常驻推理模型未声明 off 档位）
    Disable = 1,  // 显式关闭推理（thinking.disabled / effort="none" / thinkingBudget=0 等）
    Enable = 2,   // 显式开启推理（携带规范档位与可选映射值）
  };
  Mode mode = Mode::Omit;
  std::string canonical_effort;  // 规范档位："off" | "minimal" | "low" | "medium" | "high" | "xhigh" | "max"
  std::string wire_effort;       // 映射后的线缆值（Disable 模式下可能为空或自定义如 "none"/"minimal"/"0"）
};

bool eqAsciiIgnoreCase(std::string_view a, std::string_view b) noexcept;
bool isBooleanThinkingFormat(std::string_view fmt) noexcept;

// 根据模型定义与请求档位一次解析出线缆语义，确保 "" 与 "off" 及所有协议行为一致
ReasoningWireSpec resolveReasoningWireSpec(std::string_view protocol,
                                           std::string_view effective_thinking_format,
                                           const compat::ModelDefinition* mdef,
                                           std::string_view req_effort);

// 兼容公开静态序列化辅助函数（供单测与离线诊断直接调用）
ReasoningWireSpec makeLegacyReasoningSpec(std::string_view req_effort,
                                          std::string_view wire_effort,
                                          bool can_disable_reasoning,
                                          bool disable_on_empty = false);

// 解析 OpenAI Chat Completions 路由实际使用的 thinking_format（显式配置优先，否则按官方域名推断）
std::string resolveEffectiveThinkingFormat(const compat::ModelRouteProfile& profile,
                                           std::string_view endpoint,
                                           bool model_disables_reasoning);

// 归一化不同协议的完整流式推理端点 URL
std::string resolveRouteEndpoint(const compat::ModelRouteProfile& profile,
                                 std::string_view model_id);

// 校验 URL 是否为受信任的官方 HTTPS DeepSeek 域名（供 sessionLogSlice 增量上传门控）
bool isOfficialDeepSeekHttpsUrl(std::string_view url) noexcept;

// 为 OpenRouter 路由下的 Anthropic 模型自动附加三段 cache_control 断点
void applyOpenRouterAnthropicCacheControl(nlohmann::json& body_json);

// HTTP / 传输错误分类、清洗与重试退避辅助
Error classifyHttpError(int status_code, std::string_view body, std::string_view retry_after_hdr = {});
Error normalizeTransportError(Error err);
int64_t applySymmetricJitter(int64_t delay_ms, double jitter_ratio);
bool sleepInterruptible(int64_t total_ms, std::stop_token stop);

}  // namespace dsh::llm::detail
