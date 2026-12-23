#include "llm/deepseek/ds_models_catalog.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <fstream>
#include <optional>
#include <unordered_set>

namespace dsh::llm {

namespace {

constexpr std::string_view kProductToken = "deepseek-harness";
constexpr size_t kMaxBadgeTextLength = 12;

struct Semver {
  uint64_t major = 0;
  uint64_t minor = 0;
  uint64_t patch = 0;
  std::vector<std::string> prerelease;
};

bool isAsciiDigits(std::string_view s) noexcept {
  if (s.empty()) return false;
  for (unsigned char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

bool parseSemverNumeric(std::string_view s, uint64_t& out) noexcept {
  if (!isAsciiDigits(s)) return false;
  if (s.size() > 1 && s.front() == '0') return false;
  const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
  return ec == std::errc{} && ptr == s.data() + s.size();
}

// 严格解析 SemVer 2.0：MAJOR.MINOR.PATCH[-PRERELEASE][+BUILD]
std::optional<Semver> parseStrictSemver(std::string_view raw) {
  if (!raw.empty() && (raw.front() == 'v' || raw.front() == 'V')) raw.remove_prefix(1);
  if (const auto plus = raw.find('+'); plus != std::string_view::npos) {
    const std::string_view build = raw.substr(plus + 1);
    if (build.empty()) return std::nullopt;
    raw = raw.substr(0, plus);
  }
  std::string_view pre_str;
  if (const auto dash = raw.find('-'); dash != std::string_view::npos) {
    pre_str = raw.substr(dash + 1);
    if (pre_str.empty()) return std::nullopt;
    raw = raw.substr(0, dash);
  }

  std::array<std::string_view, 3> core_parts;
  size_t pos = 0;
  for (size_t i = 0; i < 3; ++i) {
    const auto dot = raw.find('.', pos);
    if (i < 2 && dot == std::string_view::npos) return std::nullopt;
    if (i == 2 && dot != std::string_view::npos) return std::nullopt;
    core_parts[i] = (dot == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, dot - pos);
    pos = dot + 1;
  }

  Semver sv;
  if (!parseSemverNumeric(core_parts[0], sv.major) ||
      !parseSemverNumeric(core_parts[1], sv.minor) ||
      !parseSemverNumeric(core_parts[2], sv.patch)) {
    return std::nullopt;
  }

  if (!pre_str.empty()) {
    size_t p = 0;
    while (p <= pre_str.size()) {
      const auto dot = pre_str.find('.', p);
      const std::string_view seg =
          (dot == std::string_view::npos) ? pre_str.substr(p) : pre_str.substr(p, dot - p);
      if (seg.empty()) return std::nullopt;
      for (unsigned char c : seg) {
        if (!(std::isalnum(c) || c == '-')) return std::nullopt;
      }
      if (isAsciiDigits(seg) && seg.size() > 1 && seg.front() == '0') return std::nullopt;
      sv.prerelease.emplace_back(seg);
      if (dot == std::string_view::npos) break;
      p = dot + 1;
    }
  }
  return sv;
}

int compareSemver(const Semver& a, const Semver& b) noexcept {
  if (a.major != b.major) return a.major < b.major ? -1 : 1;
  if (a.minor != b.minor) return a.minor < b.minor ? -1 : 1;
  if (a.patch != b.patch) return a.patch < b.patch ? -1 : 1;
  const bool a_pre = !a.prerelease.empty();
  const bool b_pre = !b.prerelease.empty();
  if (!a_pre && !b_pre) return 0;
  if (!a_pre) return 1;   // 正式版 > 预发布版
  if (!b_pre) return -1;

  const size_t n = std::min(a.prerelease.size(), b.prerelease.size());
  for (size_t i = 0; i < n; ++i) {
    const auto& sa = a.prerelease[i];
    const auto& sb = b.prerelease[i];
    if (sa == sb) continue;
    const bool na = isAsciiDigits(sa);
    const bool nb = isAsciiDigits(sb);
    if (na && nb) {
      uint64_t va = 0, vb = 0;
      std::from_chars(sa.data(), sa.data() + sa.size(), va);
      std::from_chars(sb.data(), sb.data() + sb.size(), vb);
      return va < vb ? -1 : 1;
    }
    if (na != nb) return na ? -1 : 1;  // 数字标识符 < 字母标识符
    return sa < sb ? -1 : 1;
  }
  if (a.prerelease.size() != b.prerelease.size()) {
    return a.prerelease.size() < b.prerelease.size() ? -1 : 1;
  }
  return 0;
}

bool isKnownBuiltinDeepSeekModel(std::string_view id) noexcept {
  return id == "deepseek-flash" || id == "deepseek-v4-pro";
}

std::string_view builtinDeepSeekDisplayName(std::string_view id) noexcept {
  if (id == "deepseek-flash") return "DeepSeek-V4.1-Flash";
  if (id == "deepseek-v4-pro") return "DeepSeek-V4-Pro";
  return id;
}

// 校验客户端语言标签（/^[a-z]{2,8}(?:-[a-z0-9]{1,8})*$/）
bool isValidLanguageId(std::string_view s) noexcept {
  size_t pos = 0;
  bool first = true;
  while (pos <= s.size()) {
    const auto dash = s.find('-', pos);
    const std::string_view seg = (dash == std::string_view::npos) ? s.substr(pos) : s.substr(pos, dash - pos);
    if (first) {
      if (seg.size() < 2 || seg.size() > 8) return false;
      for (unsigned char c : seg) {
        if (c < 'a' || c > 'z') return false;
      }
      first = false;
    } else {
      if (seg.empty() || seg.size() > 8) return false;
      for (unsigned char c : seg) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
      }
    }
    if (dash == std::string_view::npos) break;
    pos = dash + 1;
  }
  return !first;
}

// 校验单行可见徽章文本（拒绝控制/换行/Bidi 字符，长度 ≤ 12）
std::optional<std::string> parseBadgeText(const nlohmann::json& val) {
  if (!val.is_string()) return std::nullopt;
  const std::string raw = val.get<std::string>();
  const std::wstring wide = utf::utf8ToWide(raw);

  auto isUnreadable = [](uint32_t cp) noexcept {
    if (cp <= 0x1F || (cp >= 0x7F && cp <= 0x9F)) return true;  // Cc
    if (cp == 0x2028 || cp == 0x2029) return true;              // Zl / Zp
    if (cp == 0x061C || cp == 0x200E || cp == 0x200F ||
        (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069)) {
      return true;  // Bidi_Control
    }
    return false;
  };
  auto isSpaceOrIgnorable = [](uint32_t cp) noexcept {
    if (cp == 0x20 || cp == 0x09 || cp == 0xA0 || cp == 0x3000 || (cp >= 0x2000 && cp <= 0x200A)) return true;
    // 过滤常见 Default_Ignorable_Code_Point（零宽字符/软连字符/BOM），防止纯不可见字符通过校验
    if (cp == 0x00AD || (cp >= 0x200B && cp <= 0x200D) || cp == 0x2060 || cp == 0xFEFF) return true;
    return false;
  };

  size_t first_vis = std::wstring::npos;
  size_t last_vis = 0;
  for (size_t i = 0; i < wide.size(); ++i) {
    uint32_t cp = static_cast<uint32_t>(wide[i]);
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < wide.size()) {
      const uint32_t lo = static_cast<uint32_t>(wide[i + 1]);
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
        ++i;
      }
    }
    if (isUnreadable(cp)) return std::nullopt;
    if (!isSpaceOrIgnorable(cp)) {
      if (first_vis == std::wstring::npos) first_vis = (cp >= 0x10000u) ? i - 1 : i;
      last_vis = i + 1;
    }
  }
  if (first_vis == std::wstring::npos) return std::nullopt;

  const std::wstring trimmed = wide.substr(first_vis, last_vis - first_vis);
  size_t char_count = 0;
  for (size_t i = 0; i < trimmed.size(); ++i) {
    const uint32_t cu = static_cast<uint32_t>(trimmed[i]);
    if (cu >= 0xD800 && cu <= 0xDBFF && i + 1 < trimmed.size()) ++i;
    ++char_count;
  }
  if (char_count == 0 || char_count > kMaxBadgeTextLength) return std::nullopt;
  return utf::wideToUtf8(trimmed);
}

std::optional<compat::ModelBadge> parseBadgeOf(const nlohmann::json& row) {
  if (!row.contains("client_metadata") || row["client_metadata"].is_null()) return std::nullopt;
  if (!row["client_metadata"].is_object()) return std::nullopt;
  const auto& meta = row["client_metadata"];
  const std::string prod(kProductToken);
  if (!meta.contains(prod) || meta[prod].is_null() || !meta[prod].is_object()) return std::nullopt;
  const auto& own = meta[prod];
  if (!own.contains("badge") || own["badge"].is_null() || !own["badge"].is_object()) return std::nullopt;
  const auto& declared = own["badge"];
  if (!declared.contains("text")) return std::nullopt;

  compat::ModelBadge b;
  const auto& tv = declared["text"];
  if (tv.is_string()) {
    auto parsed = parseBadgeText(tv);
    if (!parsed) return std::nullopt;
    b.text = std::move(*parsed);
  } else if (tv.is_object()) {
    for (auto it = tv.begin(); it != tv.end(); ++it) {
      if (!isValidLanguageId(it.key())) return std::nullopt;
      auto parsed = parseBadgeText(it.value());
      if (!parsed) return std::nullopt;
      b.text_i18n[it.key()] = std::move(*parsed);
    }
    if (!b.text_i18n.contains("en")) return std::nullopt;
  } else {
    return std::nullopt;
  }

  b.tone = "neutral";
  if (declared.contains("tone") && declared["tone"].is_string()) {
    const std::string t = declared["tone"].get<std::string>();
    if (t == "neutral" || t == "info" || t == "success" || t == "warning") {
      b.tone = t;
    }
  }
  return b;
}

}  // namespace

std::string resolveDeepSeekModelListingUrl(std::string_view base_url) {
  const auto scheme_pos = base_url.find("://");
  if (scheme_pos == std::string_view::npos) {
    return "https://api.deepseek.com/models";
  }
  const size_t host_start = scheme_pos + 3;
  const size_t path_pos = base_url.find('/', host_start);
  const std::string_view origin =
      (path_pos == std::string_view::npos) ? base_url : base_url.substr(0, path_pos);
  return std::string(origin) + "/models";
}

void applyBuiltinDeepSeekReasoningEfforts(compat::ModelDefinition& model) {
  if (model.id == "deepseek-flash") {
    model.reasoning_efforts_specified = true;
    model.has_reasoning_efforts = true;
    model.reasoning_efforts = {{"off", ""}, {"low", "low"}, {"high", "high"}, {"max", "max"}};
  } else if (model.id == "deepseek-v4-pro") {
    model.reasoning_efforts_specified = true;
    model.has_reasoning_efforts = true;
    model.reasoning_efforts = {{"off", ""}, {"low", "low"}, {"high", "high"}, {"max", "max"}};
  }
}

Result<std::vector<compat::ModelDefinition>> parseDeepSeekModelListingJson(
    std::string_view json_body,
    std::string_view client_version) {
  nlohmann::json body;
  try {
    body = nlohmann::json::parse(json_body);
  } catch (const std::exception& ex) {
    return Error::make(ErrorDomain::Llm, "INVALID_RESPONSE",
                       std::string("DeepSeek /models returned invalid JSON: ") + ex.what());
  }
  if (!body.is_object() || !body.contains("data") || !body["data"].is_array()) {
    return Error::make(ErrorDomain::Llm, "INVALID_RESPONSE",
                       "DeepSeek model listing has no \"data\" array");
  }

  const auto current_sv = parseStrictSemver(client_version);
  const std::string prod_key(kProductToken);

  std::vector<compat::ModelDefinition> models;
  std::unordered_set<std::string> seen;

  for (const auto& row : body["data"]) {
    if (!row.is_object()) continue;
    const std::string id = row.value("id", std::string{});
    if (id.empty() || !seen.insert(id).second) continue;

    // 目录可见性门禁：
    // 1. 声明合法 client_requirements["deepseek-harness"].min_version 时按 SemVer 2.0 门禁判定；
    // 2. 未声明需求时仅放行内置已知模型，隐藏未知模型；
    // 3. 声明格式非法时拒绝该条目。
    bool has_min_version = false;
    bool req_ok = true;
    if (row.contains("client_requirements")) {
      if (!row["client_requirements"].is_object()) {
        req_ok = false;
      } else if (row["client_requirements"].contains(prod_key)) {
        const auto& own = row["client_requirements"][prod_key];
        if (!own.is_object()) {
          req_ok = false;
        } else if (own.contains("min_version")) {
          has_min_version = true;
          if (!own["min_version"].is_string()) {
            req_ok = false;
          } else {
            const auto min_sv = parseStrictSemver(own["min_version"].get<std::string>());
            if (!min_sv.has_value() || !current_sv.has_value() ||
                compareSemver(*current_sv, *min_sv) < 0) {
              req_ok = false;
            }
          }
        }
      }
    }
    if (!req_ok) continue;
    if (!has_min_version && !isKnownBuiltinDeepSeekModel(id)) continue;

    // 过滤支持 anthropic_messages 能力且具备文本输出的模型
    if (!row.contains("api_capabilities") || !row["api_capabilities"].is_object()) continue;
    const auto& caps = row["api_capabilities"];
    if (!caps.contains("anthropic_messages") || !caps["anthropic_messages"].is_object()) continue;
    const auto& messages_cap = caps["anthropic_messages"];

    if (row.contains("output_modalities")) {
      if (!row["output_modalities"].is_array()) continue;
      bool has_text_out = false;
      for (const auto& om : row["output_modalities"]) {
        if (om.is_string() && om.get<std::string>() == "text") {
          has_text_out = true;
          break;
        }
      }
      if (!has_text_out) continue;
    }

    std::vector<std::string> inputs;
    if (!row.contains("input_modalities")) {
      inputs.push_back("text");
    } else if (row["input_modalities"].is_array()) {
      for (const auto& im : row["input_modalities"]) {
        if (!im.is_string()) continue;
        const std::string mod = im.get<std::string>();
        if ((mod == "text" || mod == "image") &&
            std::find(inputs.begin(), inputs.end(), mod) == inputs.end()) {
          inputs.push_back(mod);
        }
      }
    }
    if (inputs.empty()) continue;

    compat::ModelDefinition m;
    m.id = id;
    m.name = row.contains("name") && row["name"].is_string() && !row["name"].get<std::string>().empty()
                 ? row["name"].get<std::string>()
                 : std::string(builtinDeepSeekDisplayName(id));
    if (row.contains("context_window") && !row["context_window"].is_null()) {
      if (!row["context_window"].is_number_integer()) continue;
      const int64_t cw = row["context_window"].get<int64_t>();
      if (cw <= 0) continue;
      m.context_window = cw;
    } else {
      m.context_window = 1'048'576;
    }
    if (row.contains("max_output_tokens") && !row["max_output_tokens"].is_null()) {
      if (!row["max_output_tokens"].is_number_integer()) continue;
      const int mt = row["max_output_tokens"].get<int>();
      if (mt <= 0) continue;
      m.max_tokens = mt;
    } else {
      m.max_tokens = 256'000;
    }
    m.input_modalities = std::move(inputs);

    // 解析动态中段系统提示与工具变更策略（缺省时继承内置已知模型默认能力）
    if (messages_cap.contains("system_prompt_update") && !messages_cap["system_prompt_update"].is_null()) {
      const std::string spu =
          messages_cap["system_prompt_update"].is_string() ? messages_cap["system_prompt_update"].get<std::string>() : "";
      m.system_prompt_update = (spu == "in-history") ? "in-history" : "leading-only";
    } else if (id == "deepseek-flash") {
      m.system_prompt_update = "in-history";
    }
    if (messages_cap.contains("tool_update") && !messages_cap["tool_update"].is_null()) {
      const std::string tu =
          messages_cap["tool_update"].is_string() ? messages_cap["tool_update"].get<std::string>() : "";
      m.tool_update = (tu == "in-history" || tu == "addition-only") ? tu : "leading-only";
    } else if (id == "deepseek-flash") {
      m.tool_update = "addition-only";
    }

    // 解析可选模型选择器徽章（非法徽章仅忽略，绝不隐藏模型）
    m.badge = parseBadgeOf(row);

    applyBuiltinDeepSeekReasoningEfforts(m);
    models.push_back(std::move(m));
  }

  if (models.empty()) {
    return Error::make(ErrorDomain::Llm, "INVALID_RESPONSE",
                       "DeepSeek model listing contains no usable Messages model");
  }
  return models;
}

DsModelsCatalog::DsModelsCatalog(std::filesystem::path dsh_home,
                                 std::shared_ptr<net::IHttpTransport> transport)
    : cache_path_(std::move(dsh_home) / "cache" / "deepseek-models.json"),
      transport_(std::move(transport)) {}

DsModelsCatalog::~DsModelsCatalog() {
  stop_src_.request_stop();
  std::jthread worker_to_join;
  {
    std::scoped_lock lk(mu_);
    worker_to_join = std::move(refresh_worker_);
  }
  if (worker_to_join.joinable()) {
    worker_to_join.join();
  }
}

std::optional<std::vector<compat::ModelDefinition>> DsModelsCatalog::loadCached(
    std::string_view base_url,
    bool* out_is_fresh) const {
  if (out_is_fresh != nullptr) *out_is_fresh = false;
  const std::string origin_url = resolveDeepSeekModelListingUrl(base_url);

  std::scoped_lock lk(mu_);
  std::ifstream in(compat::toNativeLongPath(cache_path_), std::ios::binary);
  if (!in) return std::nullopt;
  try {
    std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto j = nlohmann::json::parse(raw);
    if (!j.is_object() || j.value("listingUrl", std::string{}) != origin_url ||
        !j.contains("models") || !j["models"].is_array()) {
      return std::nullopt;
    }
    const int64_t fetched_at = j.value("fetchedAtMs", int64_t{0});
    std::vector<compat::ModelDefinition> out;
    for (const auto& item : j["models"]) {
      if (!item.is_object()) continue;
      compat::ModelDefinition m;
      m.id = item.value("id", std::string{});
      if (m.id.empty()) continue;
      m.name = item.value("name", m.id);
      m.context_window = item.value("contextWindow", int64_t{1'048'576});
      m.max_tokens = item.value("maxTokens", 256'000);
      if (item.contains("inputModalities") && item["inputModalities"].is_array()) {
        for (const auto& im : item["inputModalities"]) {
          if (im.is_string()) m.input_modalities.push_back(im.get<std::string>());
        }
      }
      if (m.input_modalities.empty()) m.input_modalities.push_back("text");
      m.system_prompt_update = item.value("systemPromptUpdate", std::string{});
      if (m.system_prompt_update.empty() && m.id == "deepseek-flash") m.system_prompt_update = "in-history";
      m.tool_update = item.value("toolUpdate", std::string{});
      if (m.tool_update.empty() && m.id == "deepseek-flash") m.tool_update = "addition-only";
      if (item.contains("badge") && item["badge"].is_object()) {
        const auto& bj = item["badge"];
        compat::ModelBadge b;
        b.tone = bj.value("tone", std::string{"neutral"});
        b.text = bj.value("text", std::string{});
        if (bj.contains("textI18n") && bj["textI18n"].is_object()) {
          for (auto it = bj["textI18n"].begin(); it != bj["textI18n"].end(); ++it) {
            if (it.value().is_string()) b.text_i18n[it.key()] = it.value().get<std::string>();
          }
        }
        if (!b.empty()) m.badge = std::move(b);
      }
      applyBuiltinDeepSeekReasoningEfforts(m);
      out.push_back(std::move(m));
    }
    if (out.empty()) return std::nullopt;
    if (out_is_fresh != nullptr) {
      *out_is_fresh = (nowEpochMs() - fetched_at) < kCacheTtlMs;
    }
    return out;
  } catch (...) {
    return std::nullopt;
  }
}

Result<std::vector<compat::ModelDefinition>> DsModelsCatalog::fetchAndCache(
    std::string_view base_url,
    const std::vector<std::pair<std::string, std::string>>& auth_headers,
    std::stop_token stop) {
  if (!transport_) {
    return Error::make(ErrorDomain::Network, "NO_TRANSPORT", "HTTP transport unavailable");
  }
  const std::string url = resolveDeepSeekModelListingUrl(base_url);
  net::HttpRequest req;
  req.method = "GET";
  req.url = url;
  req.idle_timeout_ms = 5'000;
  req.allow_redirects = false;
  req.headers.emplace_back("Accept", "application/json");
  for (const auto& [hk, hv] : auth_headers) {
    req.headers.emplace_back(hk, hv);
  }

  auto resp = transport_->sendBuffered(req, stop);
  if (!resp) return resp.error();
  const int status = resp.value().first.status_code;
  if (status < 200 || status >= 300) {
    return Error::make(ErrorDomain::Llm, "HTTP_" + std::to_string(status),
                       url + " answered HTTP " + std::to_string(status));
  }

  auto parsed = parseDeepSeekModelListingJson(resp.value().second);
  if (!parsed) return parsed.error();

  nlohmann::json arr = nlohmann::json::array();
  for (const auto& m : parsed.value()) {
    nlohmann::json entry = {
        {"id", m.id},
        {"name", m.name},
        {"contextWindow", m.context_window},
        {"maxTokens", m.max_tokens},
        {"inputModalities", m.input_modalities},
    };
    if (!m.system_prompt_update.empty()) entry["systemPromptUpdate"] = m.system_prompt_update;
    if (!m.tool_update.empty()) entry["toolUpdate"] = m.tool_update;
    if (m.badge.has_value() && !m.badge->empty()) {
      nlohmann::json bj = {{"tone", m.badge->tone}};
      if (!m.badge->text.empty()) bj["text"] = m.badge->text;
      if (!m.badge->text_i18n.empty()) bj["textI18n"] = m.badge->text_i18n;
      entry["badge"] = std::move(bj);
    }
    arr.push_back(std::move(entry));
  }
  const nlohmann::json doc = {
      {"version", 1},
      {"listingUrl", url},
      {"fetchedAtMs", nowEpochMs()},
      {"models", std::move(arr)},
  };

  {
    std::scoped_lock lk(mu_);
    std::error_code ec;
    std::filesystem::create_directories(compat::toNativeLongPath(cache_path_.parent_path()), ec);
    (void)compat::writeFileAtomic(cache_path_, doc.dump(2) + "\n", false);
  }
  return parsed;
}

void DsModelsCatalog::revalidateInBackgroundIfStale(
    std::string base_url,
    std::vector<std::pair<std::string, std::string>> auth_headers,
    std::function<void(const std::vector<compat::ModelDefinition>&)> on_updated) {
  if (auth_headers.empty()) return;
  bool is_fresh = false;
  (void)loadCached(base_url, &is_fresh);
  if (is_fresh) return;

  bool expected = false;
  if (!refreshing_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return;
  }

  std::jthread prev_worker;
  {
    std::scoped_lock lk(mu_);
    if (stop_src_.stop_requested()) {
      refreshing_.store(false, std::memory_order_release);
      return;
    }
    prev_worker = std::move(refresh_worker_);
    const auto tok = stop_src_.get_token();
    refresh_worker_ = std::jthread([this,
                                    url = std::move(base_url),
                                    hdrs = std::move(auth_headers),
                                    cb = std::move(on_updated),
                                    tok]() {
      auto res = fetchAndCache(url, hdrs, tok);
      refreshing_.store(false, std::memory_order_release);
      if (res && !tok.stop_requested() && cb) {
        cb(res.value());
      }
    });
  }
  if (prev_worker.joinable()) {
    prev_worker.join();
  }
}

}  // namespace dsh::llm
