#include "ui/theme/dsh_theme.h"

#include <sstream>
#include <string>

namespace dsh::ui {

namespace {

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

}  // namespace

std::string normalizeFontFamilyList(std::string_view raw) {
  std::string out;
  std::istringstream iss{std::string(raw)};
  std::string part;
  while (std::getline(iss, part, ',')) {
    std::string t = trimAscii(part);
    if (t.size() >= 2 && ((t.front() == '"' && t.back() == '"') || (t.front() == '\'' && t.back() == '\''))) {
      t = trimAscii(std::string_view(t).substr(1, t.size() - 2));
    }
    if (t.empty()) continue;
    if (!out.empty()) out += ", ";
    out += t;
  }
  return out;
}

std::string extractPrimaryFontFamily(std::string_view raw) {
  const std::string norm = normalizeFontFamilyList(raw);
  if (norm.empty()) return {};
  const size_t comma = norm.find(',');
  return comma == std::string::npos ? norm : trimAscii(std::string_view(norm).substr(0, comma));
}

const DshPalette& dshPalette(bool dark) noexcept {
  static const DshPalette kDark{
      el::Color(0xFF151517u),  // bg_canvas
      el::Color(0xFF1B1B1Cu),  // bg_sidebar
      el::Color(0xFF232324u),  // bg_surface
      el::Color(0xFF2C2C2Eu),  // bg_elevated
      el::Color(0xFF43454Au),  // bg_elevated_btn
      el::Color(0xFF353638u),  // bg_elevated_btn_hover
      el::Color(0xFF1B1B1Cu),  // bg_subtle
      el::Color(0xFF353638u),  // bg_module_platform (--dsw-alias-bg-module-platform: neutral-bluish-800)
      el::Color(0xFF212123u),  // bg_card_fill
      el::Color(0xFF292929u),  // bg_card_fill_hover
      el::Color(0x0DFFFFFFu),  // bg_card_tile
      el::Color(0x14FFFFFFu),  // bg_hover (rgba(255,255,255,0.08))
      el::Color(0x24FFFFFFu),  // bg_active (rgba(255,255,255,0.14))
      el::Color(0x14FFFFFFu),  // bg_skeleton (rgba(255,255,255,0.08))
      el::Color(0xFF2C2C2Eu),  // bg_user_bubble
      el::Color(0xFF34415Bu),  // bg_preview_badge
      el::Color(0xFFF9FAFBu),  // text_preview_badge
      el::Color(0x0FFFFFFFu),  // border_l1 (6% white)
      el::Color(0x1FFFFFFFu),  // border_hairline (12% white, l2)
      el::Color(0x29FFFFFFu),  // border_card (16% white, l3)
      el::Color(0x33FFFFFFu),  // border_l4 (20% white)
      el::Color(0xFF7AAAFFu),  // accent (deepseek-400)
      el::Color(0xFF4176E6u),  // accent_hover (deepseek-500)
      el::Color(0x297AAAFFu),  // accent_soft
      el::Color(0xFFF9FAFBu),  // text_primary
      el::Color(0xFFCFD3D6u),  // text_secondary
      el::Color(0xFFADB2B8u),  // text_tertiary
      el::Color(0xFF81858Cu),  // text_muted (caption)
      el::Color(0xFF3C3C3Du),  // guide_hero
      el::Color(0xFF22C55Eu),  // success
      el::Color(0xFF22C55Eu),  // done_dot (--dsw-alias-state-success-primary)
      el::Color(0xFFA78BFAu),  // hovercard_done_dot (--dsw-alias-hovercard-state-done)
      el::Color(0xFFF25A5Au),  // danger
      el::Color(0xFFF59E0Bu),  // warning
      el::Color(0x1F22C55Eu),  // diff_add_bg (12%)
      el::Color(0x1FF25A5Au),  // diff_del_bg (12%)
      el::Color(0xFF1F3124u),  // file_diff_add_bg (--dsw-alias-file-diff-added-bg)
      el::Color(0xFF41C977u),  // file_diff_add_marker (--dsw-alias-file-diff-added-marker)
      el::Color(0xFF3C1F1Bu),  // file_diff_del_bg (--dsw-alias-file-diff-deleted-bg)
      el::Color(0xFFFA423Eu),  // file_diff_del_marker (--dsw-alias-file-diff-deleted-marker)
      el::Color(0xFFF9FAFBu),  // btn_primary_fill (dark: #F9FAFB)
      el::Color(0xFF0F1115u),  // btn_primary_fg (dark: #0F1115)
      el::Color(0xFFEBEEF2u),  // btn_primary_hover
      el::Color(0x26F25A5Au),  // hover_danger (15%)
      el::Color(0xFF43454Au),  // nav_active_bg (dark: neutral-bluish-750)
      el::Color(0xFFADB2B8u),  // border_selected (neutral-bluish-400)
      el::Color(0xFFADB2B8u),  // switch_thumb_off (dark: neutral-bluish-400)
      el::Color(0x0FFFFFFFu),  // border_image (rgba(255,255,255,0.06))
  };
  static const DshPalette kLight{
      el::Color(0xFFFFFFFFu),  // bg_canvas
      el::Color(0xFFF9FAFBu),  // bg_sidebar
      el::Color(0xFFFFFFFFu),  // bg_surface
      el::Color(0xFFFFFFFFu),  // bg_elevated
      el::Color(0xFFFFFFFFu),  // bg_elevated_btn
      el::Color(0xFFF1F3F5u),  // bg_elevated_btn_hover
      el::Color(0xFFF9FAFBu),  // bg_subtle
      el::Color(0xFFF5F6F7u),  // bg_module_platform (--dsw-alias-bg-module-platform: neutral-bluish-60)
      el::Color(0xFFFAFAFAu),  // bg_card_fill
      el::Color(0xFFF5F5F5u),  // bg_card_fill_hover
      el::Color(0x80FFFFFFu),  // bg_card_tile
      el::Color(0x0F263148u),  // bg_hover (rgba(38,49,72,0.06))
      el::Color(0x1A263148u),  // bg_active (rgba(38,49,72,0.10))
      el::Color(0x0A000000u),  // bg_skeleton (rgba(0,0,0,0.04))
      el::Color(0xFFEDF3FEu),  // bg_user_bubble
      el::Color(0xFFE4EDFDu),  // bg_preview_badge
      el::Color(0xFF0E3074u),  // text_preview_badge
      el::Color(0x0A000000u),  // border_l1 (4% black)
      el::Color(0x1A000000u),  // border_hairline (10% black, l2)
      el::Color(0x1F000000u),  // border_card (12% black, l3)
      el::Color(0x29000000u),  // border_l4 (16% black)
      el::Color(0xFF4176E6u),  // accent (deepseek-500)
      el::Color(0xFF7AAAFFu),  // accent_hover (deepseek-400)
      el::Color(0x1F4176E6u),  // accent_soft
      el::Color(0xFF0F1115u),  // text_primary
      el::Color(0xFF61666Bu),  // text_secondary
      el::Color(0xFF81858Cu),  // text_tertiary
      el::Color(0xFFADB2B8u),  // text_muted (caption)
      el::Color(0xFFE5E5E5u),  // guide_hero
      el::Color(0xFF22C55Eu),  // success
      el::Color(0xFF22C55Eu),  // done_dot (--dsw-alias-state-success-primary)
      el::Color(0xFFA78BFAu),  // hovercard_done_dot (--dsw-alias-hovercard-state-done)
      el::Color(0xFFEC1313u),  // danger
      el::Color(0xFFF59E0Bu),  // warning
      el::Color(0x1422C55Eu),  // diff_add_bg (8%)
      el::Color(0x14EC1313u),  // diff_del_bg (8%)
      el::Color(0xFFE6F4E7u),  // file_diff_add_bg (--dsw-alias-file-diff-added-bg)
      el::Color(0xFF01A241u),  // file_diff_add_marker (--dsw-alias-file-diff-added-marker)
      el::Color(0xFFFCE6E2u),  // file_diff_del_bg (--dsw-alias-file-diff-deleted-bg)
      el::Color(0xFFBA2723u),  // file_diff_del_marker (--dsw-alias-file-diff-deleted-marker)
      el::Color(0xFF0F1115u),  // btn_primary_fill (light: #0F1115)
      el::Color(0xFFFFFFFFu),  // btn_primary_fg (light: #FFFFFF)
      el::Color(0xFF43454Au),  // btn_primary_hover
      el::Color(0x0DEC1313u),  // hover_danger (5%)
      el::Color(0xFFEBEEF2u),  // nav_active_bg (light: neutral-bluish-100)
      el::Color(0xFFADB2B8u),  // border_selected (neutral-bluish-400)
      el::Color(0xFFFFFFFFu),  // switch_thumb_off (light: #FFFFFF)
      el::Color(0x1A000000u),  // border_image (rgba(0,0,0,0.10))
  };
  return dark ? kDark : kLight;
}

el::TokenId hoverCardSecondaryToken() {
  static const el::TokenId tok = el::Theme::current().registerColorToken(
      "dsh.hovercard.secondary", "#CFD3D6", "#CFD3D6");
  return tok;
}

el::TokenId hoverCardTertiaryToken() {
  static const el::TokenId tok = el::Theme::current().registerColorToken(
      "dsh.hovercard.tertiary", "#ADB2B8", "#ADB2B8");
  return tok;
}

el::TokenId hoverCardActionToken() {
  static const el::TokenId tok = el::Theme::current().registerColorToken(
      "dsh.hovercard.action", "#7AAAFF", "#7AAAFF");
  return tok;
}

el::TokenId warnLabelToken() {
  static const el::TokenId tok = el::Theme::current().registerColorToken(
      "dsh.warn.label", "#DD8629", "#DD8629");
  return tok;
}

el::TokenId captionLabelToken() {
  static const el::TokenId tok = el::Theme::current().registerColorToken(
      "dsh.label.caption", "#ADB2B8", "#81858C");
  return tok;
}

el::TokenId primaryButtonFgToken() {
  static const el::TokenId tok = el::Theme::current().registerColorToken(
      "dsh.btn.primary.fg", "#FFFFFF", "#0F1115");
  return tok;
}

el::Color subtleShimmerHighlight(el::Color base, bool dark) noexcept {
  return dark ? base.mix(el::Color(0xFFFFFFFFu), 0.45f)
              : base.mix(el::Color(0xFF000000u), 0.30f);
}

namespace {

// 注册对齐原版 shiki.css 10 色明暗词法与紧凑三级灰模式的代码高亮主题
void registerDshCodeThemesOnce() {
  static const bool registered = []() {
    el::ui::CodeTheme light = el::ui::FindCodeTheme(L"vs");
    light.name = L"vs";
    light.background = el::Color(0xFFF9FAFBu);
    light.gutterBg = el::Color(0xFFF9FAFBu);
    light.plain = el::Color(0xFF0F1115u);
    light.lineNumber = el::Color(0xFF81858Cu);
    light.keyword = el::Color(0xFFD6336Cu);
    light.controlKeyword = el::Color(0xFFD6336Cu);
    light.preproc = el::Color(0xFFD6336Cu);
    light.string = el::Color(0xFF2F9E44u);
    light.number = el::Color(0xFF1C7ED6u);
    light.macro = el::Color(0xFF1C7ED6u);
    light.comment = el::Color(0xFF868E96u);
    light.function = el::Color(0xFF6741D9u);
    light.property = el::Color(0xFFE8590Cu);
    light.type = el::Color(0xFF1971C2u);
    light.punct = el::Color(0xFF495057u);
    el::ui::RegisterCodeTheme(light);

    el::ui::CodeTheme dark = el::ui::FindCodeTheme(L"vs-dark");
    dark.name = L"vs-dark";
    dark.background = el::Color(0xFF1B1B1Cu);
    dark.gutterBg = el::Color(0xFF1B1B1Cu);
    dark.plain = el::Color(0xFFF9FAFBu);
    dark.lineNumber = el::Color(0xFFADB2B8u);
    dark.keyword = el::Color(0xFFFAA2C1u);
    dark.controlKeyword = el::Color(0xFFFAA2C1u);
    dark.preproc = el::Color(0xFFFAA2C1u);
    dark.string = el::Color(0xFF69DB7Cu);
    dark.number = el::Color(0xFF4DABF7u);
    dark.macro = el::Color(0xFF4DABF7u);
    dark.comment = el::Color(0xFFADB5BDu);
    dark.function = el::Color(0xFFB197FCu);
    dark.property = el::Color(0xFFFFA94Du);
    dark.type = el::Color(0xFF74C0FCu);
    dark.punct = el::Color(0xFFCED4DAu);
    el::ui::RegisterCodeTheme(dark);

    el::ui::CodeTheme compact_light = light;
    compact_light.name = L"dsh-compact-light";
    compact_light.plain = el::Color(0xFF81858Cu);
    el::ui::RegisterCodeTheme(compact_light);

    el::ui::CodeTheme compact_dark = dark;
    compact_dark.name = L"dsh-compact-dark";
    compact_dark.plain = el::Color(0xFFADB2B8u);
    el::ui::RegisterCodeTheme(compact_dark);
    return true;
  }();
  (void)registered;
}

void registerDshDynamicSurfaceTokensOnce() {
  static const bool registered = []() {
    auto& th = el::Theme::current();
    // 对齐原版 Modal 28px 圆角无分割线/无硬边框、5px 通透中性墨色滚动条与毛玻璃菜单表面
    th.registerNumberToken("dialog.radius", "28", "28");
    th.registerNumberToken("dialog.border", "0", "0");
    th.registerNumberToken("dialog.dividers", "0", "0");
    th.registerNumberToken("scrollbar.width", "5", "5");
    th.registerColorToken("scrollbar.thumb", "#0F111547", "#FFFFFF3D");
    th.registerColorToken("scrollbar.thumb.hover", "#0F111573", "#FFFFFF66");
    th.registerNumberToken("menu.backdrop.blur", "16", "16");
    th.registerColorToken("menu.surface.fill", "#FCFDFEB3", "#303136A3");
    return true;
  }();
  (void)registered;
}

}  // namespace

void applyDshThemeTokens(bool dark,
                         std::string_view text_font_family,
                         std::string_view code_font_family) {
  registerDshDynamicSurfaceTokensOnce();
  el::applyThemeMode(dark);
  auto& th = el::Theme::current();
  el::Theme::Change chg{};
  std::string err;
  auto setTok = [&](const char* k, const char* v) { th.setOverride(k, v, &chg, &err); };

  // 对齐原版圆角、尺寸、动效节奏与发丝描边体系（Button sm 28/r8、md 36/r12，Input 32/r12，Card r20，Modal pad 24）
  setTok("button.radius", "12");
  setTok("button.height.sm", "28");
  setTok("button.height.md", "36");
  setTok("button.padding.x", "14");
  setTok("input.radius", "12");
  setTok("input.height", "32");
  setTok("border.width", "0.5");
  setTok("input.border.width", "0.5");
  setTok("input.border.width.focus", "1");
  setTok("focus.ring.width", "1.5");
  setTok("card.radius", "20");
  setTok("dialog.padding", "24");
  setTok("font.size.lg", "16");
  setTok("text.antialias", "grayscale");
  setTok("motion.fast", "100");
  setTok("motion.slow", "300");
  setTok("radius.sm", "8");
  setTok("radius.md", "12");
  setTok("radius.lg", "16");
  setTok("tag.radius", "999");
  setTok("tooltip.radius", "8");
  setTok("tooltip.padding", "4");

  const std::string norm_text = normalizeFontFamilyList(text_font_family);
  const std::string norm_code = normalizeFontFamilyList(code_font_family);
#ifdef _WIN32
  // 依托 elcpp DWrite 逗号回退链原生透传完整中英字体栈
  const char* default_text_font = "Segoe UI, Microsoft YaHei UI";
  const char* default_code_font = "Consolas, Cascadia Mono, Microsoft YaHei UI";
#else
  const char* default_text_font = "Inter, Noto Sans CJK SC, Microsoft YaHei UI";
  const char* default_code_font = "JetBrains Mono, Cascadia Mono, Noto Sans Mono";
#endif
  setTok("font.family.base", norm_text.empty() ? default_text_font : norm_text.c_str());
  setTok("font.family.mono", norm_code.empty() ? default_code_font : norm_code.c_str());
  registerDshCodeThemesOnce();

  if (dark) {
    setTok("color.primary", "#7AAAFF");
    setTok("color.primary.hover", "#4176E6");
    setTok("color.primary.active", "#2B56B8");
    setTok("color.primary.subtle", "#34415B");
    setTok("color.bg.page", "#151517");
    setTok("color.bg.card", "#2C2C2E");
    // 保持 elcpp 通用语义色不透明（elcpp 控件内部使用 withAlpha/mix，半透明会破坏 15+ 控件叠色）
    setTok("color.bg.hover", "#39393C");
    setTok("color.bg.active", "#47474B");
    setTok("color.mask", "#00000080");
    setTok("color.border.base", "#FFFFFF29");
    setTok("color.border.light", "#FFFFFF1F");
    setTok("color.border.lighter", "#FFFFFF0F");
    setTok("color.text.primary", "#F9FAFB");
    setTok("color.text.regular", "#E3E6EA");
    setTok("color.text.secondary", "#CFD3D6");
    setTok("color.text.placeholder", "#ADB2B8");
    setTok("color.success", "#22C55E");
    setTok("color.danger", "#F25A5A");
    setTok("color.warning", "#F59E0B");
    setTok("tooltip.bg", "#43454A");
    setTok("tooltip.text", "#FFFFFF");
  } else {
    setTok("color.primary", "#4176E6");
    setTok("color.primary.hover", "#7AAAFF");
    setTok("color.primary.active", "#2B56B8");
    setTok("color.primary.subtle", "#E4EDFD");
    setTok("color.bg.page", "#FFFFFF");
    setTok("color.bg.card", "#FFFFFF");
    setTok("color.bg.hover", "#EAECEF");
    setTok("color.bg.active", "#DFE3E8");
    setTok("color.mask", "#0000003D");
    setTok("color.border.base", "#0000001F");
    setTok("color.border.light", "#0000001A");
    setTok("color.border.lighter", "#0000000A");
    setTok("color.text.primary", "#0F1115");
    setTok("color.text.regular", "#262930");
    setTok("color.text.secondary", "#61666B");
    setTok("color.text.placeholder", "#81858C");
    setTok("color.success", "#22C55E");
    setTok("color.danger", "#EC1313");
    setTok("color.warning", "#F59E0B");
    setTok("tooltip.bg", "#2C2C2E");
    setTok("tooltip.text", "#FFFFFF");
  }
}

}  // namespace dsh::ui
