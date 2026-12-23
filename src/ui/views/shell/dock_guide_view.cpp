#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/widgets/view_common.h"

#include <string>
#include <vector>

namespace dsh::ui {

namespace {

el::EventFn onGuideLeftDown(std::function<void()> fn) {
  return [f = std::move(fn)](el::Event& ev) {
    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
    if (f) f();
    ev.stop();
    return true;
  };
}

void renderGuideText(std::wstring_view text,
                     float size,
                     el::TokenId color_tok,
                     int weight = 400,
                     el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
  fs.size = size;
  fs.weight = weight;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &fs;
  tp.maxLines = 1;
  tp.ellipsis = true;
  tp.wrap = false;
  el::ui::Text(tp, std::move(mod));
}

}  // namespace

// 「开始」引导页（严格对齐原版 GuideView：56px 指南针、可滚动安全居中、20px 圆角卡片、键帽快捷键、>4 张收起描述、More 钉选管理）
void renderDockGuideTab(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        const el::dock::DockTab& tab,
                        el::dock::PaneId owner_pane) {
  const auto& plugin_tabs = ctrl->uiPluginHost().activeDockTabs();
  const auto& cfg = ctrl->config();
  const std::wstring files_sc = formatShortcutDisplay(cfg, "dock.openFiles");
  const std::wstring term_sc = formatShortcutDisplay(cfg, "dock.openTerminal");
  const std::wstring browser_sc = formatShortcutDisplay(cfg, "dock.openBrowser");
  const std::wstring side_sc = formatShortcutDisplay(cfg, "session.sideChat");
  const bool sidechat_active = ctrl->isSidechatEnabled();

  const bool pin_terminal = ctrl->isGuideCardPinned(L"terminal");
  const bool pin_browser = ctrl->isGuideCardPinned(L"browser");
  const bool pin_sidechat = sidechat_active && ctrl->isGuideCardPinned(L"sidechat");
  size_t pinned_count = 1 + (pin_terminal ? 1 : 0) + (pin_browser ? 1 : 0) + (pin_sidechat ? 1 : 0);
  for (const auto& pt : plugin_tabs) {
    if (ctrl->isGuideCardPinned(pt.kind)) ++pinned_count;
  }
  // 卡片总数 >4 时自动隐藏描述副文本，保持视觉简洁（对齐原版 GuideView.tsx）
  const bool show_desc = (pinned_count <= 4);

  el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .minSize(0.f, 440.f)
            .padding(24.f, 28.f, 24.f, 56.f)
            .gapSize(14.f)
            .alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center),
        [&]() {
          el::ui::Box(el::Mod().padding(0.f, 0.f, 0.f, 16.f), [&]() {
            renderDshIcon(DshIcon::Compass, 56.f, pal.guide_hero);
          });

          // 引导页主体、入口与更多操作插件槽位
          ctrl->uiPluginHost().renderSeat(pal, "sidebar.right.tab.guide,sidebar.right.tab.guide.actions,sidebar.right.tab.guide.entry", 36.f);

          el::ui::Column(el::Mod().fillMaxWidth().maxSize(380.f, 10000.f).gapSize(14.f), [&]() {
            auto renderGuideCard = [&](DshIcon icon, el::Color icon_col, std::wstring_view desc,
                                       std::wstring_view sc, std::function<void()> on_click,
                                       el::Slot title_row) {
              const bool has_desc = show_desc && !desc.empty();
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod()
                      .fillMaxWidth()
                      .minSize(0.f, 56.f)
                      .padding(20.f, 14.f)
                      .gapSize(14.f)
                      .alignItems(el::Align::Center)
                      .cursorShape(el::CursorShape::Hand),
                  pal.bg_surface, pal.bg_hover, 20.f, pal.border_card, 0.5f,
                  onGuideLeftDown(std::move(on_click)),
                  [&]() {
                    // 对齐原版 GuideBody.tsx：有描述时 26px，纯标题行 22px，固定 26px 盒保证文字左缘对齐
                    el::ui::Box(
                        el::Mod()
                            .fixedWidth(26.f)
                            .fixedHeight(26.f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center),
                        [&]() { renderDshIcon(icon, has_desc ? 26.f : 22.f, icon_col); });
                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f).clipContent(), [&]() {
                      title_row();
                      if (has_desc) {
                        renderGuideText(desc, 11.f, el::Tk::kColorTextPlaceholder);
                      }
                    });
                    if (!sc.empty()) {
                      renderShortcutKeycap(sc, false);
                    }
                  });
            };

            // 1. 工作区文件（固定常驻，原版双色琥珀文件夹 GuideArtworkFiles）
            renderGuideCard(
                DshIcon::GuideFiles, pal.warning,
                ctrl->tr(L"浏览会话工作区的文件", L"Browse files in this workspace"), files_sc,
                [ctrl, owner_pane, tid = tab.id]() { ctrl->openFilesInDock(owner_pane, tid); },
                [&]() { renderGuideText(ctrl->tr(L"工作区文件", L"Workspace files"), 14.f, el::Tk::kColorTextPrimary, 400); });

            // 2. 新建终端 ∨（可取消钉选，原版粗蓝 PluginArtworkTerminal）
            if (pin_terminal) {
              renderGuideCard(
                  DshIcon::GuideTerminal, pal.accent,
                  ctrl->tr(L"在会话工作区运行命令", L"Run commands in this workspace"), term_sc,
                  [ctrl, owner_pane, tid = tab.id]() { ctrl->openTerminalInDock({}, owner_pane, tid); },
                  [&]() {
                    el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                      renderGuideText(ctrl->tr(L"新建终端", L"New terminal"), 14.f, el::Tk::kColorTextPrimary, 400);
                      auto shell_items = std::make_shared<std::vector<el::ui::DropdownItem>>();
                      const std::wstring pref = ctrl->preferredShell();
                      for (const auto& [sh_id, sh_label] : ctrl->dockState().discoverAvailableShells()) {
                        const std::wstring key = utf::utf8ToWide(sh_id);
                        shell_items->push_back({key, pref == key ? (sh_label + L"  ✓") : sh_label});
                      }
                      bool first_ssh = true;
                      for (const auto& sh : ctrl->listSshHosts()) {
                        const std::string lbl_u8 = "SSH · " + (sh.title.empty() ? sh.id : sh.title);
                        shell_items->push_back({L"ssh:" + utf::utf8ToWide(sh.id), utf::utf8ToWide(lbl_u8),
                                                L"terminal", false, first_ssh});
                        first_ssh = false;
                      }
                      shell_items->push_back({L"__manage_ssh__",
                                              std::wstring(ctrl->tr(L"管理 SSH 主机…", L"Manage SSH Hosts…")),
                                              L"settings", false, first_ssh});
                      el::ui::DropdownProps sdp;
                      sdp.items = shell_items.get();
                      sdp.placement = el::Placement::BelowStart;
                      sdp.onCommand = [ctrl, owner_pane, tid = tab.id, shell_items](std::wstring cmd) {
                        if (cmd == L"__manage_ssh__") { ctrl->openSettings(SettingsSection::Ssh); return; }
                        if (!cmd.starts_with(L"ssh:")) ctrl->setPreferredShell(cmd);
                        ctrl->openTerminalInDock(std::move(cmd), owner_pane, tid);
                      };
                      el::ui::Dropdown(sdp, [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod().fixedWidth(20.f).fixedHeight(20.f).alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                            el::Color(0u), pal.bg_active, 4.f, el::Color(0u), 0.f, {},
                            [&]() { renderDshIcon(DshIcon::ChevronDown, 14.f, pal.text_tertiary); });
                      });
                    });
                  });
            }

            // 3. 浏览器（可取消钉选，原版亮蓝 GuideArtworkBrowser）
            if (pin_browser) {
              renderGuideCard(
                  DshIcon::GuideBrowser, pal.accent,
                  ctrl->tr(L"浏览网页", L"Browse web pages"), browser_sc,
                  [ctrl, owner_pane, tid = tab.id]() { ctrl->openBrowserInDock({}, owner_pane, tid); },
                  [&]() { renderGuideText(ctrl->tr(L"浏览器", L"Browser"), 14.f, el::Tk::kColorTextPrimary, 400); });
            }

            // 3.5 侧边对话（仅在启用可选实验插件 @deepseek-ai/dsh-client-ui-sidechat 且钉选时显示，支持更多工具取消固定）
            if (pin_sidechat) {
              renderGuideCard(
                  DshIcon::GuideSidechat, pal.accent,
                  ctrl->tr(L"在侧栏独立探讨，不打断主对话", L"Explore a tangent without interrupting the main chat"), side_sc,
                  [ctrl, owner_pane]() { ctrl->forkSideSession({}, owner_pane); },
                  [&]() { renderGuideText(ctrl->tr(L"侧边对话", L"Side chat"), 14.f, el::Tk::kColorTextPrimary, 400); });
            }

            // 4. 已钉选插件标签卡（对齐原版：时间线使用 TimelineIcon + 任务树与定时报告副文）
            for (const auto& pt : plugin_tabs) {
              if (!ctrl->isGuideCardPinned(pt.kind)) continue;
              const std::wstring title = ctrl->isEnglish() ? pt.title_en : pt.title_zh;
              const std::wstring desc = ctrl->isEnglish() ? pt.desc_en : pt.desc_zh;
              const el::Color ic_col = (pt.icon == DshIcon::CubePlaceholder) ? pal.text_tertiary : pal.text_secondary;
              renderGuideCard(
                  pt.icon, ic_col, desc, {},
                  [ctrl, k = pt.kind, title, owner_pane, tid = tab.id]() {
                    ctrl->openPluginDockTab(k, title, owner_pane, tid);
                  },
                  [&]() { renderGuideText(title, 14.f, el::Tk::kColorTextPrimary, 400); });
            }

            // 5. 更多工具（与上方卡片共用完全一致的 .entry 几何与 0.5px 描边 + 原版 GuideMoreIcon）
            el::ui::PopoverProps mp;
            mp.placement = el::Placement::BelowStart;
            mp.width = 256.f;
            mp.showArrow = false;
            mp.paddingX = 8.f;
            mp.paddingY = 8.f;
            mp.customBg = pal.bg_elevated;
            el::ui::Popover(
                mp,
                [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .fillMaxWidth()
                          .minSize(0.f, 56.f)
                          .padding(20.f, 14.f)
                          .gapSize(14.f)
                          .alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      pal.bg_surface, pal.bg_hover, 20.f, pal.border_card, 0.5f, {},
                      [&]() {
                        el::ui::Box(
                            el::Mod().fixedWidth(26.f).fixedHeight(26.f)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                            [&]() { renderDshIcon(DshIcon::GuideMore, 22.f, pal.text_tertiary); });
                        renderGuideText(ctrl->tr(L"更多工具", L"More tools"), 14.f, el::Tk::kColorTextPrimary,
                                        400, el::Mod().growWeight(1.f));
                      });
                },
                [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                    auto renderMoreToolRow = [&](const std::wstring& cid, DshIcon ic, el::Color ic_col,
                                                 std::wstring_view label, std::function<void()> on_open) {
                      const bool pinned = ctrl->isGuideCardPinned(cid);
                      el::ui::Row(
                          el::Mod().fillMaxWidth().fixedHeight(32.f).gapSize(4.f).alignItems(el::Align::Center),
                          [&]() {
                            renderHoverSurface(
                                el::LayoutKind::Row,
                                el::Mod().growWeight(1.f).fixedHeight(30.f).padding(8.f, 0.f).gapSize(8.f)
                                    .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                                el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                                onGuideLeftDown(std::move(on_open)),
                                [&]() {
                                  renderDshIcon(ic, 16.f, ic_col);
                                  renderGuideText(label, 12.5f, el::Tk::kColorTextPrimary, 400, el::Mod().growWeight(1.f));
                                });
                            renderDshTooltip(
                                pinned ? ctrl->tr(L"从开始页取消固定", L"Unpin from Start")
                                       : ctrl->tr(L"固定到开始页", L"Pin to Start"),
                                el::Placement::AboveCenter,
                                [&]() {
                                  renderSmallIconBtn(
                                      26.f,
                                      [&]() {
                                        renderDshIcon(pinned ? DshIcon::PinFilled : DshIcon::PinOutline,
                                                      13.f, pinned ? pal.accent : pal.text_tertiary);
                                      },
                                      [ctrl, cid, pinned]() { ctrl->setGuideCardPinned(cid, !pinned); },
                                      false, 6.f);
                                },
                                {}, 500);
                          });
                    };

                    renderMoreToolRow(
                        L"terminal", DshIcon::GuideTerminal, pal.accent,
                        ctrl->tr(L"新建终端", L"New terminal"),
                        [ctrl, owner_pane, tid = tab.id]() { ctrl->openTerminalInDock({}, owner_pane, tid); });
                    renderMoreToolRow(
                        L"browser", DshIcon::GuideBrowser, pal.accent,
                        ctrl->tr(L"浏览器", L"Browser"),
                        [ctrl, owner_pane, tid = tab.id]() { ctrl->openBrowserInDock({}, owner_pane, tid); });
                    if (sidechat_active) {
                      renderMoreToolRow(
                          L"sidechat", DshIcon::GuideSidechat, pal.accent,
                          ctrl->tr(L"侧边对话", L"Side chat"),
                          [ctrl, owner_pane]() { ctrl->forkSideSession({}, owner_pane); });
                    }
                    for (const auto& pt : plugin_tabs) {
                      const std::wstring lbl = ctrl->isEnglish() ? pt.title_en : pt.title_zh;
                      renderMoreToolRow(
                          pt.kind, pt.icon, pal.text_secondary, lbl,
                          [ctrl, k = pt.kind, lbl, owner_pane, tid = tab.id]() {
                            ctrl->openPluginDockTab(k, lbl, owner_pane, tid);
                          });
                    }

                    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).margin(el::Edges(0.f, 4.f)).background(pal.border_l1));
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fillMaxWidth().fixedHeight(30.f).padding(8.f, 0.f).gapSize(8.f)
                            .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                        el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                        onGuideLeftDown([ctrl]() { ctrl->setActivePage(MainPage::Plugins); }),
                        [&]() {
                          renderDshIcon(DshIcon::Puzzle, 14.f, pal.text_tertiary);
                          renderGuideText(ctrl->tr(L"管理插件…", L"Manage plugins…"),
                                          12.5f, el::Tk::kColorTextSecondary, 400, el::Mod().growWeight(1.f));
                        });
                  });
                });
          });
        });
  });
}

}  // namespace dsh::ui
