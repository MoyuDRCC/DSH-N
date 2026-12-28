#include "compat/compaction_config.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace dsh::compat {
namespace {

constexpr int64_t kDefaultHeadroom = 32'768;
constexpr double kDefaultThresholdRatio = 0.9;
constexpr int64_t kDefaultSummaryTokens = 65'536;
constexpr double kDefaultRetainRatio = 0.16;
constexpr double kDefaultQuoteRatio = 0.16;
constexpr int64_t kDefaultQuoteTokens = 32'768;
constexpr int64_t kDefaultMinSummaryTokens = 16'384;
constexpr int64_t kDefaultLimitThreshold = 2048;
constexpr int64_t kDefaultLimitHead = 1536;
constexpr int64_t kDefaultLimitTail = 448;
constexpr int64_t kPruneMarkerChars = 39;

struct LimitsValues {
  int64_t threshold = kDefaultLimitThreshold;
  int64_t head = kDefaultLimitHead;
  int64_t tail = kDefaultLimitTail;
};

void addIssue(std::vector<CompactionConfigIssue>& out, const std::string& key, std::string message) {
  for (const auto& x : out) if (x.key == key && x.message == message) return;
  out.push_back({key, std::move(message)});
}

bool validRatio(double v) { return std::isfinite(v) && v > 0.0 && v <= 1.0; }

void validatePolicy(const CompactionPolicyConfig& p, const std::string& prefix,
                    std::vector<CompactionConfigIssue>& issues) {
  auto bad = [&](const char* key, std::string detail) {
    addIssue(issues, prefix + key, detail);
  };
  if (p.threshold_ratio && !validRatio(*p.threshold_ratio)) bad("thresholdRatio", "must be a number in (0, 1]");
  if (p.headroom_tokens && *p.headroom_tokens < 0) bad("headroomTokens", "must be a non-negative integer");
  if (p.retain_ratio && !validRatio(*p.retain_ratio)) bad("retainRatio", "must be a number in (0, 1]");
  if (p.retain_tokens && *p.retain_tokens < 0) bad("retainTokens", "must be a non-negative integer");
  if (p.quote_ratio && !validRatio(*p.quote_ratio)) bad("quoteRatio", "must be a number in (0, 1]");
  if (p.quote_tokens && *p.quote_tokens < 0) bad("quoteTokens", "must be a non-negative integer");
  if (p.max_tokens && *p.max_tokens <= 0) bad("maxTokens", "must be a positive integer");
  if (p.min_summary_tokens && *p.min_summary_tokens <= 0) bad("minSummaryTokens", "must be a positive integer");
  if (p.max_summary_omissions && *p.max_summary_omissions < 0) bad("maxSummaryOmissions", "must be a non-negative integer");
  if (p.max_pressure_failures && *p.max_pressure_failures <= 0) bad("maxPressureFailures", "must be a positive integer");
  if (p.max_overflow_retries && *p.max_overflow_retries < 0) bad("maxOverflowRetries", "must be a non-negative integer");
  if (p.summary_tool_result_limits) {
    const auto& l = *p.summary_tool_result_limits;
    if (l.threshold_chars && *l.threshold_chars <= 0) bad("summaryToolResultLimits.thresholdChars", "must be a positive integer");
    if (l.head_chars && *l.head_chars < 0) bad("summaryToolResultLimits.headChars", "must be a non-negative integer");
    if (l.tail_chars && *l.tail_chars < 0) bad("summaryToolResultLimits.tailChars", "must be a non-negative integer");
  }
  if (p.retain_ratio && p.retain_tokens) bad("retainRatio", "retainRatio and retainTokens are mutually exclusive");
  if (p.summarization_provider.has_value() != p.summarization_model.has_value()) {
    bad(p.summarization_provider.has_value() ? "summarizationModel" : "summarizationProvider",
        "summarizationProvider and summarizationModel must be set together");
  } else if (p.summarization_provider && p.summarization_model &&
             p.summarization_provider->empty() != p.summarization_model->empty()) {
    bad(p.summarization_provider->empty() ? "summarizationProvider" : "summarizationModel",
        "summarizationProvider and summarizationModel must both be empty or both be non-empty");
  }
}

LimitsValues mergeLimits(const LimitsValues& base, const CompactionToolResultLimitsConfig& partial) {
  LimitsValues r = base;
  if (partial.threshold_chars) r.threshold = *partial.threshold_chars;
  if (partial.head_chars) r.head = *partial.head_chars;
  if (partial.tail_chars) r.tail = *partial.tail_chars;
  return r;
}

void validateLimitsFit(const LimitsValues& l, const std::string& prefix,
                       std::vector<CompactionConfigIssue>& issues) {
  if (l.head + kPruneMarkerChars + l.tail > l.threshold) {
    addIssue(issues, prefix + "summaryToolResultLimits", "headChars + 39 + tailChars must not exceed thresholdChars");
  }
}

void fillLimits(ResolvedCompactionPolicy& r, const LimitsValues& l) {
  r.summary_limit_threshold_chars = l.threshold;
  r.summary_limit_head_chars = l.head;
  r.summary_limit_tail_chars = l.tail;
}

LimitsValues limitsOf(const ResolvedCompactionPolicy& p) {
  return {p.summary_limit_threshold_chars, p.summary_limit_head_chars, p.summary_limit_tail_chars};
}

}  // namespace

std::vector<CompactionConfigIssue> validateCompactionBasicConfig(const CompactionBasicConfig& raw) {
  std::vector<CompactionConfigIssue> issues;
  validatePolicy(raw, "", issues);
  const int64_t globalHeadroom = raw.headroom_tokens.value_or(kDefaultHeadroom);
  const int64_t globalMax = raw.max_tokens ? *raw.max_tokens
                              : raw.headroom_tokens ? *raw.headroom_tokens
                                                    : kDefaultSummaryTokens;
  if (globalMax <= 0) addIssue(issues, "maxTokens", "maxTokens (explicit or inherited from headroomTokens) must be a positive integer");
  const double globalThreshold = raw.threshold_ratio.value_or(kDefaultThresholdRatio);
  const bool globalRetainTail = raw.retain_tail.value_or(false);
  const std::optional<double> globalRatio = raw.retain_tokens ? std::nullopt
      : std::optional<double>{raw.retain_ratio.value_or(kDefaultRetainRatio)};
  if (globalRetainTail && globalRatio && validRatio(globalThreshold) && *globalRatio >= globalThreshold) {
    addIssue(issues, "retainRatio", "retainRatio must be less than the resolved thresholdRatio when retainTail is true");
  }
  if (raw.min_summary_tokens && globalMax > 0 && *raw.min_summary_tokens > globalMax) {
    addIssue(issues, "minSummaryTokens", "minSummaryTokens must not exceed maxTokens");
  }
  LimitsValues globalLimits;
  if (raw.summary_tool_result_limits) globalLimits = mergeLimits(globalLimits, *raw.summary_tool_result_limits);
  validateLimitsFit(globalLimits, "", issues);

  std::unordered_set<std::string> seen;
  for (size_t i = 0; i < raw.model_policies.size(); ++i) {
    const auto& p = raw.model_policies[i];
    const std::string prefix = "modelPolicies[" + std::to_string(i) + "].";
    validatePolicy(p, prefix, issues);
    if (p.provider.empty()) addIssue(issues, prefix + "provider", "provider must be a non-empty string");
    if (p.model.empty()) addIssue(issues, prefix + "model", "model must be a non-empty string");
    if (!p.provider.empty() && !p.model.empty() && !seen.insert(p.provider + std::string(1, '\0') + p.model).second) {
      addIssue(issues, prefix + "provider", "duplicate model policy for " + p.provider + "/" + p.model);
    }
    int64_t effectiveMax = globalMax;
    if (p.max_tokens) effectiveMax = *p.max_tokens;
    else if (!raw.max_tokens && p.headroom_tokens) effectiveMax = *p.headroom_tokens;
    if (effectiveMax <= 0) addIssue(issues, prefix + "maxTokens", "maxTokens (explicit or inherited) must be a positive integer");
    const std::optional<int64_t> effectiveMinRaw = p.min_summary_tokens ? p.min_summary_tokens : raw.min_summary_tokens;
    if (effectiveMinRaw && effectiveMax > 0 && *effectiveMinRaw > effectiveMax) {
      addIssue(issues, prefix + "minSummaryTokens", "minSummaryTokens must not exceed maxTokens");
    }
    const bool retainTail = p.retain_tail.value_or(globalRetainTail);
    const double threshold = p.threshold_ratio.value_or(globalThreshold);
    std::optional<double> ratio;
    if (!p.retain_tokens) {
      if (p.retain_ratio) ratio = *p.retain_ratio;
      else if (!raw.retain_tokens) ratio = raw.retain_ratio.value_or(kDefaultRetainRatio);
    }
    if (retainTail && ratio && validRatio(threshold) && *ratio >= threshold) {
      addIssue(issues, prefix + "retainRatio", "retainRatio must be less than the resolved thresholdRatio when retainTail is true");
    }
    if (p.summary_tool_result_limits) {
      validateLimitsFit(mergeLimits(globalLimits, *p.summary_tool_result_limits), prefix, issues);
    }
  }
  return issues;
}

Result<ResolvedCompactionConfig> resolveCompactionBasicConfig(const CompactionBasicConfig& raw) {
  auto issues = validateCompactionBasicConfig(raw);
  if (!issues.empty()) {
    return Error::make(ErrorDomain::Format, "COMPACTION_CONFIG_INVALID",
                       "compaction-basic configuration is invalid: " + issues.front().key + ": " + issues.front().message);
  }
  ResolvedCompactionConfig out;
  auto& d = out.defaults;
  d.threshold_ratio = raw.threshold_ratio.value_or(kDefaultThresholdRatio);
  d.headroom_tokens = raw.headroom_tokens.value_or(kDefaultHeadroom);
  d.retain_tail = raw.retain_tail.value_or(false);
  if (raw.retain_tokens) {
    d.retain_tokens = *raw.retain_tokens;
    d.retain_ratio = std::nullopt;
  } else {
    d.retain_ratio = raw.retain_ratio.value_or(kDefaultRetainRatio);
    d.retain_tokens = std::nullopt;
  }
  d.quote_ratio = raw.quote_ratio.value_or(kDefaultQuoteRatio);
  d.quote_tokens = raw.quote_tokens.value_or(kDefaultQuoteTokens);
  d.quote_before_summary = raw.quote_before_summary.value_or(false);
  d.include_failed_tool_calls = raw.include_failed_tool_calls.value_or(false);
  d.summarization_provider = raw.summarization_provider.value_or("");
  d.summarization_model = raw.summarization_model.value_or("");
  d.max_tokens = raw.max_tokens ? *raw.max_tokens
                   : raw.headroom_tokens ? *raw.headroom_tokens
                                         : kDefaultSummaryTokens;
  d.min_summary_tokens = raw.min_summary_tokens.value_or(std::min(kDefaultMinSummaryTokens, d.max_tokens));
  d.max_summary_omissions = raw.max_summary_omissions.value_or(3);
  LimitsValues globalLimits;
  if (raw.summary_tool_result_limits) globalLimits = mergeLimits(globalLimits, *raw.summary_tool_result_limits);
  fillLimits(d, globalLimits);
  d.max_pressure_failures = raw.max_pressure_failures.value_or(3);
  d.max_overflow_retries = raw.max_overflow_retries.value_or(1);
  out.auto_enabled = raw.auto_enabled.value_or(true);

  for (const auto& p : raw.model_policies) {
    ResolvedCompactionPolicy m;
    m.threshold_ratio = p.threshold_ratio.value_or(d.threshold_ratio);
    m.headroom_tokens = p.headroom_tokens.value_or(d.headroom_tokens);
    m.retain_tail = p.retain_tail.value_or(d.retain_tail);
    if (p.retain_tokens) {
      m.retain_tokens = *p.retain_tokens;
      m.retain_ratio = std::nullopt;
    } else if (p.retain_ratio) {
      m.retain_ratio = *p.retain_ratio;
      m.retain_tokens = std::nullopt;
    } else {
      m.retain_ratio = d.retain_ratio;
      m.retain_tokens = d.retain_tokens;
    }
    m.quote_ratio = p.quote_ratio.value_or(d.quote_ratio);
    m.quote_tokens = p.quote_tokens.value_or(d.quote_tokens);
    m.quote_before_summary = p.quote_before_summary.value_or(d.quote_before_summary);
    m.include_failed_tool_calls = p.include_failed_tool_calls.value_or(d.include_failed_tool_calls);
    m.summarization_provider = p.summarization_provider.value_or(d.summarization_provider);
    m.summarization_model = p.summarization_model.value_or(d.summarization_model);
    if (p.max_tokens) m.max_tokens = *p.max_tokens;
    else if (!raw.max_tokens && p.headroom_tokens) m.max_tokens = *p.headroom_tokens;
    else m.max_tokens = d.max_tokens;
    if (p.min_summary_tokens) m.min_summary_tokens = *p.min_summary_tokens;
    else if (raw.min_summary_tokens) m.min_summary_tokens = *raw.min_summary_tokens;
    else m.min_summary_tokens = std::min(kDefaultMinSummaryTokens, m.max_tokens);
    m.max_summary_omissions = p.max_summary_omissions.value_or(d.max_summary_omissions);
    if (p.summary_tool_result_limits) fillLimits(m, mergeLimits(globalLimits, *p.summary_tool_result_limits));
    else fillLimits(m, globalLimits);
    m.max_pressure_failures = p.max_pressure_failures.value_or(d.max_pressure_failures);
    m.max_overflow_retries = p.max_overflow_retries.value_or(d.max_overflow_retries);
    out.model_policies.push_back({p.provider, p.model, m});
  }
  return out;
}

ResolvedCompactionPolicy resolveCompactionTargetPolicy(const ResolvedCompactionConfig& resolved,
                                                       std::string_view provider,
                                                       std::string_view model) {
  for (const auto& p : resolved.model_policies) {
    if (p.provider == provider && p.model == model) return p.policy;
  }
  return resolved.defaults;
}

}  // namespace dsh::compat
