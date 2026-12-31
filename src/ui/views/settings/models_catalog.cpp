#include "ui/views/settings/models_catalog.h"

#include "base/utf.h"
#include "llm/provider_catalog.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <unordered_set>

namespace dsh::ui {

namespace {

compat::ModelDefinition mkModel(std::string id,
                                std::string name,
                                int64_t ctx,
                                int max_tok,
                                std::vector<std::string> input = {"text"},
                                std::vector<std::pair<std::string, std::string>> efforts = {}) {
  compat::ModelDefinition m;
  m.id = std::move(id);
  m.name = std::move(name);
  m.context_window = ctx;
  m.max_tokens = max_tok;
  m.input_modalities = std::move(input);
  m.reasoning_efforts_specified = !efforts.empty();
  m.has_reasoning_efforts = !efforts.empty();
  m.reasoning_efforts = std::move(efforts);
  return m;
}

std::string chooseCatalogKeyRef(const llm::CatalogProviderSpec& bp) {
  for (const auto& env_name : bp.credential_envs) {
    if (env_name.size() > 8 && env_name.ends_with("_API_KEY")) return env_name;
  }
  if (!bp.credential_envs.empty()) return bp.credential_envs.front();
  return deriveKeyRefFromRoute(bp.id);
}

}  // namespace

std::vector<compat::ModelDefinition> defaultDeepSeekCatalog() {
  return {
      mkModel("deepseek-flash", "DeepSeek-V4.1-Flash", 1'048'576, 256'000, {"text", "image"}),
      mkModel("deepseek-v4-pro", "DeepSeek-V4-Pro", 1'048'576, 256'000, {"text"}),
  };
}

const std::vector<CatalogProviderSpec>& builtinThirdPartyCatalogSpecs() {
  static const std::vector<CatalogProviderSpec> kCatalog = []() {
    std::vector<CatalogProviderSpec> list;
    // 目录事实源为 dsh::llm::builtinProviderCatalog()（内置模型快照）；
    // 界面层只做投影，不再手写 provider 名单。
    for (const auto& bp : llm::builtinProviderCatalog()) {
      CatalogProviderSpec spec;
      spec.profile.provider_id = bp.id;
      spec.profile.display_name = bp.display_name;
      spec.profile.protocol = bp.protocol;
      spec.profile.base_url = bp.default_base_url;
      // 设置页的 api_key_env 是用户输入密钥的托管引用名：由 catalogApiKeyEnvRef 统一挑选（优先 *_API_KEY，如 Anthropic 选
      // ANTHROPIC_API_KEY 而不是环境层的 ANTHROPIC_AUTH_TOKEN），运行期仍会按目录凭据顺序回退。
      spec.profile.api_key_env = chooseCatalogKeyRef(bp);
      spec.profile.is_catalog = true;
      spec.profile.models.reserve(bp.models.size());
      // 仅收录本构建已实现线协议的目录模型；整个 provider 没有可用模型时（typesafe 等）也不出现在“添加提供商”列表中。
      for (const auto& bm : bp.models) {
        if (!llm::isSupportedCatalogProtocol(bm.protocol)) continue;
        spec.profile.models.push_back(llm::builtinModelToDefinition(bm));
      }
      if (spec.profile.models.empty()) continue;
      spec.env_fallbacks = bp.credential_envs;
      spec.base_url_env = bp.base_url_env;
      list.push_back(std::move(spec));
    }
    return list;
  }();
  return kCatalog;
}


std::string catalogApiKeyEnvRef(std::string_view provider_id) {
  if (const auto* bp = llm::findBuiltinProviderSpec(provider_id)) return chooseCatalogKeyRef(*bp);
  return deriveKeyRefFromRoute(provider_id);
}

const CatalogProviderSpec* findCatalogProviderSpec(std::string_view provider_id) {
  for (const auto& spec : builtinThirdPartyCatalogSpecs()) {
    if (spec.profile.provider_id == provider_id) return &spec;
  }
  return nullptr;
}

const std::vector<el::ui::SelectOption>& supportedModelProtocolOptions() {
  static const std::vector<el::ui::SelectOption> kOpts = {
      {L"OpenAI Chat Completions", L"openai-completions"},
      {L"OpenAI Responses", L"openai-responses"},
      {L"Anthropic Messages", L"anthropic-messages"},
      {L"Gemini API", L"google-generative-ai"},
  };
  return kOpts;
}

std::wstring protocolDisplayLabel(std::string_view protocol) {
  if (protocol == "openai-completions") return L"OpenAI Chat Completions";
  if (protocol == "openai-responses") return L"OpenAI Responses";
  if (protocol == "anthropic-messages") return L"Anthropic Messages";
  if (protocol == "google-generative-ai") return L"Gemini API";
  return utf::utf8ToWide(protocol);
}

bool protocolNeedsKey(std::string_view protocol) noexcept {
  return protocol == "google-generative-ai";
}

std::wstring protocolBaseUrlPlaceholder(std::string_view protocol) {
  if (protocol == "anthropic-messages") return L"https://gateway.example";
  if (protocol == "google-generative-ai") return L"https://gateway.example/v1beta";
  return L"https://gateway.example/v1";
}

ProtocolReasoningRule protocolReasoningRule(std::string_view protocol) {
  if (protocol == "google-generative-ai") {
    return {{"minimal", "low", "medium", "high", "xhigh"}, true};
  }
  return {{"off", "minimal", "low", "medium", "high", "xhigh", "max"}, false};
}

std::string deriveKeyRefFromRoute(std::string_view route) {
  std::string stem;
  stem.reserve(route.size());
  bool prev_under = false;
  for (unsigned char c : route) {
    if (std::isalnum(c)) {
      stem.push_back(static_cast<char>(std::toupper(c)));
      prev_under = false;
    } else if (!prev_under && !stem.empty()) {
      stem.push_back('_');
      prev_under = true;
    }
  }
  while (!stem.empty() && stem.back() == '_') stem.pop_back();
  if (stem.empty()) return "CUSTOM_API_KEY";
  if (stem.front() >= '0' && stem.front() <= '9') {
    stem.insert(stem.begin(), '_');
  }
  return stem + "_API_KEY";
}

bool isValidRouteId(std::string_view route) noexcept {
  if (route.empty()) return false;
  if (route.front() < 'a' || route.front() > 'z') return false;
  if (route.back() == '-') return false;
  bool prev_dash = false;
  for (char c : route) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    if (!ok) return false;
    if (c == '-' && prev_dash) return false;
    prev_dash = (c == '-');
  }
  return true;
}

bool isValidHttpUrl(std::string_view url) noexcept {
  std::string s(url);
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  const bool is_http = s.starts_with("http://");
  const bool is_https = s.starts_with("https://");
  if (!is_http && !is_https) return false;
  const size_t host_start = is_https ? 8 : 7;
  if (s.size() <= host_start) return false;
  for (unsigned char c : s) {
    if (c <= 0x20 || c >= 0x7F) return false;
  }
  return s[host_start] != '/' && s[host_start] != '.';
}

std::wstring validateApiKeyDraft(std::wstring_view raw, bool is_new, bool is_english) {
  return validateApiKeyDraft(raw, is_new, ModelTranslationFn(
      [is_english](const wchar_t* zh, const wchar_t* en) { return std::wstring(is_english ? en : zh); }));
}

std::wstring validateApiKeyDraft(std::wstring_view raw, bool is_new, const ModelTranslationFn& tr) {
  if (raw.empty()) return {};
  bool all_ws = true;
  for (wchar_t ch : raw) {
    if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') {
      all_ws = false;
    }
    if (ch < 0x20 || ch > 0x7E) {
      return tr(L"该 API 密钥格式错误，请检查。",
                L"This API key is not in a valid format. Please check it.");
    }
  }
  if (all_ws) {
    if (is_new) {
      return tr(L"请输入 API 密钥；若该提供商以其他方式鉴权，可以留空。",
                L"Enter the API key, or leave the field empty if this provider authenticates another way.");
    }
    return tr(L"请输入 API 密钥；留空则保持已存储的密钥。",
              L"Enter the API key, or leave the field empty to keep the stored one.");
  }
  return {};
}

std::wstring formatCapacityShort(int64_t val) {
  if (val <= 0) return L"";
  if (val % 1'000'000 == 0) return std::to_wstring(val / 1'000'000) + L"M";
  if (val % 1'000 == 0) return std::to_wstring(val / 1'000) + L"K";
  return std::to_wstring(val);
}

std::optional<int64_t> parseCapacityStrict(std::wstring_view text, bool& out_invalid) {
  out_invalid = false;
  std::string s = utf::wideToUtf8(text);
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  if (s.empty()) return std::nullopt;

  int64_t mult = 1;
  const char last = static_cast<char>(std::tolower(static_cast<unsigned char>(s.back())));
  if (last == 'k') {
    mult = 1'000;
    s.pop_back();
  } else if (last == 'm') {
    mult = 1'000'000;
    s.pop_back();
  }
  if (s.empty()) {
    out_invalid = true;
    return std::nullopt;
  }
  char* end = nullptr;
  const double num = std::strtod(s.c_str(), &end);
  if (end != s.c_str() + s.size() || !std::isfinite(num) || num <= 0.0) {
    out_invalid = true;
    return std::nullopt;
  }
  const double scaled = num * static_cast<double>(mult);
  const double rounded = std::round(scaled);
  if (std::abs(scaled - rounded) > 1e-6 || rounded <= 0.0) {
    out_invalid = true;
    return std::nullopt;
  }
  return static_cast<int64_t>(rounded);
}

ModelsListValidation validateModelsList(
    const std::vector<compat::ModelDefinition>& models,
    const std::vector<std::pair<std::wstring, std::wstring>>& raw_capacities,
    bool check_reasoning,
    const ProtocolReasoningRule& rule,
    bool is_english) {
  return validateModelsList(models, raw_capacities, check_reasoning, rule,
                            ModelTranslationFn([is_english](const wchar_t* zh, const wchar_t* en) {
                              return std::wstring(is_english ? en : zh);
                            }));
}

ModelsListValidation validateModelsList(
    const std::vector<compat::ModelDefinition>& models,
    const std::vector<std::pair<std::wstring, std::wstring>>& raw_capacities,
    bool check_reasoning,
    const ProtocolReasoningRule& rule,
    const ModelTranslationFn& tr) {
  std::unordered_set<std::string> seen;
  for (size_t i = 0; i < models.size(); ++i) {
    const auto& m = models[i];
    std::string trimmed = m.id;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) trimmed.pop_back();
    if (trimmed.empty()) {
      return {false, i, tr(L"模型 ID 不能为空。", L"Model ID is required.")};
    }
    if (!seen.insert(trimmed).second) {
      return {false, i, tr(L"模型 ID 不能重复。", L"Model ID must be unique.")};
    }
    if (i < raw_capacities.size()) {
      bool cw_bad = false;
      (void)parseCapacityStrict(raw_capacities[i].first, cw_bad);
      if (cw_bad) {
        return {false, i, tr(L"上下文窗口必须是正数，例如 131072、256K 或 1M。",
                             L"Context window must be a positive count, like 131072, 256K, or 1M.")};
      }
      bool mt_bad = false;
      (void)parseCapacityStrict(raw_capacities[i].second, mt_bad);
      if (mt_bad) {
        return {false, i, tr(L"最大输出 token 数必须是正数，例如 8192、64K 或 1M。",
                             L"Max output tokens must be a positive count, like 8192, 64K, or 1M.")};
      }
    }
    if (check_reasoning && m.has_reasoning_efforts) {
      bool has_non_off = false;
      for (const auto& [lvl, wire] : m.reasoning_efforts) {
        if (rule.levels_only) {
          const bool in_allowed = std::find(rule.levels.begin(), rule.levels.end(), lvl) != rule.levels.end();
          if (!in_allowed || wire != lvl) {
            return {false, i,
                    tr(L"此 API 协议仅接受 minimal、low、medium、high 和 xhigh 档位，且每个档位的 API 参数值须与档位名称相同。请修改或删除其他档位。",
                       L"This API protocol accepts only the minimal, low, medium, high, and xhigh levels, each with its level name as the API value. Change or remove the other levels.")};
          }
        }
        if (lvl != "off") {
          has_non_off = true;
          if (wire.find_first_not_of(" \t\r\n") == std::string::npos) {
            return {false, i,
                    tr(L"Off 以外的档位都需要填写 API 参数值，且参数值不能为空字符串。",
                       L"Every level besides Off needs an API value, and no value can be empty.")};
          }
        }
      }
      if (!has_non_off) {
        return {false, i,
                tr(L"至少添加一个 Off 以外的档位；不需要思考请关闭推理等级。",
                   L"Add at least one level besides Off, or turn reasoning levels off.")};
      }
    }
  }
  return {};
}

const std::vector<RetryCodeDescriptor>& builtinRetryCodeDescriptors() {
  static const std::vector<RetryCodeDescriptor> kCodes = {
      {"EMPTY_RESPONSE", L"空响应", L"Empty response"},
      {"RATE_LIMIT", L"请求限流", L"Rate limited"},
      {"SERVER", L"服务器错误", L"Server error"},
      {"TIMEOUT", L"超时", L"Timeout"},
      {"TRANSPORT", L"网络错误", L"Network error"},
      {"STREAM_CLOSED", L"流提前结束", L"Stream closed early"},
      {"MALFORMED_RESPONSE", L"响应格式错误", L"Malformed response"},
      {"QUOTA", L"配额已用尽", L"Quota exceeded"},
  };
  return kCodes;
}

const std::vector<std::string>& defaultRetryableCodes() {
  static const std::vector<std::string> kDefaults = {
      "EMPTY_RESPONSE", "RATE_LIMIT", "SERVER", "TIMEOUT", "TRANSPORT",
  };
  return kDefaults;
}

std::wstring retryCodeDisplayLabel(std::string_view code, bool is_english) {
  return retryCodeDisplayLabel(code, ModelTranslationFn(
      [is_english](const wchar_t* zh, const wchar_t* en) { return std::wstring(is_english ? en : zh); }));
}

std::wstring retryCodeDisplayLabel(std::string_view code, const ModelTranslationFn& tr) {
  for (const auto& d : builtinRetryCodeDescriptors()) {
    if (code == d.code) return tr(d.zh, d.en);
  }
  return utf::utf8ToWide(code);
}

}  // namespace dsh::ui
