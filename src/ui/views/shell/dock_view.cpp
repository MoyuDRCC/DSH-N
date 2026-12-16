#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/views/shell/browser_visual_overlay.h"
#include "ui/views/shell/dock_chat_view.h"
#include "ui/views/schedules/schedule_detail_view.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace dsh::ui {

namespace {

el::EventFn onLeftDown(std::function<void()> fn) {
  return [f = std::move(fn)](el::Event& ev) {
    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
    if (f) f();
    ev.stop();
    return true;
  };
}

void renderText(std::wstring_view text,
                float size,
                el::TokenId color_tok,
                int weight = 400,
                el::Modifier mod = {},
                bool single_line = true,
                el::TokenId font_tok = el::Tk::kFontBase) {
  el::FontSpec fs = el::Tok::font(font_tok);
  fs.size = size;
  fs.weight = weight;
  el::ui::TextProps tp{text, font_tok, color_tok};
  tp.fontSpec = &fs;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
    tp.wrap = false;
  }
  el::ui::Text(tp, std::move(mod));
}

void revealPathInExplorer(const std::shared_ptr<AppController>& ctrl,
                          const std::wstring& full_path,
                          bool is_dir) {
  if (is_dir) {
    ctrl->revealWorkspaceInExplorer(utf::wideToUtf8(full_path));
    return;
  }
#ifdef _WIN32
  std::wstring norm = full_path;
  for (wchar_t& ch : norm) {
    if (ch == L'/') ch = L'\\';
  }
  const std::wstring args = L"/select,\"" + norm + L"\"";
  ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
#else
  ctrl->revealWorkspaceInExplorer(
      utf::wideToUtf8(std::filesystem::path(full_path).parent_path().wstring()));
#endif
}

void renderPathContextMenu(const std::shared_ptr<AppController>& ctrl,
                           std::wstring full_path,
                           bool is_dir,
                           el::Slot child,
                           el::Modifier mod = {}) {
  std::vector<el::ui::ContextMenuItem> items;
  items.push_back({L"copy", std::wstring(ctrl->tr(L"复制路径", L"Copy path")), L"copy"});
  if (!ctrl->isActiveWorkspaceRemote()) {
    items.push_back({L"reveal", std::wstring(ctrl->tr(L"在资源管理器中显示", L"Reveal in Explorer")),
                     L"folder", {}, false, true});
    items.push_back({L"open", std::wstring(ctrl->tr(L"使用系统默认应用打开", L"Open in default app")),
                     L"external-link"});
  }
  el::ui::ContextMenuProps cmp;
  cmp.items = &items;
  cmp.minWidth = 188.f;
  cmp.onCommand = [ctrl, p = std::move(full_path), is_dir](const std::wstring& cmd) {
    if (cmd == L"copy") {
      ctrl->copyTextWithToast(p, std::wstring(ctrl->tr(L"已复制路径", L"Path copied")));
    } else if (cmd == L"reveal") {
      revealPathInExplorer(ctrl, p, is_dir);
    } else if (cmd == L"open") {
      ctrl->openExternalPath(p);
    }
  };
  el::ui::ContextMenu(cmp, std::move(child), std::move(mod));
}

// 带深色风格 500ms Tooltip 的 28×28 工具栏图标按钮（对齐原版 ui-kit Tooltip 500ms 延迟）
void renderToolbarIconBtn(std::wstring_view tooltip_text,
                          bool disabled,
                          bool active,
                          el::Slot icon_slot,
                          std::function<void()> on_click,
                          std::wstring_view shortcut = {},
                          el::Placement tooltip_placement = el::Placement::BelowEnd) {
  auto draw_btn = [&]() {
    if (disabled) {
      el::ui::Box(el::Mod()
                      .fixedWidth(28.f)
                      .fixedHeight(28.f)
                      .alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center),
                  std::move(icon_slot));
      return;
    }
    renderSmallIconBtn(28.f, std::move(icon_slot), std::move(on_click), active);
  };
  if (tooltip_text.empty()) {
    draw_btn();
    return;
  }
  renderDshTooltip(tooltip_text, tooltip_placement, draw_btn, shortcut, 500);
}

void renderPathLabel(const std::shared_ptr<AppController>& ctrl,
                     const DshPalette& pal,
                     std::wstring_view full_path,
                     bool dirty = false,
                     bool is_dir = false) {
  std::wstring norm(full_path);
  std::wstring prefix;
  std::wstring leaf = norm;
  const size_t pos = norm.find_last_of(L"\\/");
  if (pos != std::wstring::npos && pos + 1 < norm.size()) {
    prefix = norm.substr(0, pos + 1);
    leaf = norm.substr(pos + 1);
  }
  if (dirty) leaf = L"● " + leaf;

  // 对齐原版 PathLabel.module.css：未溢出时左对齐，溢出时右对齐锁住完整文件名并在左侧 28px 平滑渐隐，悬停显示完整路径
  renderPathContextMenu(
      ctrl, norm, is_dir,
      [&]() {
        renderDshTooltip(
            norm, el::Placement::BelowStart,
            [&]() {
              el::ui::PaintBoxProps pb;
              pb.paint = [prefix, leaf, bg = pal.bg_canvas, dir_col = pal.text_tertiary, name_col = pal.text_primary](
                             el::Canvas& cv, const el::Rect& r) {
                if (r.w <= 2.f || r.h <= 2.f) return;
                el::FontSpec path_f = el::Tok::font(el::Tk::kFontBase);
                path_f.size = 12.f;
                path_f.weight = 400;

                float dir_w = 0.f;
                float name_w = 0.f;
                if (el::TextShaper* shaper = el::shaperOrNull()) {
                  if (!prefix.empty()) dir_w = shaper->measure(prefix, path_f, el::kInfinity, false).width;
                  if (!leaf.empty()) name_w = shaper->measure(leaf, path_f, el::kInfinity, false).width;
                }
                const float total_w = dir_w + name_w;
                const bool clipped = (total_w > r.w + 0.5f);
                const float start_x = clipped ? (r.right() - total_w) : r.x;

                cv.pushClip(r);
                if (!prefix.empty()) {
                  el::paintText(cv, prefix, path_f, {start_x, r.y, dir_w + 4.f, r.h}, dir_col, el::Align::Start, false,
                                false);
                }
                if (!leaf.empty()) {
                  el::paintText(cv, leaf, path_f, {start_x + dir_w, r.y, name_w + 4.f, r.h}, name_col, el::Align::Start,
                                false, false);
                }
                if (clipped) {
                  const float fade_w = std::min(28.f, r.w * 0.4f);
                  const el::Rect fade_r{r.x, r.y, fade_w, r.h};
                  cv.fillRectGradient(fade_r, el::LinearGradient::horizontal(fade_r, bg, bg.withAlpha(0.f)));
                }
                cv.popClip();
              };
              el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
                el::ui::PaintBox(pb, el::Mod().growWeight(1.f).fixedHeight(24.f));
              });
            },
            {}, 500);
      },
      el::Mod().growWeight(1.f).margin(el::Edges{0.f, 0.f, 12.f, 0.f}));
}

// 「文件」浏览页（38px 路径栏 + 刷新/按窗格搜索/资源管理器打开）
void renderFilesTab(const std::shared_ptr<AppController>& ctrl,
                    const DshPalette& pal,
                    el::dock::PaneId owner_pane) {
  const std::wstring reload_sc = formatShortcutDisplay(ctrl->config(), "dock.refreshActiveTab");
  const bool search_open = ctrl->isFilesSearchOpen(owner_pane);
  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(37.f)
            .padding(16.f, 0.f, 6.f, 0.f)
            .gapSize(4.f)
            .alignItems(el::Align::Center),
        [&]() {
          renderDockPathLabel(ctrl, pal, ctrl->activeWorkspacePath(), false, true);

          renderDockToolbarIconBtn(
              ctrl->tr(L"刷新", L"Reload"), false, false,
              [&]() { renderDshIcon(DshIcon::Refresh, 15.f, pal.text_secondary); },
              [ctrl]() { ctrl->refreshWorkspaceFiles(); }, reload_sc);

          renderDockToolbarIconBtn(
              ctrl->tr(L"搜索文件", L"Search files"), false, search_open,
              [&]() {
                renderDshIcon(DshIcon::Search, 15.f, search_open ? pal.text_primary : pal.text_secondary);
              },
              [ctrl, owner_pane]() { ctrl->toggleFilesSearch(owner_pane); });

          if (!ctrl->isActiveWorkspaceRemote()) {
            renderDshTooltip(
                ctrl->tr(L"在资源管理器中打开", L"Open in Explorer"), el::Placement::BelowEnd,
                [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .fixedHeight(26.f)
                          .padding(7.f, 0.f)
                          .gapSize(4.f)
                          .alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      pal.bg_surface, pal.bg_hover, 7.f, pal.border_hairline, 1.f,
                      onLeftDown([ctrl]() { ctrl->openExternalPath(ctrl->activeWorkspacePath()); }),
                      [&]() { renderDshIcon(DshIcon::FolderFilled, 14.f, pal.warning); });
                },
                {}, 500);
          }
        });
    el::ui::PaintBoxProps line;
    line.paint = [col = pal.border_card](el::Canvas& cv, const el::Rect& r) {
      const float y = r.y + r.h * 0.5f;
      cv.drawLine({r.x, y}, {r.right(), y}, col, 0.5f);
    };
    el::ui::PaintBox(line, el::Mod().fillMaxWidth().fixedHeight(1.f));
    renderFileTreeBody(ctrl, pal, owner_pane);
  });
}

// 浏览器页（38px 导航栏 + 聚焦显隐 Go 按钮 + DevTools + 跨重启恢复页 + 原生 WebView2）
void renderBrowserTab(const std::shared_ptr<AppController>& ctrl,
                      const DshPalette& pal,
                      const el::dock::DockTab& tab,
                      bool active,
                      bool is_floating) {
  const BrowserTabState* bst = ctrl->findBrowser(tab.contentId);
  if (!bst) return;
  const std::wstring reload_sc = formatShortcutDisplay(ctrl->config(), "dock.refreshActiveTab");
  const bool show_go = bst->address_focused || (!bst->draft_url.empty() && bst->draft_url != bst->url);

  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(38.f)
            .padding(6.f, 0.f)
            .gapSize(4.f)
            .alignItems(el::Align::Center),
        [&]() {
          renderToolbarIconBtn(
              ctrl->tr(L"后退", L"Back"), !bst->can_go_back, false,
              [&]() { renderDshIcon(DshIcon::ChevronLeft, 15.f, bst->can_go_back ? pal.text_secondary : pal.text_muted); },
              [ctrl, cid = tab.contentId, c = bst->controller]() {
                if (auto* cur = ctrl->dockState().findBrowser(cid)) cur->load_error.clear();
                if (c) c->goBack();
              });

          renderToolbarIconBtn(
              ctrl->tr(L"前进", L"Forward"), !bst->can_go_forward, false,
              [&]() { renderDshIcon(DshIcon::ChevronRight, 15.f, bst->can_go_forward ? pal.text_secondary : pal.text_muted); },
              [ctrl, cid = tab.contentId, c = bst->controller]() {
                if (auto* cur = ctrl->dockState().findBrowser(cid)) cur->load_error.clear();
                if (c) c->goForward();
              });

          renderToolbarIconBtn(
              bst->loading ? ctrl->tr(L"停止加载", L"Stop loading") : ctrl->tr(L"刷新", L"Reload"),
              bst->url.empty() && !bst->loading, bst->loading,
              [&]() {
                if (bst->loading) renderDshIcon(DshIcon::WinClose, 12.f, pal.accent);
                else renderDshIcon(DshIcon::Refresh, 14.5f, bst->url.empty() ? pal.text_muted : pal.text_secondary);
              },
              [ctrl, cid = tab.contentId, c = bst->controller, loading = bst->loading]() {
                if (!c) return;
                if (loading) {
                  c->stop();
                } else {
                  if (auto* mb = ctrl->dockState().findBrowser(cid)) mb->load_error.clear();
                  c->reload();
                }
              },
              bst->loading ? std::wstring_view{} : std::wstring_view(reload_sc));

          // 地址栏 + 聚焦显隐 Go 跳转按钮（对齐原版 BrowserView）
          el::ui::Row(el::Mod().growWeight(1.f).gapSize(4.f).alignItems(el::Align::Center), [&]() {
            el::ui::InputProps ai;
            ai.value = bst->draft_url;
            ai.placeholder = ctrl->tr(L"输入网址，按回车访问…", L"Enter URL and press Enter…");
            ai.size = el::ControlSize::Sm;
            ai.selectAllOnFocus = true;
            ai.onChange = [ctrl, cid = tab.contentId](std::wstring v) { ctrl->setBrowserDraft(cid, std::move(v)); };
            ai.onFocus = [ctrl, cid = tab.contentId]() {
              ctrl->setBrowserAddressFocused(cid, true);
              el::requestCompose();
            };
            ai.onBlur = [ctrl, cid = tab.contentId]() {
              ctrl->setBrowserAddressFocused(cid, false);
              el::requestCompose();
            };
            ai.onKeyDown = [ctrl, cid = tab.contentId](el::Event& ev) -> bool {
              if (ev.vk == el::Key::kEnter) {
                if (auto* mb = ctrl->dockState().findBrowser(cid)) {
                  mb->load_error.clear();
                  ctrl->navigateBrowser(cid, mb->draft_url);
                }
                return true;
              }
              return false;
            };
            el::ui::Input(ai, el::Mod().growWeight(1.f));

            if (show_go && !bst->draft_url.empty()) {
              renderToolbarIconBtn(
                  ctrl->tr(L"前往", L"Go"), false, false,
                  [&]() { renderDshIcon(DshIcon::LinkGo, 14.f, pal.accent); },
                  [ctrl, cid = tab.contentId]() {
                    if (auto* mb = ctrl->dockState().findBrowser(cid)) {
                      mb->load_error.clear();
                      ctrl->navigateBrowser(cid, mb->draft_url);
                    }
                  });
            }
          });

          const bool dcomp_visual = bst->controller && bst->controller->isCompositionMode();
          renderBrowserToolbarAgentBadge(bst->visual_state, pal, ctrl->isEnglish(), dcomp_visual);

          renderToolbarIconBtn(
              ctrl->tr(L"开发者工具", L"DevTools"), bst->url.empty() || bst->needs_restore, false,
              [&]() {
                renderDshIcon(DshIcon::WrenchTool, 13.5f,
                              (bst->url.empty() || bst->needs_restore) ? pal.text_muted : pal.text_secondary);
              },
              [c = bst->controller]() { if (c) c->openDevTools(); });

          renderToolbarIconBtn(
              ctrl->tr(L"在外部浏览器打开", L"Open in external browser"), bst->url.empty(), false,
              [&]() { renderDshIcon(DshIcon::ExternalLink, 14.f, bst->url.empty() ? pal.text_muted : pal.text_secondary); },
              [ctrl, u = bst->url]() { ctrl->openExternalPath(u); });
        });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));

    if (!bst->load_error.empty()) {
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .minSize(0.f, 30.f)
              .padding(12.f, 4.f)
              .gapSize(6.f)
              .background(pal.warning.withAlpha(0.14f))
              .alignItems(el::Align::Center),
          [&]() {
            renderDshIcon(DshIcon::InfoCircle, 13.5f, pal.warning);
            renderText(bst->load_error, 12.f, el::Tk::kColorTextPrimary, 400, el::Mod().growWeight(1.f));
            renderSmallIconBtn(
                22.f, [&]() { renderDshIcon(DshIcon::WinClose, 10.f, pal.text_secondary); },
                [ctrl, cid = tab.contentId]() {
                  if (auto* mb = ctrl->dockState().findBrowser(cid)) {
                    mb->load_error.clear();
                    el::requestCompose();
                  }
                });
          });
      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
    }

    if (auto* mut_bst = ctrl->dockState().findBrowser(tab.contentId)) {
      ensureBrowserPersistentCallbacks(*ctrl, *mut_bst);
    }

    el::ui::Stack(el::Mod().fillMaxWidth().growWeight(1.f).clipContent(), [&]() {
      el::ui::NativeWebViewProps wp;
      wp.controller = bst->controller;
      wp.visible = active && !shouldHideDockWebViewForModal(*ctrl, bst->controller) &&
                   (ctrl->isDockVisibleOnCurrentPage() || is_floating) &&
                   !bst->url.empty() && !bst->needs_restore;
      wp.showToolbar = false;
      wp.devTools = true;
      wp.airspaceAutoHide = true;
      el::ui::NativeWebView(wp, el::Mod().fillMaxSize());
      if (wp.visible && bst->controller && bst->controller->isCompositionMode() && bst->visual_state) {
        renderBrowserVisualOverlay(bst->visual_state, ctrl->isEnglish());
      }

      if (bst->needs_restore) {
        // 跨重启恢复的浏览器页签：展示恢复卡片避免冷启动批量加载网页
        el::ui::Column(
            el::Mod()
                .fillMaxSize()
                .background(pal.bg_canvas)
                .padding(24.f)
                .gapSize(10.f)
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center),
            [&]() {
              renderDshIcon(DshIcon::GlobeBrowser, 36.f, pal.accent);
              renderText(bst->title.empty() ? ctrl->tr(L"已保存的网页", L"Saved page") : bst->title,
                         14.f, el::Tk::kColorTextPrimary, 600);
              renderText(bst->url, 12.f, el::Tk::kColorTextPlaceholder, 400, el::Mod().maxSize(360.f, 24.f));
              el::ui::ButtonProps rb;
              rb.label = ctrl->tr(L"恢复页面", L"Restore page");
              rb.type = el::ui::ButtonType::Primary;
              rb.size = el::ControlSize::Sm;
              rb.onClick = [ctrl, cid = tab.contentId]() { ctrl->restoreBrowserTab(cid); };
              el::ui::Button(rb);
            });
      } else if (bst->url.empty()) {
        el::ui::Column(
            el::Mod()
                .fillMaxSize()
                .background(pal.bg_canvas)
                .padding(24.f)
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center),
            [&]() {
              renderText(ctrl->tr(L"在上方地址栏输入网址以开始浏览", L"Enter a URL above to start browsing"),
                         13.f, el::Tk::kColorTextPlaceholder, 400, {}, false);
            });
      }
    });
  });
}

// 构造共享的 DockSpaceProps（同时服务于停靠工作台与顶层浮窗层）
el::ui::DockSpaceProps buildSharedDockSpaceProps(const std::shared_ptr<AppController>& ctrl,
                                                 const DshPalette& pal,
                                                 std::shared_ptr<el::dock::DockModel> dm,
                                                 bool effective_fullscreen,
                                                 bool auto_fullscreen) {
  el::ui::DockSpaceProps dp;
  dp.model = dm;
  dp.flatChrome = true;
  dp.tabBarHeight = 38.f;
  dp.handleThickness = 5.f;
  dp.allowSplit = true;
  dp.horizontalSplitOnly = true;
  dp.allowFloat = true;
  dp.renderFloats = false;
  dp.allowPinTab = false;
  // 对齐原版 FloatLayer.tsx：Windows 标题栏 40px + 20px 顶部安全留白 = 60px
  dp.floatTopInset = 60.f;
  dp.englishLabels = ctrl->isEnglish();
  dp.closeShortcutHint = formatShortcutDisplay(ctrl->config(), "dock.closeActiveTab");
  dp.addTabTooltip = std::wstring(ctrl->tr(L"新标签页", L"New tab"));
  dp.flashPaneId = ctrl->dockState().flashPaneId();
  dp.flashSerial = ctrl->dockState().flashSerial();
  dp.onAddTab = [ctrl](el::dock::PaneId pid) { ctrl->openGuideInDockPane(pid); };
  dp.canAddTab = [ctrl](el::dock::PaneId pid) { return ctrl->canAddTabInPane(pid); };
  dp.onTabClosed = [ctrl](const el::dock::DockTab& t) { ctrl->handleDockTabClosed(t); };
  dp.onPaneInteract = [ctrl](el::dock::PaneId) { ctrl->setDockFocused(true); };
  dp.onFloatDocked = [ctrl](el::dock::PaneId) {
    ctrl->setDockOpen(true);
    ctrl->persistDockLayout();
  };
  dp.onLayoutChanged = [ctrl]() { ctrl->handleDockLayoutChanged(); };
  dp.onAcceptExternalDrop = [ctrl](const el::DragPayload& payload,
                                   el::dock::PaneId target_pane,
                                   el::dock::DropZone) -> bool {
    if (payload.mimeType != "application/x-dsh-session" || !payload.data) return false;
    const auto& sid = *static_cast<const std::string*>(payload.data.get());
    if (sid.empty()) return false;
    ctrl->openSessionInDock(sid, payload.summary, target_pane);
    return true;
  };

  dp.renderPaneActionsWithWidth = [ctrl, pal, dm, effective_fullscreen, auto_fullscreen](
                                      el::dock::PaneId pid, bool is_top_right, float pane_width) {
    const bool count_ok = dm && dm->canSplitMore();
    // 原版 Room Rule：当前窗格须足够宽（>=440px）才允许水平分栏，防止两格过于狭窄
    const bool room_ok = (pane_width <= 1.f || pane_width >= 440.f);
    const bool can_split = count_ok && room_ok;
    const auto& cfg = ctrl->config();
    const std::wstring split_sc = formatShortcutDisplay(cfg, "dock.splitPane");
    const std::wstring fs_sc = formatShortcutDisplay(cfg, "dock.toggleFullscreen");
    const std::wstring dock_sc = formatShortcutDisplay(cfg, "workbench.toggleDock");

    const std::wstring_view split_tip =
        !count_ok ? ctrl->tr(L"已达两格上限", L"Two-pane limit reached")
                  : (!room_ok ? ctrl->tr(L"空间不足，无法分栏", L"Not enough room to split")
                              : ctrl->tr(L"分栏", L"Split"));

    el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
      renderToolbarIconBtn(
          split_tip, !can_split, false,
          [&]() { renderDshIcon(DshIcon::SplitColumns, 15.f, can_split ? pal.text_secondary : pal.text_muted); },
          [ctrl, pid]() { ctrl->splitDockPane(pid); }, split_sc);

      if (is_top_right) {
        renderToolbarIconBtn(
            effective_fullscreen ? ctrl->tr(L"退出全屏", L"Exit fullscreen")
                                 : ctrl->tr(L"全屏查看", L"Fullscreen"),
            false, false,
            [&]() {
              renderDshIcon(effective_fullscreen ? DshIcon::ExitFullscreen : DshIcon::Maximize,
                            14.5f, pal.text_secondary);
            },
            [ctrl, auto_fullscreen]() {
              if (auto_fullscreen) ctrl->setDockOpen(false);
              else ctrl->toggleDockFullscreen();
            },
            fs_sc);

        renderToolbarIconBtn(
            ctrl->tr(L"收起右侧栏", L"Collapse right sidebar"), false, false,
            [&]() { renderDshIcon(DshIcon::PanelRight, 15.f, pal.text_secondary); },
            [ctrl]() { ctrl->setDockOpen(false); }, dock_sc);
      }
    });
  };

  dp.renderTabIcon = [ctrl, pal](const el::dock::DockTab& tab, el::Canvas& cv, const el::Rect& ir, el::Color color) -> bool {
    if (tab.kind == L"timeline") {
      paintDshIcon(DshIcon::Timeline, cv, ir, color);
      return true;
    }
    if (tab.kind == L"schedule-task") {
      paintDshIcon(DshIcon::CalendarClock, cv, ir, color);
      return true;
    }
    if (tab.kind == L"session") {
      const std::string sid = utf::wideToUtf8(tab.contentId);
      bool running = false;
      bool waiting = false;
      bool unread = false;
      bool is_side = false;
      for (const auto& s : ctrl->sessions()) {
        if (s.id == sid) {
          running = s.running_bg;
          waiting = !s.pending_interaction.empty();
          unread = s.unread;
          is_side = (s.origin == "side");
          break;
        }
      }
      // 等待用户交互优先级高于运行中（对齐原版 sidechatDotState：waiting -> 琥珀点，running -> 主题色点）
      if (waiting || running) {
        const el::Color dot_col = waiting ? pal.warning : pal.accent;
        const float cx = ir.x + ir.w * 0.5f;
        const float cy = ir.y + ir.h * 0.5f;
        cv.fillRoundRect({cx - 5.5f, cy - 5.5f, 11.f, 11.f}, 5.5f, dot_col.withAlpha(0.22f));
        cv.fillRoundRect({cx - 3.f, cy - 3.f, 6.f, 6.f}, 3.f, dot_col);
        return true;
      }
      paintDshIcon(is_side ? DshIcon::SplitColumns : DshIcon::BotPreset, cv, ir, color);
      if (!is_side && unread) {
        cv.fillRoundRect({ir.right() - 4.5f, ir.y, 4.5f, 4.5f}, 2.25f, pal.warning);
      }
      return true;
    }
    if (tab.kind == L"file") {
      const auto* ft = ctrl->findOpenFile(tab.contentId);
      const std::wstring_view target = (ft && !ft->path.empty()) ? std::wstring_view(ft->path) : std::wstring_view(tab.title);
      paintFileTypeIcon(target, cv, ir);
      return true;
    }
    return false;
  };

  dp.renderTab = [ctrl, pal, dm](const el::dock::DockTab& tab, bool active) {
    const el::dock::PaneId owner_pane = dm ? dm->ownerPaneOf(tab.id) : el::dock::PaneId{};
    const auto* pane = (dm && owner_pane.valid()) ? dm->findPane(owner_pane) : nullptr;
    const bool is_floating = (pane && pane->isFloat);
    if (tab.kind == L"guide") renderDockGuideTab(ctrl, pal, tab, owner_pane);
    else if (tab.kind == L"files") renderFilesTab(ctrl, pal, owner_pane);
    else if (tab.kind == L"file") renderDockFileTab(ctrl, pal, tab, active, owner_pane, is_floating);
    else if (tab.kind == L"terminal") renderDockTerminalTab(ctrl, pal, tab, owner_pane);
    else if (tab.kind == L"browser") renderBrowserTab(ctrl, pal, tab, active, is_floating);
    else if (tab.kind == L"session") renderDockSessionChatTab(ctrl, pal, tab);
    else if (tab.kind == L"schedule-task") renderScheduleDockTab(ctrl, pal, tab);
    else if (tab.kind == L"compaction") renderCompactionPreviewDockTab(ctrl, pal, tab);
    else if (tab.kind == L"turn_diff") renderTurnDiffReviewDockTab(ctrl, pal, tab);
    else if (tab.kind == L"forge-review") renderForgeReviewDockTab(ctrl, pal, tab);
    else ctrl->uiPluginHost().renderDockTab(tab.kind, pal);
  };

  return dp;
}

}  // namespace

void renderDockToolbarIconBtn(std::wstring_view tooltip_text,
                              bool disabled,
                              bool active,
                              el::Slot icon_slot,
                              std::function<void()> on_click,
                              std::wstring_view shortcut,
                              el::Placement tooltip_placement) {
  renderToolbarIconBtn(tooltip_text, disabled, active, std::move(icon_slot), std::move(on_click), shortcut,
                       tooltip_placement);
}

void renderDockPathLabel(const std::shared_ptr<AppController>& ctrl,
                         const DshPalette& pal,
                         std::wstring_view full_path,
                         bool dirty,
                         bool is_dir) {
  renderPathLabel(ctrl, pal, full_path, dirty, is_dir);
}

void renderDockPathContextMenu(const std::shared_ptr<AppController>& ctrl,
                               std::wstring full_path,
                               bool is_dir,
                               el::Slot child,
                               el::Modifier mod) {
  renderPathContextMenu(ctrl, std::move(full_path), is_dir, std::move(child), std::move(mod));
}

bool shouldHideDockWebViewForModal(const AppController& ctrl,
                                   const std::shared_ptr<el::ui::WebViewController>& wv_ctrl) noexcept {
  // DirectComposition 合成模式下弹窗与浮层可直接叠绘在活网页上方，仅 HWND 回退模式需要隐藏避让
  if (wv_ctrl && wv_ctrl->isCompositionMode()) return false;
  return ctrl.isModalObscuringWebView();
}

void renderDockWorkbench(const std::shared_ptr<AppController>& ctrl,
                         el::State<double> last_drag_click,
                         bool effective_fullscreen,
                         bool auto_fullscreen) {
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  auto dm = ctrl->dockModel();

  el::ui::Row(
      el::Mod().fillMaxSize().background(pal.bg_canvas),
      [&]() {
        // 左侧 0.5px 静止发丝边框（随面板 300ms 滑移同步移动；可交互 10px 拖拽热区由外层顶层覆盖层居中跨骑承载）
        el::ui::Key(0x445350u, [&]() {
          if (!effective_fullscreen) {
            el::ui::PaintBoxProps line;
            line.paint = [col = pal.border_l4](el::Canvas& cv, const el::Rect& r) {
              const float cx = r.x + r.w * 0.5f;
              cv.drawLine({cx, r.y}, {cx, r.bottom()}, col, 0.5f);
            };
            el::ui::PaintBox(line, el::Mod().fixedWidth(1.f).fillMaxHeight());
          }
        });

        auto dp = buildSharedDockSpaceProps(ctrl, pal, dm, effective_fullscreen, auto_fullscreen);
        dp.onTabBarEvent = [last_drag_click](el::Event& ev) {
          return handleTitleBarDragOrMaximize(last_drag_click, ev);
        };
        el::ui::Key(0x444B53u, [&]() { el::ui::DockSpace(dp, el::Mod().growWeight(1.f).fillMaxHeight()); });
      });
}

void renderDockFloatOverlay(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  auto dm = ctrl->dockModel();
  if (!dm || dm->state().floats.empty()) return;
  auto dp = buildSharedDockSpaceProps(ctrl, pal, dm, false, false);
  el::ui::DockFloatOverlay(dp, el::Mod().fillMaxSize());
}

}  // namespace dsh::ui
