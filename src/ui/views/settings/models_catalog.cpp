#include "ui/views/settings/models_catalog.h"

#include "base/utf.h"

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
    auto add = [&](const char* id,
                   const char* name,
                   const char* proto,
                   const char* url,
                   std::vector<std::string> envs,
                   std::vector<compat::ModelDefinition> models,
                   std::vector<std::string> base_url_env = {}) {
      CatalogProviderSpec spec;
      spec.profile.provider_id = id;
      spec.profile.display_name = name;
      spec.profile.protocol = proto;
      spec.profile.base_url = url;
      spec.profile.api_key_env = envs.empty() ? deriveKeyRefFromRoute(id) : envs.front();
      spec.profile.is_catalog = true;
      spec.profile.models = std::move(models);
      spec.env_fallbacks = std::move(envs);
      spec.base_url_env = std::move(base_url_env);
      list.push_back(std::move(spec));
    };

    // 按原版 llm-pi-ai/src/provider-data.generated.ts 完整对齐常用第三方提供商目录
    add("openai", "OpenAI", "openai-responses", "https://api.openai.com/v1", {"OPENAI_API_KEY"},
        {mkModel("gpt-5.4", "GPT-5.4", 400'000, 128'000, {"text", "image"},
                 {{"low", "low"}, {"medium", "medium"}, {"high", "high"}}),
         mkModel("gpt-5", "GPT-5", 400'000, 128'000, {"text", "image"},
                 {{"minimal", "minimal"}, {"low", "low"}, {"medium", "medium"}, {"high", "high"}}),
         mkModel("gpt-4.1", "GPT-4.1", 1'047'576, 32'768, {"text", "image"})});

    add("anthropic", "Anthropic", "anthropic-messages", "https://api.anthropic.com",
        {"ANTHROPIC_API_KEY", "ANTHROPIC_AUTH_TOKEN"},
        {mkModel("claude-sonnet-4-6", "Claude Sonnet 4.6", 200'000, 64'000, {"text", "image"},
                 {{"off", ""}, {"low", "low"}, {"medium", "medium"}, {"high", "high"}}),
         mkModel("claude-opus-4-6", "Claude Opus 4.6", 200'000, 64'000, {"text", "image"},
                 {{"off", ""}, {"low", "low"}, {"medium", "medium"}, {"high", "high"}})});

    add("google", "Google (Gemini)", "google-generative-ai",
        "https://generativelanguage.googleapis.com/v1beta", {"GEMINI_API_KEY"},
        {mkModel("gemini-2.5-pro", "Gemini 2.5 Pro", 1'048'576, 65'536, {"text", "image"},
                 {{"low", "low"}, {"medium", "medium"}, {"high", "high"}}),
         mkModel("gemini-2.5-flash", "Gemini 2.5 Flash", 1'048'576, 65'536, {"text", "image"},
                 {{"minimal", "minimal"}, {"low", "low"}, {"medium", "medium"}, {"high", "high"}})});

    add("moonshotai-cn", "Moonshot AI (CN)", "openai-completions", "https://api.moonshot.cn/v1",
        {"MOONSHOT_API_KEY"},
        {mkModel("kimi-k2-0905-preview", "Kimi K2", 256'000, 32'768, {"text"})});

    add("moonshotai", "Moonshot AI", "openai-completions", "https://api.moonshot.ai/v1",
        {"MOONSHOT_API_KEY"},
        {mkModel("kimi-k2-0905-preview", "Kimi K2", 256'000, 32'768, {"text"})});

    add("kimi-coding", "Kimi Coding", "openai-completions", "https://api.kimi.com/coding/v1",
        {"KIMI_API_KEY"},
        {mkModel("kimi-for-coding", "Kimi for Coding", 256'000, 32'768, {"text"})});

    add("zai-coding-cn", "智谱 Z.ai Coding (CN)", "openai-completions",
        "https://open.bigmodel.cn/api/coding/paas/v4", {"ZAI_CODING_CN_API_KEY"},
        {mkModel("glm-4.6", "GLM-4.6", 200'000, 16'384, {"text", "image"})});

    add("zai", "Z.ai", "openai-completions", "https://api.z.ai/api/coding/paas/v4", {"ZAI_API_KEY"},
        {mkModel("glm-4.6", "GLM-4.6", 200'000, 16'384, {"text", "image"})});

    add("minimax-cn", "MiniMax (CN)", "anthropic-messages", "https://api.minimaxi.com/anthropic",
        {"MINIMAX_CN_API_KEY"},
        {mkModel("MiniMax-M2", "MiniMax-M2", 200'000, 16'384, {"text"})});

    add("minimax", "MiniMax", "anthropic-messages", "https://api.minimax.io/anthropic",
        {"MINIMAX_API_KEY"},
        {mkModel("MiniMax-M2", "MiniMax-M2", 200'000, 16'384, {"text"})});

    add("qwen-token-plan-cn", "Qwen Token Plan (CN)", "openai-completions",
        "https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1",
        {"QWEN_TOKEN_PLAN_TEAM_CN_API_KEY", "QWEN_TOKEN_PLAN_CN_API_KEY"},
        {mkModel("qwen3-coder-plus", "Qwen3 Coder Plus", 1'000'000, 65'536, {"text"})});

    add("qwen-token-plan", "Qwen Token Plan", "openai-completions",
        "https://token-plan.maas.qwencloudapi.com/compatible-mode/v1",
        {"QWEN_TOKEN_PLAN_TEAM_API_KEY", "QWEN_TOKEN_PLAN_API_KEY"},
        {mkModel("qwen3-coder-plus", "Qwen3 Coder Plus", 1'000'000, 65'536, {"text"})});

    add("qwen-token-plan-individual-cn", "Qwen Token Plan Individual (CN)", "openai-completions",
        "https://token-plan.maas.qianwenaiapi.com/compatible-mode/v1",
        {"QWEN_TOKEN_PLAN_INDIVIDUAL_CN_API_KEY", "QWEN_TOKEN_PLAN_CN_API_KEY"},
        {mkModel("qwen3-coder-plus", "Qwen3 Coder Plus", 1'000'000, 65'536, {"text"})});

    add("qwen-token-plan-individual", "Qwen Token Plan Individual", "openai-completions",
        "https://token-plan.maas.qwencloudapi.com/compatible-mode/v1",
        {"QWEN_TOKEN_PLAN_INDIVIDUAL_API_KEY", "QWEN_TOKEN_PLAN_API_KEY"},
        {mkModel("qwen3-coder-plus", "Qwen3 Coder Plus", 1'000'000, 65'536, {"text"})});

    add("openrouter", "OpenRouter", "openai-completions", "https://openrouter.ai/api/v1",
        {"OPENROUTER_API_KEY"},
        {mkModel("openai/gpt-4.1", "OpenAI: GPT-4.1", 1'047'576, 32'768, {"text", "image"}),
         mkModel("anthropic/claude-sonnet-4.5", "Anthropic: Claude Sonnet 4.5", 200'000, 64'000, {"text", "image"}),
         mkModel("google/gemini-2.5-pro", "Google: Gemini 2.5 Pro", 1'048'576, 65'536, {"text", "image"})});

    add("xai", "xAI", "openai-completions", "https://api.x.ai/v1", {"XAI_API_KEY"},
        {mkModel("grok-4", "Grok 4", 256'000, 32'768, {"text", "image"})});

    add("groq", "Groq", "openai-completions", "https://api.groq.com/openai/v1", {"GROQ_API_KEY"},
        {mkModel("openai/gpt-oss-120b", "GPT-OSS 120B", 131'072, 32'768, {"text"})});

    add("mistral", "Mistral", "openai-completions", "https://api.mistral.ai/v1", {"MISTRAL_API_KEY"},
        {mkModel("mistral-large-latest", "Mistral Large", 128'000, 16'384, {"text"})});

    add("together", "Together AI", "openai-completions", "https://api.together.ai/v1", {"TOGETHER_API_KEY"},
        {mkModel("deepseek-ai/DeepSeek-V3", "DeepSeek-V3", 128'000, 8'192, {"text"})});

    add("fireworks", "Fireworks AI", "openai-completions", "https://api.fireworks.ai/inference/v1",
        {"FIREWORKS_API_KEY"},
        {mkModel("accounts/fireworks/models/deepseek-v3", "DeepSeek-V3", 128'000, 16'384, {"text"})});

    add("nvidia", "NVIDIA NIM", "openai-completions", "https://integrate.api.nvidia.com/v1",
        {"NVIDIA_API_KEY"},
        {mkModel("deepseek-ai/deepseek-r1", "DeepSeek-R1", 128'000, 16'384, {"text"})});

    add("huggingface", "Hugging Face", "openai-completions", "https://router.huggingface.co/v1",
        {"HF_TOKEN"},
        {mkModel("Qwen/Qwen2.5-Coder-32B-Instruct", "Qwen2.5 Coder 32B", 128'000, 16'384, {"text"})});

    add("cerebras", "Cerebras", "openai-completions", "https://api.cerebras.ai/v1", {"CEREBRAS_API_KEY"},
        {mkModel("qwen-3-32b", "Qwen 3 32B", 128'000, 16'384, {"text"})});

    add("siliconflow", "SiliconFlow (硅基流动)", "openai-completions", "https://api.siliconflow.cn/v1",
        {"SILICONFLOW_API_KEY"},
        {mkModel("deepseek-ai/DeepSeek-V3", "DeepSeek-V3", 128'000, 8'192, {"text"}),
         mkModel("deepseek-ai/DeepSeek-R1", "DeepSeek-R1", 128'000, 8'192, {"text"})});

    add("xiaomi", "Xiaomi MiMo", "openai-completions", "https://api.xiaomimimo.com/v1", {"XIAOMI_API_KEY"},
        {mkModel("mimo-v2-flash", "MiMo V2 Flash", 128'000, 16'384, {"text"})});

    add("xiaomi-token-plan-cn", "Xiaomi Token Plan (CN)", "openai-completions",
        "https://token-plan-cn.xiaomimimo.com/v1", {"XIAOMI_TOKEN_PLAN_CN_API_KEY"},
        {mkModel("mimo-v2-flash", "MiMo V2 Flash", 128'000, 16'384, {"text"})});

    add("xiaomi-token-plan-sgp", "Xiaomi Token Plan (SGP)", "openai-completions",
        "https://token-plan-sgp.xiaomimimo.com/v1", {"XIAOMI_TOKEN_PLAN_SGP_API_KEY"},
        {mkModel("mimo-v2-flash", "MiMo V2 Flash", 128'000, 16'384, {"text"})});

    add("xiaomi-token-plan-ams", "Xiaomi Token Plan (AMS)", "openai-completions",
        "https://token-plan-ams.xiaomimimo.com/v1", {"XIAOMI_TOKEN_PLAN_AMS_API_KEY"},
        {mkModel("mimo-v2-flash", "MiMo V2 Flash", 128'000, 16'384, {"text"})});

    add("ant-ling", "Ant Ling", "openai-completions", "https://api.ant-ling.com/v1", {"ANT_LING_API_KEY"},
        {mkModel("Ling-1T", "Ling-1T", 128'000, 16'384, {"text"})});

    add("baseten", "Baseten", "openai-completions", "https://inference.baseten.co/v1", {"BASETEN_API_KEY"},
        {mkModel("deepseek-ai/DeepSeek-V3", "DeepSeek-V3", 128'000, 16'384, {"text"})});

    add("meta", "Meta AI", "openai-completions", "https://api.meta.ai/v1", {"META_API_KEY"},
        {mkModel("Llama-4-Maverick-17B-128E-Instruct-FP8", "Llama 4 Maverick", 128'000, 16'384, {"text", "image"})});

    add("vercel-ai-gateway", "Vercel AI Gateway", "openai-completions", "https://ai-gateway.vercel.sh/v1",
        {"AI_GATEWAY_API_KEY"},
        {mkModel("anthropic/claude-sonnet-4.5", "Claude Sonnet 4.5", 200'000, 64'000, {"text", "image"})});

    add("azure", "Azure OpenAI", "openai-responses", "", {"AZURE_OPENAI_API_KEY"},
        {mkModel("gpt-4.1", "GPT-4.1", 1'047'576, 32'768, {"text", "image"})},
        {"AZURE_OPENAI_BASE_URL", "AZURE_OPENAI_RESOURCE_NAME"});

    return list;
  }();
  return kCatalog;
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
  if (raw.empty()) return {};
  bool all_ws = true;
  for (wchar_t ch : raw) {
    if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') {
      all_ws = false;
    }
    if (ch < 0x20 || ch > 0x7E) {
      return is_english ? L"This API key is not in a valid format. Please check it."
                        : L"该 API 密钥格式错误，请检查。";
    }
  }
  if (all_ws) {
    if (is_new) {
      return is_english ? L"Enter the API key, or leave the field empty if this provider authenticates another way."
                        : L"请输入 API 密钥；若该提供商以其他方式鉴权，可以留空。";
    }
    return is_english ? L"Enter the API key, or leave the field empty to keep the stored one."
                      : L"请输入 API 密钥；留空则保持已存储的密钥。";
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
  std::unordered_set<std::string> seen;
  for (size_t i = 0; i < models.size(); ++i) {
    const auto& m = models[i];
    std::string trimmed = m.id;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) trimmed.pop_back();
    if (trimmed.empty()) {
      return {false, i, is_english ? L"Model ID is required." : L"模型 ID 不能为空。"};
    }
    if (!seen.insert(trimmed).second) {
      return {false, i, is_english ? L"Model ID must be unique." : L"模型 ID 不能重复。"};
    }
    if (i < raw_capacities.size()) {
      bool cw_bad = false;
      (void)parseCapacityStrict(raw_capacities[i].first, cw_bad);
      if (cw_bad) {
        return {false, i, is_english ? L"Context window must be a positive count, like 131072, 256K, or 1M."
                                     : L"上下文窗口必须是正数，例如 131072、256K 或 1M。"};
      }
      bool mt_bad = false;
      (void)parseCapacityStrict(raw_capacities[i].second, mt_bad);
      if (mt_bad) {
        return {false, i, is_english ? L"Max output tokens must be a positive count, like 8192, 64K, or 1M."
                                     : L"最大输出 token 数必须是正数，例如 8192、64K 或 1M。"};
      }
    }
    if (check_reasoning && m.has_reasoning_efforts) {
      bool has_non_off = false;
      for (const auto& [lvl, wire] : m.reasoning_efforts) {
        if (rule.levels_only) {
          const bool in_allowed = std::find(rule.levels.begin(), rule.levels.end(), lvl) != rule.levels.end();
          if (!in_allowed || wire != lvl) {
            return {false, i,
                    is_english
                        ? L"This API protocol accepts only the minimal, low, medium, high, and xhigh levels, each with its level name as the API value. Change or remove the other levels."
                        : L"此 API 协议仅接受 minimal、low、medium、high 和 xhigh 档位，且每个档位的 API 参数值须与档位名称相同。请修改或删除其他档位。"};
          }
        }
        if (lvl != "off") {
          has_non_off = true;
          if (wire.find_first_not_of(" \t\r\n") == std::string::npos) {
            return {false, i,
                    is_english ? L"Every level besides Off needs an API value, and no value can be empty."
                               : L"Off 以外的档位都需要填写 API 参数值，且参数值不能为空字符串。"};
          }
        }
      }
      if (!has_non_off) {
        return {false, i,
                is_english ? L"Add at least one level besides Off, or turn reasoning levels off."
                           : L"至少添加一个 Off 以外的档位；不需要思考请关闭推理等级。"};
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
  for (const auto& d : builtinRetryCodeDescriptors()) {
    if (code == d.code) return is_english ? d.en : d.zh;
  }
  return utf::utf8ToWide(code);
}

}  // namespace dsh::ui
