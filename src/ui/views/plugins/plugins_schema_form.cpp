#include "ui/views/plugins/plugins_views.h"

#include "base/utf.h"
#include "plugin/services/cua_service.h"
#include "ui/views/plugins/cua_pip_window.h"
#include "ui/widgets/form_controls.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cwctype>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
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

bool cfgBool(const plugin::PluginRuntimeInfo& p, const char* key, bool def) {
  return p.current_config.is_object() ? p.current_config.value(key, def) : def;
}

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

struct SchemaFormCtx {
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

  void headRow(std::string_view key, std::wstring_view label,
               std::wstring_view badge = {}, PluginTagTone badge_tone = PluginTagTone::Neutral) const {
    const bool over = isOverriddenDraft(key);
    el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
      renderModelsFieldLabel(label, pal);
      if (!badge.empty()) renderPluginStatusTag(badge, badge_tone, pal);
      el::ui::Box(el::Mod().growWeight(1.f));
      if (over) {
        el::ui::Key(fnv1a64("sfc_over:" + std::string(key)), [&]() {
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
             bool password = false, std::wstring_view badge = {}, PluginTagTone badge_tone = PluginTagTone::Neutral) const {
    el::ui::Key(fnv1a64("sfc_in:" + std::string(key)), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        headRow(key, label, badge, badge_tone);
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
              std::string_view cur_u8, std::wstring_view hint, std::function<void(std::string)> on_change) const {
    el::ui::Key(fnv1a64("sfc_sel:" + std::string(key)), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
        headRow(key, label);
        el::ui::SelectProps sp;
        sp.options = &opts;
        sp.value = utf::utf8ToWide(cur_u8);
        sp.onChange = [cb = std::move(on_change)](std::wstring v) { if (cb) cb(utf::wideToUtf8(v)); };
        el::ui::Select(sp, el::Mod().fillMaxWidth());
        renderFieldHint(hint);
      });
    });
  }

  void toggle(std::string_view key, std::wstring_view label, std::wstring_view desc,
              bool checked, std::function<void(bool)> on_change) const {
    el::ui::Key(fnv1a64("sfc_tog:" + std::string(key)), [&]() {
      const bool over = isOverriddenDraft(key);
      el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Center), [&]() {
          renderStyledText(label, 13.5f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
          if (over) {
            el::ui::Key(fnv1a64("sfc_over:" + std::string(key)), [&]() {
              el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                renderPluginStatusTag(ctrl->tr(L"已覆盖", L"Overridden"), PluginTagTone::Neutral, pal);
                renderLinkTextBtn(pal, ctrl->tr(L"恢复默认", L"Reset to default"), false, {},
                                  [cb = on_reset, k = std::string(key)]() {
                                    if (cb) cb(k);
                                  });
              });
            });
          }
          el::ui::Key(fnv1a64("sfc_sw:" + std::string(key)), [&]() {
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

  void frame(bool dirty, bool valid, std::function<void()> on_save, el::Slot body,
             std::function<void()> on_discard = {}) const {
    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 0.5f).radius(12.f)
            .padding(18.f, 16.f).gapSize(18.f),
        [&]() {
          if (body) body();
          divider();
          el::ui::Row(
              el::Mod().fillMaxWidth().gapSize(8.f).justifyContent(el::Justify::End).alignItems(el::Align::Center),
              [&]() {
                if (on_discard) {
                  renderSecondaryOutlineBtn(pal, ctrl->tr(L"放弃更改", L"Discard"), false, !dirty,
                                            std::move(on_discard));
                }
                renderPrimaryActionBtn(pal, ctrl->tr(L"保存", L"Save"), !(dirty && valid), std::move(on_save));
              });
        });
  }
};

// ---- 1. 计算机操控权限配置面板 (CuaPermissionPanel) ----
plugin::CuaEnvStatus queryLiveCuaEnvStatus(const std::shared_ptr<plugin::CuaAccessService>& svc) {
  if (svc) return svc->queryEnvStatus();
  plugin::CuaEnvStatus st;
#ifdef _WIN32
  if (HDESK hd = OpenInputDesktop(0, FALSE, DESKTOP_WRITEOBJECTS)) {
    st.desktop_interactive = true;
    CloseDesktop(hd);
  }
  st.virtual_w = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  st.virtual_h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  st.monitor_count = std::max(1, GetSystemMetrics(SM_CMONITORS));
  HANDLE tok = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
    TOKEN_ELEVATION elev{};
    DWORD ret_len = 0;
    if (GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &ret_len)) {
      st.process_elevated = (elev.TokenIsElevated != 0);
    }
    CloseHandle(tok);
  }
#endif
  return st;
}

struct CuaConfigDraft {
  std::string sig;
  bool allow_all_apps = false;
  CuaModeDraftState mode;
  std::vector<std::string> blocked_apps;
  std::wstring blocked_input;
  std::wstring max_elements_str;
  std::wstring max_depth_str;
  std::unordered_set<std::string> reset_keys;
};

std::vector<std::string> readJsonStringArray(const nlohmann::json& obj, const char* key) {
  std::vector<std::string> out;
  if (!obj.is_object() || !obj.contains(key) || !obj[key].is_array()) return out;
  for (const auto& item : obj[key]) {
    if (item.is_string()) {
      const std::string s = trimAscii(item.get_ref<const std::string&>());
      if (!s.empty()) out.push_back(s);
    }
  }
  return out;
}

void renderCuaKeywordTagEditor(const SchemaFormCtx& fx, std::string_view key, std::wstring_view title,
                               std::wstring_view ph, el::State<CuaConfigDraft> draft_st,
                               std::vector<std::string> CuaConfigDraft::*list_mem,
                               std::wstring CuaConfigDraft::*input_mem) {
  const auto snap = draft_st.get();
  const auto& items = snap.*list_mem;
  const auto& input_val = snap.*input_mem;
  const std::string key_str(key);

  auto onAdd = [draft_st, list_mem, input_mem, key_str]() mutable {
    auto d = draft_st.peek();
    const std::string kw = trimAscii(utf::wideToUtf8(d.*input_mem));
    auto& vec = d.*list_mem;
    if (!kw.empty() && std::find(vec.begin(), vec.end(), kw) == vec.end()) {
      vec.push_back(kw);
      d.reset_keys.erase(key_str);
    }
    (d.*input_mem).clear();
    draft_st.set(std::move(d));
  };

  el::ui::Key(fnv1a64("cua_kw_ed:" + key_str), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
      fx.headRow(key, title);
      if (!items.empty()) {
        el::ui::Key(fnv1a64("cua_kw_tags:" + key_str), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).wrapItems(true).alignItems(el::Align::Center), [&]() {
            for (size_t i = 0; i < items.size(); ++i) {
              const std::wstring kw_w = utf::utf8ToWide(items[i]);
              el::ui::Key(fnv1a64(key_str + ":tag:" + items[i] + ":" + std::to_string(i)), [&]() {
                el::ui::Row(
                    el::Mod().fixedHeight(26.f).background(fx.pal.bg_subtle).border(fx.pal.border_card, 1.f)
                        .radius(999.f).padding(10.f, 0.f, 6.f, 0.f).gapSize(4.f).alignItems(el::Align::Center),
                    [&]() {
                      renderStyledText(kw_w, 12.f, 500, el::Tk::kColorTextPrimary, {}, true);
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fixedWidth(18.f).fixedHeight(18.f).alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                          el::Color(0u), fx.pal.hover_danger, 999.f, el::Color(0u), 0.f,
                          [draft_st, list_mem, i, key_str](el::Event& ev) mutable {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              auto d = draft_st.peek();
                              auto& vec = d.*list_mem;
                              if (i < vec.size()) vec.erase(vec.begin() + static_cast<ptrdiff_t>(i));
                              d.reset_keys.erase(key_str);
                              draft_st.set(std::move(d));
                              ev.stop();
                              return true;
                            }
                            return false;
                          },
                          [&]() { renderStyledText(L"×", 12.5f, 600, el::Tk::kColorTextSecondary); });
                    });
              });
            }
          });
        });
      }
      el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
        el::ui::InputProps in;
        in.value = input_val;
        in.placeholder = ph;
        in.size = el::ControlSize::Sm;
        in.onChange = [draft_st, input_mem](std::wstring v) mutable {
          auto d = draft_st.peek();
          d.*input_mem = std::move(v);
          draft_st.set(std::move(d));
        };
        in.onSubmit = onAdd;
        el::ui::Input(in, el::Mod().growWeight(1.f));
        renderSecondaryOutlineBtn(fx.pal, fx.ctrl->tr(L"+ 添加", L"+ Add"), true, trimWide(input_val).empty(), onAdd);
      });
    });
  });
}

// ---- 2. 通用 Schema 暂存表单与索引源辅助 ----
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
    const std::string t = trimAscii(tok);
    if (!t.empty()) arr.push_back(t);
  }
  return arr;
}

std::vector<std::string> collectConfiguredMarketIndexes(const std::shared_ptr<AppController>& ctrl) {
  std::vector<std::string> out;
  auto info = ctrl->pluginManager().getPluginInfo("plugin-market");
  if (!info.has_value() || !info->current_config.is_object()) return out;
  const auto& cfg = info->current_config;
  auto pushUnique = [&](const std::string& raw) {
    const std::string s = trimAscii(raw);
    if (!s.empty() && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
  };
  if (cfg.contains("index_url") && cfg["index_url"].is_string()) pushUnique(cfg["index_url"].get<std::string>());
  if (cfg.contains("indexes") && cfg["indexes"].is_array()) {
    for (const auto& item : cfg["indexes"]) if (item.is_string()) pushUnique(item.get<std::string>());
  }
  return out;
}

void saveMarketIndexesAndRefresh(const std::shared_ptr<AppController>& ctrl, const std::vector<std::string>& next) {
  ctrl->savePluginConfig("plugin-market", nlohmann::json{{"indexes", next}, {"index_url", nullptr}});
  if (auto msvc = ctrl->pluginManager().services().get<plugin::PluginMarketService>()) msvc->refreshCatalogAsync();
}

bool validateHttpIndexUrl(std::string_view url) {
  if (!(url.starts_with("http://") || url.starts_with("https://"))) return false;
  if (url.find('#') != std::string_view::npos || url.find(' ') != std::string_view::npos) return false;
  const std::string_view rest = url.substr(url.find("://") + 3);
  const size_t slash = rest.find('/');
  const std::string_view auth = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
  return !auth.empty() && auth.find('@') == std::string_view::npos;
}

std::optional<std::string> encodeGitIndexSource(std::string_view raw_repo, std::string_view raw_path, std::string_view raw_ref) {
  std::string repo = trimAscii(raw_repo);
  if (repo.empty() || repo.find(' ') != std::string::npos || repo.find('#') != std::string::npos || repo.find('?') != std::string::npos) return std::nullopt;
  if (repo.starts_with("git+")) repo.erase(0, 4);
  if (repo.starts_with("git@")) {
    const size_t colon = repo.find(':');
    if (colon == std::string::npos || colon + 1 >= repo.size()) return std::nullopt;
    repo = "ssh://" + repo.substr(0, colon) + "/" + repo.substr(colon + 1);
  }
  if (!(repo.starts_with("https://") || repo.starts_with("ssh://") || repo.starts_with("http://"))) return std::nullopt;

  std::string path = trimAscii(raw_path);
  while (!path.empty() && path.front() == '/') path.erase(path.begin());
  if (path.empty()) path = "index.json";
  if (path.find("..") != std::string::npos || path.find('#') != std::string::npos || path.find('?') != std::string::npos || path.find('\\') != std::string::npos) return std::nullopt;

  std::string ref = trimAscii(raw_ref);
  if (ref.empty()) ref = "main";
  if (ref.find(' ') != std::string::npos || ref.find('#') != std::string::npos || ref.find('?') != std::string::npos) return std::nullopt;
  return "git+" + repo + "#" + ref + "?path=" + path;
}

}  // namespace

void renderCuaPermissionConfigCard(const std::shared_ptr<AppController>& ctrl,
                                   const plugin::PluginRuntimeInfo& p,
                                   const DshPalette& pal) {
  el::ui::Key(fnv1a64("custom_card:computer-use"), [&]() {
    auto draft_st = el::ui::UseState(CuaConfigDraft{});
    // 顶部「偏好设置」三项为即时保存，不纳入下方草稿签名，避免切换偏好时覆盖用户尚未保存的高级配置草稿
    auto stripImmediatePrefs = [](const nlohmann::json& j) {
      if (!j.is_object()) return j;
      nlohmann::json out = j;
      out.erase("block_preview");
      out.erase("block_animations");
      out.erase("block_system_input");
      return out;
    };
    const std::string cur_sig =
        stripImmediatePrefs(p.current_config).dump() + "|" + stripImmediatePrefs(p.user_config).dump();

    const bool eff_allow_all = cfgBool(p, "allow_all_apps", false);
    const CuaPreferencesViewState eff_prefs{
        cfgBool(p, "block_preview", false),
        cfgBool(p, "block_animations", false),
        cfgBool(p, "block_system_input", true),
    };
    const CuaModeDraftState eff_mode{
        cfgBool(p, "yield_on_user_input", true),
        cfgBool(p, "preserve_clipboard", true),
        cfgBool(p, "show_floating_pip", true),
        cfgBool(p, "sandbox_enabled", false),
        p.current_config.is_object() ? p.current_config.value("sandbox_backend", std::string{"windows_sandbox"})
                                     : std::string{"windows_sandbox"},
        p.current_config.is_object() ? p.current_config.value("sandbox_workspace_mount", std::string{"readonly"})
                                     : std::string{"readonly"},
    };
    const auto eff_blocked = readJsonStringArray(p.current_config, "blocked_apps");
    const int64_t eff_max_el = p.current_config.is_object() ? p.current_config.value("max_elements", int64_t{400}) : 400;
    const int64_t eff_max_dp = p.current_config.is_object() ? p.current_config.value("max_depth", int64_t{12}) : 12;

    if (draft_st.peek().sig != cur_sig) {
      auto& d = draft_st.mutate();
      d.sig = cur_sig;
      d.allow_all_apps = eff_allow_all;
      d.mode = eff_mode;
      d.blocked_apps = eff_blocked;
      d.max_elements_str = std::to_wstring(eff_max_el);
      d.max_depth_str = std::to_wstring(eff_max_dp);
      d.reset_keys.clear();
    }

    const auto snap = draft_st.get();
    SchemaFormCtx fx{ctrl, p, pal, &snap.reset_keys, [draft_st](std::string_view key) mutable {
      auto d = draft_st.peek();
      if (key == "allow_all_apps") d.allow_all_apps = false;
      else if (key == "blocked_apps") d.blocked_apps.clear();
      else if (key == "max_elements") d.max_elements_str = L"400";
      else if (key == "max_depth") d.max_depth_str = L"12";
      d.reset_keys.emplace(key);
      draft_st.set(std::move(d));
    }};

    bool dirty = false;
    nlohmann::json patch = nlohmann::json::object();
    auto stageBool = [&](const char* k, bool cur_v, bool eff_v) {
      if (snap.reset_keys.contains(k) && isFieldOverridden(p, k)) {
        dirty = true;
        patch[k] = nullptr;
      } else if (cur_v != eff_v) {
        dirty = true;
        patch[k] = cur_v;
      }
    };
    stageBool("allow_all_apps", snap.allow_all_apps, eff_allow_all);
    stageBool("yield_on_user_input", snap.mode.yield_on_user_input, eff_mode.yield_on_user_input);
    stageBool("preserve_clipboard", snap.mode.preserve_clipboard, eff_mode.preserve_clipboard);
    stageBool("show_floating_pip", snap.mode.show_floating_pip, eff_mode.show_floating_pip);
    stageBool("sandbox_enabled", snap.mode.sandbox_enabled, eff_mode.sandbox_enabled);
    if (snap.mode.sandbox_backend != eff_mode.sandbox_backend) {
      dirty = true;
      patch["sandbox_backend"] = snap.mode.sandbox_backend;
    }
    if (snap.mode.sandbox_workspace_mount != eff_mode.sandbox_workspace_mount) {
      dirty = true;
      patch["sandbox_workspace_mount"] = snap.mode.sandbox_workspace_mount;
    }
    if (snap.reset_keys.contains("blocked_apps") && isFieldOverridden(p, "blocked_apps")) {
      dirty = true;
      patch["blocked_apps"] = nullptr;
    } else if (snap.blocked_apps != eff_blocked) {
      dirty = true;
      patch["blocked_apps"] = snap.blocked_apps;
    }
    const bool el_ok = evaluateStagedInt(snap.max_elements_str, 50, 2000, true, p, "max_elements",
                                         eff_max_el, snap.reset_keys, dirty, patch);
    const bool dp_ok = evaluateStagedInt(snap.max_depth_str, 2, 30, true, p, "max_depth",
                                         eff_max_dp, snap.reset_keys, dirty, patch);

    auto cua_svc = ctrl->pluginManager().services().get<plugin::CuaAccessService>();
    const auto env = queryLiveCuaEnvStatus(cua_svc);
    const std::string sid = ctrl->activeSessionId();

    // 说明文案 + 3 项正向「偏好设置」即时保存卡片（独立于下方高级配置草稿区，切换即生效）
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(16.f), [&]() {
      renderCuaGuidanceAndPreferencesSection(ctrl, pal, env, eff_prefs);

      fx.frame(
        dirty, el_ok && dp_ok,
        [ctrl, patch]() mutable { ctrl->savePluginConfig("computer-use", std::move(patch)); },
        [&]() {
      // 实时 Windows 桌面能力状态徽标栏（每次渲染实时探测）
      el::ui::Key(fnv1a64("cua:env_badges"), [&]() {
        el::ui::Column(
            el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(12.f, 10.f).gapSize(8.f),
            [&]() {
              renderStyledText(ctrl->tr(L"Windows 桌面能力实时状态", L"Windows desktop capability status"),
                               12.5f, 600, el::Tk::kColorTextPrimary);
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).wrapItems(true).alignItems(el::Align::Center), [&]() {
                auto renderCapBadge = [&](std::wstring_view label, std::wstring_view st_txt, PluginTagTone tone) {
                  el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    renderStyledText(label, 12.f, 400, el::Tk::kColorTextSecondary);
                    renderPluginStatusTag(st_txt, tone, pal);
                  });
                };
                renderCapBadge(ctrl->tr(L"交互桌面", L"Desktop"),
                               env.desktop_interactive ? ctrl->tr(L"已就绪", L"Ready") : ctrl->tr(L"已锁屏/受限", L"Locked"),
                               env.desktop_interactive ? PluginTagTone::Success : PluginTagTone::Danger);
                renderCapBadge(ctrl->tr(L"WGC 窗口捕获", L"WGC Capture"),
                               !cua_svc ? ctrl->tr(L"未启用", L"Disabled")
                                        : (env.wgc_available ? ctrl->tr(L"已就绪", L"Available")
                                                             : ctrl->tr(L"PrintWindow 回退", L"Fallback")),
                               !cua_svc ? PluginTagTone::Neutral
                                        : (env.wgc_available ? PluginTagTone::Success : PluginTagTone::Info));
                renderCapBadge(L"UI Automation",
                               !cua_svc ? ctrl->tr(L"未启用", L"Disabled")
                                        : (env.uia_available ? ctrl->tr(L"已就绪", L"Available")
                                                             : ctrl->tr(L"不可用", L"Unavailable")),
                               !cua_svc ? PluginTagTone::Neutral
                                        : (env.uia_available ? PluginTagTone::Success : PluginTagTone::Danger));
                const std::wstring desk_txt = std::to_wstring(env.virtual_w) + L"×" + std::to_wstring(env.virtual_h) +
                                              (ctrl->isEnglish() ? (L" · " + std::to_wstring(env.monitor_count) + L" disp")
                                                                 : (L" · " + std::to_wstring(env.monitor_count) + L" 屏"));
                renderCapBadge(ctrl->tr(L"虚拟桌面", L"Virtual Screen"), desk_txt, PluginTagTone::Neutral);
                renderCapBadge(ctrl->tr(L"进程权限", L"Privilege"),
                               env.process_elevated ? ctrl->tr(L"管理员", L"Elevated") : ctrl->tr(L"标准权限", L"Standard"),
                               env.process_elevated ? PluginTagTone::Info : PluginTagTone::Neutral);
              });
            });
      });

      renderNoticeBanner(
          pal, ctrl->tr(L"默认采用本机增强模式（后台 UIA 优先 + 物理键鼠自动礼让 + 置顶悬浮窗）；也可在下方手动开启隔离沙盒实现 100% 零抢占。",
                        L"Defaults to enhanced local mode (UIA-first, physical input yield & floating PiP). Enable isolated sandbox below for 100% zero host contention."), true);

      renderCuaModeAndSandboxSection(
          ctrl, pal, cua_svc, snap.mode,
          [draft_st](std::string_view key, bool v) mutable {
            auto d = draft_st.peek();
            if (key == "yield_on_user_input") d.mode.yield_on_user_input = v;
            else if (key == "preserve_clipboard") d.mode.preserve_clipboard = v;
            else if (key == "show_floating_pip") d.mode.show_floating_pip = v;
            else if (key == "sandbox_enabled") d.mode.sandbox_enabled = v;
            d.reset_keys.erase(std::string(key));
            draft_st.set(std::move(d));
          },
          [draft_st](std::string_view key, std::string v) mutable {
            auto d = draft_st.peek();
            if (key == "sandbox_backend") d.mode.sandbox_backend = std::move(v);
            else if (key == "sandbox_workspace_mount") d.mode.sandbox_workspace_mount = std::move(v);
            draft_st.set(std::move(d));
          });

      fx.divider();

      fx.toggle("allow_all_apps",
                ctrl->tr(L"允许所有应用（不再逐个询问）", L"Allow all apps (skip per-app prompts)"),
                ctrl->tr(L"开启后智能体可直接操控除黑名单外的全部桌面应用；关闭时默认每次访问新应用弹窗确认（可在弹窗中临时选择本次会话全部放行）。",
                         L"Grant access to all non-blocked desktop apps without prompting. When off, each new app asks once per session."),
                snap.allow_all_apps,
                [draft_st](bool v) mutable {
                  auto d = draft_st.peek();
                  d.allow_all_apps = v;
                  d.reset_keys.erase("allow_all_apps");
                  draft_st.set(std::move(d));
                });

      // 当前会话已授权/拒绝应用实时管理区（支持即时撤销或恢复询问）
      if (cua_svc && !sid.empty()) {
        const bool sess_allow_all = cua_svc->isSessionAllowAll(sid);
        const auto rows = cua_svc->listSessionDecisions(sid);
        el::ui::Key(fnv1a64("cua:session_grants"), [&]() {
          el::ui::Column(
              el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(12.f, 10.f).gapSize(8.f),
              [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
                  renderStyledText(ctrl->tr(L"当前会话应用授权状态", L"Current session app grants"),
                                   12.5f, 600, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
                  if (sess_allow_all) {
                    renderPluginStatusTag(ctrl->tr(L"本次会话全部放行", L"Session Allow-All"), PluginTagTone::Success, pal);
                    renderLinkTextBtn(pal, ctrl->tr(L"撤销全部放行", L"Revoke allow-all"), false, {},
                                      [cua_svc, sid]() { cua_svc->setSessionAllowAll(sid, false); });
                  }
                });
                if (rows.empty() && !sess_allow_all) {
                  renderStyledText(ctrl->tr(L"当前会话尚无单独授权或拒绝的应用记录。", L"No per-app approvals or refusals in this session yet."),
                                   12.f, 400, el::Tk::kColorTextSecondary);
                }
                for (size_t i = 0; i < rows.size(); ++i) {
                  const auto& r = rows[i];
                  el::ui::Key(fnv1a64("cua_row:" + r.app_id) ^ static_cast<uint64_t>(i + 1), [&]() {
                    el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
                      const std::wstring title = utf::utf8ToWide(r.display_name.empty() ? r.app_id : r.display_name);
                      renderStyledText(title, 12.5f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f), false, true);
                      const bool is_allow = (r.state == plugin::CuaAppDecisionState::Allowed);
                      renderPluginStatusTag(
                          is_allow
                              ? (r.persistent ? ctrl->tr(L"始终允许", L"Always allowed") : ctrl->tr(L"已允许", L"Allowed"))
                              : (r.persistent ? ctrl->tr(L"始终拒绝", L"Always denied") : ctrl->tr(L"已拒绝", L"Denied")),
                          is_allow ? PluginTagTone::Success : PluginTagTone::Danger, pal);
                      renderLinkTextBtn(
                          pal,
                          is_allow ? ctrl->tr(L"撤销", L"Revoke") : ctrl->tr(L"允许重试", L"Allow retry"),
                          false, {},
                          [cua_svc, sid, aid = r.app_id, is_allow]() {
                            if (is_allow) cua_svc->revokeApp(sid, aid);
                            else cua_svc->clearRefusal(sid, aid);
                          });
                    });
                  });
                }
              });
        });
      }

      fx.divider();

      renderCuaKeywordTagEditor(fx, "blocked_apps", ctrl->tr(L"禁止操控的应用/窗口黑名单", L"Blocked apps & window keywords"),
                                ctrl->tr(L"例如 1password.exe、Keepass、WeChat、Bank（始终拦截）", L"e.g. 1password.exe, Keepass, WeChat, Bank (always blocked)"),
                                draft_st, &CuaConfigDraft::blocked_apps, &CuaConfigDraft::blocked_input);

      el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Start), [&]() {
        el::ui::Column(el::Mod().growWeight(1.f), [&]() {
          fx.input("max_elements", ctrl->tr(L"单次 UI 树最大元素数", L"Max UI elements"),
                   snap.max_elements_str, L"400", !el_ok,
                   el_ok ? ctrl->tr(L"范围 50–2000，默认 400", L"Range 50–2000, default 400")
                         : ctrl->tr(L"请输入 50 到 2000 之间的整数", L"Enter an integer between 50 and 2000"),
                   [draft_st](std::wstring v) mutable {
                     auto d = draft_st.peek();
                     d.max_elements_str = std::move(v);
                     d.reset_keys.erase("max_elements");
                     draft_st.set(std::move(d));
                   });
        });
        el::ui::Column(el::Mod().growWeight(1.f), [&]() {
          fx.input("max_depth", ctrl->tr(L"UI 树最大遍历深度", L"Max UI tree depth"),
                   snap.max_depth_str, L"12", !dp_ok,
                   dp_ok ? ctrl->tr(L"范围 2–30，默认 12", L"Range 2–30, default 12")
                         : ctrl->tr(L"请输入 2 到 30 之间的整数", L"Enter an integer between 2 and 30"),
                   [draft_st](std::wstring v) mutable {
                     auto d = draft_st.peek();
                     d.max_depth_str = std::move(v);
                     d.reset_keys.erase("max_depth");
                     draft_st.set(std::move(d));
                   });
        });
      });
    },
    [draft_st]() mutable {
      auto d = draft_st.peek();
      d.sig.clear();
      draft_st.set(std::move(d));
    });
    });
  });
}

void renderStagedPluginSchemaForm(const std::shared_ptr<AppController>& ctrl,
                                  const plugin::PluginRuntimeInfo& p,
                                  const DshPalette& pal) {
  if (p.manifest.config_schema.empty()) return;

  el::ui::Key(fnv1a64("staged_schema_form:" + p.manifest.id), [&]() {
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
    SchemaFormCtx fx{ctrl, p, pal, &snap.reset_keys,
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

    bool dirty = false, all_valid = true;
    std::unordered_map<std::string, std::wstring> field_errors;
    nlohmann::json patch = nlohmann::json::object();

    for (const auto& f : p.manifest.config_schema) {
      const bool over = isFieldOverridden(p, f.key);
      if (snap.reset_keys.contains(f.key)) {
        if (over) { dirty = true; patch[f.key] = nullptr; }
        continue;
      }
      const nlohmann::json eff = effectiveFor(f);
      if (f.kind == plugin::ConfigFieldKind::Bool) {
        const bool dv = snap.bools.contains(f.key) ? snap.bools.at(f.key) : false;
        if (dv != (eff.is_boolean() ? eff.get<bool>() : false)) { dirty = true; patch[f.key] = dv; }
      } else if (f.kind == plugin::ConfigFieldKind::Select) {
        const std::string dv = snap.selects.contains(f.key) ? snap.selects.at(f.key) : std::string{};
        if (dv != (eff.is_string() ? eff.get<std::string>() : std::string{})) { dirty = true; patch[f.key] = dv; }
      } else if (f.kind == plugin::ConfigFieldKind::Int) {
        const std::wstring raw = snap.texts.contains(f.key) ? snap.texts.at(f.key) : std::wstring{};
        const bool has_bounds = (f.max_int > f.min_int);
        if (!evaluateStagedInt(raw, f.min_int, f.max_int, has_bounds, p, f.key.c_str(),
                               eff.is_number_integer() ? eff.get<int64_t>() : 0, snap.reset_keys, dirty, patch)) {
          all_valid = false;
          field_errors[f.key] = has_bounds
              ? (en ? (L"Enter a whole number in [" + std::to_wstring(f.min_int) + L".." + std::to_wstring(f.max_int) + L"], or leave blank for default")
                    : (L"请输入在 [" + std::to_wstring(f.min_int) + L".." + std::to_wstring(f.max_int) + L"] 范围内的整数，或留空恢复默认"))
              : (en ? (L"Enter a whole number >= " + std::to_wstring(f.min_int) + L", or leave blank for default")
                    : (L"请输入不小于 " + std::to_wstring(f.min_int) + L" 的整数，或留空恢复默认"));
        }
      } else if (f.kind == plugin::ConfigFieldKind::StringList) {
        const nlohmann::json arr = parseCommaStringList(snap.texts.contains(f.key) ? utf::wideToUtf8(snap.texts.at(f.key)) : std::string{});
        if (arr != (eff.is_array() ? eff : nlohmann::json::array())) { dirty = true; patch[f.key] = arr; }
      } else {
        const std::string raw = snap.texts.contains(f.key) ? trimAscii(utf::wideToUtf8(snap.texts.at(f.key))) : std::string{};
        if (raw.empty() && over && f.default_value.is_string() && !f.default_value.get<std::string>().empty()) {
          dirty = true;
          patch[f.key] = nullptr;
        } else if (raw != (eff.is_string() ? eff.get<std::string>() : std::string{})) {
          dirty = true;
          patch[f.key] = raw;
        }
      }
    }

    fx.frame(
        dirty, all_valid,
        [ctrl, pid = p.manifest.id, patch]() mutable { ctrl->savePluginConfig(pid, std::move(patch)); },
        [&]() {
      const size_t total = p.manifest.config_schema.size();
      for (size_t idx = 0; idx < total; ++idx) {
        const auto& f = p.manifest.config_schema[idx];
        const std::wstring title = utf::utf8ToWide(en ? f.title_en : f.title_zh);
        const std::wstring desc = utf::utf8ToWide(en ? f.desc_en : f.desc_zh);

        el::ui::Key(fnv1a64("sf_row:" + p.manifest.id + ":" + f.key), [&]() {
          if (f.kind == plugin::ConfigFieldKind::Bool) {
            fx.toggle(f.key, title, desc, snap.bools.contains(f.key) ? snap.bools.at(f.key) : false,
                      [draft_st, key = f.key](bool v) mutable {
                        auto d = draft_st.peek();
                        d.bools[key] = v;
                        d.reset_keys.erase(key);
                        draft_st.set(std::move(d));
                      });
          } else if (f.kind == plugin::ConfigFieldKind::Select) {
            const auto& src_opts = (en && !f.options_en.empty()) ? f.options_en : f.options;
            std::vector<el::ui::SelectOption> opts;
            opts.reserve(src_opts.size());
            for (const auto& [ov, ol] : src_opts) opts.push_back({utf::utf8ToWide(ol), utf::utf8ToWide(ov)});
            fx.select(f.key, title, opts, snap.selects.contains(f.key) ? snap.selects.at(f.key) : std::string{}, desc,
                      [draft_st, key = f.key](std::string v) mutable {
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
            if (is_secret && !trimWide(val_w).empty()) {
              const bool ready = ctrl->hasCredentialRef(trimAscii(utf::wideToUtf8(val_w)));
              badge = ready ? ctrl->tr(L"已配置密钥", L"Key configured") : ctrl->tr(L"未配置密钥", L"No key configured");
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
                     false, badge, tone);
          }
          if (idx + 1 < total) fx.divider();
        });
      }
    },
    [draft_st]() mutable {
      auto d = draft_st.peek();
      d.sig.clear();
      draft_st.set(std::move(d));
    });
  });
}

void renderMarketSourcesModal(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              el::State<bool> open) {
  el::ui::Key(fnv1a64("market_sources_modal"), [&]() {
    auto is_git_mode = el::ui::UseState(false);
    auto url_draft = el::ui::UseState(std::wstring{});
    auto git_path_draft = el::ui::UseState(std::wstring(L"index.json"));
    // 留空表示使用仓库默认分支（避免对 master 或自定义默认分支的仓库硬编码 main）
    auto git_ref_draft = el::ui::UseState(std::wstring{});
    auto err_msg = el::ui::UseState(std::wstring{});

    const std::vector<std::string> indexes = collectConfiguredMarketIndexes(ctrl);
    const bool git_mode = is_git_mode.get();

    el::ui::DialogProps dp;
    dp.title = ctrl->tr(L"索引源", L"Index sources");
    dp.width = 520.f;
    dp.onClose = [open, err_msg]() mutable { err_msg.set(L""); open.set(false); };

    auto submitAdd = [ctrl, indexes, is_git_mode, url_draft, git_path_draft, git_ref_draft, err_msg]() mutable {
      const std::string raw_u = trimAscii(utf::wideToUtf8(url_draft.peek()));
      if (raw_u.empty()) return;

      std::string canonical;
      if (is_git_mode.peek() || raw_u.starts_with("git+") || raw_u.starts_with("git@") || raw_u.ends_with(".git")) {
        auto encoded = encodeGitIndexSource(raw_u, utf::wideToUtf8(git_path_draft.peek()), utf::wideToUtf8(git_ref_draft.peek()));
        if (!encoded.has_value()) {
          err_msg.set(std::wstring(ctrl->tr(L"请使用 HTTPS 或 SSH 仓库地址，并填写有效的索引路径和 Git 引用。",
                                            L"Use an HTTPS or SSH repository address and a valid index path and Git ref.")));
          return;
        }
        canonical = std::move(*encoded);
      } else if (!validateHttpIndexUrl(raw_u)) {
        err_msg.set(std::wstring(ctrl->tr(L"请使用 http 或 https 地址，且不要包含用户名、密码或 # 片段。",
                                          L"Use an http or https address without a user name, password, or # fragment.")));
        return;
      } else {
        canonical = raw_u;
      }

      if (std::find(indexes.begin(), indexes.end(), canonical) != indexes.end()) {
        err_msg.set(std::wstring(ctrl->tr(L"已添加过这个索引源。", L"This index source is already added.")));
        return;
      }
      auto next = indexes;
      next.push_back(std::move(canonical));
      saveMarketIndexesAndRefresh(ctrl, next);
      url_draft.set(L"");
      err_msg.set(L"");
    };

    auto renderModalInput = [&](std::string_view key, std::wstring_view label, el::State<std::wstring> st, std::wstring_view ph, bool inv) {
      el::ui::Key(fnv1a64("sources_in:" + std::string(key)), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
          renderModelsFieldLabel(label, pal);
          el::ui::InputProps in;
          in.value = st.get();
          in.placeholder = ph;
          in.invalid = inv;
          in.onChange = [st, err_msg](std::wstring v) mutable { st.set(std::move(v)); err_msg.set(L""); };
          in.onSubmit = submitAdd;
          el::ui::Input(in, el::Mod().fillMaxWidth());
        });
      });
    };

    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(14.f), [&]() {
            renderFieldHint(ctrl->tr(L"可以从 JSON 地址或 Git 仓库添加插件索引。", L"Add a plugin index from a JSON address or a Git repository."));

            if (!indexes.empty()) {
              el::ui::Key(fnv1a64("sources:list"), [&]() {
                el::ui::Column(
                    el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(12.f, 8.f).gapSize(6.f),
                    [&]() {
                      for (size_t i = 0; i < indexes.size(); ++i) {
                        const std::string& src = indexes[i];
                        const std::wstring src_w = utf::utf8ToWide(src);
                        el::ui::Key(fnv1a64("mkt_src_row:" + src), [&]() {
                          el::ui::Row(el::Mod().fillMaxWidth().padding(2.f, 4.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
                            renderPluginStatusTag(src.starts_with("git+") ? L"Git" : L"JSON", PluginTagTone::Neutral, pal);
                            renderStyledText(src_w, 11.5f, 400, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f), true, true, true);
                            renderDangerTextBtn(pal, ctrl->tr(L"移除", L"Remove"), true, false, [ctrl, indexes, i]() {
                              auto next = indexes;
                              if (i < next.size()) {
                                next.erase(next.begin() + static_cast<ptrdiff_t>(i));
                                saveMarketIndexesAndRefresh(ctrl, next);
                              }
                            });
                          });
                          if (i + 1 < indexes.size()) el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
                        });
                      }
                    });
              });
            }

            el::ui::Key(fnv1a64("sources:mode_tabs"), [&]() {
              el::ui::Row(
                  el::Mod().background(pal.bg_module_platform).radius(8.f).padding(3.f, 3.f).gapSize(2.f).alignItems(el::Align::Center),
                  [&]() {
                    for (const auto& [git_flag, lbl] : std::initializer_list<std::pair<bool, std::wstring_view>>{
                             {false, ctrl->tr(L"HTTP(S) JSON 索引", L"HTTP(S) JSON Index")},
                             {true, ctrl->tr(L"Git 仓库索引", L"Git Repository Index")}}) {
                      const bool on = (git_mode == git_flag);
                      el::ui::Key(fnv1a64(git_flag ? "sources:tab_git" : "sources:tab_http"), [&]() {
                        el::ui::Box(
                            el::Mod().growWeight(1.f).background(on ? pal.bg_elevated : el::Color(0u))
                                .border(pal.border_hairline, on ? 1.f : 0.f).radius(6.f).padding(10.f, 5.f)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                            [is_git_mode, err_msg, flag = git_flag](el::Event& ev) mutable {
                              if (ev.type == el::EventType::PointerDown && ev.button == 0) { is_git_mode.set(flag); err_msg.set(L""); return true; }
                              return false;
                            },
                            [&]() { renderStyledText(lbl, 12.f, on ? 600 : 400, on ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary); });
                      });
                    }
                  });
            });

            el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
              renderModalInput("url", git_mode ? ctrl->tr(L"仓库地址", L"Repository address") : ctrl->tr(L"源地址", L"Source address"),
                               url_draft, git_mode ? L"https://github.com/owner/repository" : L"https://example.com/index.json", !err_msg.get().empty());
              if (git_mode) {
                el::ui::Key(fnv1a64("sources:git_fields"), [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(12.f).alignItems(el::Align::Start), [&]() {
                    el::ui::Box(el::Mod().growWeight(1.f), [&]() {
                      renderModalInput("git_path", ctrl->tr(L"索引文件路径", L"Index file path"), git_path_draft, L"index.json", false);
                    });
                    el::ui::Box(el::Mod().growWeight(1.f), [&]() {
                      renderModalInput("git_ref", ctrl->tr(L"Git 引用", L"Git ref"), git_ref_draft, L"main", false);
                    });
                  });
                });
              }
              if (!err_msg.get().empty()) renderFieldHint(err_msg.get(), true);
            });

            renderNoticeBanner(
                pal, ctrl->tr(L"索引由第三方提供。只添加你信任的来源：其中的插件安装后以你的权限运行。",
                              L"Indexes come from third parties. Add only sources you trust: their plugins run with your permissions once installed."), true);
          });
        },
        open.get(),
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            el::ui::ButtonProps close_btn;
            close_btn.label = ctrl->tr(L"关闭", L"Close");
            close_btn.onClick = [open, err_msg]() mutable { err_msg.set(L""); open.set(false); };
            el::ui::Button(close_btn);

            el::ui::ButtonProps add_btn;
            add_btn.label = ctrl->tr(L"+ 添加", L"+ Add");
            add_btn.type = el::ui::ButtonType::Primary;
            add_btn.disabled = trimWide(url_draft.get()).empty();
            add_btn.onClick = submitAdd;
            el::ui::Button(add_btn);
          });
        });
  });
}

}  // namespace dsh::ui
