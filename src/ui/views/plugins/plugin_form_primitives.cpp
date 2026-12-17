#include "ui/views/plugins/plugin_form_primitives.h"

#include "base/utf.h"
#include "ui/widgets/form_controls.h"

#include <cctype>
#include <charconv>
#include <cwctype>

namespace dsh::ui {

std::string trimAsciiCopy(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

std::wstring trimWideCopy(std::wstring_view sv) {
  while (!sv.empty() && std::iswspace(sv.front())) sv.remove_prefix(1);
  while (!sv.empty() && std::iswspace(sv.back())) sv.remove_suffix(1);
  return std::wstring(sv);
}

bool parseStrictInt64(std::wstring_view raw, int64_t& out) noexcept {
  const std::string s = trimAsciiCopy(utf::wideToUtf8(raw));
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

bool isPluginFieldOverridden(const plugin::PluginRuntimeInfo& p, std::string_view key) {
  if (!p.user_config.is_object()) return false;
  auto it = p.user_config.find(key);
  return it != p.user_config.end() && !it->is_null();
}

std::string pluginCfgStr(const plugin::PluginRuntimeInfo& p, const char* key, std::string_view def) {
  if (p.current_config.is_object()) {
    if (auto it = p.current_config.find(key); it != p.current_config.end() && it->is_string()) {
      return it->get<std::string>();
    }
  }
  return std::string(def);
}

int64_t pluginCfgInt(const plugin::PluginRuntimeInfo& p, const char* key, int64_t def) {
  if (p.current_config.is_object()) {
    if (auto it = p.current_config.find(key); it != p.current_config.end() && it->is_number_integer()) {
      return it->get<int64_t>();
    }
  }
  return def;
}

bool pluginCfgBool(const plugin::PluginRuntimeInfo& p, const char* key, bool def) {
  if (p.current_config.is_object()) {
    if (auto it = p.current_config.find(key); it != p.current_config.end() && it->is_boolean()) {
      return it->get<bool>();
    }
  }
  return def;
}

std::vector<std::string> readPluginJsonStringArray(const nlohmann::json& obj, const char* key) {
  std::vector<std::string> out;
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_array()) return out;
  for (const auto& item : obj[key]) {
    if (item.is_string()) {
      const std::string s = trimAsciiCopy(item.get_ref<const std::string&>());
      if (!s.empty()) out.push_back(s);
    }
  }
  return out;
}

bool isBuiltinPluginConfigView(const plugin::PluginRuntimeInfo& p) noexcept {
  return !p.manifest.official_connector &&
         p.manifest.source == plugin::PluginSource::Builtin &&
         !p.manifest.experimental &&
         !p.manifest.on_demand_official &&
         p.manifest.listed_by_default;
}

bool evaluateStagedIntField(std::wstring_view raw_w,
                            int64_t min_v,
                            int64_t max_v,
                            bool has_max,
                            const plugin::PluginRuntimeInfo& p,
                            const char* key,
                            int64_t eff_val,
                            const std::unordered_set<std::string>& reset_keys,
                            bool& dirty,
                            nlohmann::json& patch) {
  const bool over = isPluginFieldOverridden(p, key);
  if (reset_keys.contains(key)) {
    if (over) {
      dirty = true;
      patch[key] = nullptr;
    }
    return true;
  }
  const std::wstring trimmed = trimWideCopy(raw_w);
  if (trimmed.empty()) {
    if (over) {
      dirty = true;
      patch[key] = nullptr;
    }
    return true;
  }
  int64_t v = 0;
  if (!parseStrictInt64(trimmed, v) || v < min_v || (has_max && v > max_v)) return false;
  const bool changed = over ? (!p.user_config[key].is_number_integer() || p.user_config[key].get<int64_t>() != v)
                            : (v != eff_val);
  if (changed) {
    dirty = true;
    patch[key] = v;
  }
  return true;
}

void renderPluginFormText(std::wstring_view text,
                          float size,
                          int weight,
                          el::TokenId color_tok,
                          el::Modifier mod,
                          bool mono,
                          bool single_line,
                          bool selectable) {
  const el::TokenId font_tok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(font_tok);
  f.size = size;
  f.weight = weight;
  f.lineHeight = 0.f;
  el::ui::TextProps tp{text, font_tok, color_tok};
  tp.fontSpec = &f;
  tp.selectable = selectable;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

void renderFieldHint(std::wstring_view text, bool danger) {
  if (!text.empty()) {
    renderPluginFormText(text, 12.f, 400, danger ? el::Tk::kColorDanger : el::Tk::kColorTextSecondary,
                         el::Mod().fillMaxWidth());
  }
}

void renderNoticeBanner(const DshPalette& pal, std::wstring_view text, bool warn_icon) {
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_subtle)
          .border(pal.border_hairline, 1.f)
          .radius(8.f)
          .padding(12.f, 9.f)
          .gapSize(8.f)
          .alignItems(el::Align::Start),
      [&]() {
        renderDshIcon(DshIcon::InfoCircle, 14.f, warn_icon ? pal.warning : pal.accent);
        renderPluginFormText(text, 12.f, 400, el::Tk::kColorTextSecondary, el::Mod().growWeight(1.f));
      });
}

void renderFieldResetBadge(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           std::string_view key,
                           const std::function<void(std::string_view)>& on_reset) {
  el::ui::Key(pluginFormKeyHash("pf_over:" + std::string(key)), [&]() {
    el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
      renderPluginStatusTag(ctrl->tr(L"已覆盖", L"Overridden"), PluginTagTone::Neutral, pal);
      renderLinkTextBtn(pal, ctrl->tr(L"恢复默认", L"Reset to default"), false, {},
                        [cb = on_reset, k = std::string(key)]() {
                          if (cb) cb(k);
                        });
    });
  });
}

bool PluginFormCtx::isOverriddenDraft(std::string_view key) const {
  return !key.empty() && isPluginFieldOverridden(p, key) &&
         (!reset_keys || !reset_keys->contains(std::string(key)));
}

void PluginFormCtx::divider() const {
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
}

void PluginFormCtx::subPanel(float gap, el::Slot body) const {
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_subtle)
          .border(pal.border_hairline, 1.f)
          .radius(10.f)
          .padding(14.f, 12.f)
          .gapSize(gap),
      std::move(body));
}

void PluginFormCtx::headRow(std::string_view key,
                            std::wstring_view label,
                            std::wstring_view help_tip,
                            std::wstring_view badge,
                            PluginTagTone badge_tone) const {
  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
    renderModelsFieldLabel(label, pal, help_tip);
    if (!badge.empty()) renderPluginStatusTag(badge, badge_tone, pal);
    el::ui::Box(el::Mod().growWeight(1.f));
    if (isOverriddenDraft(key)) renderFieldResetBadge(ctrl, pal, key, on_reset);
  });
}

void PluginFormCtx::input(std::string_view key,
                          std::wstring_view label,
                          const std::wstring& val,
                          std::wstring_view ph,
                          bool invalid,
                          std::wstring_view hint,
                          std::function<void(std::wstring)> on_change,
                          std::wstring_view help_tip,
                          bool password,
                          std::wstring_view badge,
                          PluginTagTone badge_tone) const {
  const std::string scope_k = "pf_in:" + std::string(key.empty() ? "anon" : key) + ":" + utf::wideToUtf8(label);
  el::ui::Key(pluginFormKeyHash(scope_k), [&]() {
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

void PluginFormCtx::select(std::string_view key,
                           std::wstring_view label,
                           const std::vector<el::ui::SelectOption>& opts,
                           std::string_view cur_u8,
                           std::wstring_view hint,
                           std::function<void(std::string)> on_change,
                           bool warn_hint,
                           bool disabled) const {
  el::ui::Key(pluginFormKeyHash("pf_sel:" + std::string(key)), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
      headRow(key, label);
      el::ui::SelectProps sp;
      sp.options = &opts;
      sp.value = utf::utf8ToWide(cur_u8);
      sp.disabled = disabled;
      sp.onChange = [cb = std::move(on_change)](std::wstring v) {
        if (cb) cb(utf::wideToUtf8(v));
      };
      el::ui::Select(sp, el::Mod().fillMaxWidth());
      renderFieldHint(hint, warn_hint);
    });
  });
}

void PluginFormCtx::toggle(std::string_view key,
                           std::wstring_view label,
                           std::wstring_view desc,
                           bool checked,
                           std::function<void(bool)> on_change) const {
  const std::string scope_k = "pf_tog:" + std::string(key.empty() ? "anon" : key) + ":" + utf::wideToUtf8(label);
  el::ui::Key(pluginFormKeyHash(scope_k), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
        renderPluginFormText(label, 13.5f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
        if (isOverriddenDraft(key)) renderFieldResetBadge(ctrl, pal, key, on_reset);
        el::ui::Key(pluginFormKeyHash("pf_sw:" + scope_k), [&]() {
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

void PluginFormCtx::frame(bool dirty,
                          bool valid,
                          std::function<void()> on_save,
                          el::Slot body,
                          std::function<void()> on_discard) const {
  // 内置插件配置页统一仅保留单「保存」按钮（离页自动丢弃草稿）
  const bool show_discard = static_cast<bool>(on_discard) && !isBuiltinPluginConfigView(p);
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_surface)
          .border(pal.border_card, 0.5f)
          .radius(12.f)
          .padding(18.f, 16.f)
          .gapSize(18.f),
      [&]() {
        if (body) body();
        divider();
        el::ui::Row(
            el::Mod().fillMaxWidth().gapSize(8.f).justifyContent(el::Justify::End).alignItems(el::Align::Center),
            [&]() {
              if (show_discard) {
                renderSecondaryOutlineBtn(pal, ctrl->tr(L"放弃更改", L"Discard"), false, !dirty,
                                          std::move(on_discard));
              }
              renderPrimaryActionBtn(pal, ctrl->tr(L"保存", L"Save"), !(dirty && valid), std::move(on_save));
            });
      });
}

}  // namespace dsh::ui
