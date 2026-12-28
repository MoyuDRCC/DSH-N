#include "compat/cordis_profile_loader.h"

#include "compat/cordis_yaml_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "compat/cordis_profile_loader_internal.h"

namespace dsh::compat {

using namespace cordis_profile_loader_detail;

namespace cordis_profile_loader_detail {

void ConfigMapper::unknownField(const ConfigSource& src, const std::string& path) {
  addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedField), path,
                "config field '" + path + "' is not supported by DSH-N and was ignored");
}

void ConfigMapper::invalidValue(const ConfigSource& src, const std::string& path, const std::string& detail) {
  addDiagnostic(diags_, src, std::string(kConfigDiagInvalidValue), path,
                "config value for '" + path + "' is invalid and was ignored", detail);
}

void ConfigMapper::platformSkipped(const std::string& rid, const ConfigSource& src) {
  if (platform_diag_done_) return;
  platform_diag_done_ = true;
  addDiagnostic(diags_, src, std::string(kConfigDiagPlatformSkipped), rid,
                "row '" + rid + "' is inactive on this platform and was ignored");
}

void ConfigMapper::taintPlugin(const std::string& rid) {
  if (rid == "ui-cua" || rid == "cua-windows") cfg_.plugins["computer-use"].enabled = false;
  else if (rid == "subagent") cfg_.plugins["subagent"].enabled = false;
  else if (rid == "web") cfg_.plugins["web-search"].enabled = false;
  else if (rid == "progress-updates") cfg_.progress_updates_disabled = true;
  else if (rid == "timeline-experimental") cfg_.plugins["timeline"].enabled = false;
  else if (rid == "agent-loop") cfg_.plugins["agent-loop"].enabled = false;
  else if (rid == "pwsh-sandbox" || rid == "bash-sandbox") cfg_.plugins["shell"].enabled = false;
  else if (rid == "cot-translation") cfg_.plugins["cot-translation"].enabled = false;
  else if (rid == "plugin-market") cfg_.plugins["plugin-market"].enabled = false;
  else if (rid == "compaction-basic") {
    cfg_.compaction_basic = CompactionBasicConfig{};
    cfg_.compaction_basic_valid = false;
    cfg_.compaction_basic_error = "compaction-basic configuration cannot be applied; automatic compaction is disabled";
    std::erase_if(sources_, [](const ConfigSource& s) { return s.key.starts_with("compaction-basic."); });
  }
}

void ConfigMapper::parseRetryPolicy(const OJson& v, RetryPolicyConfig& out, const ConfigSource& src, const std::string& base) {
  if (v.is_null()) return;
  if (!v.is_object()) {
    invalidValue(src, base, "retryPolicy must be a mapping");
    return;
  }
  for (auto it = v.begin(); it != v.end(); ++it) {
    const std::string& k = it.key();
    const OJson& x = it.value();
    if (k == "mode") {
      if (x.is_string()) {
        out.mode = x.get<std::string>();
        putSource(sources_, src, base + ".mode");
      }
    } else if (k == "maxRetries") {
      if (const auto n = asInt(x); n && *n >= 0) {
        out.max_retries = static_cast<int>(*n);
        putSource(sources_, src, base + ".maxRetries");
      }
    } else if (k == "retryableCodes") {
      if (x.is_array()) {
        out.retryable_codes.clear();
        for (const auto& c : x) {
          if (c.is_string() && !c.get_ref<const std::string&>().empty()) out.retryable_codes.push_back(c.get<std::string>());
        }
        putSource(sources_, src, base + ".retryableCodes");
      }
    } else if (k == "backoff") {
      if (!x.is_object()) {
        invalidValue(src, base + ".backoff", "backoff must be a mapping");
        continue;
      }
      for (auto bit = x.begin(); bit != x.end(); ++bit) {
        const std::string& bk = bit.key();
        if (bk == "initialDelayMs") {
          if (const auto n = asInt(bit.value()); n && *n > 0) {
            out.initial_delay_ms = static_cast<int>(*n);
            putSource(sources_, src, base + ".backoff." + bk);
          }
        } else if (bk == "maxDelayMs") {
          if (const auto n = asInt(bit.value()); n && *n > 0) {
            out.max_delay_ms = static_cast<int>(*n);
            putSource(sources_, src, base + ".backoff." + bk);
          }
        } else if (bk == "jitterRatio") {
          if (const auto d = asDouble(bit.value()); d.has_value()) {
            out.jitter_ratio = *d;
            putSource(sources_, src, base + ".backoff." + bk);
          }
        } else {
          unknownField(src, base + ".backoff." + bk);
        }
      }
    } else {
      unknownField(src, base + "." + k);
    }
  }
}

void ConfigMapper::parseCompat(const OJson& v, ModelRouteProfile& p, const ConfigSource& src, const std::string& base) {
  if (v.is_null()) return;
  if (!v.is_object()) {
    invalidValue(src, base, "compat must be a mapping");
    return;
  }
  for (auto it = v.begin(); it != v.end(); ++it) {
    const std::string& k = it.key();
    const OJson& x = it.value();
    if (k == "promptCacheKeyMode") {
      if (x.is_string()) {
        const std::string s = x.get<std::string>();
        if (s == "auto" || s == "enabled" || s == "disabled") {
          p.compat.prompt_cache_key_mode = s;
          putSource(sources_, src, base + ".promptCacheKeyMode");
        } else {
          invalidValue(src, base + ".promptCacheKeyMode", s);
        }
      }
    } else if (k == "requiresNonNullAssistantContent") {
      if (const auto b = asBool(x); b.has_value()) {
        p.compat.requires_non_null_assistant_content = *b;
        putSource(sources_, src, base + ".requiresNonNullAssistantContent");
      }
    } else if (k == "requiresToolsWithToolHistory") {
      if (const auto b = asBool(x); b.has_value()) {
        p.compat.requires_tools_with_tool_history = *b;
        putSource(sources_, src, base + ".requiresToolsWithToolHistory");
      }
    } else if (k == "thinkingFormat") {
      if (x.is_string() && !x.get_ref<const std::string&>().empty()) {
        p.thinking_format = x.get<std::string>();
        putSource(sources_, src, base + ".thinkingFormat");
      }
    } else {
      unknownField(src, base + "." + k);
    }
  }
}

ModelDefinition ConfigMapper::parsePiModel(const OJson& m, const ConfigSource& src, const std::string& base) {
  ModelDefinition md;
  if (!m.is_object()) {
    invalidValue(src, base, "model entry must be a mapping");
    return md;
  }
  if (m.contains("id")) md.id = scalarText(m["id"]);
  const std::string prefix = base + "." + (md.id.empty() ? std::string("?") : md.id);
  for (auto it = m.begin(); it != m.end(); ++it) {
    const std::string& k = it.key();
    const OJson& x = it.value();
    if (k == "id") {
      putSource(sources_, src, prefix + ".id");
    } else if (k == "name") {
      md.name = scalarText(x);
      putSource(sources_, src, prefix + ".name");
    } else if (k == "contextWindow") {
      if (const auto n = asInt(x); n.has_value()) {
        md.context_window = *n;
        putSource(sources_, src, prefix + ".contextWindow");
      }
    } else if (k == "maxTokens") {
      if (const auto n = asInt(x); n.has_value()) {
        md.max_tokens = static_cast<int>(*n);
        putSource(sources_, src, prefix + ".maxTokens");
      }
    } else if (k == "input" || k == "inputModalities") {
      if (x.is_array()) {
        md.input_modalities.clear();
        for (const auto& mod : x) {
          if (mod.is_string() && !mod.get_ref<const std::string&>().empty()) md.input_modalities.push_back(mod.get<std::string>());
        }
        putSource(sources_, src, prefix + "." + k);
      }
    } else if (k == "reasoningEfforts") {
      if (x.is_boolean() && !x.get<bool>()) {
        md.reasoning_efforts_specified = true;
        md.has_reasoning_efforts = false;
        md.reasoning_efforts.clear();
        putSource(sources_, src, prefix + ".reasoningEfforts");
      } else if (x.is_object()) {
        md.reasoning_efforts_specified = true;
        md.has_reasoning_efforts = true;
        md.reasoning_efforts.clear();
        for (auto e = x.begin(); e != x.end(); ++e) {
          const std::string wire = e.value().is_null() ? std::string() : scalarText(e.value());
          md.reasoning_efforts.emplace_back(e.key(), wire);
        }
        putSource(sources_, src, prefix + ".reasoningEfforts");
      }
    } else {
      unknownField(src, prefix + "." + k);
    }
  }
  if (!md.id.empty()) {
    if (md.name.empty()) md.name = md.id;
    sortReasoningEfforts(md.reasoning_efforts);
  }
  return md;
}

ModelDefinition ConfigMapper::parseDeepSeekModel(const OJson& m, const ConfigSource& src, const std::string& base) {
  ModelDefinition md;
  if (!m.is_object()) {
    invalidValue(src, base, "model entry must be a mapping");
    return md;
  }
  if (m.contains("id")) md.id = scalarText(m["id"]);
  const std::string prefix = base + "." + (md.id.empty() ? std::string("?") : md.id);
  for (auto it = m.begin(); it != m.end(); ++it) {
    const std::string& k = it.key();
    const OJson& x = it.value();
    if (k == "id") {
      putSource(sources_, src, prefix + ".id");
    } else if (k == "name") {
      md.name = scalarText(x);
      putSource(sources_, src, prefix + ".name");
    } else if (k == "contextWindow") {
      if (const auto n = asInt(x); n.has_value()) {
        md.context_window = *n;
        putSource(sources_, src, prefix + ".contextWindow");
      }
    } else if (k == "maxTokens") {
      if (const auto n = asInt(x); n.has_value()) {
        md.max_tokens = static_cast<int>(*n);
        putSource(sources_, src, prefix + ".maxTokens");
      }
    } else if (k == "inputModalities" || k == "input") {
      if (x.is_array()) {
        md.input_modalities.clear();
        for (const auto& mod : x) {
          if (mod.is_string() && !mod.get_ref<const std::string&>().empty()) md.input_modalities.push_back(mod.get<std::string>());
        }
        putSource(sources_, src, prefix + "." + k);
      }
    } else {
      unknownField(src, prefix + "." + k);
    }
  }
  if (!md.id.empty() && md.name.empty()) md.name = md.id;
  return md;
}

void ConfigMapper::applyFinalDisabled(const RowInfo& row) {
  if (!row.disabled.present) return;
  const std::string& rid = row.id;
  ConfigSource src = row.disabled.src;
  src.row_id = rid;
  const bool is_other_shell = rid == kOtherShellSectionId;
  if (row.disabled.is_js) {
    addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedJs), rid + ".disabled",
                  "!!js expression in '" + rid + ".disabled' cannot be evaluated by the native runtime; the row is treated as disabled",
                  row.disabled.js_source);
    disabled_rows_.insert(rid);
    taintPlugin(rid);
    return;
  }
  if (rid == "progress-updates") {
    if (row.disabled.value) cfg_.progress_updates_disabled = true;
    else cfg_.progress_updates_disabled = false;
    disabled_rows_.insert(rid);
    return;
  }
  if (rid == "pwsh-sandbox" || rid == "bash-sandbox") {
    if (is_other_shell) {
      platformSkipped(rid, src);
      return;
    }
    cfg_.plugins["shell"].enabled = !row.disabled.value;
    disabled_rows_.insert(rid);
    return;
  }
  if (rid == "ui-cua" || rid == "cua-windows") {
    cfg_.plugins["computer-use"].enabled = !row.disabled.value;
    disabled_rows_.insert(rid);
    return;
  }
  const bool plugin_row = rid == "subagent" || rid == "web" || rid == "timeline-experimental" || rid == "agent-loop" ||
                          rid == "cot-translation" || rid == "plugin-market";
  if (plugin_row) {
    const std::string pid = rid == "web" ? "web-search" : (rid == "timeline-experimental" ? "timeline" : rid);
    cfg_.plugins[pid].enabled = !row.disabled.value;
    disabled_rows_.insert(rid);
    return;
  }
  if (rid == "llm-pi-ai" || rid == "llm-deepseek") {
    if (row.disabled.value) {
      disabled_rows_.insert(rid);
      addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedOption), rid + ".disabled",
                    "DSH-N cannot disable the built-in '" + rid + "' adapter row; its configured routes are ignored");
    }
    return;
  }
  if (rid == "compaction-basic") {
    if (!row.disabled.value) return;
    cfg_.compaction_basic = CompactionBasicConfig{};
    cfg_.compaction_basic_valid = false;
    cfg_.compaction_basic_error = "compaction-basic row is disabled; automatic compaction is disabled";
    std::erase_if(sources_, [](const ConfigSource& s) { return s.key.starts_with("compaction-basic."); });
    disabled_rows_.insert(rid);
    return;
  }
  if (!isMappedRowId(rid)) return;
  if (row.disabled.value) {
    disabled_rows_.insert(rid);
    addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedOption), rid + ".disabled",
                  "disabled override on configuration-only row '" + rid + "' cannot be applied by DSH-N; its configuration is ignored");
  }
}

void ConfigMapper::applyPiProvider(const OJson& pv, const std::string& pid, const ConfigSource& src) {
  const std::string base = "llm-pi-ai.providers." + pid;
  if (!pv.is_object()) {
    invalidValue(src, base, "provider must be a mapping");
    return;
  }
  ModelRouteProfile p;
  p.provider_id = pid;
  p.display_name = pid;
  for (auto it = pv.begin(); it != pv.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "displayName") {
      if (v.is_string() && !v.get_ref<const std::string&>().empty()) {
        p.display_name = v.get<std::string>();
        putSource(sources_, src, base + ".displayName");
      }
    } else if (k == "apiKeyEnv") {
      p.api_key_env = scalarText(v);
      putSource(sources_, src, base + ".apiKeyEnv");
    } else if (k == "api") {
      p.protocol = scalarText(v);
      // 只有显式且非空的 api: 才算协议覆盖；缺省协议在 upsert 时回退到兼容默认值
      p.api_explicit = !p.protocol.empty();
      putSource(sources_, src, base + ".api");
    } else if (k == "baseURL") {
      p.base_url = scalarText(v);
      putSource(sources_, src, base + ".baseURL");
    } else if (k == "requestImageMaxDimension") {
      const auto n = asInt(v);
      if (n && *n > 0 && *n <= (std::numeric_limits<int>::max)()) {
        p.request_image_max_dimension = static_cast<int>(*n);
        putSource(sources_, src, base + ".requestImageMaxDimension");
      }
    } else if (k == "models") {
      p.models_overridden = true;
      putSource(sources_, src, base + ".models");
      if (v.is_array()) {
        for (const auto& m : v) {
          ModelDefinition md = parsePiModel(m, src, base + ".models");
          if (!md.id.empty()) p.models.push_back(std::move(md));
        }
      }
    } else if (k == "retryPolicy") {
      p.retry_policy = RetryPolicyConfig{};
      putSource(sources_, src, base + ".retryPolicy");
      parseRetryPolicy(v, p.retry_policy, src, base + ".retryPolicy");
    } else if (k == "compat") {
      putSource(sources_, src, base + ".compat");
      parseCompat(v, p, src, base + ".compat");
    } else if (k == "headers") {
      if (!v.is_object()) {
        invalidValue(src, base + ".headers", "headers must be a mapping");
        continue;
      }
      for (auto hit = v.begin(); hit != v.end(); ++hit) {
        if (hit.value().is_structured()) {
          invalidValue(src, base + ".headers." + hit.key(), "header value must be a scalar");
          continue;
        }
        p.headers.emplace_back(hit.key(), scalarText(hit.value()));
        putSource(sources_, src, base + ".headers." + hit.key());
      }
    } else if (k == "modelOverrides") {
      if (!v.is_object()) {
        invalidValue(src, base + ".modelOverrides", "modelOverrides must be a mapping");
        continue;
      }
      for (auto mit = v.begin(); mit != v.end(); ++mit) {
        const std::string& mid = mit.key();
        const std::string obase = base + ".modelOverrides." + mid;
        if (!mit.value().is_object()) {
          invalidValue(src, obase, "model override must be a mapping");
          continue;
        }
        ModelOverride mo;
        for (auto oit = mit.value().begin(); oit != mit.value().end(); ++oit) {
          const std::string& ok = oit.key();
          const OJson& ov = oit.value();
          if (ok == "name") {
            mo.name = scalarText(ov);
            putSource(sources_, src, obase + ".name");
          } else if (ok == "contextWindow") {
            if (const auto n = asInt(ov); n && *n > 0) {
              mo.context_window = *n;
              putSource(sources_, src, obase + ".contextWindow");
            }
          } else if (ok == "maxTokens") {
            if (const auto n = asInt(ov); n && *n > 0) {
              mo.max_tokens = static_cast<int>(*n);
              putSource(sources_, src, obase + ".maxTokens");
            }
          } else if (ok == "input" || ok == "inputModalities") {
            if (ov.is_array()) {
              mo.input_modalities.clear();
              for (const auto& mod : ov) {
                if (mod.is_string() && !mod.get_ref<const std::string&>().empty()) mo.input_modalities.push_back(mod.get<std::string>());
              }
              putSource(sources_, src, obase + "." + ok);
            }
          } else if (ok == "reasoningEfforts") {
            if (ov.is_boolean() && !ov.get<bool>()) {
              mo.disable_reasoning = true;
              mo.reasoning_efforts_specified = false;
              mo.reasoning_efforts.clear();
              putSource(sources_, src, obase + ".reasoningEfforts");
            } else if (ov.is_object()) {
              mo.disable_reasoning = false;
              mo.reasoning_efforts_specified = true;
              mo.reasoning_efforts.clear();
              for (auto e = ov.begin(); e != ov.end(); ++e) {
                const std::string wire = e.value().is_null() ? std::string() : scalarText(e.value());
                mo.reasoning_efforts.emplace_back(e.key(), wire);
              }
              putSource(sources_, src, obase + ".reasoningEfforts");
            }
          } else {
            unknownField(src, obase + "." + ok);
          }
        }
        bool replaced = false;
        for (auto& existing_mo : p.model_overrides) {
          if (existing_mo.first == mid) {
            existing_mo.second = std::move(mo);
            replaced = true;
            break;
          }
        }
        if (!replaced) p.model_overrides.emplace_back(mid, std::move(mo));
      }
    } else if (k == "thinkingBudgets") {
      if (!v.is_object()) {
        invalidValue(src, base + ".thinkingBudgets", "thinkingBudgets must be a mapping");
        continue;
      }
      for (auto bit = v.begin(); bit != v.end(); ++bit) {
        const std::string& bk = bit.key();
        std::optional<int64_t>* slot = nullptr;
        if (bk == "minimal") slot = &p.thinking_budgets.minimal;
        else if (bk == "low") slot = &p.thinking_budgets.low;
        else if (bk == "medium") slot = &p.thinking_budgets.medium;
        else if (bk == "high") slot = &p.thinking_budgets.high;
        if (slot == nullptr) {
          unknownField(src, base + ".thinkingBudgets." + bk);
          continue;
        }
        if (const auto n = asInt(bit.value()); n && *n >= 0) {
          *slot = *n;
          putSource(sources_, src, base + ".thinkingBudgets." + bk);
        }
      }
    } else if (k == "cacheRetention") {
      const std::string s = scalarText(v);
      if (s == "none" || s == "short" || s == "long") {
        p.cache_retention = s;
        putSource(sources_, src, base + ".cacheRetention");
      } else {
        invalidValue(src, base + ".cacheRetention", s);
      }
    } else if (k == "transport") {
      const std::string s = scalarText(v);
      if (s == "sse" || s == "websocket" || s == "websocket-cached" || s == "auto") {
        p.transport = s;
        putSource(sources_, src, base + ".transport");
      } else {
        invalidValue(src, base + ".transport", s);
      }
    } else if (k == "timeoutMs") {
      if (const auto n = asInt(v); n && *n >= 0) {
        p.timeout_ms = *n;
        putSource(sources_, src, base + ".timeoutMs");
      }
    } else {
      unknownField(src, base + "." + k);
    }
  }
  upsertProviderProfile(cfg_.custom_providers, std::move(p));
}

}  // namespace cordis_profile_loader_detail

RowInfo& ensureRow(RowComposition& comp, const std::string& id, const ConfigSource& src) {
  auto it = comp.rows.find(id);
  if (it != comp.rows.end()) return it->second;
  RowInfo row;
  row.id = id;
  row.origin = src;
  row.origin.row_id = id;
  auto [inserted, ok] = comp.rows.emplace(id, std::move(row));
  (void)ok;
  comp.row_order.push_back(id);
  return inserted->second;
}

// 受限的 disabled: !!js 求值：只支持平台/架构常量、字符串/布尔字面量、比较与逻辑运算，
// 足以正确判定官方层（如 cua.patch.yml）的平台门控，不执行任意 JS。
namespace disabled_js {
struct Value {
  bool is_bool = false;
  bool b = false;
  std::string s;
};
struct Parser {
  std::string_view src;
  size_t pos = 0;
  bool ok = true;

  void ws() {
    while (pos < src.size() && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\n' || src[pos] == '\r')) ++pos;
  }
  bool eat(std::string_view token) {
    ws();
    if (src.substr(pos, token.size()) == token) {
      pos += token.size();
      return true;
    }
    return false;
  }
  std::optional<Value> parseOr() {
    auto left = parseAnd();
    if (!left) return std::nullopt;
    while (ok) {
      const size_t save = pos;
      if (!eat("||")) { pos = save; break; }
      auto right = parseAnd();
      if (!right) return std::nullopt;
      left = Value{true, truthy(*left) || truthy(*right), {}};
    }
    return left;
  }
  std::optional<Value> parseAnd() {
    auto left = parseUnary();
    if (!left) return std::nullopt;
    while (ok) {
      const size_t save = pos;
      if (!eat("&&")) { pos = save; break; }
      auto right = parseUnary();
      if (!right) return std::nullopt;
      left = Value{true, truthy(*left) && truthy(*right), {}};
    }
    return left;
  }
  std::optional<Value> parseUnary() {
    if (eat("!")) {
      auto v = parseUnary();
      if (!v) return std::nullopt;
      return Value{true, !truthy(*v), {}};
    }
    return parseCompare();
  }
  std::optional<Value> parseCompare() {
    auto left = parsePrimary();
    if (!left) return std::nullopt;
    ws();
    static constexpr const char* ops[] = {"===", "!==", "==", "!="};
    for (const char* op : ops) {
      if (src.substr(pos, std::strlen(op)) != op) continue;
      pos += std::strlen(op);
      auto right = parsePrimary();
      if (!right) return std::nullopt;
      const bool equal = scalar(*left) == scalar(*right);
      return Value{true, std::string_view(op).starts_with("!=") ? !equal : equal, {}};
    }
    return left;
  }
  std::optional<Value> parsePrimary() {
    ws();
    if (pos >= src.size()) return std::nullopt;
    if (src[pos] == '(') {
      ++pos;
      auto v = parseOr();
      if (!v || !eat(")")) return std::nullopt;
      return v;
    }
    if (src[pos] == '\'' || src[pos] == '"') {
      const char quote = src[pos++];
      std::string out;
      while (pos < src.size() && src[pos] != quote) {
        if (src[pos] == '\\' && pos + 1 < src.size()) ++pos;
        out.push_back(src[pos++]);
      }
      if (pos >= src.size()) return std::nullopt;
      ++pos;
      return Value{false, false, out};
    }
    size_t start = pos;
    while (pos < src.size() && (std::isalnum(static_cast<unsigned char>(src[pos])) || src[pos] == '_' || src[pos] == '.')) ++pos;
    if (pos == start) return std::nullopt;
    const std::string_view ident = src.substr(start, pos - start);
    if (ident == "true") return Value{true, true, {}};
    if (ident == "false") return Value{true, false, {}};
    if (ident == "process.platform") {
#if defined(_WIN32)
      return Value{false, false, "win32"};
#elif defined(__APPLE__)
      return Value{false, false, "darwin"};
#else
      return Value{false, false, "linux"};
#endif
    }
    if (ident == "process.arch") {
#if defined(_M_ARM64) || defined(__aarch64__)
      return Value{false, false, "arm64"};
#else
      return Value{false, false, "x64"};
#endif
    }
    return std::nullopt;
  }
  static bool truthy(const Value& v) { return v.is_bool ? v.b : !v.s.empty(); }
  static std::string scalar(const Value& v) { return v.is_bool ? (v.b ? "true" : "false") : v.s; }
};
}  // namespace disabled_js

std::optional<bool> evaluateDisabledJs(const std::string& expr) {
  disabled_js::Parser p{expr, 0, true};
  auto v = p.parseOr();
  p.ws();
  if (!v || !p.ok || p.pos != expr.size()) return std::nullopt;
  return disabled_js::Parser::truthy(*v);
}

void applyDisabledValue(RowInfo& row, const OJson& v, const ConfigSource& src, std::vector<ConfigDiagnostic>& diags) {
  ConfigSource s = src;
  s.row_id = row.id;
  if (isJsExpr(v)) {
    row.disabled.present = true;
    row.disabled.src = s;
    row.disabled.js_source = v["__jsExpr"].get<std::string>();
    if (const auto evaluated = evaluateDisabledJs(row.disabled.js_source); evaluated.has_value()) {
      row.disabled.value = *evaluated;
      row.disabled.is_js = false;
    } else {
      row.disabled.value = true;  // 无法求值：按停用拒绝
      row.disabled.is_js = true;
    }
    return;
  }
  if (const auto b = asBool(v); b.has_value()) {
    row.disabled.present = true;
    row.disabled.value = *b;
    row.disabled.is_js = false;
    row.disabled.js_source.clear();
    row.disabled.src = s;
    return;
  }
  if (v.is_null()) {
    row.disabled.present = true;
    row.disabled.value = false;
    row.disabled.is_js = false;
    row.disabled.js_source.clear();
    row.disabled.src = s;
    return;
  }
  addDiagnostic(diags, s, std::string(kConfigDiagPatchInvalid), row.id + ".disabled",
                "disabled must be a boolean or a !!js expression");
}

void assignInsertIdsInList(OJson& list,
                           std::unordered_set<std::string>& used,
                           uint64_t& next_id);

// group config 数组覆盖是整体替换：先卸载该 group 的整个旧子树（行、子行与已累积的配置片段），再挂载新数组。
void removeGroupChildren(RowComposition& comp, const std::string& group_id) {
  std::unordered_set<std::string> removed;
  std::vector<std::string> stack{group_id};
  while (!stack.empty()) {
    const std::string pid = stack.back();
    stack.pop_back();
    for (const auto& rid : comp.row_order) {
      const auto it = comp.rows.find(rid);
      if (it != comp.rows.end() && it->second.parent_id == pid && removed.insert(rid).second) stack.push_back(rid);
    }
  }
  if (removed.empty()) return;
  comp.removed_child_ids.insert(removed.begin(), removed.end());
  std::erase_if(comp.rows, [&](const auto& kv) { return removed.contains(kv.first); });
  std::erase_if(comp.row_order, [&](const std::string& id) { return removed.contains(id); });
  std::erase_if(comp.fragments, [&](const ConfigFragment& f) { return removed.contains(f.row_id); });
}

// 把一条 patch（id 定向覆盖或 insert 子项）应用到行组合：后写覆盖 disabled/name，config 片段按顺序累积。
// parent_id 仅对 insert 生效：group 的 config 子项与行内 insert 子项记录父行，供 disabled 传播。
void applyRowPatch(RowComposition& comp,
                   const OJson& patch,
                   const ConfigSource& src,
                   std::vector<ConfigDiagnostic>& diags,
                   bool is_insert,
                   const std::string& loc,
                   const std::string& parent_id) {
  if (!patch.is_object()) {
    addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc, "patch entry must be a mapping");
    return;
  }
  const auto id_it = patch.find("id");
  if (id_it == patch.end() || !id_it->is_string() || id_it->get_ref<const std::string&>().empty()) {
    addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc + ".id",
                  "patch entry requires a non-empty string id");
    return;
  }
  const std::string id = id_it->get<std::string>();
  auto existing = comp.rows.find(id);
  if (!is_insert && existing == comp.rows.end() && comp.removed_child_ids.contains(id)) return;
  if (is_insert) comp.removed_child_ids.erase(id);
  if (!is_insert && existing != comp.rows.end()) {
    const auto name_it = patch.find("name");
    if (name_it != patch.end() && name_it->is_string()) {
      const std::string nm = name_it->get<std::string>();
      if (!nm.empty() && existing->second.has_name && existing->second.name != nm) {
        addDiagnostic(diags, src, std::string(kConfigDiagPatchNameMismatch), id,
                      "patch name '" + nm + "' does not match row '" + id + "' name '" + existing->second.name +
                          "'; patch skipped");
        return;
      }
    }
  }
  RowInfo& row = ensureRow(comp, id, src);
  if (is_insert) row.parent_id = parent_id;
  ConfigSource row_src = src;
  row_src.row_id = id;
  const auto name_it = patch.find("name");
  if (name_it != patch.end() && name_it->is_string()) {
    if (is_insert || !row.has_name) {
      row.has_name = true;
      row.name = name_it->get<std::string>();
    }
  }
  for (auto it = patch.begin(); it != patch.end(); ++it) {
    const std::string& key = it.key();
    if (key == "id" || key == "insert" || key == "name" || key == "config" || key == "disabled" || key == "group") continue;
    if (isMappedRowId(id)) {
      addDiagnostic(diags, row_src, std::string(kConfigDiagUnsupportedOption), id + "." + key,
                    "patch option '" + key + "' on row '" + id + "' is not supported by DSH-N and was ignored");
    }
  }
  // 先记录本行 disabled（group 行也要），后续覆盖 disabled:false 才能真正解除组禁用
  const auto dit = patch.find("disabled");
  if (dit != patch.end()) applyDisabledValue(row, *dit, row_src, diags);
  // group 是行自身属性：insert 设置、后续覆盖未声明 group 时沿用既有值
  if (patch.contains("group") && patch["group"].is_boolean()) row.is_group = patch["group"].get<bool>();
  if (row.is_group) {
    auto cit = patch.find("config");
    if (cit != patch.end() && cit->is_array()) {
      // group 的 config 数组赋值先卸载旧子树整体替换，再执行 ensureIds 并逐项挂载新子项
      removeGroupChildren(comp, id);
      OJson configured = *cit;
      assignInsertIdsInList(configured, comp.used_ids, comp.next_auto_id);
      for (size_t j = 0; j < configured.size(); ++j) {
        applyRowPatch(comp, configured[j], row_src, diags, true,
                      loc + ".config[" + std::to_string(j) + "]", id);
      }
    }
    return;
  }
  const auto cit = patch.find("config");
  if (cit != patch.end() && !cit->is_null()) {
    if (isJsExpr(*cit)) {
      ConfigFragment f;
      f.row_id = id;
      f.src = row_src;
      f.from_insert = is_insert;
      f.js_expression = true;
      f.js_source = (*cit)["__jsExpr"].get<std::string>();
      comp.fragments.push_back(std::move(f));
    } else if (cit->is_object()) {
      ConfigFragment f;
      f.row_id = id;
      f.src = row_src;
      f.from_insert = is_insert;
      f.config = *cit;
      comp.fragments.push_back(std::move(f));
    } else {
      addDiagnostic(diags, row_src, std::string(kConfigDiagPatchInvalid), id + ".config",
                    "config must be a mapping");
    }
  }
}

// JS 真值语义：null/false/空串/0 视为缺省 id，其余值（含非空字符串、数字、对象/数组）保留给后续校验
bool isTruthyPatchValue(const OJson& v) {
  if (v.is_null()) return false;
  if (v.is_boolean()) return v.get<bool>();
  if (v.is_string()) return !v.get_ref<const std::string&>().empty();
  if (v.is_number_integer()) return v.get<int64_t>() != 0;
  if (v.is_number_unsigned()) return v.get<uint64_t>() != 0;
  if (v.is_number_float()) return v.get<double>() != 0.0;
  return true;  // 对象（含 !!js）/数组在 JS 中为真；留给后续类型诊断
}

// 预收集各层显式声明的 id，保证自动生成 id 不会撞上任意层（含后续层）的显式 id
void collectDeclaredIds(const OJson& v, std::unordered_set<std::string>& used) {
  if (v.is_object()) {
    const auto id = v.find("id");
    if (id != v.end() && id->is_string() && !id->get_ref<const std::string&>().empty()) {
      used.insert(id->get<std::string>());
    }
    for (auto it = v.begin(); it != v.end(); ++it) collectDeclaredIds(it.value(), used);
  } else if (v.is_array()) {
    for (const auto& item : v) collectDeclaredIds(item, used);
  }
}

// ensureInsertIds：为 insert 列表及其 group config 子项中省略 id 的条目补稳定唯一 id
void assignInsertIdsInList(OJson& list,
                           std::unordered_set<std::string>& used,
                           uint64_t& next_id) {
  if (!list.is_array()) return;
  for (auto& entry : list) {
    if (!entry.is_object()) continue;
    const auto id = entry.find("id");
    if (id == entry.end() || !isTruthyPatchValue(*id)) {
      std::string generated;
      do {
        generated = "dsh-auto-" + std::to_string(next_id++);
      } while (used.contains(generated));
      used.insert(generated);
      entry["id"] = generated;
    }
    const auto group = entry.find("group");
    const auto config = entry.find("config");
    if (group != entry.end() && group->is_boolean() && group->get<bool>() && config != entry.end() &&
        config->is_array()) {
      assignInsertIdsInList(*config, used, next_id);
    }
  }
}

void assignPatchInsertIds(OJson& patch,
                          std::unordered_set<std::string>& used,
                          uint64_t& next_id) {
  if (!patch.is_object()) return;
  const auto ins = patch.find("insert");
  if (ins != patch.end() && ins->is_array()) assignInsertIdsInList(*ins, used, next_id);
}

void handlePatch(RowComposition& comp,
                 const OJson& patch,
                 const ConfigSource& src,
                 std::vector<ConfigDiagnostic>& diags,
                 const std::string& loc) {
  if (!patch.is_object()) {
    addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc, "patch entry must be a mapping");
    return;
  }
  const auto ins = patch.find("insert");
  if (ins != patch.end()) {
    if (!ins->is_array()) {
      addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc + ".insert",
                    "insert must be a sequence of entries");
      return;
    }
    const auto id_it = patch.find("id");
    if (id_it != patch.end() && isTruthyPatchValue(*id_it)) {
      // 行内 insert：向已有 group 行的 config 末尾追加子项；其余键（name/config/disabled）不参与
      if (!id_it->is_string()) {
        addDiagnostic(diags, src, std::string(kConfigDiagPatchInvalid), loc + ".id",
                      "inline insert requires a string target row id; insert skipped");
        return;
      }
      const std::string target_id = id_it->get<std::string>();
      ConfigSource row_src = src;
      row_src.row_id = target_id;
      const auto target = comp.rows.find(target_id);
      if (target == comp.rows.end()) {
        addDiagnostic(diags, row_src, std::string(kConfigDiagPatchInvalid), loc + ".id",
                      "patch insert: target row '" + target_id + "' not found; inline insert skipped");
        return;
      }
      if (!target->second.is_group) {
        addDiagnostic(diags, row_src, std::string(kConfigDiagPatchInvalid), loc + ".id",
                      "patch insert: target row '" + target_id + "' is not a group; inline insert skipped");
        return;
      }
      for (size_t j = 0; j < ins->size(); ++j) {
        applyRowPatch(comp, (*ins)[j], src, diags, true, loc + ".insert[" + std::to_string(j) + "]",
                      target_id);
      }
      return;
    }
    // 顶层匿名 insert：追加到根行集合
    for (size_t j = 0; j < ins->size(); ++j) {
      applyRowPatch(comp, (*ins)[j], src, diags, true, loc + ".insert[" + std::to_string(j) + "]",
                    std::string());
    }
    return;
  }
  applyRowPatch(comp, patch, src, diags, false, loc, std::string());
}

Result<void> mergeCordisProfileLayers(const std::vector<CordisPatchLayer>& layers,
                                      NativeUiConfig& cfg,
                                      std::vector<ConfigSource>* out_sources,
                                      std::vector<ConfigDiagnostic>* out_diagnostics) {
  std::vector<ConfigSource> local_sources;
  std::vector<ConfigDiagnostic> local_diags;
  std::vector<ConfigSource>& sources = out_sources != nullptr ? *out_sources : local_sources;
  std::vector<ConfigDiagnostic>& diags = out_diagnostics != nullptr ? *out_diagnostics : local_diags;

  struct LoadedDoc {
    const CordisPatchLayer* layer;
    yaml::EntryYamlDocument doc;
  };
  std::vector<LoadedDoc> docs;
  docs.reserve(layers.size());
  for (const auto& layer : layers) {
    std::error_code ec;
    const bool exists = std::filesystem::exists(layer.path, ec);
    if (!exists) {
      if (layer.required) {
        return Error::make(ErrorDomain::Io, "CONFIG_PATCH_READ_FAILED",
                           "failed to read overlay " + layer.path.string() + ": file does not exist");
      }
      continue;  // 可选层缺失 = 空层
    }
    std::ifstream in(layer.path, std::ios::binary);
    if (!in.is_open()) {
      return Error::make(ErrorDomain::Io, "CONFIG_PATCH_READ_FAILED",
                         "failed to read patches " + layer.path.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
      return Error::make(ErrorDomain::Io, "CONFIG_PATCH_READ_FAILED",
                         "failed to read patches " + layer.path.string());
    }
    auto doc = yaml::parseEntryYamlDocument(ss.str());
    if (!doc) {
      return Error::make(doc.error().domain, doc.error().code,
                         layer.label + " (" + layer.path.string() + "): " + doc.error().message);
    }
    docs.push_back({&layer, std::move(doc.value())});
  }

  // ensureInsertIds / ensureIds：先收齐全部层显式 id，再按层序为省略 id 的 insert 与 group config 条目
  // 分配确定性唯一 id（insert 在应用前预分配；group config 在挂载时按目标是否 group 补分配）
  RowComposition comp;
  for (const auto& loaded : docs) collectDeclaredIds(loaded.doc.value, comp.used_ids);
  for (auto& loaded : docs) {
    const CordisPatchLayer& layer = *loaded.layer;
    auto& entries = loaded.doc.value;
    for (size_t i = 0; i < entries.size(); ++i) {
      assignPatchInsertIds(entries[i], comp.used_ids, comp.next_auto_id);
      ConfigSource src;
      src.layer = layer.label;
      src.kind = layer.kind;
      src.file = layer.path;
      src.patch_index = static_cast<int>(i);
      src.line = i < loaded.doc.entry_lines.size() ? loaded.doc.entry_lines[i] : 0;
      handlePatch(comp, entries[i], src, diags, "#patch[" + std::to_string(i) + "]");
    }
  }

  // 未知段（未被 DSH-N 映射、也不由 MCP/连接器解析器消费的行）显式诊断
  for (const auto& id : comp.row_order) {
    if (isMappedRowId(id) || isHandledElsewhereRowId(id)) continue;
    const auto it = comp.rows.find(id);
    if (it == comp.rows.end()) continue;
    const std::string& nm = it->second.name;
    const bool retired = id == "ralph" || id == "workflow" || id == "workflow-engine" ||
                         id == "workflowEngine" || id.starts_with("workflow-") ||
                         nm.find("ralph") != std::string::npos || nm.find("workflow") != std::string::npos;
    addDiagnostic(diags, it->second.origin,
                  std::string(retired ? kConfigDiagRetiredFeature : kConfigDiagUnsupportedSection), id,
                  retired ? ("retired feature section '" + id + "' is no longer available; its configuration was ignored")
                          : ("config section '" + id + "' is not mapped by DSH-N and was ignored"));
  }

  ConfigMapper mapper(cfg, sources, diags);
  mapper.run(comp);
  return Result<void>::success();
}

}  // namespace dsh::compat
