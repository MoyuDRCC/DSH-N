#include "ui/views/settings/settings_views.h"

#include "el/widgets/interaction.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/view_common.h"

#include <algorithm>

namespace dsh::ui {

namespace {

// 设置中心主面板阴影与 28px 大圆角表面（对齐 SettingsRoot.module.css .panel）
struct SettingsShellVisual : el::VisualBase {
  el::Color bg;
  el::Color rim;
  float radius = 28.f;
  bool dark = false;
};

void drawSettingsShellSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const SettingsShellVisual*>(vp);
  const el::Color black(0xFF000000u);
  // 广域高斯环境影 + 紧贴底边接触影（对齐原版 --dsw-elevation-prominent 与 elcpp kModalShadow）
  cv.drawShadow(v.bounds, v.radius, 26.f, 0.f, 8.f, black.withAlpha(v.dark ? 0.32f : 0.11f));
  cv.drawShadow(v.bounds, v.radius, 5.f, 0.f, 1.5f, black.withAlpha(v.dark ? 0.10f : 0.03f));
  cv.fillRoundRect(v.bounds, v.radius, v.bg);
  if (v.rim.a() > 0) {
    cv.strokeRoundRect(v.bounds, v.radius, v.rim, 0.5f);
  }
}

}  // namespace

void renderSettingsDialog(const std::shared_ptr<AppController>& ctrl) {
  el::PresenceSpec ps;
  ps.enterMs = 200;
  ps.exitMs = 160;
  ps.enterCurve = el::Easing::Smooth;
  ps.exitCurve = el::Easing::Snappy;
  const el::PresenceState presence = el::ui::UsePresence(ctrl->isSettingsOpen(), ps);
  if (!presence.mounted) return;

  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  el::Size win = el::currentWindow() ? el::currentWindow()->size() : el::Size{1440.f, 900.f};
  if (win.w < 100.f || win.h < 100.f) win = {1440.f, 900.f};
  // 严格对齐原版 SettingsRoot.module.css：遮罩避开顶部 40px Windows 标题栏，弹窗 824×min(800, 100vh - 88)，圆角 28px
  constexpr float kChromeTop = 40.f;
  const float avail_h = std::max(360.f, win.h - kChromeTop);
  const float panel_w = std::min(824.f, std::max(560.f, win.w - 48.f));
  const float panel_h = std::min(800.f, std::max(420.f, avail_h - 48.f));
  constexpr float kNavWidth = 212.f;
  constexpr float kHeaderHeight = 54.f;
  const float body_h = std::max(200.f, panel_h - kHeaderHeight);
  const float content_w = std::max(320.f, panel_w - kNavWidth);
  const float anim_p = presence.progress;
  const float panel_scale = 0.985f + 0.015f * anim_p;

  el::OverlaySpec os;
  os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZDialog));
  os.placement = el::Placement::BelowStart;
  os.hasAnchorRect = true;
  os.anchorRect = el::Rect{0.f, 0.f, win.w, kChromeTop};
  os.modal = true;
  os.margin = 0.f;
  os.dismissOnOutsideClick = false;
  os.onDismiss = [ctrl]() {
    if (!ctrl->isShortcutsModalOpen() && !ctrl->isUpdateDialogOpen() &&
        !ctrl->pendingSshTofuQuestion().has_value()) {
      ctrl->setSettingsOpen(false);
    }
  };

  el::EmitSpec root;
  root.kind = el::ComponentKind::Dialog;
  root.layout = el::LayoutKind::Stack;
  root.hitTestable = true;

  el::EmitOverlay(
      os, root,
      el::Mod()
          .fixedWidth(win.w)
          .fixedHeight(avail_h)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        // 标题栏下方半透明遮罩（浅色 24% 黑 / 深色 50% 黑，点击关闭设置，随进退场平滑渐隐）
        const float mask_alpha = (ctrl->isDarkTheme() ? 0.50f : 0.24f) * anim_p;
        const el::Color mask_col = el::Color(0xFF000000u).withAlpha(mask_alpha);
        el::EmitSpec scrim;
        scrim.kind = el::ComponentKind::Dialog;
        scrim.hitTestable = true;
        scrim.onEvent = [ctrl](el::Event& ev) {
          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
            ctrl->setSettingsOpen(false);
            ev.stop();
            return true;
          }
          return false;
        };
        el::Emit(scrim, el::Mod().fixedWidth(win.w).fixedHeight(avail_h).background(mask_col));

        // 824×min(800, 100vh-48) 大圆角 28px 弹窗容器
        auto shell_vis = std::make_shared<SettingsShellVisual>();
        shell_vis->bg = pal.bg_elevated;
        shell_vis->rim = ctrl->isDarkTheme() ? pal.border_l1 : el::Color(0u);
        shell_vis->radius = 28.f;
        shell_vis->dark = ctrl->isDarkTheme();

        el::EmitSpec panel;
        panel.kind = el::ComponentKind::Dialog;
        panel.layout = el::LayoutKind::Row;
        panel.visual = shell_vis;
        panel.draw = drawSettingsShellSurface;
        panel.hitTestable = true;
        panel.onEvent = [](el::Event& ev) {
          if (ev.type == el::EventType::PointerDown) {
            ev.stop();
            return true;
          }
          return false;
        };

        el::Modifier panel_mod = el::Mod().fixedWidth(panel_w).fixedHeight(panel_h).clipContent();
        if (anim_p < 0.999f) {
          panel_mod.opacity(presence.opacity).scale(panel_scale, panel_scale).transformOrigin(0.5f, 0.5f);
        }
        el::Emit(panel, std::move(panel_mod), [&]() {
          // 左侧 212px 导航轨（上：54px 标题区「设置」；下：40px 项高圆角导航列表）
          el::ui::Column(el::Mod().fixedWidth(kNavWidth).fixedHeight(panel_h), [&]() {
            el::ui::Box(
                el::Mod().fixedWidth(kNavWidth).fixedHeight(kHeaderHeight).padding(24.f, 22.f, 12.f, 8.f),
                [&]() {
                  el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                  tf.size = 16.f;
                  tf.weight = 500;
                  tf.lineHeight = 24.f;
                  el::ui::TextProps tp{ctrl->tr(L"设置", L"Settings"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  tp.fontSpec = &tf;
                  el::ui::Text(tp);
                });

            el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fixedWidth(kNavWidth).fixedHeight(body_h).clipContent(), [&]() {
              el::ui::Column(
                  el::Mod().fillMaxWidth().padding(12.f, 10.f, 12.f, 16.f).gapSize(4.f),
                  [&]() {
                    // 设置固定分区导航项
                    struct NavItem {
                      SettingsSection sec;
                      DshIcon icon;
                      const wchar_t* zh;
                      const wchar_t* en;
                    };
                    static constexpr NavItem kNav[] = {
                        {SettingsSection::Account, DshIcon::UserOutline, L"账号与余额", L"Account"},
                        {SettingsSection::General, DshIcon::SettingsGear, L"通用设置", L"General"},
                        {SettingsSection::Models, DshIcon::DatabaseModels, L"模型", L"Models"},
                        {SettingsSection::Ssh, DshIcon::TerminalPrompt, L"SSH 远程", L"SSH Remotes"},
                        {SettingsSection::Presets, DshIcon::BotPreset, L"Agent 预设", L"Agent presets"},
                    };
                    const SettingsSection cur = ctrl->activeSettingsSection();
                    for (const auto& item : kNav) {
                      const bool active = (cur == item.sec);
                      const el::Color rest_bg = active ? pal.nav_active_bg : el::Color(0u);
                      const el::Color hover_bg = active ? pal.nav_active_bg : pal.bg_hover;
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod()
                              .fillMaxWidth()
                              .fixedHeight(40.f)
                              .padding(12.f, 0.f, 16.f, 0.f)
                              .gapSize(8.f)
                              .alignItems(el::Align::Center)
                              .cursorShape(el::CursorShape::Hand),
                          rest_bg, hover_bg, 12.f, el::Color(0u), 0.f,
                          [ctrl, sec = item.sec](el::Event& ev) {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              ctrl->setSettingsSection(sec);
                              ev.stop();
                              return true;
                            }
                            return false;
                          },
                          [&]() {
                            renderDshIcon(item.icon, 16.f, pal.text_primary);
                            el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                            nf.size = 14.f;
                            nf.weight = 400;
                            nf.lineHeight = 22.f;
                            el::ui::TextProps tp{ctrl->tr(item.zh, item.en), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                            tp.fontSpec = &nf;
                            tp.maxLines = 1;
                            tp.ellipsis = true;
                            el::ui::Text(tp, el::Mod().growWeight(1.f));
                          });
                    }
                    // settings.section 的每个条目各对应一项导航；固定分区之后逐条列出已注册的 React 设置分区。
                    const auto plugin_sections = ctrl->uiPluginHost().settingsSectionEntries();
                    const std::string active_plugin_section = ctrl->activePluginSettingsSection();
                    for (const auto& entry : plugin_sections) {
                      const bool active = cur == SettingsSection::PluginSettings && active_plugin_section == entry.id;
                      const el::Color rest_bg = active ? pal.nav_active_bg : el::Color(0u);
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fillMaxWidth().fixedHeight(40.f).padding(12.f, 0.f, 16.f, 0.f)
                              .gapSize(8.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                          rest_bg, pal.bg_hover, 12.f, el::Color(0u), 0.f,
                          [ctrl, id = entry.id](el::Event& ev) {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              ctrl->setPluginSettingsSection(id);
                              ctrl->setSettingsSection(SettingsSection::PluginSettings);
                              ev.stop();
                              return true;
                            }
                            return false;
                          },
                          [&]() {
                            renderDshIcon(DshIcon::Sparkle, 16.f, pal.text_primary);
                            el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                            nf.size = 14.f;
                            nf.weight = 400;
                            nf.lineHeight = 22.f;
                            el::ui::TextProps tp{entry.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                            tp.fontSpec = &nf;
                            tp.maxLines = 1;
                            tp.ellipsis = true;
                            el::ui::Text(tp, el::Mod().growWeight(1.f));
                          });
                    }
                  });
            });
          });

          // 右侧主内容列（上：54px 头部操作栏；下：24px 水平留白的独立滚动内容区）
          el::ui::Column(el::Mod().fixedWidth(content_w).fixedHeight(panel_h), [&]() {
            el::ui::Row(
                el::Mod()
                    .fixedWidth(content_w)
                    .fixedHeight(kHeaderHeight)
                    .padding(14.f, 14.f, 16.f, 10.f)
                    .gapSize(8.f)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::End),
                [&]() {
                  // 「打开配置文件」按钮（对齐 Button variant="outline" size="sm"：h28, r8, 12px，松开按键生效）
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .fixedHeight(28.f)
                          .padding(10.f, 0.f)
                          .alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 8.f, pal.border_card, 0.5f,
                      el::ui::makeClickHandler([ctrl]() { ctrl->openConfigFileInDock(); }),
                      [&]() {
                        el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                        cf.size = 12.f;
                        cf.weight = 400;
                        cf.lineHeight = 18.f;
                        el::ui::TextProps cp{ctrl->tr(L"打开配置文件", L"Open configuration file"),
                                             el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                        cp.fontSpec = &cf;
                        el::ui::Text(cp);
                      });

                  // 关闭按钮（28×28, r8, 14px primary 图标 + hover 轻底，松开按键且光标在按钮内时生效）
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .fixedWidth(28.f)
                          .fixedHeight(28.f)
                          .alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center)
                          .cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                      el::ui::makeClickHandler([ctrl]() { ctrl->setSettingsOpen(false); }),
                      [&]() { renderVecIcon(L"close", 14.f, pal.text_primary); });
                });

            // React 座位：设置弹窗标题、关闭、操作与分组图标槽位（无条目时不占位）
            ctrl->uiPluginHost().renderSeat(pal, "settings.header,settings.close,settings.action,settings.section.icon", 28.f);

            const auto sec = ctrl->activeSettingsSection();
            if (sec == SettingsSection::PluginSettings) {
              // React Surface 独立 WebView2 视图：只渲染选中的 settings.section 条目；未选中则用第一条。
              const auto entries = ctrl->uiPluginHost().settingsSectionEntries();
              std::string chosen = ctrl->activePluginSettingsSection();
              bool exists = false;
              for (const auto& e : entries) { if (e.id == chosen) { exists = true; break; } }
              if (!exists) chosen = entries.empty() ? std::string{} : entries.front().id;
              el::ui::Column(el::Mod().fixedWidth(content_w).fixedHeight(body_h)
                                     .padding(24.f, 0.f, 15.f, 24.f), [&]() {
                ctrl->uiPluginHost().renderSettingsSurfaceSection(
                    pal, [ctrl]() { ctrl->setSettingsSection(SettingsSection::General); }, chosen);
              });
            } else {
              el::ui::ScrollProps body_sp;
              body_sp.gutter = el::ScrollbarGutter::Stable;
              el::ui::Scroll(body_sp, el::Mod().fixedWidth(content_w).fixedHeight(body_h).clipContent(), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth().padding(24.f, 0.f, 15.f, 24.f), [&]() {
                  el::ui::Key(0x5E770000ULL + static_cast<uint64_t>(sec), [&]() {
                    switch (sec) {
                      case SettingsSection::Account:  renderAccountSection(ctrl, pal); break;
                      case SettingsSection::General:  renderGeneralSection(ctrl, pal); break;
                      case SettingsSection::Models:   renderModelsSection(ctrl, pal); break;
                      case SettingsSection::Presets:  renderSettingsPresetsSection(ctrl, pal); break;
                      case SettingsSection::Ssh:      renderSettingsSshSection(ctrl, pal); break;
                      case SettingsSection::PluginSettings: break;
                    }
                  });
                });
              });
            }
          });
        });
      });
}

}  // namespace dsh::ui
