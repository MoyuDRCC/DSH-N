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

namespace dsh::compat::cordis_profile_loader_detail {

nlohmann::json& ensureJsonObject(nlohmann::json& parent, const std::string& key) {
  if (!parent.contains(key) || !parent[key].is_object()) parent[key] = nlohmann::json::object();
  return parent[key];
}
void ConfigMapper::applyCuaWindows(const OJson& obj, const ConfigSource& src) {
  const std::string rid = "cua-windows";
  nlohmann::json& ccfg = ensurePluginConfig(cfg_, "computer-use");
  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "offerSkill") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["offer_skill"] = *b;
        saw_cua_win_offer_skill_ = true;
        put(rid + "." + k);
      }
    } else if (k == "progressiveDisclosure") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["progressive_disclosure"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "approvalTimeoutMs") {
      if (v.is_boolean() && !v.get<bool>()) {
        ccfg["approval_timeout_ms"] = 0;
        saw_cua_win_timeout_ = true;
        put(rid + "." + k);
      } else if (const auto n = asInt(v); n && *n >= 0) {
        ccfg["approval_timeout_ms"] = *n;
        saw_cua_win_timeout_ = true;
        put(rid + "." + k);
      }
    } else if (k == "blockSystemInput") {
      if (const auto b = asBool(v); b.has_value()) {
        cua_win_block_input_ = *b;
        cua_win_block_src_ = src;
        cua_win_block_src_.row_id = rid;
        put(rid + "." + k);
      }
    } else if (k == "requireSystemInputApproval") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["requireSystemInputApproval"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "agentPreset") {
      // 字符串原样保留（运行时仍启用程序运行时），但不再选择预设；仅 ptc 不提示迁移
      if (v.is_string()) {
        const std::string preset = v.get<std::string>();
        ccfg["agentPreset"] = preset;
        put(rid + "." + k);
        if (preset != "ptc") {
          const bool builtin = preset == "chat" || preset == "standard" || preset == "minimal";
          std::string msg = "cua-windows.agentPreset '" + preset +
                            "' no longer selects a preset; declare cuaExposedTool: \"cua\" on the target preset";
          if (!builtin && !preset.empty()) {
            msg += " or add presets/" + preset + ".json with cuaExposedTool: \"cua\"";
          }
          addDiagnostic(diags_, src, std::string(kConfigDiagRetiredFeature), rid + "." + k, std::move(msg));
        }
      } else if (v.is_boolean() && !v.get<bool>()) {
        // false 仍表示仅提供原始工具的全量开关
        ccfg["agentPreset"] = false;
        put(rid + "." + k);
      } else {
        addDiagnostic(diags_, src, std::string(kConfigDiagRetiredFeature), rid + "." + k,
                      "cua-windows.agentPreset is retired; configure tool-cua exposedTool (cua or cua_run_code) in each preset instead");
      }
    } else if (k == "recentActivityWindowMs") {
      if (v.is_string() && v.get_ref<const std::string&>() == "off") {
        ccfg["recentActivityWindowMs"] = "off";
        put(rid + "." + k);
      } else if (const auto n = asInt(v); n && *n >= 1) {
        ccfg["recentActivityWindowMs"] = *n;
        put(rid + "." + k);
      }
    } else if (k == "maxAppMatches" || k == "timeoutMs" || k == "maxClickHoldMs" || k == "dragDurationMs" ||
               k == "dragSteps" || k == "maxClipboardBytes") {
      if (const auto n = asInt(v); n && *n >= 0) {
        ccfg[k] = *n;
        put(rid + "." + k);
      }
    } else if (k == "maxElements") {
      if (const auto n = asInt(v); n && *n >= 0) {
        ccfg["max_elements"] = *n;
        put(rid + "." + k);
      }
    } else if (k == "maxDepth") {
      if (const auto n = asInt(v); n && *n >= 0) {
        ccfg["max_depth"] = *n;
        put(rid + "." + k);
      }
    } else if (k == "inputGap") {
      if (!v.is_object()) {
        invalidValue(src, rid + ".inputGap", "inputGap must be a mapping");
        continue;
      }
      nlohmann::json& gap = ensureJsonObject(ccfg, "inputGap");
      for (auto git = v.begin(); git != v.end(); ++git) {
        const std::string& gk = git.key();
        if (gk != "show" && gk != "activate" && gk != "useSystemInput") {
          unknownField(src, rid + ".inputGap." + gk);
          continue;
        }
        if (git.value().is_string() && git.value().get_ref<const std::string&>() == "off") {
          gap[gk] = "off";
          put(rid + ".inputGap." + gk);
          continue;
        }
        if (!git.value().is_object()) {
          invalidValue(src, rid + ".inputGap." + gk, "expected 'off' or a mapping");
          continue;
        }
        nlohmann::json& sub = ensureJsonObject(gap, gk);
        for (auto sit = git.value().begin(); sit != git.value().end(); ++sit) {
          const std::string& sk = sit.key();
          if (sk == "quietForMs" || sk == "maxWaitMs") {
            if (const auto n = asInt(sit.value()); n && *n >= 1) {
              sub[sk] = *n;
              put(rid + ".inputGap." + gk + "." + sk);
            }
          } else if (sk == "events") {
            if (sit.value().is_string()) {
              const std::string ev = sit.value().get<std::string>();
              if (ev == "keyboard" || ev == "all") {
                sub[sk] = ev;
                put(rid + ".inputGap." + gk + "." + sk);
              } else {
                invalidValue(src, rid + ".inputGap." + gk + "." + sk, ev);
              }
            }
          } else {
            unknownField(src, rid + ".inputGap." + gk + "." + sk);
          }
        }
      }
    } else if (k == "standaloneRunCode") {
      if (!v.is_object()) {
        invalidValue(src, rid + ".standaloneRunCode", "standaloneRunCode must be a mapping");
        continue;
      }
      nlohmann::json& root = ensureJsonObject(ccfg, "standaloneRunCode");
      for (auto sit = v.begin(); sit != v.end(); ++sit) {
        const std::string& sk = sit.key();
        if (sk != "runtime" && sk != "executor") {
          unknownField(src, rid + ".standaloneRunCode." + sk);
          continue;
        }
        if (!sit.value().is_object()) {
          invalidValue(src, rid + ".standaloneRunCode." + sk, "expected a mapping");
          continue;
        }
        nlohmann::json& sub = ensureJsonObject(root, sk);
        for (auto fit = sit.value().begin(); fit != sit.value().end(); ++fit) {
          const std::string& fk = fit.key();
          const OJson& fv = fit.value();
          if (fk == "timeoutMs" || fk == "maxTimeoutMs" || fk == "maxOutputBytes" ||
              fk == "maxSubCallsPerMinute" || fk == "maxParallelSubCalls") {
            if (const auto n = asInt(fv); n && *n >= 1) {
              sub[fk] = *n;
              put(rid + ".standaloneRunCode." + sk + "." + fk);
            }
          } else if (fv.is_structured()) {
            unknownField(src, rid + ".standaloneRunCode." + sk + "." + fk);
          } else {
            // 未知标量字段原样保留，供扩展字段无损回写
            sub[fk] = nlohmann::json(fv);
            put(rid + ".standaloneRunCode." + sk + "." + fk);
          }
        }
      }
    } else if (k == "screenshotTarget") {
      if (!v.is_object()) {
        invalidValue(src, rid + ".screenshotTarget", "screenshotTarget must be a mapping");
        continue;
      }
      nlohmann::json& target = ensureJsonObject(ccfg, "screenshotTarget");
      for (auto tit = v.begin(); tit != v.end(); ++tit) {
        const std::string& tk = tit.key();
        if (tk == "longEdge" || tk == "maxBytes") {
          if (const auto n = asInt(tit.value()); n && *n >= 1) {
            target[tk] = *n;
            put(rid + ".screenshotTarget." + tk);
          }
        } else {
          unknownField(src, rid + ".screenshotTarget." + tk);
        }
      }
    } else {
      unknownField(src, rid + "." + k);
    }
  }
}

void ConfigMapper::applyUiCua(const OJson& obj, const ConfigSource& src) {
  const std::string rid = "ui-cua";
  nlohmann::json& ccfg = ensurePluginConfig(cfg_, "computer-use");
  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "enabled") {
      if (const auto b = asBool(v); b.has_value()) {
        cfg_.plugins["computer-use"].enabled = *b;
        put(rid + "." + k);
      }
    } else if (k == "blockSystemInput") {
      if (const auto b = asBool(v); b.has_value()) {
        ui_cua_block_input_ = *b;
        ui_cua_block_src_ = src;
        ui_cua_block_src_.row_id = rid;
        put(rid + "." + k);
      }
    } else if (k == "blockPreview") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["block_preview"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "blockAnimations") {
      if (const auto b = asBool(v); b.has_value()) {
        ccfg["block_animations"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "offerSkill") {
      if (!saw_cua_win_offer_skill_) {
        if (const auto b = asBool(v); b.has_value()) {
          ccfg["offer_skill"] = *b;
          put(rid + "." + k);
        }
      }
    } else if (k == "approvalTimeoutMs") {
      if (!saw_cua_win_timeout_) {
        if (v.is_boolean() && !v.get<bool>()) {
          ccfg["approval_timeout_ms"] = 0;
          put(rid + "." + k);
        } else if (const auto n = asInt(v); n && *n >= 0) {
          ccfg["approval_timeout_ms"] = *n;
          put(rid + "." + k);
        }
      }
    } else {
      unknownField(src, rid + "." + k);
    }
  }
}

void ConfigMapper::applyModelSelection(const OJson& obj, const ConfigSource& src) {
  const std::string rid = "subagent-model-selection-settings";
  nlohmann::json& pcfg = ensurePluginConfig(cfg_, "subagent");
  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "enabled") {
      if (const auto b = asBool(v); b.has_value()) {
        pcfg["allow_model_selection"] = *b;
        put(rid + "." + k);
      }
    } else if (k == "allowedModels") {
      nlohmann::json arr = nlohmann::json::array();
      if (v.is_array()) {
        for (size_t idx = 0; idx < v.size(); ++idx) {
          const OJson& item = v[idx];
          if (!item.is_object()) continue;
          const std::string prov = item.contains("provider") ? scalarText(item["provider"]) : std::string();
          const std::string mod = item.contains("model") ? scalarText(item["model"]) : std::string();
          for (auto iit = item.begin(); iit != item.end(); ++iit) {
            if (iit.key() != "provider" && iit.key() != "model") {
              unknownField(src, rid + ".allowedModels." + std::to_string(idx) + "." + iit.key());
            }
          }
          if (prov.empty() || mod.empty()) continue;
          const std::string combined = prov + "/" + mod;
          bool dup = false;
          for (const auto& x : arr) {
            if (x.is_string() && x.get_ref<const std::string&>() == combined) {
              dup = true;
              break;
            }
          }
          if (!dup) arr.push_back(combined);
        }
      }
      pcfg["allowed_models"] = arr;
      put(rid + "." + k);
    } else if (k == "defaultModel") {
      if (v.is_null() || (v.is_string() && (v.get_ref<const std::string&>().empty() || v.get_ref<const std::string&>() == "null" ||
                                             v.get_ref<const std::string&>() == "~"))) {
        pcfg.erase("default_model");
        std::erase_if(sources_, [&](const ConfigSource& s) { return s.key == rid + ".defaultModel"; });
        put(rid + "." + k);
      } else if (v.is_object()) {
        const std::string prov = v.contains("provider") ? scalarText(v["provider"]) : std::string();
        const std::string mod = v.contains("model") ? scalarText(v["model"]) : std::string();
        for (auto iit = v.begin(); iit != v.end(); ++iit) {
          if (iit.key() != "provider" && iit.key() != "model") unknownField(src, rid + ".defaultModel." + iit.key());
        }
        if (!prov.empty() && !mod.empty()) {
          pcfg["default_model"] = prov + "/" + mod;
          put(rid + "." + k);
        }
      } else {
        invalidValue(src, rid + ".defaultModel", "expected a mapping or null");
      }
    } else if (k == "allowParentModel") {
      const bool explicit_null =
          v.is_null() || (v.is_string() && (v.get_ref<const std::string&>().empty() ||
                                           v.get_ref<const std::string&>() == "null" ||
                                           v.get_ref<const std::string&>() == "~"));
      if (explicit_null) {
        // 显式 null 保留为内部 null：运行时按旧语义处理，保存时据此删除 YAML 键
        pcfg["allow_parent_model"] = nullptr;
        put(rid + "." + k);
      } else if (const auto b = asBool(v); b.has_value()) {
        // 仅 YAML 显式设置布尔值时才写入 JSON config，缺键保持旧配置语义
        pcfg["allow_parent_model"] = *b;
        put(rid + "." + k);
      } else {
        invalidValue(src, rid + ".allowParentModel", "expected a boolean or null");
      }
    } else {
      unknownField(src, rid + "." + k);
    }
  }
}

void ConfigMapper::applyDeepSeek(const OJson& obj, const ConfigSource& src) {
  const std::string rid = "llm-deepseek";
  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    const std::string& k = it.key();
    const OJson& v = it.value();
    if (k == "baseURL") {
      cfg_.deepseek_base_url = scalarText(v);
      put(rid + "." + k);
    } else if (k == "models") {
      cfg_.deepseek_models.clear();
      cfg_.deepseek_models_overridden = true;
      std::erase_if(sources_, [&](const ConfigSource& s) { return s.key.starts_with("llm-deepseek.models."); });
      put(rid + "." + k);
      if (v.is_array()) {
        for (const auto& m : v) {
          ModelDefinition md = parseDeepSeekModel(m, src, rid + ".models");
          if (!md.id.empty()) cfg_.deepseek_models.push_back(std::move(md));
        }
      } else if (!v.is_null()) {
        invalidValue(src, rid + ".models", "models must be a sequence");
      }
    } else if (k == "retryPolicy") {
      cfg_.deepseek_retry_policy = RetryPolicyConfig{};
      put(rid + "." + k);
      parseRetryPolicy(v, cfg_.deepseek_retry_policy, src, rid + ".retryPolicy");
    } else {
      unknownField(src, rid + "." + k);
    }
  }
}

void ConfigMapper::pruneLlmSources() {
  std::erase_if(sources_, [&](const ConfigSource& s) {
    constexpr std::string_view kProv = "llm-pi-ai.providers.";
    if (s.key.starts_with(kProv)) {
      const std::string rest = s.key.substr(kProv.size());
      const size_t dot = rest.find('.');
      const std::string pid = dot == std::string::npos ? rest : rest.substr(0, dot);
      const ModelRouteProfile* found = nullptr;
      for (const auto& p : cfg_.custom_providers) {
        if (p.provider_id == pid) {
          found = &p;
          break;
        }
      }
      if (found == nullptr) return true;
      if (dot != std::string::npos) {
        const std::string sub = rest.substr(dot + 1);
        constexpr std::string_view kModels = "models.";
        if (sub.starts_with(kModels)) {
          const std::string mrest = sub.substr(kModels.size());
          bool ok = false;
          for (const auto& m : found->models) {
            if (mrest == m.id || mrest.starts_with(m.id + ".")) {
              ok = true;
              break;
            }
          }
          if (!ok) return true;
        }
      }
      return false;
    }
    constexpr std::string_view kDsModels = "llm-deepseek.models.";
    if (s.key.starts_with(kDsModels)) {
      const std::string mrest = s.key.substr(kDsModels.size());
      for (const auto& m : cfg_.deepseek_models) {
        if (mrest == m.id || mrest.starts_with(m.id + ".")) return false;
      }
      return true;
    }
    return false;
  });
}


}  // namespace dsh::compat::cordis_profile_loader_detail
