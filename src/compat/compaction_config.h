#pragma once

#include "base/result.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

// cordis.patch.yml 的 compaction-basic 行（原始可选键，未填=继承/默认）。
struct CompactionToolResultLimitsConfig {
  std::optional<int64_t> threshold_chars;
  std::optional<int64_t> head_chars;
  std::optional<int64_t> tail_chars;
  bool operator==(const CompactionToolResultLimitsConfig&) const = default;
};

struct CompactionPolicyConfig {
  std::optional<double> threshold_ratio;
  std::optional<int64_t> headroom_tokens;
  std::optional<bool> retain_tail;
  std::optional<double> retain_ratio;
  std::optional<int64_t> retain_tokens;
  std::optional<double> quote_ratio;
  std::optional<int64_t> quote_tokens;
  std::optional<bool> quote_before_summary;
  std::optional<bool> include_failed_tool_calls;
  std::optional<std::string> summarization_provider;
  std::optional<std::string> summarization_model;
  std::optional<int64_t> max_tokens;
  std::optional<int64_t> min_summary_tokens;
  std::optional<int64_t> max_summary_omissions;
  std::optional<CompactionToolResultLimitsConfig> summary_tool_result_limits;
  std::optional<int64_t> max_pressure_failures;
  std::optional<int64_t> max_overflow_retries;
  bool operator==(const CompactionPolicyConfig&) const = default;
};

struct CompactionModelPolicyConfig : CompactionPolicyConfig {
  std::string provider;
  std::string model;
  bool operator==(const CompactionModelPolicyConfig&) const = default;
};

struct CompactionBasicConfig : CompactionPolicyConfig {
  std::vector<CompactionModelPolicyConfig> model_policies;
  std::optional<bool> auto_enabled;
  bool operator==(const CompactionBasicConfig&) const = default;
};

// 解析后的政策字段（与上游 ResolvedPolicyFields 对齐）。
struct ResolvedCompactionPolicy {
  double threshold_ratio = 0.8;
  int64_t headroom_tokens = 65'536;
  bool retain_tail = false;
  std::optional<double> retain_ratio;  // retainTokens 与 retainRatio 恰有一个有效
  std::optional<int64_t> retain_tokens;
  double quote_ratio = 0.16;
  int64_t quote_tokens = 32'768;
  bool quote_before_summary = false;
  bool include_failed_tool_calls = false;
  std::string summarization_provider;
  std::string summarization_model;
  int64_t max_tokens = 65'536;
  int64_t min_summary_tokens = 16'384;
  int64_t max_summary_omissions = 3;
  int64_t summary_limit_threshold_chars = 2048;
  int64_t summary_limit_head_chars = 1536;
  int64_t summary_limit_tail_chars = 448;
  int64_t max_pressure_failures = 3;
  int64_t max_overflow_retries = 1;
  bool operator==(const ResolvedCompactionPolicy&) const = default;
};

struct ResolvedCompactionModelPolicy {
  std::string provider;
  std::string model;
  ResolvedCompactionPolicy policy;  // 已与全局合并后的完整政策
  bool operator==(const ResolvedCompactionModelPolicy&) const = default;
};

struct ResolvedCompactionConfig {
  ResolvedCompactionPolicy defaults;
  std::vector<ResolvedCompactionModelPolicy> model_policies;
  bool auto_enabled = true;
};

struct CompactionConfigIssue {
  std::string key;      // 相对 compaction-basic 的路径，如 modelPolicies[0].minSummaryTokens
  std::string message;
};

// 严格校验（未知/类型/范围/互斥/继承后 minSummaryTokens 与摘要限额）；纯函数。
std::vector<CompactionConfigIssue> validateCompactionBasicConfig(const CompactionBasicConfig& raw);

// 将已校验原始配置解析为完整默认值 + 模型覆盖的合并政策；纯函数。
Result<ResolvedCompactionConfig> resolveCompactionBasicConfig(const CompactionBasicConfig& raw);

// 按精确 provider/model 选政策；无匹配返回全局默认（纯函数）。
ResolvedCompactionPolicy resolveCompactionTargetPolicy(const ResolvedCompactionConfig& resolved,
                                                       std::string_view provider,
                                                       std::string_view model);

}  // namespace dsh::compat