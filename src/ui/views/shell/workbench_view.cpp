#include "ui/views/shell/shell_views.h"

#ifdef EL_ENABLE_INSPECTOR
#include "el/devtools/inspector.h"
#endif
#include "ui/state/connectors_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/chat/chat_views.h"
#include "ui/views/plugins/mcp_import_modal.h"
#include "ui/views/settings/settings_views.h"
#include "ui/views/shell/browser_control_ui.h"
#include "ui/views/shell/update_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>

namespace dsh::ui {

namespace {

// 在顶层穿透覆盖层中放置居中跨骑边界的 10px 垂直拖拽热区，避免被列裁剪或相邻面板吞噬
void renderOverlayDragHandle(const DshPalette& pal,
                             bool align_right,
                             float edge_offset,
                             float current_width,
                             std::function<void(float)> on_width_change) {
  constexpr float kHandleW = 10.f;
  el::EmitSpec handle_layer;
  handle_layer.kind = el::ComponentKind::Box;
  handle_layer.layout = el::LayoutKind::Row;
  handle_layer.hitTestable = false;

  el::EmitSpec spacer;
  spacer.kind = el::ComponentKind::Box;
  spacer.layout = el::LayoutKind::Leaf;
  spacer.hitTestable = false;
  spacer.inert = true;

  el::Modifier layer_mod = el::Mod().fillMaxSize();
  if (align_right) layer_mod.justifyContent(el::Justify::End);
  const float spacer_w = std::max(0.f, edge_offset - kHandleW * 0.5f);

  el::Emit(handle_layer, std::move(layer_mod), [&]() {
    if (!align_right) el::Emit(spacer, el::Mod().fixedWidth(spacer_w).fillMaxHeight());
    renderVerticalDragSplitter(pal, false, current_width, align_right, std::move(on_width_change), false, kHandleW);
    if (align_right) el::Emit(spacer, el::Mod().fixedWidth(spacer_w).fillMaxHeight());
  });
}

}  // namespace

void renderWorkbench(const std::shared_ptr<AppController>& ctrl) {
  // 根级通用 UI 版本槽 + 独立流式对话版本槽：普通刷新与高频流式输出均保留 Scope/MemoScope 局部重绘边界
  auto ui_rev = el::ui::UseState<uint64_t>(0u);
  auto chat_stream_rev = el::ui::UseState<uint64_t>(0u);
  ctrl->bindReactiveStates(ui_rev, chat_stream_rev);
  ctrl->ensureLocalFilePollLoop();
  (void)ui_rev.get();

  auto last_drag_click = el::ui::UseState(0.0);
  auto was_narrow = el::ui::UseState(false);
  auto narrow_auto_collapsed = el::ui::UseState(false);
  auto was_dock_open = el::ui::UseState(false);
  auto last_session_switch_seq = el::ui::UseState<uint64_t>(0u);
  auto last_title = el::ui::UseState(std::wstring{});
  auto sidebar_anim = el::ui::UseMemo<std::shared_ptr<SmoothTransition>>(
      1u, []() { return std::make_shared<SmoothTransition>(); });
  auto dock_anim = el::ui::UseMemo<std::shared_ptr<SmoothTransition>>(
      2u, []() { return std::make_shared<SmoothTransition>(); });
  auto fs_anim = el::ui::UseMemo<std::shared_ptr<SmoothTransition>>(
      3u, []() { return std::make_shared<SmoothTransition>(); });

  const DshPalette& pal = dshPalette(ctrl->isDarkTheme());

  // 动态同步系统窗口标题：存在活跃会话时显示“会话标题 — DeepSeek Harness”
  const std::wstring desired_title =
      (!ctrl->activeSessionId().empty() && !ctrl->activeSessionTitle().empty())
          ? (ctrl->activeSessionTitle() + L" — DeepSeek Harness")
          : std::wstring(L"DeepSeek Harness");
  if (desired_title != last_title.peek()) {
    if (auto* w = el::currentWindow()) {
      w->setTitle(desired_title);
    }
    last_title.mutate() = desired_title;
  }

  const float raw_win_w = el::currentWindow() ? el::currentWindow()->size().w : 1440.f;
  const float win_w = (raw_win_w > 1.f) ? raw_win_w : 1440.f;
  ctrl->setLiveWindowWidth(win_w);
  const bool on_chat = (ctrl->activePage() == MainPage::Chat);
  const float target_sidebar_w = ctrl->sidebarWidth();

  // 主窗体响应式侧栏规则：
  // 1) 窗口由宽变窄跨过 1024px 时自动收起侧栏且瞬时落地
  // 2) 窄窗 (<1024px) 下展开右侧栏时自动收起左侧栏
  // 3) 窗口 <768px 时右侧栏自动全屏接管主画布；>=768px 时保障 CENTER_MIN=400 与 RIGHTBAR_MIN=300
  bool snap_sidebar_resize = false;
  const bool is_narrow = (raw_win_w > 1.f && raw_win_w < 1024.f);
  if (raw_win_w > 1.f) {
    if (is_narrow && !was_narrow.peek()) {
      was_narrow.mutate() = true;
      if (ctrl->isSidebarOpen()) {
        narrow_auto_collapsed.mutate() = true;
        ctrl->setSidebarOpen(false);
        snap_sidebar_resize = true;
      } else {
        narrow_auto_collapsed.mutate() = false;
      }
    } else if (is_narrow && ctrl->isSidebarOpen()) {
      // 用户在窄窗下手动展开过侧栏后，取消“自动折叠待恢复”标记
      narrow_auto_collapsed.mutate() = false;
    } else if (!is_narrow && was_narrow.peek()) {
      was_narrow.mutate() = false;
      if (narrow_auto_collapsed.peek() && !ctrl->isSidebarOpen()) {
        ctrl->setSidebarOpen(true);
        snap_sidebar_resize = true;
      }
      narrow_auto_collapsed.mutate() = false;
    }
  }

  const bool auto_fullscreen = (raw_win_w > 1.f && raw_win_w < 768.f);
  bool dock_open_now = on_chat && ctrl->isDockOpen();
  if (dock_open_now && !was_dock_open.peek()) {
    was_dock_open.mutate() = true;
    if (is_narrow && ctrl->isSidebarOpen()) {
      ctrl->setSidebarOpen(false);
    }
  } else if (!dock_open_now && was_dock_open.peek()) {
    was_dock_open.mutate() = false;
  }

  bool effective_fullscreen = dock_open_now && (auto_fullscreen || ctrl->isDockFullscreen());
  if (dock_open_now && !effective_fullscreen && raw_win_w >= 768.f) {
    const float sb_est = ctrl->isSidebarOpen() ? target_sidebar_w : 0.f;
    if (win_w - sb_est - 400.f < 300.f) {
      if (ctrl->isSidebarOpen() && (win_w - 400.f >= 300.f)) {
        ctrl->setSidebarOpen(false);
      } else if (win_w - 400.f < 300.f) {
        ctrl->setDockOpen(false);
        dock_open_now = false;
      }
    }
  }

  // 切换会话或切入新会话时按同步导航序号取消右侧栏过渡动画，冷切换首帧即瞬时贴合且不干扰聊天视图切换序号
  const uint64_t cur_switch_seq = ctrl->navigationIntentSeq();
  const bool session_switched = (cur_switch_seq != last_session_switch_seq.peek());
  if (session_switched) {
    last_session_switch_seq.mutate() = cur_switch_seq;
  }

  // 侧栏、右侧栏及全屏过渡统一采用 300ms ease-in-out 动画
  const float sidebar_t =
      stepSmoothTransition(sidebar_anim, ctrl->isSidebarOpen() ? 1.f : 0.f, 300.0, snap_sidebar_resize);
  const float dock_t = stepSmoothTransition(dock_anim, dock_open_now ? 1.f : 0.f, 300.0, session_switched);
  const float fs_t =
      stepSmoothTransition(fs_anim, effective_fullscreen ? 1.f : 0.f, 300.0, !dock_open_now || session_switched);

  const float vis_sidebar_w = std::round(target_sidebar_w * sidebar_t);
  const float resolved_dock_w = ctrl->resolveEffectiveDockWidth(win_w, vis_sidebar_w);
  const float canvas_w = std::max(300.f, win_w - vis_sidebar_w);
  const bool fully_fullscreen = effective_fullscreen && (fs_t >= 0.995f) && (dock_t >= 0.995f);

  // 右侧工作台与全屏覆盖层协同布局：
  // 1) 底层主内容区仅按非全屏常规轨道宽度 dock_track_w 排布，全屏展开/退出 300ms 期间对话流零重排
  // 2) 顶层右侧工作台按 300ms 曲线在 resolved_dock_w 与 canvas_w 间平滑滑移覆盖画布
  const float dock_track_w = auto_fullscreen ? 0.f : std::round(resolved_dock_w * dock_t);
  const float interp_dock_w = resolved_dock_w + (canvas_w - resolved_dock_w) * fs_t;
  const float vis_dock_w = fully_fullscreen ? canvas_w : std::round(interp_dock_w * dock_t);
  setLiveAnimatedPanelWidths(vis_sidebar_w, dock_track_w);

  const float sidebar_opacity = ctrl->isSidebarOpen()
                                    ? std::clamp((sidebar_t - 0.15f) / 0.85f, 0.f, 1.f)
                                    : std::clamp((sidebar_t - 0.45f) / 0.55f, 0.f, 1.f);

  // 顶层采用 Stack 承载：底层三栏主框架 + 顶层浮窗层（可跨栏悬浮于聊天与侧栏之上） + 通知与模态框
  el::ui::Stack(
      el::Mod().fillMaxSize().background(pal.bg_sidebar),
      [&]() {
        el::ui::Column(
            el::Mod().fillMaxSize(),
            [&]() {
              // 顶部 40px Windows 统一标题栏（Scope 隔离纯局部 State 滚动/悬停时的跨栏重组）
              el::ui::Key(0x54424152u, [&]() {
                el::ui::Scope([&]() { renderWindowsTitleBar(ctrl, pal, last_drag_click); });
              });

              // React 座位：根/主区/右栏/前导/覆盖层/开发者与投屏底层槽位（无条目时不占位）
              ctrl->uiPluginHost().renderSeat(
                  pal, "root,main,rightbar,shell.leading,shell.overlay,devtools.bottom.tab,app-cast.overlay,contextMenu.content,contextMenu.icon", 36.f);

              // 下方主体三栏区（外层 Stack 承载顶层跨骑边界拖拽热区，避免被列裁剪或邻栏吞噬）
              el::ui::Stack(
                  el::Mod().fillMaxWidth().growWeight(1.f).clipContent(),
                  [&]() {
                    el::ui::Row(
                        el::Mod().fillMaxSize().clipContent(),
                        [&]() {
                          // 第 1 栏：可拖拽调宽侧边栏（300ms 平滑滑移）
                          if (vis_sidebar_w >= 1.f) {
                            el::ui::Key(0x53494445u, [&]() {
                              el::ui::ScrollProps ssp;
                              ssp.axis = el::Orientation::Horizontal;
                              ssp.showBar = false;
                              ssp.offset = std::max(0.f, target_sidebar_w - vis_sidebar_w);
                              ssp.contentExtent = target_sidebar_w;
                              el::ui::Scroll(
                                  ssp,
                                  el::Mod()
                                      .fixedWidth(vis_sidebar_w)
                                      .fillMaxHeight()
                                      .clipContent()
                                      .opacity(sidebar_opacity),
                                  [&]() {
                                    el::ui::Scope([&]() { renderSidebar(ctrl, last_drag_click); });
                                  });
                            });
                          }

                          // 第 2+3 栏：嵌入式圆角主内容画布（Windows 端始终保持左上角 16px 圆角）
                          renderRoundedCanvasFrame(pal, true, [&]() {
                            el::ui::Stack(el::Mod().fillMaxSize().clipContent(), [&]() {
                              // 底层：主内容页 + 常规右侧轨道占位（全屏滑移期间保持稳定宽度，避免中间列重排抖动）
                              el::ui::Row(el::Mod().fillMaxSize().clipContent(), [&]() {
                                el::ui::Key(0x43454Eu, [&]() {
                                  if (!fully_fullscreen) {
                                    switch (ctrl->activePage()) {
                                      case MainPage::Plugins:
                                        el::ui::Key(0x43454E02u, [&]() { renderPluginsCenter(ctrl, last_drag_click); });
                                        break;
                                      case MainPage::Schedules:
                                        el::ui::Key(0x43454E03u, [&]() { renderSchedulesCenter(ctrl, last_drag_click); });
                                        break;
                                      case MainPage::PluginPage: {
                                        const std::string& pid = ctrl->activePluginPageId();
                                        const uint64_t pkey = 0x43454E0400000000ULL ^ std::hash<std::string>{}(pid);
                                        el::ui::Key(pkey, [&]() {
                                          ctrl->uiPluginHost().renderPluginMainPage(pid, pal, last_drag_click);
                                        });
                                        break;
                                      }
                                      case MainPage::Chat:
                                      default:
                                        el::ui::Key(0x43454E01u, [&]() {
                                          el::ui::Scope([&]() { renderChatCenter(ctrl, last_drag_click); });
                                        });
                                        break;
                                    }
                                  }
                                });

                                if (!fully_fullscreen && dock_track_w >= 1.f) {
                                  el::ui::Key(0x4454524Bu, [&]() {
                                    el::ui::Box(el::Mod().fixedWidth(dock_track_w).fillMaxHeight());
                                  });
                                }
                              });

                              // 右边缘会话拖拽投入热区：右侧栏收起且正在拖出左侧会话时浮现半透明投递条（悬停输入框投递区时隐藏，保持单提示）
                              if (on_chat && !dock_open_now && !ctrl->isComposerDropHovered()) {
                                const el::DragPayload* active_drag = el::activeDragPayload();
                                if (active_drag && active_drag->mimeType == "application/x-dsh-session" &&
                                    active_drag->data) {
                                  const std::string drag_sid = *static_cast<const std::string*>(active_drag->data.get());
                                  const std::wstring drag_title = active_drag->summary;
                                  el::EmitSpec drop_wrap;
                                  drop_wrap.kind = el::ComponentKind::Box;
                                  drop_wrap.layout = el::LayoutKind::Row;
                                  drop_wrap.hitTestable = false;
                                  el::Emit(drop_wrap, el::Mod().fillMaxSize().justifyContent(el::Justify::End), [&]() {
                                    el::ui::Column(
                                        el::Mod()
                                            .fixedWidth(168.f)
                                            .fillMaxHeight()
                                            .padding(14.f)
                                            .background(pal.accent.withAlpha(0.14f))
                                            .border(pal.accent, 1.5f)
                                            .alignItems(el::Align::Center)
                                            .justifyContent(el::Justify::Center)
                                            .gapSize(8.f),
                                        [ctrl, drag_sid, drag_title](el::Event& ev) {
                                          if (ev.type == el::EventType::PointerUp && ev.button == 0) {
                                            ctrl->openSessionInDock(drag_sid, drag_title);
                                            el::cancelDrag();
                                            ev.stop();
                                            return true;
                                          }
                                          return false;
                                        },
                                        [&]() {
                                          renderDshIcon(DshIcon::PanelRight, 22.f, pal.accent);
                                          el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                                          df.size = 12.5f;
                                          df.weight = 600;
                                          el::ui::TextProps dp{ctrl->tr(L"松手在侧栏打开", L"Drop to open in sidebar"),
                                                               el::Tk::kFontBase, el::Tk::kColorPrimary};
                                          dp.fontSpec = &df;
                                          el::ui::Text(dp);
                                        });
                                  });
                                }
                              }

                              // 顶层右对齐覆盖层：空白区点击穿透，单实例保活挂载右侧工作台
                              el::EmitSpec dock_layer;
                              dock_layer.kind = el::ComponentKind::Box;
                              dock_layer.layout = el::LayoutKind::Row;
                              dock_layer.hitTestable = false;
                              el::Emit(dock_layer, el::Mod().fillMaxSize().justifyContent(el::Justify::End), [&]() {
                                el::ui::Key(0x444F43u, [&]() {
                                  const auto dm = ctrl->dockModel();
                                  const bool has_tabs = dm && !dm->state().tabs.empty();
                                  const bool should_mount = on_chat && (dock_open_now || vis_dock_w >= 1.f || has_tabs);
                                  if (!should_mount) return;

                                  // 保持恒定的双层 Row 树深度，确保收起/滑移/展开/全屏全流程中所有内部 Hook 与编辑器/终端/WebView2 实例零重建
                                  // 完全收起时置 inert=true，防止隐藏的编辑器/终端/地址栏拦截 Tab 键盘焦点
                                  const bool collapsed_hidden = (!dock_open_now && vis_dock_w < 1.f);
                                  el::EmitSpec outer_spec;
                                  outer_spec.kind = el::ComponentKind::Box;
                                  outer_spec.layout = el::LayoutKind::Row;
                                  outer_spec.hitTestable = !collapsed_hidden;
                                  outer_spec.inert = collapsed_hidden;
                                  el::Modifier outer_mod =
                                      fully_fullscreen
                                          ? el::Mod().growWeight(1.f).fillMaxHeight().clipContent()
                                          : el::Mod()
                                                .fixedWidth(vis_dock_w >= 1.f ? vis_dock_w : 0.f)
                                                .fillMaxHeight()
                                                .clipContent();
                                  const bool sliding = (!fully_fullscreen && vis_dock_w >= 1.f && dock_t < 0.995f);
                                  el::Modifier inner_mod =
                                      sliding
                                          ? el::Mod().fixedWidth(std::max(300.f, interp_dock_w)).fillMaxHeight()
                                          : el::Mod().growWeight(1.f).fillMaxHeight();
                                  el::Emit(outer_spec, std::move(outer_mod), [&]() {
                                    el::ui::Row(std::move(inner_mod), [&]() {
                                      el::ui::Scope([&]() {
                                        renderDockWorkbench(ctrl, last_drag_click, effective_fullscreen,
                                                            auto_fullscreen);
                                      });
                                    });
                                  });
                                });
                              });

                              // 右侧栏折叠且当前会话仍有浏览器 AI 操控/人工接管时，在画布右下角呈现轻量迷你控制胶囊
                              el::ui::Key(0x42524D49u, [&]() {
                                renderCollapsedBrowserMiniPill(ctrl, pal, on_chat && !dock_open_now && vis_dock_w < 1.f);
                              });

                              // 右侧面板左边界 10px 跨骑拖拽热区（置于右侧面板之上、无裁剪遮挡）
                              el::ui::Key(0x4453504Cu, [&]() {
                                if (dock_open_now && !effective_fullscreen && dock_t >= 0.99f && fs_t <= 0.01f &&
                                    vis_dock_w >= 1.f) {
                                  renderOverlayDragHandle(pal, true, vis_dock_w - 0.5f, resolved_dock_w,
                                                          [ctrl](float w) { ctrl->setDockWidth(w); });
                                }
                              });
                            });
                          });
                        });

                    // 左侧栏右边界 10px 跨骑拖拽热区（置于侧栏与主画布之上，不受列裁剪）
                    el::ui::Key(0x5353504Cu, [&]() {
                      if (vis_sidebar_w >= 1.f && ctrl->isSidebarOpen() && sidebar_t >= 0.99f) {
                        renderOverlayDragHandle(pal, false, vis_sidebar_w, target_sidebar_w,
                                                [ctrl](float w) { ctrl->setSidebarWidth(w); });
                      }
                    });
                  });
            });

        // 顶层浮窗层：覆盖聊天与侧栏之上，空白区完全点击穿透
        el::ui::Key(0x464C4F41u, [&]() {
          if (ctrl->hasDockFloatingPanes()) {
            renderDockFloatOverlay(ctrl, pal);
          }
        });

        el::ui::Key(0x544F4153u, [&]() {
          el::ui::Scope([&]() { renderFloatingToastOverlay(ctrl, pal); });
        });
        el::ui::Key(0x41524553u, [&]() { renderAutoResumeOverlay(ctrl, pal); });
        // 顶层弹窗各自独立 Key 隔离，防止条件显隐导致兄弟组件 Hook 槽位错位
        el::ui::Key(0x534554u, [&]() { renderSettingsDialog(ctrl); });
        el::ui::Key(0x534843u, [&]() { renderShortcutsModal(ctrl); });
        el::ui::Key(0x415558u, [&]() { renderAuxModals(ctrl); });
        el::ui::Key(0x5550444Du, [&]() { renderUpdateModals(ctrl); });
        el::ui::Key(0x494D50u, [&]() {
          ctrl->uiPluginHost().bindHostController(ctrl);
          ctrl->uiPluginHost().renderChatImportModal(ctrl, pal);
        });
        el::ui::Key(0x4D435049u, [&]() {
          renderMcpImportModal(
              ctrl, ctrl->connectorsController(), pal,
              ctrl->isMcpImportModalOpen(),
              [ctrl]() { ctrl->setMcpImportModalOpen(false); },
              [ctrl](bool busy) { ctrl->setMcpImportBusy(busy); });
        });
        el::ui::Key(0x504D4F44u, [&]() { ctrl->uiPluginHost().renderPluginModals(ctrl, pal); });
#ifdef EL_ENABLE_INSPECTOR
        el::devtools::InspectorOverlay();
#endif
      });
}

}  // namespace dsh::ui
