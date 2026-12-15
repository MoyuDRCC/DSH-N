#include "ui/views/settings/settings_views.h"
#include "ui/views/settings/settings_general_controls.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

// 对齐原版 GeneralSection.module.css：13px/500 分组标题 + 10px 间距 + 20px 圆角（--dsw-radius-xl）0.5px 描边设置卡片
void renderSettingsGroupCard(const DshPalette& pal,
                             std::wstring_view heading,
                             el::Slot body) {
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
    el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
    hf.size = 13.f;
    hf.weight = 500;
    hf.lineHeight = 22.f;
    el::ui::TextProps hp{heading, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
    hp.fontSpec = &hf;
    el::ui::Text(hp);

    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_elevated)
            .border(pal.border_l4, 0.5f)
            .radius(20.f)
            .padding(16.f, 0.f),
        std::move(body));
  });
}

}  // namespace

void renderSettingsHairline(const DshPalette& pal) {
  el::ui::PaintBoxProps pb;
  pb.paint = [col = pal.border_hairline](el::Canvas& cv, const el::Rect& r) {
    cv.fillRect({r.x, r.y + r.h - 0.5f, r.w, 0.5f}, col);
  };
  el::ui::PaintBox(pb, el::Mod().fillMaxWidth().fixedHeight(1.f));
}

void renderSettingsFlatRow(const DshPalette& pal,
                           std::wstring_view title,
                           std::wstring_view description,
                           el::Slot control,
                           bool with_divider,
                           bool secondary_desc) {
  el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .padding(0.f, 16.f)
            .gapSize(8.f)
            .alignItems(el::Align::Center),
        [&]() {
          el::ui::Column(
              el::Mod().growWeight(1.f).padding(0.f, 0.f, 48.f, 0.f).gapSize(4.f),
              [&]() {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 14.f;
                tf.weight = 400;
                tf.lineHeight = 22.f;
                el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &tf;
                el::ui::Text(tp);

                if (!description.empty()) {
                  el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                  df.size = 12.f;
                  df.weight = 400;
                  df.lineHeight = 18.f;
                  el::ui::TextProps dp{
                      description, el::Tk::kFontBase,
                      secondary_desc ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder};
                  dp.fontSpec = &df;
                  el::ui::Text(dp, el::Mod().fillMaxWidth());
                }
              });
          if (control) control();
        });
    if (with_divider) renderSettingsHairline(pal);
  });
}

void renderFullAccessRiskDialog(const std::shared_ptr<AppController>& ctrl,
                                bool open,
                                bool for_new_sessions,
                                std::function<void()> on_cancel,
                                std::function<void()> on_confirm) {
  auto risk_ack = el::ui::UseState(false);
  auto was_open = el::ui::UseState(false);
  if (open && !was_open.peek()) {
    risk_ack.set(false);
  }
  if (was_open.peek() != open) {
    was_open.set(open);
  }

  el::ui::DialogProps dp;
  dp.title = ctrl->tr(L"确认启用完全权限？", L"Enable Full access?");
  dp.width = 432.f;
  dp.onClose = [risk_ack, on_cancel]() mutable {
    risk_ack.set(false);
    if (on_cancel) on_cancel();
  };

  el::ui::Dialog(
      dp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(14.f), [&]() {
          el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
          bf.size = 13.5f;
          bf.lineHeight = 20.f;
          const std::wstring_view desc_text =
              for_new_sessions
                  ? ctrl->tr(
                        L"启用完全权限后，新会话将减少确认步骤，并且可以直接执行更多操作，包括敏感操作、文件修改或外部命令。仅建议在你信任后续任务时使用。",
                        L"Full access lets new sessions reduce confirmation steps and perform more actions directly, including sensitive operations, file changes, or external commands. Only use it when you trust subsequent tasks.")
                  : ctrl->tr(
                        L"启用完全权限后，智能体将减少确认步骤，并且可以直接执行更多操作，包括敏感操作、文件修改或外部命令。仅建议在你信任当前任务时使用。",
                        L"Full access reduces confirmation steps and lets the agent perform more actions directly, including sensitive operations, file changes, or external commands. Only use it when you trust the current task.");
          el::ui::TextProps desc{desc_text, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          desc.fontSpec = &bf;
          el::ui::Text(desc, el::Mod().fillMaxWidth());

          el::ui::CheckboxProps cb;
          cb.checked = risk_ack.get();
          cb.label = ctrl->tr(L"我已了解风险，并愿意继续", L"I understand the risks and want to continue");
          cb.onChange = [risk_ack](bool v) mutable { risk_ack.set(v); };
          el::ui::Checkbox(cb);
        });
      },
      open,
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel_btn;
          cancel_btn.label = ctrl->tr(L"取消", L"Cancel");
          cancel_btn.onClick = [risk_ack, on_cancel]() mutable {
            risk_ack.set(false);
            if (on_cancel) on_cancel();
          };
          el::ui::Button(cancel_btn);

          el::ui::ButtonProps ok_btn;
          ok_btn.label = ctrl->tr(L"启用完全权限", L"Enable Full access");
          ok_btn.type = el::ui::ButtonType::Danger;
          ok_btn.disabled = !risk_ack.get();
          ok_btn.onClick = [risk_ack, on_confirm]() mutable {
            risk_ack.set(false);
            if (on_confirm) on_confirm();
          };
          el::ui::Button(ok_btn);
        });
      });
}

void renderGeneralSection(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  auto confirm_full_access = el::ui::UseState(false);
  auto confirm_auto_review = el::ui::UseState(false);
  auto auto_risk_acked = el::ui::UseState(false);
  auto fonts_expanded = el::ui::UseState(false);
  auto nightly_clicks = el::ui::UseState(0);
  auto confirm_nightly = el::ui::UseState(false);
  const auto& cfg = ctrl->config();
  const auto& upd = ctrl->updateSnapshot();
  const bool ch_error = !upd.config_error.empty();
  const bool can_unlock_nightly = !upd.channel_unlocked && !upd.channel_changing && !ch_error;

  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 8.f).gapSize(28.f), [&]() {
    // 顶部页面标题（18/500 lh28，与首张分组卡片保持 24px 视觉间距）
    el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, 0.f, 0.f, 0.f), [&]() {
      el::FontSpec htf = el::Tok::font(el::Tk::kFontBase);
      htf.size = 18.f;
      htf.weight = 500;
      htf.lineHeight = 28.f;
      el::ui::TextProps htp{ctrl->tr(L"通用设置", L"General"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      htp.fontSpec = &htf;
      el::ui::Text(htp);
    });

    // 分组一：常规（语言 / 外观 / 字号大小与可扩展字体设置）
    renderSettingsGroupCard(pal, ctrl->tr(L"常规", L"Preferences"), [&]() {
      renderSettingsFlatRow(
          pal,
          ctrl->tr(L"语言", L"Language"),
          L"",
          [&]() {
            const std::vector<PillOption> kLangs = {
                {L"zh-CN", L"简体中文"},
                {L"en-US", L"English"},
                {L"ja-JP", L"日本語"},
                {L"de-DE", L"Deutsch"},
                {L"es-ES", L"Español"},
                {L"fr-FR", L"Français"},
                {L"pt-BR", L"Português"},
                {L"ru-RU", L"Русский"},
            };
            std::wstring cur_lang = utf::utf8ToWide(cfg.language);
            bool matched = false;
            for (const auto& opt : kLangs) {
              if (opt.value == cur_lang) {
                matched = true;
                break;
              }
            }
            if (!matched && cur_lang.size() >= 2) {
              const std::wstring pfx = cur_lang.substr(0, 2);
              for (const auto& opt : kLangs) {
                if (opt.value.size() >= 2 && opt.value.substr(0, 2) == pfx) {
                  cur_lang = opt.value;
                  matched = true;
                  break;
                }
              }
            }
            if (!matched) {
              cur_lang = ctrl->isEnglish() ? L"en-US" : L"zh-CN";
            }
            renderPillSelector(
                pal, kLangs, cur_lang,
                [ctrl](std::wstring v) { ctrl->setLanguage(utf::wideToUtf8(v)); },
                164.f);
          });

      el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 16.f).gapSize(8.f), [&]() {
        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
        tf.size = 14.f;
        tf.weight = 400;
        tf.lineHeight = 22.f;
        el::ui::TextProps tp{ctrl->tr(L"外观", L"Appearance"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &tf;
        el::ui::Text(tp);

        el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
          struct ThemeCube {
            const char* key;
            DshIcon icon;
            const wchar_t* zh;
            const wchar_t* en;
          };
          static constexpr ThemeCube kCubes[] = {
              {"light", DshIcon::Sun, L"浅色", L"Light"},
              {"dark", DshIcon::Moon, L"深色", L"Dark"},
              {"system", DshIcon::Monitor, L"跟随系统", L"System"},
          };
          const bool dark = ctrl->isDarkTheme();
          // 对齐原版 AppearanceRow.module.css：默认无边框中性底色，选中态加深填充 + 0.5px 边框
          const el::Color selected_fill = dark ? el::Color(0xFF43454Au) : el::Color(0xFFEBEEF2u);
          const el::Color selected_border = dark ? el::Color(0xFF979DA6u) : el::Color(0xFF61666Bu);
          for (const auto& c : kCubes) {
            const bool active = (cfg.theme_preference == c.key);
            const el::Color rest_bg = active ? selected_fill : pal.bg_module_platform;
            const el::Color hover_bg = active ? selected_fill : pal.bg_hover;
            const el::Color border_col = active ? selected_border : el::Color(0u);

            renderHoverSurface(
                el::LayoutKind::Column,
                el::Mod()
                    .growWeight(1.f)
                    .fixedHeight(82.f)
                    .padding(12.f, 20.f)
                    .gapSize(4.f)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center)
                    .cursorShape(el::CursorShape::Hand),
                rest_bg, hover_bg, 16.f, border_col, active ? 0.5f : 0.f,
                [ctrl, k = std::string(c.key)](el::Event& ev) {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ctrl->setThemePreference(k);
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  renderDshIcon(c.icon, 16.f, pal.text_primary);
                  el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                  cf.size = 14.f;
                  cf.weight = 400;
                  cf.lineHeight = 22.f;
                  el::ui::TextProps cp{ctrl->tr(c.zh, c.en), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  cp.fontSpec = &cf;
                  cp.wrap = false;
                  cp.align = el::Align::Center;
                  el::ui::Text(cp);
                });
          }
        });
      });
      renderSettingsHairline(pal);

      el::ui::Key(0x6E040001ULL, [&]() {
        renderFontSizeStepperRow(
            pal,
            ctrl->tr(L"字号大小", L"Font size"),
            ctrl->tr(L"仅影响会话内容的字号", L"Only affects conversation content"),
            ctrl->textFontSizePx(), 10, 22,
            [ctrl](int px) { ctrl->setTextFontSize(px); },
            true, fonts_expanded.get(),
            ctrl->tr(L"更多字体设置", L"More font settings"),
            [fonts_expanded]() mutable { fonts_expanded.set(!fonts_expanded.peek()); },
            fonts_expanded.get());
      });

      if (fonts_expanded.get()) {
        el::ui::Key(0x6E040002ULL, [&]() {
          const std::wstring_view ph = ctrl->tr(L"默认", L"Default");
          renderFontFamilySettingRow(
              pal,
              ctrl->tr(L"正文字体", L"Text font"),
              ctrl->tr(L"用于界面与会话正文。多个字体用逗号分隔，留空使用默认字体",
                       L"Used for the interface and conversation text. Separate fonts with commas; leave empty for the default"),
              cfg.text_font_family, ph,
              [ctrl](std::string v) { ctrl->setTextFontFamily(std::move(v)); }, true);

          renderFontFamilySettingRow(
              pal,
              ctrl->tr(L"代码字体", L"Code font"),
              ctrl->tr(L"用于代码块、行内代码与工具输出。多个字体用逗号分隔，留空使用默认字体",
                       L"Used for code blocks, inline code, and tool output. Separate fonts with commas; leave empty for the default"),
              cfg.code_font_family, ph,
              [ctrl](std::string v) { ctrl->setCodeFontFamily(std::move(v)); }, true);

          renderFontSizeStepperRow(
              pal,
              ctrl->tr(L"代码字号", L"Code font size"),
              ctrl->tr(L"用于代码块、行内代码与工具输出", L"Used for code blocks, inline code, and tool output"),
              ctrl->codeFontSizePx(), 10, 16,
              [ctrl](int px) { ctrl->setCodeFontSize(px); },
              false, false, L"", {}, true);

          renderFontFamilySettingRow(
              pal,
              ctrl->tr(L"终端字体", L"Terminal font"),
              ctrl->tr(L"用于侧栏终端。多个字体用逗号分隔，留空使用默认字体",
                       L"Used for the sidebar terminal. Separate fonts with commas; leave empty for the default"),
              cfg.terminal_font_family, ph,
              [ctrl](std::string v) { ctrl->setTerminalFontFamily(std::move(v)); }, true);

          renderFontSizeStepperRow(
              pal,
              ctrl->tr(L"终端字号", L"Terminal font size"),
              ctrl->tr(L"用于侧栏终端", L"Used for the sidebar terminal"),
              ctrl->terminalFontSizePx(), 10, 20,
              [ctrl](int px) { ctrl->setTerminalFontSize(px); },
              false, false, L"", {}, false);
        });
      }
    });

    // 分组二：会话偏好（默认权限 / 工作步骤展示组 / 个性化推荐 / 显示代码工作视图 / 性能与用量）
    renderSettingsGroupCard(pal, ctrl->tr(L"会话偏好", L"Chat experience"), [&]() {
      renderSettingsFlatRow(
          pal,
          ctrl->tr(L"会话默认权限", L"Default session permission"),
          ctrl->tr(L"选择新会话的默认权限模式", L"Choose the default permission mode for new sessions"),
          [&]() {
            const std::vector<PillOption> kPerms = {
                {L"read-only", std::wstring(ctrl->tr(L"仅可查看", L"Read Only"))},
                {L"workspace-write", std::wstring(ctrl->tr(L"工作区内修改", L"Workspace Write"))},
                {L"auto", std::wstring(ctrl->tr(L"自动审查 (实验)", L"Auto review (Exp)"))},
                {L"danger-full-access", std::wstring(ctrl->tr(L"完全权限", L"Full access"))},
            };
            renderPillSelector(
                pal, kPerms, utf::utf8ToWide(cfg.default_permission_mode),
                [ctrl, confirm_full_access, confirm_auto_review, auto_risk_acked](std::wstring v) mutable {
                  const std::string mode = utf::wideToUtf8(v);
                  if (mode == ctrl->config().default_permission_mode) return;
                  if (mode == "danger-full-access") {
                    confirm_full_access.set(true);
                    return;
                  }
                  if (mode == "auto") {
                    auto_risk_acked.set(false);
                    confirm_auto_review.set(true);
                    return;
                  }
                  ctrl->setDefaultPermissionMode(mode);
                },
                196.f);
          });

      el::ui::Key(0x6E050001ULL, [&]() {
        renderSettingsFlatRow(
            pal,
            ctrl->tr(L"工作步骤展示", L"Step display"),
            ctrl->tr(L"选择希望看到多少工具调用细节", L"Choose how much tool execution detail to show"),
            [&]() {
              const std::vector<PillOption> kModes = {
                  {L"compact", std::wstring(ctrl->tr(L"简洁", L"Compact"))},
                  {L"standard", std::wstring(ctrl->tr(L"标准", L"Standard"))},
                  {L"detailed", std::wstring(ctrl->tr(L"详细", L"Detailed"))},
                  {L"verbose", std::wstring(ctrl->tr(L"完全展开", L"Verbose"))},
              };
              renderPillSelector(
                  pal, kModes, utf::utf8ToWide(cfg.step_display_mode),
                  [ctrl](std::wstring v) { ctrl->setStepDisplayMode(utf::wideToUtf8(v)); },
                  160.f);
            });

        renderSettingsFlatRow(
            pal,
            ctrl->tr(L"工作步骤收起时机", L"Step auto-collapse"),
            ctrl->tr(L"选择何时自动收起工作步骤", L"Choose when to automatically collapse work steps"),
            [&]() {
              const std::vector<PillOption> kTimings = {
                  {L"after_turn", std::wstring(ctrl->tr(L"回答结束后", L"After reply finishes"))},
                  {L"next_input", std::wstring(ctrl->tr(L"下次有新消息时", L"On next message"))},
              };
              renderPillSelector(
                  pal, kTimings, utf::utf8ToWide(cfg.step_collapse_timing),
                  [ctrl](std::wstring v) { ctrl->setStepCollapseTiming(utf::wideToUtf8(v)); },
                  188.f);
            });

        if (cfg.step_display_mode != "verbose") {
          el::ui::Key(0x6E050003ULL, [&]() {
            renderSettingsFlatRow(
                pal,
                ctrl->tr(L"收起后显示的回复", L"Replies shown when collapsed"),
                ctrl->tr(L"工作步骤收起后，保留哪些助手回复",
                         L"Choose which assistant replies remain visible when steps collapse"),
                [&]() {
                  const std::vector<PillOption> kReplies = {
                      {L"all", std::wstring(ctrl->tr(L"全部回复", L"All replies"))},
                      {L"final_only", std::wstring(ctrl->tr(L"仅最终回答", L"Final answer only"))},
                  };
                  renderPillSelector(
                      pal, kReplies, utf::utf8ToWide(cfg.folded_replies),
                      [ctrl](std::wstring v) { ctrl->setFoldedReplies(utf::wideToUtf8(v)); },
                      180.f);
                });
          });
        }
      });

      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .padding(0.f, 16.f)
                .gapSize(24.f)
                .alignItems(el::Align::Center),
            [&]() {
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 14.f;
                tf.weight = 400;
                tf.lineHeight = 20.f;
                el::ui::TextProps tp{ctrl->tr(L"个性化推荐", L"Personalized recommendations"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &tf;
                el::ui::Text(tp);

                el::ui::Row(el::Mod().fillMaxWidth().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                  el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                  df.size = 12.f;
                  df.lineHeight = 18.f;
                  el::ui::TextProps dp{
                      ctrl->tr(L"针对你对 DSH 的个性化需求，在回答下方展示推荐卡片",
                               L"Shows recommendation cards below the answer for what you want from DSH"),
                      el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                  dp.fontSpec = &df;
                  el::ui::Text(dp, el::Mod().growWeight(1.f));

                  el::ui::PopoverProps info_pp;
                  info_pp.placement = el::Placement::BelowEnd;
                  info_pp.trigger = el::ui::PopoverTrigger::Hover;
                  info_pp.width = 300.f;
                  info_pp.showArrow = false;
                  info_pp.menuSurface = true;
                  info_pp.paddingX = 12.f;
                  info_pp.paddingY = 10.f;
                  info_pp.anchorMargin = 6.f;
                  el::ui::Popover(
                      info_pp,
                      [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod()
                                .fixedWidth(20.f)
                                .fixedHeight(20.f)
                                .alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center)
                                .cursorShape(el::CursorShape::Hand),
                            el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, {},
                            [&]() { renderDshIcon(DshIcon::InfoCircle, 12.f, pal.text_muted); });
                      },
                      [&]() {
                        el::FontSpec inf = el::Tok::font(el::Tk::kFontBase);
                        inf.size = 12.f;
                        inf.lineHeight = 18.f;
                        el::ui::TextProps inp{
                            ctrl->tr(
                                L"想要能长期使用的页面或小工具时，提议新增个性化页面，点击创建后在后台生成；问到本应用怎么做某件事或缺少某项能力时，推荐对应的内置插件，点击启用后开启。",
                                L"When you want a page or small tool you can keep, it proposes a new personalized page built in the background; when you ask how to do something or say a capability is missing, it recommends the built-in plugin that provides it."),
                            el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        inp.fontSpec = &inf;
                        el::ui::Text(inp, el::Mod().fillMaxWidth());
                      });
                });
              });

              renderHighContrastSwitch(pal, cfg.action_cards_enabled, false,
                                       [ctrl](bool v) { ctrl->setActionCardsEnabled(v); });
            });
        renderSettingsHairline(pal);
      });

      el::ui::Key(0x6E060001ULL, [&]() {
        renderSettingsFlatRow(
            pal,
            ctrl->tr(L"显示代码工作视图", L"Show coding view"),
            ctrl->tr(L"开启后，显示轨迹、本轮代码差异，可选择完整的 Agent 预设切换",
                     L"Shows trajectory, code diffs, and all Agent presets"),
            [&]() {
              renderHighContrastSwitch(pal, cfg.show_code_work_view, false,
                                       [ctrl](bool v) { ctrl->setShowCodeWorkView(v); });
            },
            true, true);
      });

      renderSettingsFlatRow(
          pal,
          ctrl->tr(L"性能与用量", L"Performance & usage"),
          ctrl->tr(L"选择性能与用量信息展示的详细程度",
                   L"Choose how much performance and usage information to show"),
          [&]() {
            const std::vector<PillOption> kPerfOpts = {
                {L"compact", std::wstring(ctrl->tr(L"简洁", L"Compact"))},
                {L"detailed", std::wstring(ctrl->tr(L"详细", L"Detailed"))},
            };
            renderPillSelector(
                pal, kPerfOpts, cfg.show_usage_stats ? L"detailed" : L"compact",
                [ctrl](std::wstring v) { ctrl->setShowUsageStats(v == L"detailed"); },
                148.f);
          },
          false);
    });

    // 分组三：交互与快捷键（网页链接打开方式 / 繁忙发送行为 / 快捷键）
    renderSettingsGroupCard(pal, ctrl->tr(L"交互与快捷键", L"Interaction and shortcuts"), [&]() {
      renderSettingsFlatRow(
          pal,
          ctrl->tr(L"网页链接默认打开方式", L"Default link opening"),
          ctrl->tr(L"对话中网页链接的打开位置", L"Where web links in conversations open"),
          [&]() {
            const std::vector<PillOption> kLinks = {
                {L"sidebar", std::wstring(ctrl->tr(L"应用内侧边栏", L"In-app sidebar"))},
                {L"new-tab", std::wstring(ctrl->tr(L"默认浏览器", L"Default browser"))},
            };
            renderPillSelector(
                pal, kLinks, utf::utf8ToWide(cfg.link_opening),
                [ctrl](std::wstring v) { ctrl->setLinkOpening(utf::wideToUtf8(v)); },
                180.f);
          });

      renderSettingsFlatRow(
          pal,
          ctrl->tr(L"繁忙时的发送行为", L"Send behavior when busy"),
          ctrl->tr(L"智能体运行时 Enter 键和发送按钮的行为；Ctrl+Enter 使用另一行为",
                   L"Behavior of Enter and Send while running; Ctrl+Enter uses the other behavior"),
          [&]() {
            const std::vector<PillOption> kEnterOpts = {
                {L"queue", std::wstring(ctrl->tr(L"排队发送", L"Queue"))},
                {L"steer", std::wstring(ctrl->tr(L"插话发送", L"Steer"))},
            };
            renderPillSelector(
                pal, kEnterOpts, utf::utf8ToWide(cfg.busy_enter_behavior),
                [ctrl](std::wstring v) { ctrl->setBusyEnterBehavior(utf::wideToUtf8(v)); },
                164.f);
          });

      renderSettingsFlatRow(
          pal,
          ctrl->tr(L"快捷键", L"Keyboard shortcuts"),
          ctrl->tr(L"查看和编辑当前可用的快捷键和输入操作",
                   L"View and edit available shortcuts and input actions"),
          [&]() {
            const el::KeyChord open_chord = resolveShortcutChord(cfg, "shortcuts.open");
            const std::wstring chord_str = open_chord.valid() ? el::ShortcutManager::formatChord(open_chord) : L"";
            renderDshTooltip(
                ctrl->tr(L"全局唤起查看", L"Open from anywhere"),
                el::Placement::AboveCenter,
                [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .minSize(90.f, 36.f)
                          .fixedHeight(36.f)
                          .padding(14.f, 0.f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center)
                          .cursorShape(el::CursorShape::Hand),
                      pal.bg_module_platform, pal.bg_hover, 12.f, el::Color(0u), 0.f,
                      [ctrl](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          ctrl->setShortcutsModalOpen(true);
                          ev.stop();
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                        bf.size = 14.f;
                        bf.weight = 400;
                        bf.lineHeight = 22.f;
                        el::ui::TextProps bp{ctrl->tr(L"编辑快捷键", L"Edit shortcuts"),
                                             el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        bp.fontSpec = &bf;
                        el::ui::Text(bp);
                      });
                },
                chord_str, 350);
          },
          false);
    });

    // 分组四：数据管理（严格对齐原版顺序：官方 API 上传 Session Log -> 导入 DeepSeek 会话 -> 命令行工具 PATH）
    renderSettingsGroupCard(pal, ctrl->tr(L"数据管理", L"Data management"), [&]() {
      renderSettingsFlatRow(
          pal,
          ctrl->tr(L"在使用官方模型 API 时上传 Session Log",
                   L"Upload session log when using the official model API"),
          ctrl->tr(L"帮助改进 DeepSeek 模型与产品", L"Help improve DeepSeek models and products."),
          [&]() {
            renderHighContrastSwitch(pal, cfg.session_log_upload_enabled, false,
                                     [ctrl](bool v) { ctrl->setSessionLogUploadEnabled(v); });
          },
          true, true);

      renderSettingsFlatRow(
          pal,
          ctrl->tr(L"导入 DeepSeek 会话", L"Import DeepSeek chats"),
          ctrl->tr(L"从 DeepSeek 账号或官网导出的 ZIP 文件导入聊天记录，在 DeepSeek Harness 中继续对话",
                   L"Import your chats from your DeepSeek account or from a ZIP export of the DeepSeek website, and continue them in DeepSeek Harness."),
          [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod()
                    .minSize(72.f, 36.f)
                    .fixedHeight(36.f)
                    .padding(14.f, 0.f)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center)
                    .cursorShape(el::CursorShape::Hand),
                pal.bg_module_platform, pal.bg_hover, 12.f, el::Color(0u), 0.f,
                [ctrl](el::Event& ev) {
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ctrl->pickAndImportDeepSeekChat();
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                  bf.size = 14.f;
                  bf.weight = 400;
                  bf.lineHeight = 22.f;
                  el::ui::TextProps bp{ctrl->tr(L"导入", L"Import"),
                                       el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  bp.fontSpec = &bf;
                  el::ui::Text(bp);
                });
          },
          true, true);

      renderCliPathRow(ctrl, pal, false);
    });

    // 分组五：版本与更新（对齐原版 DesktopChannelRow + CurrentVersionRow，含 5 连击解锁每日构建彩蛋）
    renderSettingsGroupCard(pal, ctrl->tr(L"版本与更新", L"Version and updates"), [&]() {
      const std::wstring cur_channel_w = ch_error ? std::wstring{}
                                                  : utf::utf8ToWide(update::channelToString(upd.channel));

      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .padding(0.f, 16.f)
                .gapSize(24.f)
                .alignItems(el::Align::Center),
            [&]() {
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 14.f;
                tf.weight = 400;
                tf.lineHeight = 22.f;
                el::ui::TextProps tp{ctrl->tr(L"更新渠道", L"Update channel"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &tf;
                el::ui::Text(tp);

                el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                df.size = 12.f;
                df.weight = 400;
                df.lineHeight = 18.f;
                el::ui::TextProps dp{
                    ctrl->tr(L"正式版适合日常使用；开发版可提前体验新功能，但可能不稳定。",
                             L"Stable is suitable for everyday use. Development offers early access to new features but may be unstable."),
                    el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                dp.fontSpec = &df;
                el::ui::Text(dp, el::Mod().fillMaxWidth());

                if (ch_error) {
                  el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                  ef.size = 12.f;
                  ef.lineHeight = 18.f;
                  el::ui::TextProps ep{
                      ctrl->tr(L"未能应用更新配置。请点击桌面更新入口查看原因。",
                               L"Could not apply update settings. Open the desktop update indicator for details."),
                      el::Tk::kFontBase, el::Tk::kColorDanger};
                  ep.fontSpec = &ef;
                  el::ui::Text(ep, el::Mod().fillMaxWidth());
                }
              });

              std::vector<PillOption> channels = {
                  {L"stable", std::wstring(ctrl->tr(L"正式版", L"Stable"))},
                  {L"develop", std::wstring(ctrl->tr(L"开发版", L"Development"))},
              };
              if (upd.channel_unlocked) {
                channels.push_back({L"nightly", std::wstring(ctrl->tr(L"每日构建", L"Nightly"))});
              }
              renderPillSelector(
                  pal, channels, cur_channel_w,
                  [ctrl](std::wstring v) { ctrl->selectUpdateChannel(utf::wideToUtf8(v), false); },
                  164.f,
                  upd.channel_changing,
                  ctrl->tr(L"配置不可用", L"Configuration unavailable"));
            });
        renderSettingsHairline(pal);
      });

      const std::wstring version_line =
          std::wstring(ctrl->tr(L"当前版本：", L"Current version: ")) + utf::utf8ToWide(DSH_APP_VERSION);
      el::ui::Box(
          el::Mod().fillMaxWidth().padding(0.f, 16.f),
          [can_unlock_nightly, nightly_clicks, confirm_nightly](el::Event& ev) mutable {
            if (can_unlock_nightly && ev.type == el::EventType::PointerDown && ev.button == 0) {
              const int next = nightly_clicks.peek() + 1;
              if (next >= 5) {
                nightly_clicks.set(0);
                confirm_nightly.set(true);
              } else {
                nightly_clicks.set(next);
              }
              ev.stop();
              return true;
            }
            return false;
          },
          [&]() {
            el::FontSpec vf = el::Tok::font(el::Tk::kFontBase);
            vf.size = 14.f;
            vf.weight = 400;
            vf.lineHeight = 22.f;
            el::ui::TextProps vp{version_line, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            vp.fontSpec = &vf;
            el::ui::Text(vp);
          });
    });
  });

  // 高危「完全权限」二次风险确认弹窗（独立 Key 隔离钩子槽）
  el::ui::Key(0x6E990001ULL, [&]() {
    renderFullAccessRiskDialog(
        ctrl, confirm_full_access.get(), true,
        [confirm_full_access]() mutable { confirm_full_access.set(false); },
        [ctrl, confirm_full_access]() mutable {
          confirm_full_access.set(false);
          ctrl->setDefaultPermissionMode("danger-full-access");
        });
  });

  // 实验性「自动审查 (auto)」权限确认弹窗（对齐原版风险告知 + 必须勾选确认）
  el::ui::Key(0x6E990002ULL, [&]() {
    el::ui::DialogProps adp;
    adp.title = ctrl->tr(L"确认启用自动审查（实验）？", L"Enable Auto review (experimental)?");
    adp.width = 450.f;
    adp.onClose = [confirm_auto_review]() mutable { confirm_auto_review.set(false); };
    el::ui::Dialog(
        adp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            el::ui::Text(
                el::ui::TextProps{
                    ctrl->tr(L"自动审查不使用沙箱。每次原生工具调用和 PTC 内层调用前，都会由与当前 agent 相同的模型进行审查；审查拒绝的调用由你批准或拒绝。此功能仍属实验性，可能误放行或误拒绝，并会消耗额外 token。",
                             L"Auto review runs without a sandbox. Before every native tool call and PTC inner call, the same model as the current agent reviews whether to allow it; you approve or reject each call it denies. This feature is experimental, can falsely allow or deny actions, and uses additional tokens."),
                    el::Tk::kFontBase, el::Tk::kColorTextRegular},
                el::Mod().fillMaxWidth());
            el::ui::CheckboxProps ckp;
            ckp.label = ctrl->tr(L"我已了解这些风险，并愿意继续", L"I understand these risks and want to continue");
            ckp.checked = auto_risk_acked.get();
            ckp.onChange = [auto_risk_acked](bool v) mutable { auto_risk_acked.set(v); };
            el::ui::Checkbox(ckp);
          });
        },
        confirm_auto_review.get(),
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            el::ui::ButtonProps cancel;
            cancel.label = ctrl->tr(L"取消", L"Cancel");
            cancel.onClick = [confirm_auto_review]() mutable { confirm_auto_review.set(false); };
            el::ui::Button(cancel);

            el::ui::ButtonProps ok;
            ok.label = ctrl->tr(L"启用自动审查", L"Enable Auto review");
            ok.type = el::ui::ButtonType::Primary;
            ok.disabled = !auto_risk_acked.get();
            ok.onClick = [ctrl, confirm_auto_review]() mutable {
              confirm_auto_review.set(false);
              ctrl->setDefaultPermissionMode("auto");
            };
            el::ui::Button(ok);
          });
        });
  });

  // 隐藏 5 连击解锁每日构建 (nightly) 风险确认弹窗（对齐原版 CurrentVersionRow.tsx）
  el::ui::Key(0x6E990003ULL, [&]() {
    el::ui::DialogProps ndp;
    ndp.title = ctrl->tr(L"切换到每日构建更新渠道？", L"Switch to nightly updates?");
    ndp.width = 440.f;
    ndp.titleWeight = 600;
    ndp.onClose = [confirm_nightly]() mutable { confirm_nightly.set(false); };
    el::ui::Dialog(
        ndp,
        [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Start), [&]() {
            renderDshIcon(DshIcon::WarningTriangle, 18.f, pal.warning);
            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 13.f;
            df.lineHeight = 20.f;
            el::ui::TextProps dp{
                ctrl->tr(L"每日构建包含未经充分验证的改动，可能出现崩溃、功能异常，以及会话或本地数据与其他版本不兼容的情况。建议先备份重要数据，再切换。",
                         L"Nightly builds contain changes that have not been fully tested. They may crash, behave unexpectedly, or make sessions and local data incompatible with other versions. Back up important data before switching."),
                el::Tk::kFontBase, el::Tk::kColorTextRegular};
            dp.fontSpec = &df;
            el::ui::Text(dp, el::Mod().growWeight(1.f));
          });
        },
        confirm_nightly.get() && can_unlock_nightly,
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            el::ui::ButtonProps cancel;
            cancel.label = ctrl->tr(L"取消", L"Cancel");
            cancel.onClick = [confirm_nightly]() mutable { confirm_nightly.set(false); };
            el::ui::Button(cancel);

            el::ui::ButtonProps confirm;
            confirm.label = ctrl->tr(L"切换到每日构建", L"Switch to nightly");
            confirm.type = el::ui::ButtonType::Primary;
            confirm.onClick = [ctrl, confirm_nightly]() mutable {
              confirm_nightly.set(false);
              ctrl->selectUpdateChannel("nightly", true);
            };
            el::ui::Button(confirm);
          });
        });
  });
}

}  // namespace dsh::ui
