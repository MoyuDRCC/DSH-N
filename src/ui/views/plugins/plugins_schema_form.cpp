#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"

#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

struct SchemaFormDraft {
  std::string sig;
  std::unordered_map<std::string, bool> bools;
  std::unordered_map<std::string, std::string> selects;
  std::unordered_map<std::string, std::wstring> texts;
  std::unordered_set<std::string> reset_keys;
};

void assignDraftFieldFromJson(SchemaFormDraft& d, const plugin::ConfigFieldSpec& f, const nlohmann::json& val) {
  if (f.kind == plugin::ConfigFieldKind::Bool) {
    d.bools[f.key] = val.is_boolean() ? val.get<bool>() : false;
  } else if (f.kind == plugin::ConfigFieldKind::Select) {
    d.selects[f.key] = val.is_string() ? val.get<std::string>() : std::string{};
  } else if (f.kind == plugin::ConfigFieldKind::Int) {
    d.texts[f.key] = val.is_number_integer() ? std::to_wstring(val.get<int64_t>()) : std::wstring{};
  } else if (f.kind == plugin::ConfigFieldKind::StringList) {
    std::string joined;
    if (val.is_array()) {
      for (const auto& item : val) {
        if (item.is_string()) {
          if (!joined.empty()) joined += ", ";
          joined += item.get<std::string>();
        }
      }
    }
    d.texts[f.key] = utf::utf8ToWide(joined);
  } else {
    d.texts[f.key] = val.is_string() ? utf::utf8ToWide(val.get<std::string>()) : std::wstring{};
  }
}

nlohmann::json parseCommaStringList(const std::string& raw) {
  nlohmann::json arr = nlohmann::json::array();
  std::stringstream ss(raw);
  std::string tok;
  while (std::getline(ss, tok, ',')) {
    const std::string t = trimAsciiCopy(tok);
    if (!t.empty()) arr.push_back(t);
  }
  return arr;
}

}  // namespace

void renderStagedPluginSchemaForm(const std::shared_ptr<AppController>& ctrl,
                                  const plugin::PluginRuntimeInfo& p,
                                  const DshPalette& pal) {
  if (p.manifest.config_schema.empty()) return;

  el::ui::Key(pluginFormKeyHash("staged_schema_form:" + p.manifest.id), [&]() {
    const bool en = ctrl->isEnglish();
    auto draft_st = el::ui::UseState(SchemaFormDraft{});
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    auto effectiveFor = [&](const plugin::ConfigFieldSpec& f) -> nlohmann::json {
      if (p.current_config.is_object() && p.current_config.contains(f.key) && !p.current_config[f.key].is_null()) {
        return p.current_config[f.key];
      }
      return f.default_value;
    };

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.bools.clear();
      d.selects.clear();
      d.texts.clear();
      d.reset_keys.clear();
      for (const auto& f : p.manifest.config_schema) {
        assignDraftFieldFromJson(d, f, effectiveFor(f));
      }
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys,
                     [draft_st, schema = p.manifest.config_schema](std::string_view key) mutable {
                       auto d = draft_st.peek();
                       for (const auto& f : schema) {
                         if (f.key == key) {
                           assignDraftFieldFromJson(d, f, f.default_value);
                           break;
                         }
                       }
                       d.reset_keys.emplace(key);
                       draft_st.set(std::move(d));
                     }};

    bool dirty = false;
    bool all_valid = true;
    std::unordered_map<std::string, std::wstring> field_errors;
    nlohmann::json patch = nlohmann::json::object();

    for (const auto& f : p.manifest.config_schema) {
      const bool over = isPluginFieldOverridden(p, f.key);
      if (snap.reset_keys.contains(f.key)) {
        if (over) {
          dirty = true;
          patch[f.key] = nullptr;
        }
        continue;
      }
      const nlohmann::json eff = effectiveFor(f);
      if (f.kind == plugin::ConfigFieldKind::Bool) {
        const bool dv = snap.bools.contains(f.key) ? snap.bools.at(f.key) : false;
        if (dv != (eff.is_boolean() ? eff.get<bool>() : false)) {
          dirty = true;
          patch[f.key] = dv;
        }
      } else if (f.kind == plugin::ConfigFieldKind::Select) {
        const std::string dv = snap.selects.contains(f.key) ? snap.selects.at(f.key) : std::string{};
        if (dv != (eff.is_string() ? eff.get<std::string>() : std::string{})) {
          dirty = true;
          patch[f.key] = dv;
        }
      } else if (f.kind == plugin::ConfigFieldKind::Int) {
        const std::wstring raw = snap.texts.contains(f.key) ? snap.texts.at(f.key) : std::wstring{};
        const bool has_bounds = (f.max_int > f.min_int);
        if (!evaluateStagedIntField(raw, f.min_int, f.max_int, has_bounds, p, f.key.c_str(),
                                    eff.is_number_integer() ? eff.get<int64_t>() : 0, snap.reset_keys, dirty, patch)) {
          all_valid = false;
          field_errors[f.key] =
              has_bounds
                  ? (en ? (L"Enter a whole number in [" + std::to_wstring(f.min_int) + L".." +
                           std::to_wstring(f.max_int) + L"], or leave blank for default")
                        : (L"请输入在 [" + std::to_wstring(f.min_int) + L".." + std::to_wstring(f.max_int) +
                           L"] 范围内的整数，或留空恢复默认"))
                  : (en ? (L"Enter a whole number >= " + std::to_wstring(f.min_int) + L", or leave blank for default")
                        : (L"请输入不小于 " + std::to_wstring(f.min_int) + L" 的整数，或留空恢复默认"));
        }
      } else if (f.kind == plugin::ConfigFieldKind::StringList) {
        const nlohmann::json arr =
            parseCommaStringList(snap.texts.contains(f.key) ? utf::wideToUtf8(snap.texts.at(f.key)) : std::string{});
        if (arr != (eff.is_array() ? eff : nlohmann::json::array())) {
          dirty = true;
          patch[f.key] = arr;
        }
      } else {
        const std::string raw =
            snap.texts.contains(f.key) ? trimAsciiCopy(utf::wideToUtf8(snap.texts.at(f.key))) : std::string{};
        if (raw.empty() && over && f.default_value.is_string() && !f.default_value.get<std::string>().empty()) {
          dirty = true;
          patch[f.key] = nullptr;
        } else if (raw != (eff.is_string() ? eff.get<std::string>() : std::string{})) {
          dirty = true;
          patch[f.key] = raw;
        }
      }
    }

    // 内置插件配置页底部仅保留单「保存」按钮；非内置插件保留「放弃更改」
    std::function<void()> on_discard;
    if (!isBuiltinPluginConfigView(p)) {
      on_discard = [draft_st]() mutable {
        auto d = draft_st.peek();
        d.sig.clear();
        draft_st.set(std::move(d));
      };
    }

    fx.frame(
        dirty, all_valid,
        [ctrl, pid = p.manifest.id, patch]() mutable { ctrl->savePluginConfig(pid, std::move(patch)); },
        [&]() {
          const size_t total = p.manifest.config_schema.size();
          for (size_t idx = 0; idx < total; ++idx) {
            const auto& f = p.manifest.config_schema[idx];
            const std::wstring title = translateUtf8Pair(f.title_zh, f.title_en);
            const std::wstring desc = translateUtf8Pair(f.desc_zh, f.desc_en);

            el::ui::Key(pluginFormKeyHash("sf_row:" + p.manifest.id + ":" + f.key), [&]() {
              if (f.kind == plugin::ConfigFieldKind::Bool) {
                fx.toggle(f.key, title, desc, snap.bools.contains(f.key) ? snap.bools.at(f.key) : false,
                          [draft_st, key = f.key](bool v) mutable {
                            auto d = draft_st.peek();
                            d.bools[key] = v;
                            d.reset_keys.erase(key);
                            draft_st.set(std::move(d));
                          });
              } else if (f.kind == plugin::ConfigFieldKind::Select) {
                std::vector<el::ui::SelectOption> opts;
                opts.reserve(f.options.size());
                for (const auto& [ov, ol] : f.options) {
                  std::string en_label = ol;
                  for (const auto& [ev, el_lbl] : f.options_en) {
                    if (ev == ov) { en_label = el_lbl; break; }
                  }
                  opts.push_back({translateUtf8Pair(ol, en_label), utf::utf8ToWide(ov)});
                }
                fx.select(f.key, title, opts, snap.selects.contains(f.key) ? snap.selects.at(f.key) : std::string{},
                          desc, [draft_st, key = f.key](std::string v) mutable {
                            auto d = draft_st.peek();
                            d.selects[key] = std::move(v);
                            d.reset_keys.erase(key);
                            draft_st.set(std::move(d));
                          });
              } else {
                const std::wstring val_w = snap.texts.contains(f.key) ? snap.texts.at(f.key) : std::wstring{};
                std::wstring def_ph;
                if (f.default_value.is_number_integer()) def_ph = std::to_wstring(f.default_value.get<int64_t>());
                else if (f.default_value.is_string()) def_ph = utf::utf8ToWide(f.default_value.get<std::string>());
                const auto err_it = field_errors.find(f.key);
                const bool has_err = (err_it != field_errors.end());
                const bool is_secret = (f.kind == plugin::ConfigFieldKind::SecretRef);
                std::wstring_view badge;
                PluginTagTone tone = PluginTagTone::Neutral;
                if (is_secret && !trimWideCopy(val_w).empty()) {
                  const bool ready = ctrl->hasCredentialRef(trimAsciiCopy(utf::wideToUtf8(val_w)));
                  badge = ready ? ctrl->tr(L"已配置密钥", L"Key configured")
                                : ctrl->tr(L"未配置密钥", L"No key configured");
                  tone = ready ? PluginTagTone::Success : PluginTagTone::Neutral;
                }
                // SecretRef 字段存的是凭据环境变量引用名（如 DEEPSEEK_API_KEY），明文展示便于辨认
                fx.input(f.key, title, val_w, def_ph, has_err,
                         has_err ? std::wstring_view(err_it->second) : std::wstring_view(desc),
                         [draft_st, key = f.key](std::wstring v) mutable {
                           auto d = draft_st.peek();
                           d.texts[key] = std::move(v);
                           d.reset_keys.erase(key);
                           draft_st.set(std::move(d));
                         },
                         {}, false, badge, tone);
              }
              if (idx + 1 < total) fx.divider();
            });
          }
        },
        std::move(on_discard));
  });
}

}  // namespace dsh::ui
