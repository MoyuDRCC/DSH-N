// 内置 provider 目录的解析与投影；表数据由 tools/pi_ai_catalog/generate_provider_catalog.py 生成到 provider_catalog_table.cpp。
#include "llm/provider_catalog.h"
#include "llm/provider_catalog_internal.h"

#include <stdexcept>
#include <string>
#include <string_view>

namespace dsh::llm {

namespace {

// 每个 provider 一行（TAB 分隔）：
//   id  display_name  protocol  default_base_url  env_csv  base_url_env_csv  auth  credential_envs_csv  model_count
// 随后 model_count 行模型（TAB 分隔）：
//   protocol  id  name  context_window  max_tokens  input_csv  effort_pairs  base_url  thinking_format
//   prompt_cache_key_mode  req_non_null  req_tools_history  headers  supports_long_cache_retention(0|1)
//   google_thinking_config(level|budget|空)  google_requires_tool_call_id(1|0|空)
// effort_pairs 为 level=wire 档位表，wire 为空表示 off / 各协议省略关闭参数；档位按表内顺序。

std::vector<std::string_view> splitTabs(std::string_view line) {
  std::vector<std::string_view> out;
  size_t start = 0;
  while (true) {
    const size_t pos = line.find('\t', start);
    if (pos == std::string_view::npos) {
      out.push_back(line.substr(start));
      return out;
    }
    out.push_back(line.substr(start, pos - start));
    start = pos + 1;
  }
}

std::vector<std::string> splitCsv(std::string_view raw) {
  std::vector<std::string> out;
  if (raw.empty()) return out;
  size_t start = 0;
  while (true) {
    const size_t pos = raw.find(',', start);
    out.emplace_back(raw.substr(start, pos == std::string_view::npos ? pos : pos - start));
    if (pos == std::string_view::npos) return out;
    start = pos + 1;
  }
}

bool parsePositive(std::string_view raw, int64_t& out) {
  if (raw.empty()) return false;
  int64_t value = 0;
  for (char c : raw) {
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
  }
  out = value;
  return true;
}

CatalogAuth parseAuthKind(std::string_view s) {
  if (s == "anthropic-token-aware") return CatalogAuth::AnthropicTokenAware;
  if (s == "azure") return CatalogAuth::Azure;
  if (s == "cloudflare-gateway") return CatalogAuth::CloudflareGateway;
  if (s == "aws-bedrock") return CatalogAuth::AwsBedrock;
  if (s == "google-cloud") return CatalogAuth::GoogleCloud;
  if (s == "oauth-only") return CatalogAuth::OAuthOnly;
  return CatalogAuth::ByProtocol;
}

std::vector<std::pair<std::string, std::string>> parseEfforts(std::string_view raw) {
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& item : splitCsv(raw)) {
    const size_t eq = item.find('=');
    if (eq != std::string::npos) out.emplace_back(item.substr(0, eq), item.substr(eq + 1));
  }
  return out;
}

std::vector<std::pair<std::string, std::string>> parseHeaders(std::string_view raw) {
  std::vector<std::pair<std::string, std::string>> out;
  if (raw.empty()) return out;
  size_t start = 0;
  while (start <= raw.size()) {
    const size_t pos = raw.find('|', start);
    const std::string_view item = raw.substr(start, pos == std::string_view::npos ? pos : pos - start);
    const size_t colon = item.find(':');
    if (colon != std::string_view::npos) {
      std::string_view value = item.substr(colon + 1);
      while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
      out.emplace_back(std::string(item.substr(0, colon)), std::string(value));
    }
    if (pos == std::string_view::npos) break;
    start = pos + 1;
  }
  return out;
}

std::vector<CatalogProviderSpec> parseCatalogTable() {
  std::vector<CatalogProviderSpec> out;
  const std::string table_storage = std::string(detail::kCatalogTablePart1) + detail::kCatalogTablePart2;
  const std::string_view all(table_storage);
  size_t pos = 0;
  auto nextLine = [&]() -> std::string_view {
    if (pos >= all.size()) return {};
    const size_t eol = all.find('\n', pos);
    const std::string_view line = eol == std::string_view::npos ? all.substr(pos) : all.substr(pos, eol - pos);
    pos = eol == std::string_view::npos ? all.size() : eol + 1;
    return line;
  };
  while (pos < all.size()) {
    const std::string_view line = nextLine();
    if (line.empty()) continue;  // kCatalogTable 首尾换行
    const auto f = splitTabs(line);
    if (f.size() != 9) throw std::runtime_error("provider_catalog: malformed provider row");
    CatalogProviderSpec p;
    p.id = std::string(f[0]);
    p.display_name = std::string(f[1]);
    p.protocol = std::string(f[2]);
    p.default_base_url = std::string(f[3]);
    p.env = splitCsv(f[4]);
    p.base_url_env = splitCsv(f[5]);
    p.auth = parseAuthKind(f[6]);
    p.credential_envs = splitCsv(f[7]);
    int64_t model_count = 0;
    if (!parsePositive(f[8], model_count)) continue;
    p.models.reserve(static_cast<size_t>(model_count));
    for (int64_t i = 0; i < model_count; ++i) {
      const auto mf = splitTabs(nextLine());
      if (mf.size() != 16) throw std::runtime_error("provider_catalog: malformed model row");
      CatalogModelSpec m;
      m.protocol = std::string(mf[0]);
      m.id = std::string(mf[1]);
      m.name = std::string(mf[2]);
      int64_t ctx = 0, max_tok = 0;
      parsePositive(mf[3], ctx);
      parsePositive(mf[4], max_tok);
      m.context_window = ctx;
      m.max_tokens = static_cast<int>(max_tok);
      for (auto& mod : splitCsv(mf[5])) {
        if (mod == "image") m.input_image = true;
        if (mod == "text") m.input_text = true;
      }
      m.reasoning_efforts = parseEfforts(mf[6]);
      m.reasoning_efforts_specified = true;
      m.has_reasoning_efforts = !m.reasoning_efforts.empty();
      m.base_url = std::string(mf[7]);
      m.thinking_format = std::string(mf[8]);
      m.prompt_cache_key_mode = std::string(mf[9]);
      m.requires_non_null_assistant_content = (mf[10] == "1");
      m.requires_tools_with_tool_history = (mf[11] == "1");
      m.headers = parseHeaders(mf[12]);
      m.supports_long_cache_retention = (mf[13] == "1");
      m.thinking_config = std::string(mf[14]);
      if (mf[15] == "1") m.requires_tool_call_id = 1;
      else if (mf[15] == "0") m.requires_tool_call_id = 0;
      p.models.push_back(std::move(m));
    }
    out.push_back(std::move(p));
  }
  return out;
}

}  // namespace

const std::vector<CatalogProviderSpec>& builtinProviderCatalog() {
  static const std::vector<CatalogProviderSpec> kCatalog = parseCatalogTable();
  return kCatalog;
}

const CatalogProviderSpec* findBuiltinProviderSpec(std::string_view id) {
  for (const auto& p : builtinProviderCatalog()) {
    if (p.id == id) return &p;
  }
  return nullptr;
}

bool isSupportedCatalogProtocol(std::string_view protocol) noexcept {
  return protocol == "anthropic-messages" || protocol == "openai-completions" ||
         protocol == "openai-responses" || protocol == "azure-openai-responses" ||
         protocol == "google-generative-ai" || protocol == "google-vertex" ||
         protocol == "deepseek-messages" || protocol == "bedrock-converse-stream" ||
         protocol == "mistral-conversations" || protocol == "openai-codex-responses" ||
         protocol == "pi-messages" || protocol == "google-interactions";
}

const CatalogModelSpec* findBuiltinModelSpec(const CatalogProviderSpec& provider, std::string_view model_id) {
  for (const auto& m : provider.models) {
    if (m.id == model_id) return &m;
  }
  return nullptr;
}

std::string modelOverrideCatalogError(const CatalogProviderSpec& provider, std::string_view model_id) {
  if (findBuiltinModelSpec(provider, model_id) != nullptr) return {};
  return "llm-pi-ai: provider \"" + provider.id + "\" modelOverrides names \"" + std::string(model_id) +
         "\", which the installed catalog does not describe";
}

compat::ModelDefinition builtinModelToDefinition(const CatalogModelSpec& model) {
  compat::ModelDefinition def;
  def.id = model.id;
  def.name = model.name;
  def.context_window = model.context_window;
  def.max_tokens = model.max_tokens;
  if (model.input_text) def.input_modalities.push_back("text");
  if (model.input_image) def.input_modalities.push_back("image");
  if (def.input_modalities.empty()) def.input_modalities.push_back("text");
  def.reasoning_efforts_specified = model.reasoning_efforts_specified;
  def.has_reasoning_efforts = model.has_reasoning_efforts;
  def.reasoning_efforts = model.reasoning_efforts;
  return def;
}

}  // namespace dsh::llm
