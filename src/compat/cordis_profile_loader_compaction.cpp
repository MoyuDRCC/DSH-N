#include "compat/cordis_profile_loader.h"
#include "compat/cordis_profile_loader_internal.h"
#include "compat/cordis_yaml_utils.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::compat {
using namespace cordis_profile_loader_detail;
namespace cordis_profile_loader_detail {

bool applyCompactionBasicConfigFragment(NativeUiConfig& cfg_, std::vector<ConfigSource>& sources_,
                                             std::vector<ConfigDiagnostic>& diags_, const ConfigSource& src,
                                             const OJson& obj) {
    if (!cfg_.compaction_basic_valid) return false;
    CompactionBasicConfig next = cfg_.compaction_basic;
    bool invalid = false;
    std::vector<std::string> applied;
    auto reject = [&](const std::string& key, std::string_view code, std::string detail) {
      invalid = true;
      addDiagnostic(diags_, src, std::string(code), "compaction-basic." + key,
                    "compaction-basic configuration is invalid; automatic compaction is disabled", std::move(detail));
    };
    auto readInt = [](const OJson& v, int64_t& out) -> bool {
      if (v.is_number_integer()) { out = v.get<int64_t>(); return true; }
      if (v.is_number_float()) {
        const double d = v.get<double>();
        if (std::isfinite(d) && std::floor(d) == d && d >= -9.0e18 && d <= 9.0e18) { out = static_cast<int64_t>(d); return true; }
      }
      return false;
    };
    auto readNum = [](const OJson& v, double& out) -> bool {
      if (!v.is_number()) return false;
      out = v.get<double>();
      return std::isfinite(out);
    };
    auto parseLimits = [&](const OJson& v, const std::string& base, CompactionToolResultLimitsConfig& out) -> bool {
      if (!v.is_object()) { reject(base, kConfigDiagInvalidValue, "summaryToolResultLimits must be a mapping"); return false; }
      bool ok = true;
      for (auto it = v.begin(); it != v.end(); ++it) {
        const std::string k = it.key();
        const std::string path = base + "summaryToolResultLimits." + k;
        int64_t n = 0;
        if (k == "thresholdChars") { if (readInt(it.value(), n)) out.threshold_chars = n; else { ok = false; reject(path, kConfigDiagInvalidValue, "thresholdChars must be an integer"); } }
        else if (k == "headChars") { if (readInt(it.value(), n)) out.head_chars = n; else { ok = false; reject(path, kConfigDiagInvalidValue, "headChars must be an integer"); } }
        else if (k == "tailChars") { if (readInt(it.value(), n)) out.tail_chars = n; else { ok = false; reject(path, kConfigDiagInvalidValue, "tailChars must be an integer"); } }
        else { ok = false; reject(path, kConfigDiagUnsupportedField, "unknown summaryToolResultLimits key '" + k + "'"); }
      }
      return ok;
    };
    auto parsePolicy = [&](const OJson& v, const std::string& prefix, CompactionPolicyConfig& out,
                           std::string* provider, std::string* model, bool target) {
      for (auto it = v.begin(); it != v.end(); ++it) {
        const std::string k = it.key();
        const std::string path = prefix + k;
        const OJson& x = it.value();
        bool ok = true;
        if (target && k == "provider") {
          if (x.is_string() && !x.get<std::string>().empty()) *provider = x.get<std::string>();
          else { ok = false; reject(path, kConfigDiagInvalidValue, "provider must be a non-empty string"); }
        } else if (target && k == "model") {
          if (x.is_string() && !x.get<std::string>().empty()) *model = x.get<std::string>();
          else { ok = false; reject(path, kConfigDiagInvalidValue, "model must be a non-empty string"); }
        } else if (k == "thresholdRatio" || k == "retainRatio" || k == "quoteRatio") {
          double d = 0;
          if (readNum(x, d)) { if (k == "thresholdRatio") out.threshold_ratio = d; else if (k == "retainRatio") out.retain_ratio = d; else out.quote_ratio = d; }
          else { ok = false; reject(path, kConfigDiagInvalidValue, k + " must be a number"); }
        } else if (k == "headroomTokens" || k == "retainTokens" || k == "quoteTokens" || k == "maxTokens" || k == "minSummaryTokens" || k == "maxSummaryOmissions" || k == "maxPressureFailures" || k == "maxOverflowRetries") {
          int64_t n = 0;
          if (readInt(x, n)) {
            if (k == "headroomTokens") out.headroom_tokens = n;
            else if (k == "retainTokens") out.retain_tokens = n;
            else if (k == "quoteTokens") out.quote_tokens = n;
            else if (k == "maxTokens") out.max_tokens = n;
            else if (k == "minSummaryTokens") out.min_summary_tokens = n;
            else if (k == "maxSummaryOmissions") out.max_summary_omissions = n;
            else if (k == "maxPressureFailures") out.max_pressure_failures = n;
            else out.max_overflow_retries = n;
          } else { ok = false; reject(path, kConfigDiagInvalidValue, k + " must be an integer"); }
        } else if (k == "retainTail" || k == "quoteBeforeSummary" || k == "includeFailedToolCalls") {
          if (x.is_boolean()) { if (k == "retainTail") out.retain_tail = x.get<bool>(); else if (k == "quoteBeforeSummary") out.quote_before_summary = x.get<bool>(); else out.include_failed_tool_calls = x.get<bool>(); }
          else { ok = false; reject(path, kConfigDiagInvalidValue, k + " must be a boolean"); }
        } else if (k == "summarizationProvider" || k == "summarizationModel") {
          if (x.is_string()) { if (k == "summarizationProvider") out.summarization_provider = x.get<std::string>(); else out.summarization_model = x.get<std::string>(); }
          else { ok = false; reject(path, kConfigDiagInvalidValue, k + " must be a string"); }
        } else if (k == "summaryToolResultLimits") {
          CompactionToolResultLimitsConfig limits;
          if (parseLimits(x, prefix, limits)) out.summary_tool_result_limits = std::move(limits);
          else ok = false;
        } else {
          ok = false;
          reject(path, kConfigDiagUnsupportedField, "unknown compaction-basic key '" + k + "'");
        }
        if (ok) applied.push_back(path);
      }
    };
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string k = it.key();
      const OJson& x = it.value();
      if (k == "modelPolicies") {
        if (!x.is_array()) { reject(k, kConfigDiagInvalidValue, "modelPolicies must be an array"); continue; }
        std::vector<CompactionModelPolicyConfig> list;
        for (size_t i = 0; i < x.size(); ++i) {
          const std::string prefix = "modelPolicies[" + std::to_string(i) + "].";
          if (!x[i].is_object()) { reject(prefix.substr(0, prefix.size() - 1), kConfigDiagInvalidValue, "model policy must be a mapping"); continue; }
          CompactionModelPolicyConfig item;
          parsePolicy(x[i], prefix, item, &item.provider, &item.model, true);
          list.push_back(std::move(item));
        }
        next.model_policies = std::move(list);
        applied.push_back(k);
      } else if (k == "auto") {
        if (x.is_boolean()) { next.auto_enabled = x.get<bool>(); applied.push_back(k); }
        else reject(k, kConfigDiagInvalidValue, "auto must be a boolean");
      } else if (k == "provider" || k == "model") {
        reject(k, kConfigDiagUnsupportedField, "unknown compaction-basic key '" + k + "'");
      } else {
        // 仅分派到共享政策字段解析；未知顶层键在 parsePolicy 内统一拒绝。
        CompactionPolicyConfig& policy = next;
        OJson one = OJson::object();
        one[k] = x;
        parsePolicy(one, "", policy, nullptr, nullptr, false);
      }
    }
    if (!invalid) {
      const auto issues = validateCompactionBasicConfig(next);
      if (!issues.empty()) {
        invalid = true;
        for (const auto& issue : issues) {
          addDiagnostic(diags_, src, std::string(kConfigDiagInvalidValue), "compaction-basic." + issue.key,
                        "compaction-basic configuration is invalid; automatic compaction is disabled", issue.message);
        }
      }
    }
    if (invalid) {
      cfg_.compaction_basic = CompactionBasicConfig{};
      cfg_.compaction_basic_valid = false;
      cfg_.compaction_basic_error = "compaction-basic configuration is invalid; automatic compaction is disabled";
      std::erase_if(sources_, [](const ConfigSource& s) { return s.key.starts_with("compaction-basic."); });
      return false;
    }
    cfg_.compaction_basic = std::move(next);
    cfg_.compaction_basic_valid = true;
    cfg_.compaction_basic_error.clear();
    for (const auto& key : applied) putSource(sources_, src, "compaction-basic." + key);
    return true;
}
}  // namespace cordis_profile_loader_detail
}  // namespace dsh::compat
