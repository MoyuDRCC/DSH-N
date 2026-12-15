#include "ui/views/plugins/plugins_views.h"

#include "base/utf.h"
#include "ui/widgets/form_controls.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cwctype>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

std::wstring trimWide(std::wstring_view sv) {
  while (!sv.empty() && std::iswspace(sv.front())) sv.remove_prefix(1);
  while (!sv.empty() && std::iswspace(sv.back())) sv.remove_suffix(1);
  return std::wstring(sv);
}

bool parseStrictInt(std::wstring_view raw, int64_t& out) noexcept {
  const std::string s = trimAscii(utf::wideToUtf8(raw));
  if (s.empty()) return false;
  const char* p = s.data();
  const char* end = s.data() + s.size();
  if (*p == '+') {
    ++p;
    if (p == end || *p == '+' || *p == '-') return false;
  }
  int64_t val = 0;
  auto [ptr, ec] = std::from_chars(p, end, val);
  if (ec != std::errc{} || ptr != end) return false;
  out = val;
  return true;
}

bool isFieldOverridden(const plugin::PluginRuntimeInfo& p, std::string_view key) {
  if (!p.user_config.is_object()) return false;
  auto it = p.user_config.find(key);
  return it != p.user_config.end() && !it->is_null();
}

std::string cfgStr(const plugin::PluginRuntimeInfo& p, const char* key, std::string_view def = {}) {
  return p.current_config.is_object() ? p.current_config.value(key, std::string(def)) : std::string(def);
}

int64_t cfgInt(const plugin::PluginRuntimeInfo& p, const char* key, int64_t def) {
  return p.current_config.is_object() ? p.current_config.value(key, def) : def;
}

bool cfgBool(const plugin::PluginRuntimeInfo& p, const char* key, bool def) {
  return p.current_config.is_object() ? p.current_config.value(key, def) : def;
}

// 绑定草稿字段更新，同时清除该字段的暂存「恢复默认」标记
template <typename D, typename M>
auto bindStagedField(el::State<D> st, M D::*member, std::string key) {
  return [st, member, k = std::move(key)](M v) mutable {
    auto d = st.peek();
    d.*member = std::move(v);
    if (!k.empty()) d.reset_keys.erase(k);
    st.set(std::move(d));
  };
}

// 校验暂存整数输入：已点击「恢复默认」或留空时延迟在点击「保存」时发送 nullptr
bool evaluateStagedInt(std::wstring_view raw_w, int64_t min_v, int64_t max_v, bool has_max,
                       const plugin::PluginRuntimeInfo& p, const char* key, int64_t eff_val,
                       const std::unordered_set<std::string>& reset_keys,
                       bool& dirty, nlohmann::json& patch) {
  const bool over = isFieldOverridden(p, key);
  if (reset_keys.contains(key)) {
    if (over) { dirty = true; patch[key] = nullptr; }
    return true;
  }
  const std::wstring trimmed = trimWide(raw_w);
  if (trimmed.empty()) {
    if (over) { dirty = true; patch[key] = nullptr; }
    return true;
  }
  int64_t v = 0;
  if (!parseStrictInt(trimmed, v) || v < min_v || (has_max && v > max_v)) return false;
  const bool changed = over ? (!p.user_config[key].is_number_integer() || p.user_config[key].get<int64_t>() != v)
                            : (v != eff_val);
  if (changed) { dirty = true; patch[key] = v; }
  return true;
}

void renderStyledText(std::wstring_view text, float size, int weight, el::TokenId color_tok,
                      el::Modifier mod = {}, bool mono = false, bool single_line = false, bool selectable = false) {
  const el::TokenId font_tok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(font_tok);
  f.size = size;
  f.weight = weight;
  f.lineHeight = 0.f;
  el::ui::TextProps tp{text, font_tok, color_tok};
  tp.fontSpec = &f;
  tp.selectable = selectable;
  if (single_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void renderFieldHint(std::wstring_view text, bool danger = false) {
  if (!text.empty()) {
    renderStyledText(text, 12.f, 400, danger ? el::Tk::kColorDanger : el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());
  }
}

void renderNoticeBanner(const DshPalette& pal, std::wstring_view text, bool warn_icon = false) {
  el::ui::Row(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(8.f)
          .padding(12.f, 9.f).gapSize(8.f).alignItems(el::Align::Start),
      [&]() {
        renderDshIcon(DshIcon::InfoCircle, 14.f, warn_icon ? pal.warning : pal.accent);
        renderStyledText(text, 12.f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
      });
}

// 暂存式表单上下文：每个字段独立 Key 隔离，「恢复默认」仅更新本地草稿并标记脏态，点击「保存」后统一提交
struct PluginFormCtx {
  const std::shared_ptr<AppController>& ctrl;
  const plugin::PluginRuntimeInfo& p;
  const DshPalette& pal;
  const std::unordered_set<std::string>* reset_keys = nullptr;
  std::function<void(std::string_view)> on_reset;

  bool isOverriddenDraft(std::string_view key) const {
    return !key.empty() && isFieldOverridden(p, key) &&
           (!reset_keys || !reset_keys->contains(std::string(key)));
  }

  void divider() const {
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
  }

  void subPanel(float gap, el::Slot body) const {
    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(14.f, 12.f).gapSize(gap),
        std::move(body));
  }

  void headRow(std::string_view key, std::wstring_view label, std::wstring_view help_tip = {},
               std::wstring_view badge = {}, PluginTagTone badge_tone = PluginTagTone::Neutral) const {
    const bool over = isOverriddenDraft(key);
    el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
      renderModelsFieldLabel(label, pal, help_tip);
      if (!badge.empty()) renderPluginStatusTag(badge, badge_tone, pal);
      el::ui::Box(el::Mod().growWeight(1.f));
      if (over) {
        el::ui::Key(fnv1a64("pfc_over:" + std::string(key)), [&]() {
          el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            renderPluginStatusTag(ctrl->tr(L"已覆盖", L"Overridden"), PluginTagTone::Neutral, pal);
            renderLinkTextBtn(pal, ctrl->tr(L"恢复默认", L"Reset to default"), false, {},
                              [cb = on_reset, k = std::string(key)]() {
                                if (cb) cb(k);
                              });
          });
        });
      }
    });
  }

  void input(std::string_view key, std::wstring_view label, const std::wstring& val, std::wstring_view ph,
             bool invalid, std::wstring_view hint, std::function<void(std::wstring)> on_change,
             std::wstring_view help_tip = {}, bool password = false,
             std::wstring_view badge = {}, PluginTagTone badge_tone = PluginTagTone::Neutral) const {
    const std::string scope_k = "pfc_in:" + std::string(key.empty() ? "anon" : key) + ":" + utf::wideToUtf8(label);
    el::ui::Key(fnv1a64(scope_k), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        headRow(key, label, help_tip, badge, badge_tone);
        el::ui::InputProps in;
        in.value = val;
        in.placeholder = ph;
        in.invalid = invalid;
        in.password = password;
        in.showPassword = password;
        in.onChange = std::move(on_change);
        el::ui::Input(in, el::Mod().fillMaxWidth());
        renderFieldHint(hint, invalid);
      });
    });
  }

  void select(std::string_view key, std::wstring_view label, const std::vector<el::ui::SelectOption>& opts,
              std::string_view cur_u8, std::wstring_view hint, std::function<void(std::string)> on_change,
              bool warn_hint = false) const {
    el::ui::Key(fnv1a64("pfc_sel:" + std::string(key)), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        headRow(key, label);
        el::ui::SelectProps sp;
        sp.options = &opts;
        sp.value = utf::utf8ToWide(cur_u8);
        sp.onChange = [cb = std::move(on_change)](std::wstring v) { if (cb) cb(utf::wideToUtf8(v)); };
        el::ui::Select(sp, el::Mod().fillMaxWidth());
        renderFieldHint(hint, warn_hint);
      });
    });
  }

  void toggle(std::string_view key, std::wstring_view label, std::wstring_view desc,
              bool checked, std::function<void(bool)> on_change) const {
    const std::string scope_k = "pfc_tog:" + std::string(key.empty() ? "anon" : key) + ":" + utf::wideToUtf8(label);
    el::ui::Key(fnv1a64(scope_k), [&]() {
      const bool over = isOverriddenDraft(key);
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
          renderStyledText(label, 13.5f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
          if (over) {
            el::ui::Key(fnv1a64("pfc_over:" + std::string(key)), [&]() {
              el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                renderPluginStatusTag(ctrl->tr(L"已覆盖", L"Overridden"), PluginTagTone::Neutral, pal);
                renderLinkTextBtn(pal, ctrl->tr(L"恢复默认", L"Reset to default"), false, {},
                                  [cb = on_reset, k = std::string(key)]() {
                                    if (cb) cb(k);
                                  });
              });
            });
          }
          el::ui::Key(fnv1a64("pfc_sw:" + scope_k), [&]() {
            el::ui::SwitchProps sw;
            sw.checked = checked;
            sw.onChange = std::move(on_change);
            el::ui::Switch(sw);
          });
        });
        renderFieldHint(desc);
      });
    });
  }

  void frame(bool dirty, bool valid, std::function<void()> on_save, el::Slot body) const {
    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f)
            .padding(18.f, 16.f).gapSize(18.f),
        [&]() {
          if (body) body();
          divider();
          el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::End).alignItems(el::Align::Center), [&]() {
            renderPrimaryActionBtn(pal, ctrl->tr(L"保存", L"Save"), !(dirty && valid), std::move(on_save));
          });
        });
  }
};

// ---- 1. 子智能体专属配置卡片 (SubagentCard) ----
struct SubagentCardDraft {
  std::string sig;
  std::wstring depth_text, active_text;
  std::string default_model;
  bool allow_model_selection = false;
  std::set<std::string> selected_models;
  std::vector<std::string> initial_saved_models;
  std::unordered_set<std::string> reset_keys;
};

void renderSubagentConfigCard(const std::shared_ptr<AppController>& ctrl,
                              const plugin::PluginRuntimeInfo& p,
                              const DshPalette& pal) {
  el::ui::Key(fnv1a64("custom_card:subagent"), [&]() {
    auto draft_st = el::ui::UseState(SubagentCardDraft{});
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    int64_t def_depth = 1, def_active = 8;
    for (const auto& f : p.manifest.config_schema) {
      if (f.key == "max_depth" && f.default_value.is_number_integer()) def_depth = f.default_value.get<int64_t>();
      if (f.key == "max_active" && f.default_value.is_number_integer()) def_active = f.default_value.get<int64_t>();
    }
    const int64_t eff_depth = cfgInt(p, "max_depth", def_depth);
    const int64_t eff_active = cfgInt(p, "max_active", def_active);
    const std::string eff_default_model = cfgStr(p, "default_model", "");
    const bool eff_allow_sel = cfgBool(p, "allow_model_selection", false);

    std::set<std::string> committed_models;
    if (p.current_config.is_object() && p.current_config.contains("allowed_models") && p.current_config["allowed_models"].is_array()) {
      for (const auto& m : p.current_config["allowed_models"]) {
        if (m.is_string() && !m.get_ref<const std::string&>().empty()) committed_models.insert(m.get<std::string>());
      }
    }

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.depth_text = std::to_wstring(eff_depth);
      d.active_text = std::to_wstring(eff_active);
      d.default_model = eff_default_model;
      d.allow_model_selection = eff_allow_sel;
      d.selected_models = committed_models;
      d.initial_saved_models.assign(committed_models.begin(), committed_models.end());
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st, def_depth, def_active](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "max_depth") d.depth_text = std::to_wstring(def_depth);
      else if (key == "max_active") d.active_text = std::to_wstring(def_active);
      else if (key == "default_model") d.default_model.clear();
      else if (key == "allow_model_selection") d.allow_model_selection = false;
      else if (key == "allowed_models") d.selected_models.clear();
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    bool dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    const bool depth_ok = evaluateStagedInt(snap.depth_text, 0, 0, false, p, "max_depth", eff_depth, snap.reset_keys, dirty, patch);
    const bool active_ok = evaluateStagedInt(snap.active_text, 1, 0, false, p, "max_active", eff_active, snap.reset_keys, dirty, patch);
    if (snap.reset_keys.contains("default_model") && isFieldOverridden(p, "default_model")) {
      dirty = true;
      patch["default_model"] = nullptr;
    } else if (snap.default_model != eff_default_model) {
      dirty = true;
      if (snap.default_model.empty()) patch["default_model"] = nullptr;
      else patch["default_model"] = snap.default_model;
    }
    if (snap.reset_keys.contains("allow_model_selection") && isFieldOverridden(p, "allow_model_selection")) {
      dirty = true;
      patch["allow_model_selection"] = nullptr;
    } else if (snap.allow_model_selection != eff_allow_sel) {
      dirty = true;
      patch["allow_model_selection"] = snap.allow_model_selection;
    }
    if (snap.reset_keys.contains("allowed_models") && isFieldOverridden(p, "allowed_models")) {
      dirty = true;
      patch["allowed_models"] = nullptr;
    } else if (snap.selected_models != committed_models) {
      dirty = true;
      patch["allowed_models"] = std::vector<std::string>(snap.selected_models.begin(), snap.selected_models.end());
    }

    const bool model_invalid = snap.allow_model_selection && snap.selected_models.empty();
    const auto groups = ctrl->modelProviderGroups();
    std::unordered_set<std::string> available_keys;
    for (const auto& g : groups) {
      for (const auto& m : g.models) available_keys.insert(m.provider_id + "/" + m.model_id);
    }
    std::vector<std::string> stale_routes;
    for (const auto& rk : snap.initial_saved_models) {
      if (!available_keys.contains(rk)) stale_routes.push_back(rk);
    }

    const std::wstring depth_tip(ctrl->tr(
        L"限制 Agent 创建子智能体的递归层级。\n0：禁用子智能体\n1：仅允许主 Agent 创建子智能体\n如果某个工具单独设置了最大递归深度，以该工具的设置为准。",
        L"Limits how many levels of Subagents an Agent can create.\n0: Disable Subagents\n1: Only the main Agent can create Subagents\nIf a tool defines its own maximum recursion depth, that setting takes precedence."));
    const std::wstring active_tip(ctrl->tr(
        L"同一主 Agent 下，所有递归层级同时存活的子智能体总数，主 Agent 不计入。达到上限时，新的启动请求会被拒绝。",
        L"Total live Subagents under the same main Agent, across all recursion levels. The main Agent is excluded. New start requests are rejected when the limit is reached."));
    const std::wstring depth_ph = std::to_wstring(def_depth), active_ph = std::to_wstring(def_active);

    fx.frame(dirty, depth_ok && active_ok && !model_invalid,
             [ctrl, patch]() mutable { ctrl->savePluginConfig("subagent", std::move(patch)); }, [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
        renderStyledText(ctrl->tr(L"运行限制", L"Limits"), 14.f, 600, el::Tk::kColorTextPrimary);
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(16.f).alignItems(el::Align::Start), [&]() {
          el::ui::Box(el::Mod().growWeight(1.f), [&]() {
            fx.input("max_depth", ctrl->tr(L"最大递归深度", L"Maximum recursion depth"), snap.depth_text, depth_ph,
                     !depth_ok, !depth_ok ? ctrl->tr(L"请输入不小于 0 的整数，或留空恢复默认。", L"Enter a whole number >= 0, or leave blank for default.") : L"",
                     bindStagedField(draft_st, &SubagentCardDraft::depth_text, "max_depth"), depth_tip);
          });
          el::ui::Box(el::Mod().growWeight(1.f), [&]() {
            fx.input("max_active", ctrl->tr(L"子智能体并行数量上限", L"Subagent parallelism limit"), snap.active_text, active_ph,
                     !active_ok, !active_ok ? ctrl->tr(L"请输入不小于 1 的整数，或留空恢复默认。", L"Enter a whole number >= 1, or leave blank for default.") : L"",
                     bindStagedField(draft_st, &SubagentCardDraft::active_text, "max_active"), active_tip);
          });
        });
      });

      fx.divider();

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
        renderStyledText(ctrl->tr(L"模型选择", L"Model selection"), 14.f, 600, el::Tk::kColorTextPrimary);

        static constexpr std::string_view kInheritRoute = "__inherit__";
        std::vector<el::ui::SelectOption> default_opts;
        default_opts.push_back({std::wstring(ctrl->tr(L"与父 Agent 相同", L"Same as parent agent")), L"__inherit__"});
        for (const auto& g : groups) {
          for (const auto& m : g.models) {
            const std::string rk = m.provider_id + "/" + m.model_id;
            default_opts.push_back({m.display_name + L" · " + g.provider_name, utf::utf8ToWide(rk)});
          }
        }
        if (!snap.default_model.empty() && !available_keys.contains(snap.default_model)) {
          default_opts.push_back({utf::utf8ToWide(snap.default_model) +
                                      std::wstring(ctrl->tr(L"（当前不可用）", L" (Currently unavailable)")),
                                  utf::utf8ToWide(snap.default_model)});
        }
        fx.select("default_model", ctrl->tr(L"子智能体默认模型", L"Default Subagent model"), default_opts,
                  snap.default_model.empty() ? kInheritRoute : std::string_view(snap.default_model),
                  ctrl->tr(L"父智能体未指定模型时使用此项。",
                           L"Used when an agent starts a Subagent without choosing a model. A delegation tool with its own configured model keeps that model."),
                  [draft_st](std::string v) mutable {
                    auto d = draft_st.peek();
                    d.default_model = (v == "__inherit__") ? std::string{} : std::move(v);
                    d.reset_keys.erase("default_model");
                    draft_st.set(std::move(d));
                  });

        fx.toggle("allow_model_selection", ctrl->tr(L"允许 Agent 为子智能体选择模型", L"Allow agents to choose models for Subagents"),
                  snap.allow_model_selection
                      ? ctrl->tr(L"开启后，Agent 可以从下方授权模型中，为每个子智能体选择提供方、模型和推理强度。修改会立即对所有会话生效。",
                                 L"When enabled, agents can choose a provider, model, and reasoning effort for each Subagent from the authorized models below. Changes apply immediately to every session.")
                      : ctrl->tr(L"关闭后，子智能体使用配置的默认模型或继承父 Agent 的模型；已选模型会保留。",
                                 L"Subagents use configured defaults or inherit the parent agent's model. Saved model choices are retained."),
                  snap.allow_model_selection, bindStagedField(draft_st, &SubagentCardDraft::allow_model_selection, "allow_model_selection"));

        if (snap.allow_model_selection) {
          el::ui::Key(fnv1a64("subagent:models_panel"), [&]() {
            fx.subPanel(12.f, [&]() {
              fx.headRow("allowed_models", ctrl->tr(L"Agent 可选择的模型", L"Models agents may choose"));
              if (groups.empty() && stale_routes.empty()) {
                renderFieldHint(ctrl->tr(L"当前没有模型提供方公布模型。", L"No model provider currently advertises a model."));
              }

              auto renderCandidate = [&](const std::string& rk, std::wstring_view mtitle, const std::wstring& rlbl, bool unavail) {
                const bool checked = snap.selected_models.contains(rk);
                auto toggleKey = [draft_st, rk](bool next_on) mutable {
                  auto d = draft_st.peek();
                  if (next_on) d.selected_models.insert(rk);
                  else d.selected_models.erase(rk);
                  d.reset_keys.erase("allowed_models");
                  draft_st.set(std::move(d));
                };
                el::ui::Key(fnv1a64("sub_cand:" + rk), [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().padding(4.f, 3.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    el::ui::CheckboxProps cb;
                    cb.checked = checked;
                    cb.onChange = toggleKey;
                    el::ui::Checkbox(cb);
                    el::ui::Row(
                        el::Mod().growWeight(1.f).gapSize(8.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                        [checked, toggleKey](el::Event& ev) mutable {
                          if (ev.type == el::EventType::PointerDown && ev.button == 0) { toggleKey(!checked); return true; }
                          return false;
                        },
                        [&]() {
                          renderStyledText(mtitle, 13.f, 500, el::Tk::kColorTextPrimary);
                          renderStyledText(rlbl, 11.5f, 400, el::Tk::kColorTextPlaceholder, el::Mod().growWeight(1.f), true, true);
                          if (unavail) renderPluginStatusTag(ctrl->tr(L"当前不可用", L"Currently unavailable"), PluginTagTone::Neutral, pal);
                        });
                  });
                });
              };

              for (const auto& g : groups) {
                if (g.models.empty()) continue;
                el::ui::Key(fnv1a64("sub_grp:" + g.provider_id), [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                    renderStyledText(g.provider_name, 12.f, 600, el::Tk::kColorTextSecondary);
                    for (const auto& m : g.models) {
                      const std::string rk = m.provider_id + "/" + m.model_id;
                      const std::wstring rlbl = g.provider_name + L" · " + utf::utf8ToWide(rk);
                      renderCandidate(rk, m.display_name, rlbl, false);
                    }
                  });
                });
              }

              if (!stale_routes.empty()) {
                el::ui::Key(fnv1a64("sub_grp_stale"), [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                    renderStyledText(ctrl->tr(L"已保存但当前不可用", L"Saved but currently unavailable"), 12.f, 600, el::Tk::kColorTextSecondary);
                    for (const auto& rk : stale_routes) {
                      const size_t slash = rk.find('/');
                      const std::wstring mtitle = utf::utf8ToWide(slash == std::string::npos ? rk : rk.substr(slash + 1));
                      const std::wstring rlbl = utf::utf8ToWide(rk);
                      renderCandidate(rk, mtitle, rlbl, true);
                    }
                  });
                });
              }
            });
            if (model_invalid) renderFieldHint(ctrl->tr(L"保存前请至少选择一个模型。", L"Select at least one model before saving."), true);
          });
        }
      });
    });
  });
}

// ---- 2. 网页搜索与获取专属配置卡片 (WebSearchCard) ----
struct WebSearchCardDraft {
  std::string sig;
  std::string search_provider = "auto", search_billing = "auto", fetch_provider = "http", fetch_billing = "auto";
  std::wstring result_count_text = L"10", api_key_draft, base_url_text, max_uses_text = L"5";
  bool clear_saved_key = false;
  std::unordered_set<std::string> reset_keys;
};

std::string normalizeBillingMode(std::string raw) {
  if (raw == "api_key" || raw == "api-key") return "api-key";
  return (raw == "account") ? "account" : "auto";
}

std::wstring_view billingHintText(const std::shared_ptr<AppController>& ctrl, std::string_view mode) {
  if (mode == "account") return ctrl->tr(L"需要先登录 DeepSeek 账号。", L"Requires signing in to DeepSeek.");
  if (mode == "api-key") return ctrl->tr(L"使用「模型」页配置的 API Key，需要先配置。", L"Uses the API key from the Models page; set one first.");
  return ctrl->tr(
      L"跟随当前会话的 DeepSeek 账号或 API Key；会话用其他模型时，优先用 API Key，没有则用已登录账号。",
      L"Follows the conversation's DeepSeek account or API key; with other models, uses the API key first, then the signed-in account.");
}

void renderWebSearchConfigCard(const std::shared_ptr<AppController>& ctrl,
                               const plugin::PluginRuntimeInfo& p,
                               const DshPalette& pal) {
  el::ui::Key(fnv1a64("custom_card:web-search"), [&]() {
    auto draft_st = el::ui::UseState(WebSearchCardDraft{});
    const bool en = ctrl->isEnglish();
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    std::string eff_sp = cfgStr(p, "search_provider", "auto");
    if (eff_sp != "deepseek-search-api" && eff_sp != "deepseek-official") eff_sp = "auto";
    std::string eff_fp = cfgStr(p, "fetch_provider", "http");
    if (eff_fp != "deepseek-fetch-api") eff_fp = "http";

    const int64_t eff_count = cfgInt(p, "result_count", 10), eff_max_uses = cfgInt(p, "max_uses", 5);
    const std::string eff_sb = normalizeBillingMode(cfgStr(p, "search_billing", cfgStr(p, "billing", "auto")));
    const std::string eff_fb = normalizeBillingMode(cfgStr(p, "fetch_billing", cfgStr(p, "billing", "auto")));
    const std::string eff_base_url = isFieldOverridden(p, "base_url") && p.user_config["base_url"].is_string()
                                         ? p.user_config["base_url"].get<std::string>() : std::string{};

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.search_provider = eff_sp;
      d.result_count_text = std::to_wstring(eff_count);
      d.search_billing = eff_sb;
      d.base_url_text = utf::utf8ToWide(eff_base_url);
      d.max_uses_text = std::to_wstring(eff_max_uses);
      d.fetch_provider = eff_fp;
      d.fetch_billing = eff_fb;
      d.clear_saved_key = false;
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "search_provider") d.search_provider = "auto";
      else if (key == "result_count") d.result_count_text = L"10";
      else if (key == "search_billing") d.search_billing = "auto";
      else if (key == "base_url") d.base_url_text.clear();
      else if (key == "max_uses") d.max_uses_text = L"5";
      else if (key == "fetch_provider") d.fetch_provider = "http";
      else if (key == "fetch_billing") d.fetch_billing = "auto";
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    const auto cred_info = ctrl->describeCredentialRef("DEEPSEEK_WEB_SEARCH_API_KEY");
    const bool is_env_key = cred_info.configured && cred_info.source == compat::CredentialSource::ProcessEnv;
    const bool has_managed_key = cred_info.configured && cred_info.source == compat::CredentialSource::ManagedFile && !snap.clear_saved_key;

    bool count_ok = true, max_uses_ok = true, config_dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    for (const auto& rk : snap.reset_keys) {
      if (isFieldOverridden(p, rk)) {
        config_dirty = true;
        patch[rk] = nullptr;
      }
    }
    if (!snap.reset_keys.contains("search_provider") && snap.search_provider != eff_sp) {
      config_dirty = true;
      patch["search_provider"] = snap.search_provider;
    }
    if (!snap.reset_keys.contains("fetch_provider") && snap.fetch_provider != eff_fp) {
      config_dirty = true;
      patch["fetch_provider"] = snap.fetch_provider;
    }

    if (snap.search_provider == "deepseek-search-api") {
      count_ok = evaluateStagedInt(snap.result_count_text, 1, 50, true, p, "result_count", eff_count, snap.reset_keys, config_dirty, patch);
      if (!snap.reset_keys.contains("search_billing") && snap.search_billing != eff_sb) {
        config_dirty = true;
        patch["search_billing"] = snap.search_billing;
      }
    } else if (snap.search_provider == "deepseek-official") {
      if (!snap.reset_keys.contains("base_url")) {
        const std::string u_trim = trimAscii(utf::wideToUtf8(snap.base_url_text));
        if (u_trim.empty()) {
          if (isFieldOverridden(p, "base_url")) { config_dirty = true; patch["base_url"] = nullptr; }
        } else if (u_trim != eff_base_url) {
          config_dirty = true;
          patch["base_url"] = u_trim;
        }
      }
      max_uses_ok = evaluateStagedInt(snap.max_uses_text, 1, 20, true, p, "max_uses", eff_max_uses, snap.reset_keys, config_dirty, patch);
    }
    if (snap.fetch_provider == "deepseek-fetch-api" && !snap.reset_keys.contains("fetch_billing") && snap.fetch_billing != eff_fb) {
      config_dirty = true;
      patch["fetch_billing"] = snap.fetch_billing;
    }

    const std::string key_secret = is_env_key ? std::string{} : trimAscii(utf::wideToUtf8(snap.api_key_draft));
    const bool key_dirty = !is_env_key && (snap.search_provider == "deepseek-official") && (!key_secret.empty() || snap.clear_saved_key);

    static const std::vector<el::ui::SelectOption> kSearchZh = {
        {L"自动选择", L"auto"}, {L"DeepSeek Search API", L"deepseek-search-api"}, {L"DeepSeek 服务端搜索", L"deepseek-official"}};
    static const std::vector<el::ui::SelectOption> kSearchEn = {
        {L"Automatic", L"auto"}, {L"DeepSeek Search API", L"deepseek-search-api"}, {L"DeepSeek server-side search", L"deepseek-official"}};
    static const std::vector<el::ui::SelectOption> kFetchZh = {{L"本机直接获取", L"http"}, {L"DeepSeek Fetch API", L"deepseek-fetch-api"}};
    static const std::vector<el::ui::SelectOption> kFetchEn = {{L"Direct fetch", L"http"}, {L"DeepSeek Fetch API", L"deepseek-fetch-api"}};
    static const std::vector<el::ui::SelectOption> kBillZh = {
        {L"自动", L"auto"}, {L"已登录的 DeepSeek 账号", L"account"}, {L"DeepSeek API Key", L"api-key"}};
    static const std::vector<el::ui::SelectOption> kBillEn = {
        {L"Automatic", L"auto"}, {L"Signed-in DeepSeek account", L"account"}, {L"DeepSeek API key", L"api-key"}};

    fx.frame(config_dirty || key_dirty, count_ok && max_uses_ok,
             [ctrl, draft_st, patch, config_dirty, key_dirty, key_secret, clear_key = snap.clear_saved_key]() mutable {
               if (key_dirty) {
                 if (!key_secret.empty()) ctrl->saveCredentialRef("DEEPSEEK_WEB_SEARCH_API_KEY", key_secret);
                 else if (clear_key) ctrl->unsetCredentialRef("DEEPSEEK_WEB_SEARCH_API_KEY");
               }
               if (config_dirty) ctrl->savePluginConfig("web-search", std::move(patch));
               auto d = draft_st.peek();
               d.api_key_draft.clear();
               d.clear_saved_key = false;
               d.reset_keys.clear();
               draft_st.set(std::move(d));
             }, [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
        renderStyledText(ctrl->tr(L"网页搜索", L"Web search"), 14.f, 600, el::Tk::kColorTextPrimary);

        const std::wstring_view sp_hint =
            snap.search_provider == "auto"
                ? ctrl->tr(L"跟随当前会话的模型：DeepSeek 模型使用 DeepSeek 服务端搜索，搜索不按次收费；其他模型使用 DeepSeek Search API。",
                           L"Follows the conversation's model: DeepSeek models use DeepSeek server-side search, which has no per-search charge; other models use DeepSeek Search API.")
                : (snap.search_provider == "deepseek-search-api"
                       ? ctrl->tr(L"通过 DeepSeek Search API 获取结构化网页搜索摘要与引用链接。", L"Retrieve ranked web search snippets and citations via DeepSeek Search API.")
                       : ctrl->tr(L"通过 DeepSeek 服务端 Messages 接口执行内置联网搜索。", L"Run server-side web searches through the DeepSeek Messages endpoint."));
        fx.select("search_provider", ctrl->tr(L"网页搜索提供方", L"Web search provider"),
                  en ? kSearchEn : kSearchZh, snap.search_provider, sp_hint,
                  bindStagedField(draft_st, &WebSearchCardDraft::search_provider, "search_provider"));

        if (snap.search_provider != "deepseek-official") {
          el::ui::Key(fnv1a64("ws:guide_link"), [&]() {
            el::ui::Row(
                el::Mod().gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                [ctrl, en](el::Event& ev) {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ctrl->openExternalPath(en ? L"https://api-docs.deepseek.com/guides/search"
                                              : L"https://api-docs.deepseek.com/zh-cn/guides/search");
                    return true;
                  }
                  return false;
                },
                [&]() {
                  renderStyledText(ctrl->tr(L"网页搜索与获取指南", L"Search & Fetch guide"), 12.f, 400, el::Tk::kColorPrimary);
                  renderDshIcon(DshIcon::ExternalLink, 12.f, pal.accent);
                });
          });
        }

        if (snap.search_provider == "deepseek-search-api") {
          el::ui::Key(fnv1a64("ws:search_api"), [&]() {
            fx.subPanel(14.f, [&]() {
              fx.input("result_count", ctrl->tr(L"每次搜索结果数", L"Results per search"), snap.result_count_text, L"10", !count_ok,
                       !count_ok ? ctrl->tr(L"请填 1–50 的整数；留空表示使用默认值。", L"Enter an integer from 1 to 50, or leave blank to use the default.")
                                 : ctrl->tr(L"每次搜索返回的结果条数，1–50，默认 10。", L"Results returned per search: 1 to 50, default 10."),
                       bindStagedField(draft_st, &WebSearchCardDraft::result_count_text, "result_count"));
              fx.select("search_billing", ctrl->tr(L"计费方式", L"Billing"), en ? kBillEn : kBillZh,
                        snap.search_billing, billingHintText(ctrl, snap.search_billing),
                        bindStagedField(draft_st, &WebSearchCardDraft::search_billing, "search_billing"));
            });
          });
        } else if (snap.search_provider == "deepseek-official") {
          el::ui::Key(fnv1a64("ws:official"), [&]() {
            fx.subPanel(14.f, [&]() {
              el::ui::Key(fnv1a64("ws:official:api_key"), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                  const bool key_configured = cred_info.configured && !snap.clear_saved_key;
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                    renderModelsFieldLabel(ctrl->tr(L"API Key", L"API key"), pal);
                    renderPluginStatusTag(
                        is_env_key ? ctrl->tr(L"环境变量", L"Env var")
                                   : (key_configured ? ctrl->tr(L"已配置密钥", L"A key is configured")
                                                     : ctrl->tr(L"未配置密钥", L"No key is configured")),
                        key_configured ? PluginTagTone::Success : PluginTagTone::Neutral, pal);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    if (has_managed_key) {
                      el::ui::Key(fnv1a64("ws:official:clear_key"), [&]() {
                        renderLinkTextBtn(pal, ctrl->tr(L"清除密钥", L"Clear key"), false, {}, [draft_st]() mutable {
                          auto d = draft_st.peek();
                          d.api_key_draft.clear();
                          d.clear_saved_key = true;
                          draft_st.set(std::move(d));
                        });
                      });
                    }
                  });
                  const std::wstring mask_ph =
                      ((is_env_key || has_managed_key) && snap.api_key_draft.empty())
                          ? utf::utf8ToWide(cred_info.masked.empty() ? "••••••••" : cred_info.masked)
                          : std::wstring(ctrl->tr(L"输入新密钥以保存（DEEPSEEK_WEB_SEARCH_API_KEY）",
                                                  L"Enter a new key to save (DEEPSEEK_WEB_SEARCH_API_KEY)"));
                  el::ui::InputProps ki;
                  ki.value = is_env_key ? std::wstring{} : snap.api_key_draft;
                  ki.placeholder = mask_ph;
                  ki.password = true;
                  ki.showPassword = !is_env_key && !snap.api_key_draft.empty();
                  ki.disabled = is_env_key;
                  ki.onChange = [draft_st](std::wstring v) mutable {
                    auto d = draft_st.peek();
                    d.api_key_draft = std::move(v);
                    if (!d.api_key_draft.empty()) d.clear_saved_key = false;
                    draft_st.set(std::move(d));
                  };
                  el::ui::Input(ki, el::Mod().fillMaxWidth());
                  renderFieldHint(is_env_key
                      ? ctrl->tr(L"当前由进程环境变量提供，无法在此覆盖",
                                 L"Provided by process environment variable (read-only)")
                      : ctrl->tr(L"账号模型发起的请求使用已登录账号；其他请求使用此 API Key（DEEPSEEK_WEB_SEARCH_API_KEY），默认与「模型」页共用。",
                                 L"Uses the signed-in account on account-model requests; otherwise uses this API key (DEEPSEEK_WEB_SEARCH_API_KEY), shared with Models by default."));
                });
              });

              fx.input("base_url", ctrl->tr(L"Base URL", L"Base URL"), snap.base_url_text, L"https://api.deepseek.com/anthropic", false,
                       ctrl->tr(L"填写含 API 前缀的地址；留空时使用官方地址；程序追加 /messages。",
                                L"Include the API prefix. Leave blank to use the official address. The provider appends /messages."),
                       bindStagedField(draft_st, &WebSearchCardDraft::base_url_text, "base_url"));

              fx.input("max_uses", ctrl->tr(L"单次请求最多搜索次数", L"Maximum searches per request"), snap.max_uses_text, L"5", !max_uses_ok,
                       !max_uses_ok ? ctrl->tr(L"请填 1–20 的整数；留空表示使用默认值。", L"Enter an integer from 1 to 20, or leave blank to use the default.")
                                    : ctrl->tr(L"每次 Messages 请求允许的服务端搜索次数上限，1–20，默认 5。", L"Maximum server-side searches per Messages request: 1 to 20, default 5."),
                       bindStagedField(draft_st, &WebSearchCardDraft::max_uses_text, "max_uses"));
            });
          });
        }
      });

      fx.divider();

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
        renderStyledText(ctrl->tr(L"网页获取", L"Web fetch"), 14.f, 600, el::Tk::kColorTextPrimary);

        fx.select("fetch_provider", ctrl->tr(L"网页获取提供方", L"Web fetch provider"), en ? kFetchEn : kFetchZh, snap.fetch_provider,
                  snap.fetch_provider == "deepseek-fetch-api"
                      ? ctrl->tr(L"通过 DeepSeek Fetch API 抓取网页并提取干净的 Markdown 正文。", L"Fetch web pages via DeepSeek Fetch API and extract clean Markdown content.")
                      : ctrl->tr(L"由本机直接抓取目标网页（内置内网地址 SSRF 防护，无需计费）。", L"Fetch web pages directly from this machine (with built-in SSRF protection)."),
                  bindStagedField(draft_st, &WebSearchCardDraft::fetch_provider, "fetch_provider"));

        if (snap.fetch_provider == "deepseek-fetch-api") {
          el::ui::Key(fnv1a64("ws:fetch"), [&]() {
            fx.subPanel(0.f, [&]() {
              fx.select("fetch_billing", ctrl->tr(L"计费方式", L"Billing"), en ? kBillEn : kBillZh,
                        snap.fetch_billing, billingHintText(ctrl, snap.fetch_billing),
                        bindStagedField(draft_st, &WebSearchCardDraft::fetch_billing, "fetch_billing"));
            });
          });
        }
      });
    });
  });
}

// ---- 3. 思考过程翻译专属配置卡片 (CotTranslationCard) ----
struct CotTranslationDraft {
  std::string sig, provider = "bing";
  std::wstring target_language = L"auto";
  std::unordered_set<std::string> reset_keys;
};

bool isValidTargetLangCode(std::string_view raw) noexcept {
  if (raw.empty() || raw == "auto") return true;
  if (raw.size() < 2 || raw.size() > 32) return false;
  bool has_alpha = false;
  for (unsigned char c : raw) {
    if (std::isalpha(c)) has_alpha = true;
    else if (!(std::isdigit(c) || c == '-' || c == '_')) return false;
  }
  return has_alpha;
}

void renderCotTranslationConfigCard(const std::shared_ptr<AppController>& ctrl,
                                    const plugin::PluginRuntimeInfo& p,
                                    const DshPalette& pal) {
  el::ui::Key(fnv1a64("custom_card:cot-translation"), [&]() {
    auto draft_st = el::ui::UseState(CotTranslationDraft{});
    const bool en = ctrl->isEnglish();
    const std::string cur_sig = p.current_config.dump() + "|" + p.user_config.dump();

    std::string eff_prov = cfgStr(p, "provider", "bing");
    if (eff_prov != "bing" && eff_prov != "google" && eff_prov != "deepseek-account" && eff_prov != "deepseek-official") {
      eff_prov = "bing";
    }
    const bool lang_over = isFieldOverridden(p, "target_language");
    std::string eff_lang = cfgStr(p, "target_language", "auto");
    if (!lang_over && (eff_lang.empty() || eff_lang == "Simplified Chinese (简体中文)")) eff_lang = "auto";

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.provider = eff_prov;
      d.target_language = utf::utf8ToWide(eff_lang);
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    PluginFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "provider") d.provider = "bing";
      else if (key == "target_language") d.target_language = L"auto";
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    const bool has_account = ctrl->accountSnapshot().signed_in;
    bool has_official_key = ctrl->hasCredentialRef("DEEPSEEK_API_KEY");
    if (!has_official_key) {
      for (const auto& g : ctrl->modelProviderGroups()) {
        if (g.provider_id == "deepseek-official" && !g.models.empty()) {
          has_official_key = true;
          break;
        }
      }
    }

    std::vector<el::ui::SelectOption> trans_opts = {
        {en ? L"Bing (free)" : L"Bing (免费)", L"bing"},
        {en ? L"Google (free)" : L"Google (免费)", L"google"},
    };
    if (has_account || eff_prov == "deepseek-account" || snap.provider == "deepseek-account") {
      trans_opts.push_back({has_account
                                ? (en ? L"DeepSeek Flash — account (paid)" : L"DeepSeek Flash — 账号 (计费)")
                                : (en ? L"DeepSeek Flash — account (unavailable)" : L"DeepSeek Flash — 账号 (不可用)"),
                            L"deepseek-account"});
    }
    if (has_official_key || eff_prov == "deepseek-official" || snap.provider == "deepseek-official") {
      trans_opts.push_back({has_official_key
                                ? (en ? L"DeepSeek Flash — API Key (paid)" : L"DeepSeek Flash — API Key (计费)")
                                : (en ? L"DeepSeek Flash — API Key (unavailable)" : L"DeepSeek Flash — API Key (不可用)"),
                            L"deepseek-official"});
    }

    const std::string lang_u8 = trimAscii(utf::wideToUtf8(snap.target_language));
    const bool lang_invalid = !isValidTargetLangCode(lang_u8);
    bool dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    if (snap.reset_keys.contains("provider") && isFieldOverridden(p, "provider")) {
      dirty = true;
      patch["provider"] = nullptr;
    } else if (snap.provider != eff_prov) {
      dirty = true;
      patch["provider"] = snap.provider;
    }
    if (snap.reset_keys.contains("target_language") && lang_over) {
      dirty = true;
      patch["target_language"] = nullptr;
    } else if (lang_u8.empty()) {
      if (lang_over) { dirty = true; patch["target_language"] = nullptr; }
    } else if (!lang_invalid && lang_u8 != eff_lang) {
      dirty = true;
      patch["target_language"] = lang_u8;
    }

    const bool prov_unavail_acct = (snap.provider == "deepseek-account" && !has_account);
    const bool prov_unavail_key = (snap.provider == "deepseek-official" && !has_official_key);
    const bool prov_unavail = prov_unavail_acct || prov_unavail_key;
    const bool is_paid = (snap.provider == "deepseek-account" || snap.provider == "deepseek-official");

    const std::wstring_view prov_hint =
        prov_unavail_acct
            ? ctrl->tr(L"当前未登录 DeepSeek 账号，请先登录后再使用该翻译服务，或切换其他服务。",
                       L"Sign in to your DeepSeek account first, or choose another translation service.")
            : (prov_unavail_key
                   ? ctrl->tr(L"当前未配置 DeepSeek API Key，请先在「模型」页配置，或切换其他服务。",
                              L"Configure a DeepSeek API key on the Models page first, or choose another translation service.")
                   : (is_paid
                          ? ctrl->tr(L"每个未缓存片段都会通过所选账号或官方 API 凭据单独发送一次计费的 DeepSeek Flash 请求；重新展开会复用已保存的译文。",
                                     L"Each uncached fragment sends a separate paid DeepSeek Flash request through the selected account or official API credentials. Reopening reasoning reuses saved results.")
                          : ctrl->tr(L"Bing 和 Google 翻译无需额外登录或 API key，但匿名接口可能拒绝或限制请求。",
                                     L"Bing and Google need no translation login or API key. Their anonymous endpoints may reject or limit requests.")));

    fx.frame(dirty, !lang_invalid && !prov_unavail, [ctrl, patch]() mutable { ctrl->savePluginConfig("cot-translation", std::move(patch)); }, [&]() {
      renderNoticeBanner(pal, ctrl->tr(L"展开的思考内容会发送给所选翻译服务，可能包含私有代码或对话细节。",
                                       L"Expanded reasoning is sent to the selected service. It may contain private code or conversation details."), true);
      fx.select("provider", ctrl->tr(L"翻译服务", L"Translation service"), trans_opts, snap.provider,
                prov_hint, bindStagedField(draft_st, &CotTranslationDraft::provider, "provider"), prov_unavail);
      fx.input("target_language", ctrl->tr(L"目标语言", L"Target language"), snap.target_language, L"auto", lang_invalid,
               lang_invalid ? ctrl->tr(L"请填写 auto 或语言代码，例如 zh、en、ja。", L"Enter auto or a language code, such as zh, en, or ja.")
                            : ctrl->tr(L"auto 使用界面语言；也可填写语言代码，例如 zh、en、ja。", L"auto follows the UI language; language codes such as zh, en, and ja also work."),
               bindStagedField(draft_st, &CotTranslationDraft::target_language, "target_language"));
    });
  });
}

}  // namespace

bool renderBuiltinPluginCustomConfigCard(const std::shared_ptr<AppController>& ctrl,
                                         const plugin::PluginRuntimeInfo& p,
                                         const DshPalette& pal) {
  if (p.manifest.id == "subagent") { renderSubagentConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "web-search") { renderWebSearchConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "cot-translation") { renderCotTranslationConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "computer-use") { renderCuaPermissionConfigCard(ctrl, p, pal); return true; }
  if (p.manifest.id == "timeline") { renderTimelineConfigCard(ctrl, p, pal); return true; }
  return false;
}

}  // namespace dsh::ui
