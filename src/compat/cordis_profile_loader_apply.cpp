#include "compat/cordis_profile_loader.h"

#include "compat/cordis_yaml_utils.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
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

void ConfigMapper::applyConfig(const ConfigFragment& frag) {
  const std::string& rid = frag.row_id;
  if (disabled_rows_.contains(rid)) return;
  ConfigSource src = frag.src;
  src.row_id = rid;
  if (rid == std::string(kOtherShellSectionId)) {
    platformSkipped(rid, src);
    return;
  }
  if (frag.js_expression) {
    addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedJs), rid + ".config",
                  "!!js expression in '" + rid + ".config' cannot be evaluated by the native runtime; the config was not applied",
                  frag.js_source);
    taintPlugin(rid);
    return;
  }
  OJson obj = frag.config;
  // 被消费字段子树内的 !!js：整段不应用，逐条诊断并停用受影响条目（不能求值就不猜测）
  std::vector<std::pair<std::string, std::string>> js_leaves;
  for (auto it = obj.begin(); it != obj.end(); ++it) {
    if (isConsumedConfigKey(rid, it.key())) collectJsLeaves(it.value(), it.key(), js_leaves);
  }
  if (!js_leaves.empty()) {
    for (const auto& [path, expr] : js_leaves) {
      addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedJs), rid + "." + path,
                    "!!js expression in consumed config field '" + rid + "." + path +
                        "' cannot be evaluated by the native runtime; the fragment was not applied",
                    expr);
    }
    taintPlugin(rid);
    return;
  }

  const auto put = [&](std::string key) { putSource(sources_, src, std::move(key)); };
  const auto diag = [&](std::string_view code, std::string path, std::string message, std::string detail = {}) {
    addDiagnostic(diags_, src, std::string(code), std::move(path), std::move(message), std::move(detail));
  };
  // 退役的 workflowEngine 配置不阻断启动：递归移除并给出诊断
  std::function<void(OJson&, const std::string&)> stripRetiredWorkflowEngine =
      [&](OJson& node, const std::string& base) {
        if (!node.is_object()) return;
        for (auto it = node.begin(); it != node.end();) {
          const std::string path = base.empty() ? it.key() : base + "." + it.key();
          if (it.key() == "workflowEngine") {
            diag(kConfigDiagRetiredFeature, path,
                 "retired configuration '" + path + "' (workflow engine) was removed and ignored");
            it = node.erase(it);
            continue;
          }
          if (it.value().is_object()) stripRetiredWorkflowEngine(it.value(), path);
          ++it;
        }
      };
  stripRetiredWorkflowEngine(obj, rid);

  if (rid == "progress-updates") {
    for (auto it = obj.begin(); it != obj.end(); ++it) unknownField(src, rid + "." + it.key());
    return;
  }
  if (rid == "system-prompt") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "includeHarnessIdentity" || k == "includeRuntimeContext") {
        if (const auto b = asBool(it.value()); b.has_value()) {
          if (k == "includeHarnessIdentity") cfg_.include_harness_identity = *b;
          else cfg_.include_runtime_context = *b;
          put(rid + "." + k);
        } else {
          invalidValue(src, rid + "." + k, "system-prompt." + k + " must be a boolean");
        }
      } else if (k == "personaPrefix" || k == "personaSuffix") {
        // 部署人设由 DSH-N 预设体系提供；这些字段已被预设映射消费，不再作为独立配置项。
      } else if (k == "toolOrder") {
        if (it.value().is_null()) {
          cfg_.tool_order.reset();
          cfg_.tool_order_shape_invalid = false;
          put(rid + "." + k);
        } else if (it.value().is_array()) {
          std::vector<std::string> order;
          bool all_strings = true;
          for (const auto& item : it.value()) {
            if (!item.is_string()) {
              all_strings = false;
              break;
            }
            order.push_back(item.get<std::string>());
          }
          if (!all_strings) {
            cfg_.tool_order_shape_invalid = true;
            invalidValue(src, rid + "." + k, "system-prompt.toolOrder must be null or an array of strings");
          } else {
            // 数组形状合法但含重复/缺 rest：给出配置诊断，同时保留原值交给实时层锁存上次有效顺序（compat 不反向依赖 agent 库）
            std::unordered_set<std::string> seen;
            std::string shape_error;
            for (const auto& name : order) {
              if (!seen.insert(name).second) {
                shape_error = "toolOrder lists \"" + name + "\" more than once";
                break;
              }
            }
            if (shape_error.empty() && !seen.contains("<unlisted-tools>")) {
              shape_error = "toolOrder must contain the \"<unlisted-tools>\" rest entry (where unlisted tools are inserted)";
            }
            cfg_.tool_order_shape_invalid = false;
            if (!shape_error.empty()) {
              invalidValue(src, rid + "." + k, shape_error);
            } else {
              put(rid + "." + k);
            }
            cfg_.tool_order = std::move(order);
          }
        } else {
          cfg_.tool_order_shape_invalid = true;
          invalidValue(src, rid + "." + k, "system-prompt.toolOrder must be null or an array of strings");
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }
  if (rid == "agent-team") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "defaultEnabled") {
        if (const auto b = asBool(it.value()); b.has_value()) {
          cfg_.agent_team_default_enabled = *b;
          ensurePluginConfig(cfg_, "subagent")["team_default_enabled"] = *b;
          put(rid + "." + k);
        } else {
          invalidValue(src, rid + "." + k, "agent-team.defaultEnabled must be a boolean");
        }
      } else if (k == "maxTasks") {
        if (const auto n = asInt(it.value()); n && *n >= 1) {
          ensurePluginConfig(cfg_, "subagent")["team_max_tasks"] = *n;
          put(rid + "." + k);
        } else {
          invalidValue(src, rid + "." + k, "agent-team.maxTasks must be a positive integer");
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }
  if (rid == "compaction-basic") {
    applyCompactionBasicConfigFragment(cfg_, sources_, diags_, src, obj);
    return;
  }

  // 辅助模型：共享行与各任务独立行（auxiliary-model / auxiliary-model-<task>）。
  // 形状在加载期校验；调用期的模型能力（reasoning 等级）由 LLM 选择器再验证。
  if (rid == "auxiliary-model" || isAuxiliaryTaskRowId(rid)) {
    auto parseExact = [](const OJson& v, std::string& provider_out, std::string& model_out) -> bool {
      if (!v.is_object()) return false;
      const auto pit = v.find("provider");
      const auto mit = v.find("model");
      if (pit == v.end() || mit == v.end() || !pit->is_string() || !mit->is_string()) return false;
      const std::string p = pit->get<std::string>();
      const std::string m = mit->get<std::string>();
      if (p.empty() || m.empty()) return false;
      provider_out = p;
      model_out = m;
      return true;
    };
    auto invalid = [&](const std::string& path, std::string msg) {
      diag(kConfigDiagInvalidValue, path, std::move(msg));
    };
    if (rid == "auxiliary-model") {
      AuxiliaryModelSharedConfig& shared = cfg_.auxiliary_model;
      for (auto it = obj.begin(); it != obj.end(); ++it) {
        const std::string& k = it.key();
        const OJson& v = it.value();
        if (k == "model") {
          std::string p, m;
          if (v.is_string() && v.get<std::string>() == "automatic") {
            shared.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Automatic, {}, {}};
            put(rid + "." + k);
          } else if (parseExact(v, p, m)) {
            shared.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Exact, p, m};
            put(rid + "." + k);
          } else {
            invalid(rid + "." + k, "auxiliary-model.model must be 'automatic' or an object with non-empty provider and model");
          }
        } else if (k == "reasoningEffort") {
          if (v.is_null()) {
            shared.reasoning_effort.reset();
            put(rid + "." + k);
          } else if (v.is_string() && !v.get_ref<const std::string&>().empty()) {
            shared.reasoning_effort = v.get<std::string>();
            put(rid + "." + k);
          } else {
            invalid(rid + "." + k, "auxiliary-model.reasoningEffort must be a non-empty string");
          }
        } else if (k == "candidates") {
          if (!v.is_array()) {
            invalid(rid + "." + k, "auxiliary-model.candidates must be a sequence of {provider, model}");
          } else {
            std::vector<AuxiliaryModelRoute> parsed;
            for (size_t i = 0; i < v.size(); ++i) {
              std::string p, m;
              if (parseExact(v[i], p, m)) {
                parsed.push_back({std::move(p), std::move(m)});
              } else {
                invalid(rid + ".candidates[" + std::to_string(i) + "]",
                        "auxiliary-model candidate must be an object with non-empty provider and model");
              }
            }
            shared.candidates = std::move(parsed);
            shared.candidates_configured = true;
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      }
      return;
    }
    const std::string suffix = rid.substr(std::string("auxiliary-model-").size());
    AuxiliaryModelTaskConfig& task = cfg_.auxiliary_tasks[suffix];
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      if (k == "model") {
        if (v.is_string()) {
          const std::string s = v.get<std::string>();
          if (s == "primary") {
            task.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Primary, {}, {}};
            put(rid + "." + k);
          } else if (s == "auxiliary") {
            task.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Auxiliary, {}, {}};
            put(rid + "." + k);
          } else {
            invalid(rid + "." + k, rid + ".model must be 'primary', 'auxiliary' or an object with non-empty provider and model");
          }
        } else {
          std::string p, m;
          if (parseExact(v, p, m)) {
            task.model = AuxiliaryModelChoice{AuxiliaryModelChoiceKind::Exact, p, m};
            put(rid + "." + k);
          } else {
            invalid(rid + "." + k, rid + ".model must be 'primary', 'auxiliary' or an object with non-empty provider and model");
          }
        }
      } else if (k == "reasoningEffort") {
        if (v.is_null()) {
          task.reasoning_effort.reset();
          put(rid + "." + k);
        } else if (v.is_string() && !v.get_ref<const std::string&>().empty()) {
          task.reasoning_effort = v.get<std::string>();
          put(rid + "." + k);
        } else {
          invalid(rid + "." + k, rid + ".reasoningEffort must be a non-empty string");
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "agent-default-model") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      if (k == "provider" && v.is_string() && !v.get_ref<const std::string&>().empty()) {
        cfg_.default_provider = v.get<std::string>();
        put(rid + "." + k);
      } else if (k == "model" && v.is_string() && !v.get_ref<const std::string&>().empty()) {
        cfg_.default_model = v.get<std::string>();
        put(rid + "." + k);
      } else if (k == "reasoningEffort" && v.is_string() && !v.get_ref<const std::string&>().empty()) {
        cfg_.default_reasoning_effort = v.get<std::string>();
        put(rid + "." + k);
      } else if (k != "provider" && k != "model" && k != "reasoningEffort") {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "permission" || rid == "sandbox-policy") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "defaultPreset" || k == "mode") {
        if (it.value().is_string()) {
          const std::string s = it.value().get<std::string>();
          if (s == "read-only" || s == "workspace-write" || s == "danger-full-access") {
            cfg_.default_permission_mode = s;
            put(rid + "." + k);
          }
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "agent-preset-registry") {
    // 预设配置若仍引用已下线的 workflow/ralph 工具，给出不阻断启动的诊断
    std::function<void(const OJson&, const std::string&)> scanRetiredToolRefs =
        [&](const OJson& node, const std::string& base) {
          if (node.is_string()) {
            const std::string s = node.get<std::string>();
            if (s == "ralph" || s == "workflow" || s == "run_workflow") {
              diag(kConfigDiagRetiredFeature, base,
                   "retired tool '" + s + "' referenced by preset configuration was ignored");
            }
            return;
          }
          if (node.is_object()) {
            for (auto it = node.begin(); it != node.end(); ++it) {
              scanRetiredToolRefs(it.value(), base.empty() ? it.key() : base + "." + it.key());
            }
          } else if (node.is_array()) {
            for (size_t i = 0; i < node.size(); ++i) {
              scanRetiredToolRefs(node[i], base + "[" + std::to_string(i) + "]");
            }
          }
        };
    scanRetiredToolRefs(obj, rid);
    const bool has_legacy_key = obj.contains("legacyEnabled");
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "legacyEnabled") {
        if (const auto b = asBool(it.value()); b.has_value()) {
          cfg_.legacy_enabled = *b;
          put(rid + "." + k);
        } else {
          diag(kConfigDiagInvalidValue, rid + "." + k, rid + ".legacyEnabled must be a boolean");
        }
      } else if (k != "selectedDefault" && k != "default" && k != "defaultPreset") {
        unknownField(src, rid + "." + k);
      }
    }
    // 旧配置（未声明 legacyEnabled）中 standard/cordis/minimal 默认迁移为智能体模式；creator 先归一为 cordis
    const bool legacy_declared = has_legacy_key || cfg_.legacy_enabled.has_value();
    auto migrateDefault = [&](std::string s) {
      if (s == "creator") s = "cordis";
      if (!legacy_declared && (s == "standard" || s == "cordis" || s == "minimal")) return std::string("ptc");
      return s;
    };
    for (const char* key : {"default", "defaultPreset"}) {
      if (obj.contains(key) && !obj[key].is_null()) {
        cfg_.deployment_agent_preset = migrateDefault(scalarText(obj[key]));
        put(rid + "." + key);
      }
    }
    if (obj.contains("selectedDefault") && !obj["selectedDefault"].is_null()) {
      cfg_.selected_agent_preset = migrateDefault(scalarText(obj["selectedDefault"]));
      put(rid + ".selectedDefault");
    }
    cfg_.default_agent_preset = cfg_.selected_agent_preset.value_or(
        cfg_.deployment_agent_preset.empty() ? std::string("ptc") : cfg_.deployment_agent_preset);
    return;
  }

  if (rid == "ui-agent-preset") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "chatEnabled") {
        if (const auto b = asBool(it.value()); b.has_value()) {
          cfg_.chat_enabled = *b;
          put(rid + "." + k);
        } else {
          diag(kConfigDiagInvalidValue, rid + "." + k, rid + ".chatEnabled must be a boolean");
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "ui-settings") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "enabled") {
        if (const auto b = asBool(it.value()); b.has_value()) {
          cfg_.show_code_work_view = *b;
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "ui-conversation") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "busyEnter") {
        if (it.value().is_string()) {
          const std::string s = it.value().get<std::string>();
          if (s == "queue" || s == "steer") {
            cfg_.busy_enter_behavior = s;
            put(rid + "." + k);
          }
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "locale" || rid == "ui-locale") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "preference") {
        if (it.value().is_string() && !it.value().get_ref<const std::string&>().empty()) {
          const std::string v = it.value().get<std::string>();
          if (v == "en" || v.starts_with("en-")) cfg_.language = "en-US";
          else if (v == "zh" || v.starts_with("zh-")) cfg_.language = "zh-CN";
          else cfg_.language = v;
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "ui-chat") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      const std::string s = scalarText(v);
      if (k == "transcriptView") {
        if (s == "compact" || s == "standard" || s == "detailed" || s == "verbose") {
          cfg_.step_display_mode = s;
          put(rid + "." + k);
        } else if (s == "normal" || s == "expanded") {
          cfg_.step_display_mode = "detailed";
          put(rid + "." + k);
        } else if (v.is_null() || s.empty() || s == "null" || s == "~") {
          cfg_.step_display_mode = "standard";
          put(rid + "." + k);
        }
      } else if (k == "performanceUsage") {
        cfg_.show_usage_stats = s != "compact";
        put(rid + "." + k);
      } else if (k == "collapseTiming") {
        if (s == "next-input" || s == "next_input") {
          cfg_.step_collapse_timing = "next_input";
          put(rid + "." + k);
        } else if (s == "completion" || s == "after-turn" || s == "after_turn") {
          cfg_.step_collapse_timing = "after_turn";
          put(rid + "." + k);
        }
      } else if (k == "foldedReplies") {
        if (s == "final" || s == "final-only" || s == "final_only") {
          cfg_.folded_replies = "final_only";
          put(rid + "." + k);
        } else if (s == "all") {
          cfg_.folded_replies = "all";
          put(rid + "." + k);
        }
      } else if (k == "linkOpening") {
        if (s == "sidebar" || s == "new-tab") {
          cfg_.link_opening = s;
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "ui-theme") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      if (k == "preference" && v.is_string()) {
        const std::string s = v.get<std::string>();
        if (s == "light" || s == "dark" || s == "system") {
          cfg_.theme_preference = s;
          if (s == "light") cfg_.dark_theme = false;
          else if (s == "dark") cfg_.dark_theme = true;
          put(rid + "." + k);
        }
      } else if (k == "fontSize") {
        if (const auto fs = asInt(v); fs && *fs >= 10 && *fs <= 22) {
          cfg_.font_size = std::to_string(*fs);
          put(rid + "." + k);
        }
      } else if (k == "codeFontSize") {
        if (const auto fs = asInt(v); fs && *fs >= 10 && *fs <= 16) {
          cfg_.code_font_size = static_cast<int>(*fs);
          put(rid + "." + k);
        }
      } else if (k == "terminalFontSize") {
        if (const auto fs = asInt(v); fs && *fs >= 10 && *fs <= 20) {
          cfg_.terminal_font_size = static_cast<int>(*fs);
          put(rid + "." + k);
        }
      } else if (k == "textFontFamily" || k == "codeFontFamily" || k == "terminalFontFamily") {
        const std::string s = scalarText(v);
        if (k == "textFontFamily") cfg_.text_font_family = s;
        else if (k == "codeFontFamily") cfg_.code_font_family = s;
        else cfg_.terminal_font_family = s;
        put(rid + "." + k);
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "action-cards" || rid == "session-log-deepseek") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "enabled") {
        const auto b = asBool(it.value());
        if (!b.has_value()) continue;
        if (rid == "action-cards") cfg_.action_cards_enabled = *b;
        else cfg_.session_log_upload_enabled = *b;
        put(rid + "." + k);
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "subagent") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "maxActiveSubagents") {
        if (const auto n = asInt(it.value()); n && *n >= 1) {
          ensurePluginConfig(cfg_, "subagent")["max_active"] = static_cast<int>(*n);
          put(rid + "." + k);
        }
      } else if (k == "maxDepth") {
        if (const auto n = asInt(it.value()); n && *n >= 0) {
          cfg_.max_subagent_depth = static_cast<int>(*n);
          ensurePluginConfig(cfg_, "subagent")["max_depth"] = static_cast<int>(*n);
          put(rid + "." + k);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "subagent-model-selection-settings") {
    applyModelSelection(obj, src);
    return;
  }

  if (rid == "web" || rid == "web-deepseek-api" || rid == "web-search-deepseek") {
    nlohmann::json& wcfg = ensurePluginConfig(cfg_, "web-search");
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      const std::string s = scalarText(v);
      if (rid == "web") {
        if (k == "searchProvider" || k == "fetchProvider") {
          if (!v.is_null() && !s.empty()) {
            wcfg[k == "searchProvider" ? "search_provider" : "fetch_provider"] = s;
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      } else if (rid == "web-deepseek-api") {
        if (k == "count") {
          if (const auto n = asInt(v); n && *n >= 1) {
            wcfg["result_count"] = static_cast<int>(*n);
            put(rid + "." + k);
          }
        } else if (k == "searchBilling" || k == "fetchBilling") {
          if (s == "auto" || s == "account" || s == "api-key") {
            wcfg[k == "searchBilling" ? "search_billing" : "fetch_billing"] = s;
            put(rid + "." + k);
          }
        } else if (k == "searchApiKeyEnv" || k == "fetchApiKeyEnv" || k == "searchBaseURL" || k == "fetchBaseURL") {
          if (!s.empty()) {
            const char* dst = k == "searchApiKeyEnv" ? "search_api_key_ref"
                              : k == "fetchApiKeyEnv" ? "fetch_api_key_ref"
                              : k == "searchBaseURL" ? "search_base_url"
                                                      : "fetch_base_url";
            wcfg[dst] = s;
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      } else {
        if (k == "baseURL" || k == "apiKeyEnv") {
          if (!s.empty()) {
            wcfg[k == "baseURL" ? "base_url" : "api_key_ref"] = s;
            put(rid + "." + k);
          }
        } else if (k == "maxUses") {
          if (const auto n = asInt(v); n && *n >= 1) {
            wcfg["max_uses"] = static_cast<int>(*n);
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      }
    }
    return;
  }

  if (rid == "agent-loop" || rid == "pwsh-sandbox" || rid == "bash-sandbox" || rid == "timeline-experimental") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      if (rid == "agent-loop") {
        if (k == "maxParallelToolCalls") {
          if (const auto n = asInt(v); n && *n >= 1) {
            ensurePluginConfig(cfg_, "agent-loop")["max_parallel"] = static_cast<int>(*n);
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      } else if (rid == "pwsh-sandbox" || rid == "bash-sandbox") {
        if (k == "timeoutMs" || k == "maxOutputBytes") {
          if (const auto n = asInt(v); n && *n > 0) {
            ensurePluginConfig(cfg_, "shell")[k == "timeoutMs" ? "timeout_ms" : "max_output_bytes"] = *n;
            put(rid + "." + k);
          }
        } else {
          unknownField(src, rid + "." + k);
        }
      } else {
        nlohmann::json& tcfg = ensurePluginConfig(cfg_, "timeline");
        if (k == "language") {
          if (!v.is_null() && !scalarText(v).empty()) {
            tcfg["language"] = scalarText(v);
            put(rid + "." + k);
          }
        } else if (k == "progressDecimals") {
          if (const auto n = asInt(v); n && *n >= 0 && *n <= 3) {
            tcfg["progress_decimals"] = static_cast<int>(*n);
            put(rid + "." + k);
          }
        } else if (k == "segmentedProgress") {
          if (const auto b = asBool(v); b.has_value()) {
            tcfg["segmented_progress"] = *b;
            put(rid + "." + k);
          }
        } else if (k == "allowTodo") {
          if (const auto b = asBool(v); b.has_value()) {
            tcfg["replace_todo"] = !*b;
            put(rid + "." + k);
          }
        } else if (k == "autoOpenSidebar") {
          if (const auto b = asBool(v); b.has_value()) {
            tcfg["auto_open_sidebar"] = *b;
            put(rid + "." + k);
          }
        } else if (k == "reminderIterations") {
          if (const auto n = asInt(v); n && *n >= 1) {
            tcfg["reminder_iterations"] = *n;
            put(rid + "." + k);
          }
        } else if (k == "reportsEnabled") {
          if (const auto b = asBool(v); b.has_value()) {
            tcfg["reports_enabled"] = *b;
            put(rid + "." + k);
          }
        } else if (k == "reportReasoningEffort") {
          // 退役字段：加载期保留进 timeline 插件配置，仅在该插件激活时由插件校验阻断并给出迁移诊断。
          tcfg["report_reasoning_effort"] = nlohmann::json::parse(v.dump(), nullptr, false);
          put(rid + "." + k);
        } else {
          unknownField(src, rid + "." + k);
        }
      }
    }
    return;
  }

  if (rid == "cot-translation" || rid == "translator") {
    auto& pcfg = ensurePluginConfig(cfg_, "cot-translation");
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      const OJson& v = it.value();
      const std::string s = scalarText(v);
      if (k == "provider") {
        if (!v.is_null() && !s.empty()) {
          pcfg["provider"] = s;
          put(rid + "." + k);
        }
      } else if (k == "targetLanguage") {
        if (!v.is_null() && !s.empty()) {
          pcfg["target_language"] =
              s == "zh" ? "zh-CN" : (s == "en-US" ? "en" : s);
          put(rid + "." + k);
        }
      } else if (k == "llmTimeoutMs" || k == "llmMaxOutputTokens" || k == "deepseekTimeoutMs" ||
                 k == "deepseekMaxOutputTokens") {
        // 旧 deepseek* 字段同样保留为独立键，由翻译插件激活时区分默认/非默认并阻断。
        const auto n = asInt(v);
        if (!n || *n <= 0) {
          invalidValue(src, rid + "." + k, k + " must be a positive integer");
          continue;
        }
        const char* dst = k == "llmTimeoutMs" ? "llm_timeout_ms"
                          : k == "llmMaxOutputTokens" ? "llm_max_output_tokens"
                          : k == "deepseekTimeoutMs" ? "deepseek_timeout_ms"
                                                       : "deepseek_max_output_tokens";
        pcfg[dst] = *n;
        put(rid + "." + k);
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "cua-windows") {
    applyCuaWindows(obj, src);
    return;
  }

  if (rid == "ui-cua") {
    applyUiCua(obj, src);
    return;
  }

  if (rid == "plugin-market") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "indexes") {
        nlohmann::json arr = nlohmann::json::array();
        if (it.value().is_array()) {
          for (const auto& x : it.value()) {
            if (x.is_string() && !x.get_ref<const std::string&>().empty()) arr.push_back(x.get<std::string>());
          }
        }
        ensurePluginConfig(cfg_, "plugin-market")["indexes"] = std::move(arr);
        put(rid + "." + k);
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }

  if (rid == "llm-deepseek") {
    applyDeepSeek(obj, src);
    return;
  }

  if (rid == "llm-pi-ai") {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
      const std::string& k = it.key();
      if (k == "providers") {
        const OJson& providers = it.value();
        if (providers.is_null()) continue;
        if (!providers.is_object()) {
          invalidValue(src, rid + ".providers", "providers must be a mapping");
          continue;
        }
        put(rid + ".providers");
        for (auto pit = providers.begin(); pit != providers.end(); ++pit) {
          applyPiProvider(pit.value(), pit.key(), src);
        }
      } else {
        unknownField(src, rid + "." + k);
      }
    }
    return;
  }
}

void ConfigMapper::run(const RowComposition& comp) {
  // 旧行为：配置中存在 ui-cua 段时预填跨端共享默认值（仅补缺省，不覆盖显式值）
  if (comp.rows.find("ui-cua") != comp.rows.end()) {
    auto& st = cfg_.plugins["computer-use"];
    if (!st.enabled.has_value()) st.enabled = kDefaultCuaEnabled;
    nlohmann::json& ccfg = ensurePluginConfig(cfg_, "computer-use");
    if (!ccfg.contains("block_system_input")) ccfg["block_system_input"] = false;
    if (!ccfg.contains("block_preview")) ccfg["block_preview"] = false;
    if (!ccfg.contains("block_animations")) ccfg["block_animations"] = false;
  }
  // disabled 以最终声明为准（后写覆盖）。group 行自身始终启用（Entry.disabled: group always enabled），
  // 但其 disabled 选项沿父链传给全部非 group 子孙行：任一祖先为 true / 不可求值 !!js，子行整体不生效。
  for (const auto& rid : comp.row_order) {
    const RowInfo& row = comp.rows.at(rid);
    if (row.is_group) {
      if (row.disabled.present && row.disabled.is_js) {
        ConfigSource src = row.disabled.src;
        src.row_id = rid;
        addDiagnostic(diags_, src, std::string(kConfigDiagUnsupportedJs), rid + ".disabled",
                      "!!js expression in group '" + rid + "' disabled cannot be evaluated; its child rows are treated as disabled",
                      row.disabled.js_source);
      }
      continue;
    }
    const RowInfo* disabled_parent = nullptr;
    std::string parent_id = row.parent_id;
    for (size_t depth = 0; !parent_id.empty() && depth <= comp.rows.size(); ++depth) {
      const auto parent = comp.rows.find(parent_id);
      if (parent == comp.rows.end()) break;
      const RowInfo& p = parent->second;
      if (p.is_group && p.disabled.present && (p.disabled.is_js || p.disabled.value)) {
        disabled_parent = &p;
        break;
      }
      parent_id = p.parent_id;
    }
    if (disabled_parent != nullptr) {
      // 父组停用优先于子行自己的 disabled:false；子行按停用处理并跳过配置覆写
      RowInfo effective = row;
      effective.disabled.present = true;
      effective.disabled.value = true;
      effective.disabled.is_js = false;
      effective.disabled.js_source.clear();
      effective.disabled.src = disabled_parent->disabled.src;
      applyFinalDisabled(effective);
      disabled_rows_.insert(rid);
    } else if (row.disabled.present) {
      applyFinalDisabled(row);
    }
  }
  for (const auto& frag : comp.fragments) applyConfig(frag);
  // blockSystemInput：ui-cua（UI 写入权威）优先，cua-windows 仅缺省兜底
  nlohmann::json& ccfg = ensurePluginConfig(cfg_, "computer-use");
  if (ui_cua_block_input_.has_value()) {
    ccfg["block_system_input"] = *ui_cua_block_input_;
    putSource(sources_, ui_cua_block_src_, "ui-cua.blockSystemInput");
    std::erase_if(sources_, [](const ConfigSource& s) { return s.key == "cua-windows.blockSystemInput"; });
  } else if (cua_win_block_input_.has_value()) {
    ccfg["block_system_input"] = *cua_win_block_input_;
    putSource(sources_, cua_win_block_src_, "cua-windows.blockSystemInput");
    std::erase_if(sources_, [](const ConfigSource& s) { return s.key == "ui-cua.blockSystemInput"; });
  }
  pruneLlmSources();
}

}  // namespace cordis_profile_loader_detail

// 按 provider_id 更新或追加提供商路由配置：后出现的同 id 片段覆盖己方声明的字段，
// 未声明的字段（含 models 中同 id 模型的未声明字段）继承既有定义。
void upsertProviderProfile(std::vector<ModelRouteProfile>& list, ModelRouteProfile p) {
  if (p.provider_id.empty()) return;
  const bool name_was_default = p.display_name.empty() || p.display_name == p.provider_id;
  if (p.display_name.empty()) p.display_name = p.provider_id;
  const bool proto_was_empty = p.protocol.empty();
  if (p.protocol.empty()) p.protocol = "openai-completions";
  p.api_explicit = p.api_explicit && !proto_was_empty;
  for (auto& existing : list) {
    if (existing.provider_id != p.provider_id) continue;
    if (name_was_default && !existing.display_name.empty()) p.display_name = existing.display_name;
    if (proto_was_empty && !existing.protocol.empty()) {
      // 后续片段未声明 api: 时继承既有协议，并连同“是否显式覆盖”标记一起继承
      p.protocol = existing.protocol;
      p.api_explicit = existing.api_explicit;
    }
    if (p.base_url.empty() && !existing.base_url.empty()) p.base_url = existing.base_url;
    if (p.api_key_env.empty() && !existing.api_key_env.empty()) p.api_key_env = existing.api_key_env;
    if (p.thinking_format.empty() && !existing.thinking_format.empty()) p.thinking_format = existing.thinking_format;
    if (p.request_image_max_dimension <= 0 && existing.request_image_max_dimension > 0) {
      p.request_image_max_dimension = existing.request_image_max_dimension;
    }
    if (!p.models_overridden && p.models.empty() && !existing.models.empty()) {
      p.models = std::move(existing.models);
      p.models_overridden = existing.models_overridden;
    } else {
      for (auto& next_m : p.models) {
        for (const auto& old_m : existing.models) {
          if (old_m.id != next_m.id) continue;
          if (next_m.context_window <= 0 && old_m.context_window > 0) next_m.context_window = old_m.context_window;
          if (next_m.max_tokens <= 0 && old_m.max_tokens > 0) next_m.max_tokens = old_m.max_tokens;
          if (next_m.input_modalities.empty() && !old_m.input_modalities.empty()) {
            next_m.input_modalities = old_m.input_modalities;
          }
          if (!next_m.reasoning_efforts_specified && !next_m.has_reasoning_efforts && next_m.reasoning_efforts.empty() &&
              (old_m.reasoning_efforts_specified || old_m.has_reasoning_efforts || !old_m.reasoning_efforts.empty())) {
            next_m.reasoning_efforts_specified = old_m.reasoning_efforts_specified;
            next_m.has_reasoning_efforts = old_m.has_reasoning_efforts;
            next_m.reasoning_efforts = old_m.reasoning_efforts;
          }
          break;
        }
      }
    }
    if (p.retry_policy.isInherited() && !existing.retry_policy.isInherited()) {
      p.retry_policy = existing.retry_policy;
    }
    if (p.compat.prompt_cache_key_mode.empty() && !existing.compat.prompt_cache_key_mode.empty()) {
      p.compat.prompt_cache_key_mode = existing.compat.prompt_cache_key_mode;
    }
    if (!p.compat.requires_non_null_assistant_content.has_value() &&
        existing.compat.requires_non_null_assistant_content.has_value()) {
      p.compat.requires_non_null_assistant_content = existing.compat.requires_non_null_assistant_content;
    }
    if (!p.compat.requires_tools_with_tool_history.has_value() &&
        existing.compat.requires_tools_with_tool_history.has_value()) {
      p.compat.requires_tools_with_tool_history = existing.compat.requires_tools_with_tool_history;
    }
    // 高级路由字段：片段未声明时继承既有值；声明了则覆盖或按键合并
    if (p.headers.empty()) {
      p.headers = existing.headers;
    } else if (!existing.headers.empty()) {
      auto merged = existing.headers;
      for (const auto& h : p.headers) {
        bool found = false;
        for (auto& e : merged) {
          if (e.first == h.first) {
            e.second = h.second;
            found = true;
            break;
          }
        }
        if (!found) merged.push_back(h);
      }
      p.headers = std::move(merged);
    }
    if (p.model_overrides.empty()) {
      p.model_overrides = existing.model_overrides;
    } else if (!existing.model_overrides.empty()) {
      auto merged = existing.model_overrides;
      for (auto& mo : p.model_overrides) {
        bool found = false;
        for (auto& e : merged) {
          if (e.first != mo.first) continue;
          ModelOverride& old = e.second;
          ModelOverride& next = mo.second;
          // 同 id 的覆盖片段未声明的字段继承旧值（与模型表合并规则一致）
          if (next.name.empty()) next.name = old.name;
          if (next.context_window <= 0) next.context_window = old.context_window;
          if (next.max_tokens <= 0) next.max_tokens = old.max_tokens;
          if (next.input_modalities.empty()) next.input_modalities = old.input_modalities;
          if (!next.disable_reasoning && !next.reasoning_efforts_specified && next.reasoning_efforts.empty()) {
            next.disable_reasoning = old.disable_reasoning;
            next.reasoning_efforts_specified = old.reasoning_efforts_specified;
            next.reasoning_efforts = old.reasoning_efforts;
          }
          e.second = std::move(next);
          found = true;
          break;
        }
        if (!found) merged.push_back(std::move(mo));
      }
      p.model_overrides = std::move(merged);
    }
    if (p.thinking_budgets.empty()) {
      p.thinking_budgets = existing.thinking_budgets;
    } else {
      if (!p.thinking_budgets.minimal) p.thinking_budgets.minimal = existing.thinking_budgets.minimal;
      if (!p.thinking_budgets.low) p.thinking_budgets.low = existing.thinking_budgets.low;
      if (!p.thinking_budgets.medium) p.thinking_budgets.medium = existing.thinking_budgets.medium;
      if (!p.thinking_budgets.high) p.thinking_budgets.high = existing.thinking_budgets.high;
    }
    if (p.cache_retention.empty()) p.cache_retention = existing.cache_retention;
    if (p.transport.empty()) p.transport = existing.transport;
    if (!p.timeout_ms.has_value()) p.timeout_ms = existing.timeout_ms;
    existing = std::move(p);
    return;
  }
  list.push_back(std::move(p));
}

}  // namespace dsh::compat
