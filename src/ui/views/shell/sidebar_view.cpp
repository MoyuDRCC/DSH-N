#include "ui/views/shell/shell_views.h"

#include "base/time_utils.h"
#include "el/gfx/svg_doc.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/motion_primitives.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/views/shell/account_notifications_view.h"
#include "ui/views/shell/sidebar_internal.h"
#include "ui/views/shell/update_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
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

// 全局导航行（对齐原版 SidebarRoot .panelRow：32px 高、12px 圆角、14px 常规主字色、6px 间距，28x28 取消固定钮）
void renderSidebarNavRow(const std::shared_ptr<AppController>& ctrl,
                         const DshPalette& pal,
                         DshIcon icon,
                         std::wstring_view label,
                         bool active,
                         std::function<void()> onClick,
                         std::string unpin_panel_id = {},
                         std::string_view icon_svg = {}) {
  auto hovered = el::ui::UseState(false);
  const bool is_hover = hovered.get();
  const el::Color row_bg =
      el::ui::UseAnimatedColor((active || is_hover) ? pal.bg_hover : el::Color(0u), 100, el::Easing::EaseOut);

  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(32.f)
          .background(row_bg)
          .radius(12.f)
          .padding(9.f, 0.f, 2.f, 0.f)
          .gapSize(6.f)
          .alignItems(el::Align::Center)
          .cursorShape(el::CursorShape::Hand),
      [hovered, cb = std::move(onClick)](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) {
          hovered.set(true);
          return false;
        }
        if (ev.type == el::EventType::PointerLeave) {
          hovered.set(false);
          return false;
        }
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (cb) cb();
          return true;
        }
        return false;
      },
      [&]() {
        if (icon_svg.empty() || !renderCustomSvgIcon(icon_svg, 16.f, pal.text_primary)) {
          renderDshIcon(icon, 16.f, pal.text_primary);
        }
        el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
        nf.size = 14.f;
        nf.weight = 400;
        el::ui::TextProps tp{label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &nf;
        tp.maxLines = 1;
        tp.ellipsis = true;
        el::ui::Text(tp, el::Mod().growWeight(1.f));

        // 对齐原版：除固定常驻的「插件」外，悬停时右侧浮现 28×28 无底色取消固定按钮（14px 图标）
        if (is_hover && !unpin_panel_id.empty()) {
          el::ui::Key(0x554E504Eu, [&]() {
            renderDshTooltip(
                ctrl->tr(L"取消固定", L"Unpin from sidebar"),
                el::Placement::BelowEnd,
                [&]() {
                  renderRowInlineIconBtn(
                      28.f, DshIcon::PinFilled, 14.f, pal.text_muted, pal.text_primary,
                      [ctrl, pid = unpin_panel_id]() { ctrl->setSidebarPanelPinned(pid, false); });
                },
                {}, 500);
          });
        }
      });
}

// 静默滚动条追踪状态（对齐原版 SidebarRoot .quietBars：移入瞬显，移出停留 500ms 后 200ms 线性淡出；下拉展开时保持可见）
struct QuietBarTracker : std::enable_shared_from_this<QuietBarTracker> {
  bool visible = false;
  bool pointer_inside = false;
  double fade_start_ms = -1.0;
  int open_menus = 0;
  uint64_t leave_gen = 0;

  void showImmediate() {
    ++leave_gen;
    const bool changed = !visible || fade_start_ms >= 0.0;
    visible = true;
    fade_start_ms = -1.0;
    if (changed) el::requestCompose();
  }

  void scheduleHideIfOutside() {
    if (pointer_inside || open_menus > 0 || !visible) return;
    const uint64_t gen = ++leave_gen;
    std::weak_ptr<QuietBarTracker> weak = weak_from_this();
    el::postDelayed(0.5, [weak, gen]() {
      if (auto locked = weak.lock();
          locked && locked->leave_gen == gen && locked->visible &&
          !locked->pointer_inside && locked->open_menus <= 0) {
        locked->visible = false;
        locked->fade_start_ms = el::animationNowMs();
        el::requestCompose();
      }
    });
  }

  void onPointerEnter() {
    pointer_inside = true;
    showImmediate();
  }

  void onPointerLeave() {
    pointer_inside = false;
    scheduleHideIfOutside();
  }

  void onMenuVisibleChange(bool open) {
    open_menus = std::max(0, open_menus + (open ? 1 : -1));
    if (open) showImmediate();
    else scheduleHideIfOutside();
  }

  float currentOpacity(double now_ms) {
    if (visible) return 1.f;
    if (fade_start_ms < 0.0) return 0.f;
    const double elapsed = now_ms - fade_start_ms;
    if (elapsed >= 200.0) {
      fade_start_ms = -1.0;
      return 0.f;
    }
    el::requestCompose();
    return std::clamp(1.f - static_cast<float>(elapsed / 200.0), 0.f, 1.f);
  }
};

// 左侧底部账号菜单入口（对齐原版 AccountMenu：三项无分割线、动态设置快捷键、未登录态不拉满整栏）
void renderAccountMenuDropdown(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               const std::shared_ptr<QuietBarTracker>& quiet_bar,
                               const std::shared_ptr<HoverCardGroupState>& hc_group) {
  auto menu_open = el::ui::UseState(false);
  if (menu_open.get() && hc_group) hc_group->keepMenuAlive("nav-account");
  const auto& snap = ctrl->accountSnapshot();
  const bool signed_in = snap.signed_in;
  const std::wstring avatar_path = snap.local_avatar_path.wstring();
  const std::wstring settings_sc = formatShortcutDisplay(ctrl->config(), "workbench.toggleSettings");

  std::vector<el::ui::DropdownItem> items;
  items.reserve(3);
  items.push_back({L"settings", std::wstring(ctrl->tr(L"设置", L"Settings"))});
  items.push_back({L"contact", std::wstring(ctrl->tr(L"意见反馈", L"Feedback"))});
  if (signed_in) {
    items.push_back({L"sign_out", std::wstring(ctrl->tr(L"退出登录", L"Sign out"))});
  } else {
    items.push_back({L"sign_in", std::wstring(ctrl->tr(L"登录", L"Sign in"))});
  }

  el::ui::DropdownProps fdp;
  fdp.items = &items;
  fdp.placement = el::Placement::AboveStart;
  fdp.matchAnchorWidth = signed_in;
  fdp.minWidth = signed_in ? 196.f : 156.f;
  if (!signed_in) fdp.itemHeight = 40.f;
  fdp.onVisibleChange = [menu_open, quiet_bar, hc_group](bool open) mutable {
    menu_open.set(open);
    if (hc_group) hc_group->setMenuOpen("nav-account", open);
    if (quiet_bar) quiet_bar->onMenuVisibleChange(open);
  };
  fdp.itemSlot = [pal, signed_in, settings_sc](const el::ui::DropdownItem& item) {
    DshIcon ic = DshIcon::SettingsGear;
    if (item.key == L"contact") ic = DshIcon::PaperPlane;
    else if (item.key == L"sign_out") ic = DshIcon::LogOut;
    else if (item.key == L"sign_in") ic = DshIcon::UserOutline;

    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .fillMaxHeight()
            .padding(signed_in ? 8.f : 10.f, 0.f)
            .gapSize(signed_in ? 6.f : 8.f)
            .alignItems(el::Align::Center),
        [&]() {
          renderDshIcon(ic, 14.f, pal.text_secondary);
          el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
          mf.size = signed_in ? 13.f : 14.f;
          mf.lineHeight = signed_in ? 20.f : 22.f;
          el::ui::TextProps tp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          tp.fontSpec = &mf;
          el::ui::Text(tp, el::Mod().growWeight(1.f));

          if (item.key == L"settings" && !settings_sc.empty()) {
            el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
            kf.size = 11.5f;
            el::ui::TextProps kp{settings_sc, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            kp.fontSpec = &kf;
            el::ui::Text(kp);
          }
        });
  };
  fdp.onCommand = [ctrl](std::wstring cmd) {
    if (cmd == L"settings") {
      ctrl->setSettingsOpen(true);
      if (ctrl->accountSnapshot().signed_in) ctrl->refreshAccountDetails();
    } else if (cmd == L"contact") {
      ctrl->openPlatformWebPath("/");
    } else if (cmd == L"sign_in") {
      ctrl->openAccountSignInModal(true);
    } else if (cmd == L"sign_out") {
      ctrl->requestAccountSignOut();
    }
  };

  el::ui::Dropdown(
      fdp,
      [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(signed_in ? 44.f : 32.f)
                .padding(signed_in ? 6.f : 9.f, 0.f)
                .gapSize(8.f)
                .alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            el::Color(menu_open.get() ? pal.bg_hover : el::Color(0u)), pal.bg_hover, 12.f,
            el::Color(0u), 0.f, {}, [&]() {
              if (signed_in) {
                const std::wstring disp = ctrl->accountDisplayName();
                renderAccountAvatarBadge(avatar_path, 24.f, ctrl->isDarkTheme());
                el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                sf.size = 14.f;
                el::ui::TextProps tp{disp, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &sf;
                tp.ellipsis = true;
                tp.maxLines = 1;
                el::ui::Text(tp, el::Mod().growWeight(1.f));
              } else {
                renderDshIcon(DshIcon::MoreHorizontal, 14.f, pal.text_secondary);
                el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                sf.size = 14.f;
                el::ui::TextProps tp{ctrl->tr(L"更多", L"More"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &sf;
                tp.wrap = false;
                tp.maxLines = 1;
                tp.ellipsis = true;
                el::ui::Text(tp, el::Mod().growWeight(1.f));
              }
            });
      },
      el::Mod().fillMaxWidth());
}

// 顶部居中深色悬浮 Toast 表面绘制（对齐原版 Toast.module.css：明暗双主题统一深色胶囊 + lv3 投影）
struct FloatingToastVisual : el::VisualBase {
  el::Color bg;
  float radius = 16.f;
};

void drawFloatingToastSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const FloatingToastVisual*>(vp);
  const bool dark = el::Theme::current().dark();
  const el::Color black(0xFF000000u);
  cv.drawShadow(v.bounds, v.radius, 18.f, 0.f, 6.f, black.withAlpha(dark ? 0.34f : 0.16f));
  cv.drawShadow(v.bounds, v.radius, 4.f, 0.f, 1.5f, black.withAlpha(dark ? 0.14f : 0.06f));
  cv.fillRoundRect(v.bounds, v.radius, v.bg);
}

// 悬浮 Toast 进退场动画状态：按 cur.id 重播 -6px→0 160ms ease-out 滑入；减弱动效去除纵移仅保留 1000ms Smooth 淡出
struct FloatingToastAnimState {
  uint64_t active_id = 0;
  SidebarToastNotice shown{};
  double enter_start_ms = -1.0;
  double exit_start_ms = -1.0;
  bool exiting = false;
  bool mounted = false;
  bool tick_armed = false;
};

}  // namespace

void renderFloatingToastOverlay(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto& toast_opt = ctrl->sidebarToast();
  auto anim = el::ui::UseMemo<std::shared_ptr<FloatingToastAnimState>>(
      0x54535441u, []() { return std::make_shared<FloatingToastAnimState>(); });
  auto scheduled_id = el::ui::UseState<uint64_t>(0u);

  bool active = toast_opt.has_value();
  if (active) {
    const auto& cur = *toast_opt;
    const int64_t now_ms = nowEpochMs();
    if (now_ms >= cur.expires_ms) {
      ctrl->dismissSidebarToast();
      active = false;
    } else if (scheduled_id.peek() != cur.id) {
      scheduled_id.mutate() = cur.id;
      const double delay_s = std::max(0.05, static_cast<double>(cur.expires_ms - now_ms) / 1000.0);
      const uint64_t expected_id = cur.id;
      el::postDelayed(delay_s, [ctrl, expected_id]() {
        if (ctrl->sidebarToast().has_value() && ctrl->sidebarToast()->id == expected_id) {
          ctrl->dismissSidebarToast();
        }
      });
    }
  }

  const double now_anim = el::animationNowMs();
  if (active) {
    const auto& cur = *toast_opt;
    if (!anim->mounted || anim->exiting || anim->active_id != cur.id) {
      anim->active_id = cur.id;
      anim->shown = cur;
      anim->enter_start_ms = now_anim;
      anim->exit_start_ms = -1.0;
      anim->exiting = false;
      anim->mounted = true;
    } else {
      anim->shown = cur;
    }
  } else if (anim->mounted && !anim->exiting) {
    anim->exiting = true;
    anim->exit_start_ms = now_anim;
  }

  if (!anim->mounted || anim->shown.message.empty()) return;

  const bool reduced = el::isReducedMotion();
  float opacity = 1.f;
  float offset_y = 0.f;
  bool need_next_frame = false;

  if (anim->exiting) {
    const double elapsed = now_anim - anim->exit_start_ms;
    if (elapsed >= 1000.0) {
      anim->mounted = false;
      anim->exiting = false;
      anim->active_id = 0;
      return;
    }
    const float raw = static_cast<float>(std::clamp(elapsed / 1000.0, 0.0, 1.0));
    opacity = 1.f - el::ease(el::Easing::Smooth, raw);
    offset_y = 0.f;
    need_next_frame = true;
  } else if (!reduced) {
    const double elapsed = now_anim - anim->enter_start_ms;
    if (elapsed < 160.0) {
      const float raw = static_cast<float>(std::clamp(elapsed / 160.0, 0.0, 1.0));
      const float eased = el::ease(el::Easing::EaseOut, raw);
      opacity = eased;
      offset_y = -6.f * (1.f - eased);
      need_next_frame = true;
    }
  }

  if (need_next_frame && !anim->tick_armed) {
    anim->tick_armed = true;
    std::weak_ptr<FloatingToastAnimState> weak = anim;
    el::postDelayed(0.0, [weak]() {
      if (auto st = weak.lock()) {
        st->tick_armed = false;
        if (st->mounted) el::requestCompose();
      }
    });
  }

  const SidebarToastNotice& toast = anim->shown;

  // 明暗双主题统一深色悬浮底（--dsw-alias-toast-bg: #353638 light / #43454A dark）
  auto vis = std::make_shared<FloatingToastVisual>();
  vis->bg = ctrl->isDarkTheme() ? el::Color(0xFF43454Au) : el::Color(0xFF353638u);
  vis->radius = 16.f;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Message;
  spec.layout = el::LayoutKind::Row;
  spec.visual = vis;
  spec.draw = drawFloatingToastSurface;
  spec.inert = anim->exiting;
  spec.hitTestable = !anim->exiting &&
                     (!toast.undo_archive_session_id.empty() || toast.show_filter_archived ||
                      !toast.action_label.empty());

  el::OverlaySpec os;
  os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZMessage));
  os.placement = el::Placement::TopCenter;
  os.margin = 44.f;  // 紧贴 40px 标题栏下方居中悬浮，不遮挡标题栏且不挤压侧栏
  os.modal = false;
  os.dismissOnOutsideClick = false;

  el::Modifier mod = el::Mod()
                         .padding(16.f, 12.f)
                         .gapSize(toast.undo_archive_session_id.empty() ? 10.f : 4.f)
                         .alignItems(el::Align::Center)
                         .maxSize(640.f, 120.f);
  if (opacity < 0.999f) mod.opacity(opacity);
  if (std::fabs(offset_y) > 0.01f) mod.translate(0.f, offset_y);

  el::ui::Key(anim->active_id + 1u, [&]() {
    el::EmitOverlay(os, spec, std::move(mod), [&]() {
      if (toast.tone == ToastTone::Warning) {
        renderVecIcon(L"warning", 16.f, pal.warning);
      } else if (toast.tone == ToastTone::Success) {
        renderVecIcon(L"check-circle", 16.f, pal.success);
      }

      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
      tf.size = 14.f;
      tf.lineHeight = 22.f;
      tf.weight = 400;
      el::ui::TextProps tp{toast.message, el::Tk::kFontBase, el::Tk::kTooltipText};
      tp.fontSpec = &tf;
      tp.maxLines = 2;
      el::ui::Text(tp);

      // 对齐原版 Toast.tsx：归档通知采用中性无图标胶囊，文案拼接「会话已归档，可 [撤销] 或 [筛选已归档会话]」，双操作同为 #7AAAFF
      const el::TokenId action_tok = hoverCardActionToken();
      if (!toast.undo_archive_session_id.empty()) {
        el::ui::Row(
            el::Mod().cursorShape(el::CursorShape::Hand).padding(2.f, 0.f),
            [ctrl, sid = toast.undo_archive_session_id](el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->undoArchiveSession(sid);
                ev.stop();
                return true;
              }
              return false;
            },
            [&]() {
              el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
              af.size = 14.f;
              af.lineHeight = 22.f;
              af.weight = 500;
              el::ui::TextProps up{ctrl->tr(L"撤销", L"Undo"), el::Tk::kFontBase, action_tok};
              up.fontSpec = &af;
              el::ui::Text(up);
            });
      }

      if (toast.show_filter_archived) {
        if (!toast.undo_archive_session_id.empty()) {
          el::ui::TextProps sep{ctrl->tr(L"或", L"or"), el::Tk::kFontBase, el::Tk::kTooltipText};
          sep.fontSpec = &tf;
          el::ui::Text(sep);
        }
        el::ui::Row(
            el::Mod().cursorShape(el::CursorShape::Hand).padding(2.f, 0.f),
            [ctrl](el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->setSessionFilterMode(SessionFilterMode::Archived);
                ctrl->dismissSidebarToast();
                ev.stop();
                return true;
              }
              return false;
            },
            [&]() {
              el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
              af.size = 14.f;
              af.weight = 500;
              el::ui::TextProps fp{ctrl->tr(L"筛选已归档会话", L"Filter archived"),
                                   el::Tk::kFontBase, action_tok};
              fp.fontSpec = &af;
              el::ui::Text(fp);
            });
      }

      if (!toast.action_label.empty() &&
          (toast.action_callback || (!toast.action_plugin_id.empty() && !toast.action_id.empty()))) {
        el::ui::Row(
            el::Mod().cursorShape(el::CursorShape::Hand).padding(4.f, 0.f),
            [ctrl,
             cb = toast.action_callback,
             pid = toast.action_plugin_id,
             aid = toast.action_id,
             payload = toast.action_payload](el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->dismissSidebarToast();
                if (cb) {
                  cb();
                } else {
                  ctrl->uiPluginHost().dispatchSlotAction(pid, "toast", aid, payload);
                }
                ev.stop();
                return true;
              }
              return false;
            },
            [&]() {
              el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
              af.size = 14.f;
              af.lineHeight = 22.f;
              af.weight = 500;
              el::ui::TextProps ap{toast.action_label, el::Tk::kFontBase, action_tok};
              ap.fontSpec = &af;
              el::ui::Text(ap);
            });
      }
    });
  });
}

void renderSidebar(const std::shared_ptr<AppController>& ctrl, el::State<double> last_drag_click) {
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  auto new_sess_hover = el::ui::UseState(false);
  auto new_sess_key_anim = el::ui::UseMemo<std::shared_ptr<SmoothTransition>>(
      2u, []() { return std::make_shared<SmoothTransition>(); });
  auto quiet_bar = el::ui::UseMemo<std::shared_ptr<QuietBarTracker>>(
      1u, []() { return std::make_shared<QuietBarTracker>(); });
  auto handoff = el::ui::UseMemo<std::shared_ptr<SidebarScrollHandoff>>(
      3u, []() { return std::make_shared<SidebarScrollHandoff>(); });
  auto hc_group = el::ui::UseMemo<std::shared_ptr<HoverCardGroupState>>(
      5u, []() { return std::make_shared<HoverCardGroupState>(); });
  auto nav_node = el::ui::UseState<el::NodeRef>(el::NodeRef{});
  hc_group->beginFrame();

  // nav_clip 使用 LayoutKind::Scroll，内部 nav_node 始终以无界高度测量，任何状态下均可准确采样自然高度
  if (nav_node.peek().valid()) {
    el::Rect nr{};
    if (el::nodeRect(nav_node.peek(), &nr) && nr.h > 1.f) {
      handoff->nav_height = nr.h;
    }
  }
  const float nav_limit = handoff->list_measured
                              ? std::clamp(handoff->max_nav_offset, 0.f, handoff->nav_height)
                              : handoff->nav_height;
  handoff->nav_offset = std::clamp(handoff->nav_offset, 0.f, nav_limit);
  const float nav_offset = handoff->nav_offset;
  const float new_key_t = stepSmoothTransition(new_sess_key_anim, new_sess_hover.get() ? 1.f : 0.f, 150.0);
  const float bar_opacity = quiet_bar->currentOpacity(el::animationNowMs());
  const std::wstring new_sess_shortcut = formatShortcutDisplay(ctrl->config(), "session.new");

  el::ui::Column(
      el::Mod()
          .fixedWidth(ctrl->sidebarWidth())
          .fillMaxHeight()
          .background(pal.bg_sidebar)
          .padding(8.f, 0.f, 8.f, 6.f)
          .gapSize(4.f),
      [quiet_bar](el::Event& ev) {
        if (ev.type == el::EventType::PointerEnter) {
          quiet_bar->onPointerEnter();
          return false;
        }
        if (ev.type == el::EventType::PointerLeave) {
          quiet_bar->onPointerLeave();
          return false;
        }
        return false;
      },
      [&]() {
        // 1) 顶部品牌标识行（Windows 40px 高，点击直接新建会话）
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(40.f)
                .padding(8.f, 0.f)
                .alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            [ctrl, last_drag_click](el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->createNewSession();
                return true;
              }
              return handleTitleBarDragOrMaximize(last_drag_click, ev);
            },
            [&]() { renderBrandWordmark(20.f, pal.text_primary, pal.bg_sidebar); });

        // 2) 38px 抬起圆角胶囊按钮行：「新会话」+ 可选「DeepSeek 会话导入」图标按钮
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(4.f, 2.f, 4.f, 6.f).gapSize(6.f).alignItems(el::Align::Center),
            [&]() {
              const bool hot = new_sess_hover.get();
              const el::Color btn_bg = hot ? pal.bg_elevated_btn_hover : pal.bg_elevated_btn;
              el::ui::Stack(
                  el::Mod()
                      .growWeight(1.f)
                      .fixedHeight(38.f)
                      .background(btn_bg)
                      .border(pal.border_card, 0.5f)
                      .radius(12.f)
                      .clipContent()
                      .cursorShape(el::CursorShape::Hand),
                  [ctrl, new_sess_hover](el::Event& ev) mutable {
                    if (ev.type == el::EventType::PointerEnter) new_sess_hover.set(true);
                    else if (ev.type == el::EventType::PointerLeave) new_sess_hover.set(false);
                    else if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                      ctrl->createNewSession();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    // 绝对视觉居中：图标 + 标题始终居于按钮中心，窄侧栏悬停时由右侧渐隐遮罩平滑让位快捷键
                    el::ui::Row(
                        el::Mod()
                            .fillMaxSize()
                            .padding(12.f, 0.f)
                            .gapSize(6.f)
                            .alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center),
                        [&]() {
                          renderDshIcon(DshIcon::NewChat, 14.f, pal.text_primary);
                          el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                          bf.size = 14.f;
                          bf.weight = 500;
                          bf.lineHeight = 22.f;
                          el::ui::TextProps bt{ctrl->tr(L"新会话", L"New Session"), el::Tk::kFontBase,
                                               el::Tk::kColorTextPrimary};
                          bt.fontSpec = &bf;
                          bt.wrap = false;
                          bt.maxLines = 1;
                          el::ui::Text(bt);
                        });

                    if (new_key_t > 0.02f && !new_sess_shortcut.empty()) {
                      el::ui::Row(
                          el::Mod()
                              .fillMaxSize()
                              .padding(0.f, 0.f, 12.f, 0.f)
                              .justifyContent(el::Justify::End)
                              .alignItems(el::Align::Center)
                              .opacity(new_key_t),
                          [&]() {
                            // 左侧 16px 水平渐隐遮罩 + 实心承托底，防止窄侧栏时文字与快捷键重叠
                            el::ui::PaintBoxProps mask_pb;
                            mask_pb.paint = [btn_bg](el::Canvas& cv, const el::Rect& r) {
                              cv.fillRectGradient(
                                  r, el::LinearGradient::horizontal(r, btn_bg.withAlpha(0.f), btn_bg));
                            };
                            el::ui::PaintBox(mask_pb, el::Mod().fixedWidth(16.f).fillMaxHeight());
                            el::ui::Row(
                                el::Mod().fillMaxHeight().background(btn_bg).alignItems(el::Align::Center),
                                [&]() { renderShortcutKeycap(new_sess_shortcut, false); });
                          });
                    }
                  });

              if (ctrl->pluginManager().isActive("deepseek-chat-import")) {
                el::ui::Key(0x494D5042u, [&]() {
                  static constexpr std::string_view kUploadSvg =
                      R"(<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">)"
                      R"(<path d="M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4"/>)"
                      R"(<polyline points="17 8 12 3 7 8"/><line x1="12" x2="12" y1="3" y2="15"/></svg>)";
                  renderDshTooltip(
                      ctrl->tr(L"导入 DeepSeek 官网对话", L"Import DeepSeek chats"),
                      el::Placement::BelowCenter,
                      [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod()
                                .fixedWidth(38.f)
                                .fixedHeight(38.f)
                                .alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center)
                                .cursorShape(el::CursorShape::Hand),
                            pal.bg_elevated_btn, pal.bg_elevated_btn_hover, 12.f, pal.border_card, 1.f,
                            [ctrl](el::Event& ev) {
                              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                ctrl->uiPluginHost().openChatImportModal();
                                ev.stop();
                                return true;
                              }
                              return false;
                            },
                            [&]() {
                              el::ui::PaintBoxProps upb;
                              const el::Color ic_col = pal.text_primary;
                              upb.paint = [ic_col](el::Canvas& cv, const el::Rect& r) {
                                static el::SvgDocument doc = []() {
                                  el::SvgDocument d;
                                  el::SvgDocument::parse(kUploadSvg, &d);
                                  return d;
                                }();
                                doc.paint(cv, r, ic_col, true);
                              };
                              el::ui::PaintBox(upb, el::Mod().fixedWidth(15.5f).fixedHeight(15.5f));
                            });
                      },
                      {}, 350);
                });
              }
            });

        // 3+4) 共享滚动交接区（对齐原版 scroll-handoff.ts：同步切分滚轮像素给顶部导航区和下方列表，跨边界零丢帧）
        el::ui::Column(
            el::Mod().fillMaxWidth().growWeight(1.f).clipContent(),
            [handoff](el::Event& ev) {
              if (ev.type != el::EventType::Wheel) return false;
              return handoff->scrollSplit(-ev.wheel * 48.f);
            },
            [&]() {
              el::EmitSpec nav_clip_spec;
              nav_clip_spec.kind = el::ComponentKind::Box;
              nav_clip_spec.layout = el::LayoutKind::Scroll;
              nav_clip_spec.scroll.axis = el::Orientation::Vertical;
              nav_clip_spec.scroll.offset = 0.f;  // 受控锁定 0 偏移，禁止内核滚轮私自滚动导航裁剪壳
              nav_clip_spec.scroll.showBar = false;
              nav_clip_spec.hitTestable = false;

              el::Modifier nav_clip = el::Mod().fillMaxWidth().clipContent();
              if (handoff->nav_height > 1.f && nav_offset > 0.5f) {
                nav_clip.fixedHeight(std::max(0.f, handoff->nav_height - nav_offset));
              }
              el::Emit(nav_clip_spec, std::move(nav_clip), [&]() {
                el::Modifier inner_nav = el::Mod().fillMaxWidth().padding(0.f, 2.f, 0.f, 6.f).gapSize(2.f);
                if (nav_offset > 0.5f) inner_nav.translate(0.f, -nav_offset);
                nav_node.mutate() = el::ui::Column(inner_nav, [&]() {
                  // 「插件」入口固定常驻，不提供取消固定
                  el::ui::Key(0x4E415601u, [&]() {
                    renderSidebarNavRow(ctrl, pal, DshIcon::Puzzle, ctrl->tr(L"插件", L"Plugins"),
                                        ctrl->activePage() == MainPage::Plugins,
                                        [ctrl]() { ctrl->setActivePage(MainPage::Plugins); });
                  });

                  const bool sched_pinned = ctrl->isSidebarPanelPinned("automations");
                  if (sched_pinned) {
                    el::ui::Key(0x4E415602u, [&]() {
                      renderSidebarNavRow(ctrl, pal, DshIcon::CalendarClock,
                                          ctrl->tr(L"自动化任务", L"Automation tasks"),
                                          ctrl->activePage() == MainPage::Schedules,
                                          [ctrl]() { ctrl->setActivePage(MainPage::Schedules); },
                                          "automations");
                    });
                  }

                  const auto plugin_navs = ctrl->uiPluginHost().activeNavPages();
                  for (const auto& pnav : plugin_navs) {
                    const std::string pin_key = "plugin:" + pnav.page_id;
                    if (!ctrl->isSidebarPanelPinned(pin_key, pnav.default_pinned)) continue;
                    const bool active = (ctrl->activePage() == MainPage::PluginPage &&
                                         ctrl->activePluginPageId() == pnav.page_id);
                    el::ui::Key(fnv1a64("pnav:" + pnav.page_id), [&]() {
                      renderSidebarNavRow(
                          ctrl, pal, pnav.icon,
                          ctrl->isEnglish() ? std::wstring_view(pnav.title_en) : std::wstring_view(pnav.title_zh),
                          active,
                          [ctrl, pid = pnav.page_id]() { ctrl->navigateMainPage(MainPage::PluginPage, pid); },
                          pin_key, pnav.icon_svg);
                    });
                  }

                  // 「更多」下拉菜单：按值捕获项元数据，固定 288px 宽对齐原版 .moreMenu，并保留 SSH/Dock 扩展入口
                  struct MoreItemMeta {
                    DshIcon icon = DshIcon::Puzzle;
                    std::string repin_panel_id;
                    std::string icon_svg;
                  };
                  std::vector<el::ui::DropdownItem> more_items;
                  auto more_meta = std::make_shared<std::unordered_map<std::wstring, MoreItemMeta>>();

                  bool has_unpinned_section = false;
                  if (!sched_pinned) {
                    more_items.push_back({L"unpinned:automations",
                                          std::wstring(ctrl->tr(L"自动化任务", L"Automation tasks"))});
                    (*more_meta)[L"unpinned:automations"] = {DshIcon::CalendarClock, "automations", {}};
                    has_unpinned_section = true;
                  }
                  for (const auto& pnav : plugin_navs) {
                    const std::string pin_key = "plugin:" + pnav.page_id;
                    if (ctrl->isSidebarPanelPinned(pin_key, pnav.default_pinned)) continue;
                    const std::wstring wkey = L"unpinned_plugin:" + utf::utf8ToWide(pnav.page_id);
                    more_items.push_back({wkey, ctrl->isEnglish() ? pnav.title_en : pnav.title_zh});
                    (*more_meta)[wkey] = {pnav.icon, pin_key, pnav.icon_svg};
                    has_unpinned_section = true;
                  }

                  more_items.push_back({L"browse_plugins",
                                        std::wstring(ctrl->tr(L"浏览更多插件", L"Browse more plugins")),
                                        {}, false, has_unpinned_section});
                  (*more_meta)[L"browse_plugins"] = {DshIcon::Puzzle, {}};

                  more_items.push_back({L"create_plugin",
                                        std::wstring(ctrl->tr(L"创建你的插件", L"Create your plugin"))});
                  (*more_meta)[L"create_plugin"] = {DshIcon::PlusThin, {}};

                  // 保留的 DSH-N 快捷扩展入口（以分隔线与原版插件区清晰区分）
                  more_items.push_back({L"ssh_hosts",
                                        std::wstring(ctrl->tr(L"管理 SSH 远程主机", L"Manage SSH remote hosts")),
                                        {}, false, true});
                  (*more_meta)[L"ssh_hosts"] = {DshIcon::TerminalPrompt, {}};

                  for (const auto& dtab : ctrl->uiPluginHost().activeDockTabs()) {
                    const std::wstring dk = L"dock:" + dtab.kind;
                    more_items.push_back({dk, ctrl->isEnglish() ? dtab.title_en : dtab.title_zh});
                    (*more_meta)[dk] = {DshIcon::AppsAdd, {}};
                  }

                  auto more_open = el::ui::UseState(false);
                  if (more_open.get()) hc_group->keepMenuAlive("nav-more");
                  el::ui::DropdownProps more_dp;
                  more_dp.items = &more_items;
                  more_dp.placement = el::Placement::BelowStart;
                  more_dp.matchAnchorWidth = false;
                  more_dp.minWidth = 288.f;
                  more_dp.onVisibleChange = [quiet_bar, more_open, hc_group](bool open) mutable {
                    more_open.set(open);
                    hc_group->setMenuOpen("nav-more", open);
                    quiet_bar->onMenuVisibleChange(open);
                  };
                  more_dp.itemSlot = [ctrl, pal, more_meta](const el::ui::DropdownItem& item) {
                    el::ui::Key(fnv1a64("more_row:" + utf::wideToUtf8(item.key)), [&]() {
                      DshIcon ic = DshIcon::Puzzle;
                      std::string repin_id;
                      std::string ic_svg;
                      if (auto it = more_meta->find(item.key); it != more_meta->end()) {
                        ic = it->second.icon;
                        repin_id = it->second.repin_panel_id;
                        ic_svg = it->second.icon_svg;
                      }
                      el::ui::Row(
                          el::Mod()
                              .fillMaxWidth()
                              .fillMaxHeight()
                              .padding(8.f, 0.f)
                              .gapSize(6.f)
                              .alignItems(el::Align::Center),
                          [&]() {
                            if (ic_svg.empty() || !renderCustomSvgIcon(ic_svg, 14.5f, pal.text_secondary)) {
                              renderDshIcon(ic, 14.5f, pal.text_secondary);
                            }
                            el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                            mf.size = 13.f;
                            el::ui::TextProps tp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                            tp.fontSpec = &mf;
                            tp.wrap = false;
                            tp.ellipsis = true;
                            tp.maxLines = 1;
                            el::ui::Text(tp, el::Mod().growWeight(1.f));

                            if (!repin_id.empty()) {
                              el::ui::Key(0x524550494Eu, [&]() {
                                renderDshTooltip(
                                    ctrl->tr(L"固定到左侧栏", L"Pin to sidebar"),
                                    el::Placement::BelowEnd,
                                    [&]() {
                                      renderRowInlineIconBtn(
                                          22.f, DshIcon::PinOutline, 13.f, pal.text_tertiary, pal.text_primary,
                                          [ctrl, repin_id]() { ctrl->setSidebarPanelPinned(repin_id, true); });
                                    },
                                    {}, 400);
                              });
                            }
                          });
                    });
                  };
                  more_dp.onCommand = [ctrl](std::wstring cmd) {
                    if (cmd == L"unpinned:automations") ctrl->setActivePage(MainPage::Schedules);
                    else if (cmd.starts_with(L"unpinned_plugin:")) {
                      ctrl->navigateMainPage(MainPage::PluginPage, utf::wideToUtf8(cmd.substr(16)));
                    } else if (cmd == L"browse_plugins") ctrl->openPluginsPage();
                    else if (cmd == L"create_plugin") ctrl->startCreatePluginDraft();
                    else if (cmd == L"ssh_hosts") ctrl->openSettings(SettingsSection::Ssh);
                    else if (cmd.starts_with(L"dock:")) ctrl->openDockTab(cmd.substr(5));
                  };
                  el::ui::Dropdown(
                      more_dp,
                      [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod()
                                .fillMaxWidth()
                                .fixedHeight(32.f)
                                .padding(9.f, 0.f)
                                .gapSize(6.f)
                                .alignItems(el::Align::Center)
                                .cursorShape(el::CursorShape::Hand),
                            more_open.get() ? pal.bg_hover : el::Color(0u), pal.bg_hover, 12.f,
                            el::Color(0u), 0.f, {}, [&]() {
                              renderDshIcon(DshIcon::AppsAdd, 16.f, pal.text_primary);
                              el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                              nf.size = 14.f;
                              el::ui::TextProps tp{ctrl->tr(L"更多", L"More"), el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                              tp.fontSpec = &nf;
                              el::ui::Text(tp, el::Mod().growWeight(1.f));
                            });
                      },
                      el::Mod().fillMaxWidth());
                });
              });

              // 工作区与会话区（含联动搜索条、3 组视图选项、工作区树/单列表、+5 水位线、行动画与拖拽幽灵预览）
              renderSidebarWorkspaceTree(ctrl, pal, bar_opacity, handoff, hc_group);
              handoff->laid_out_nav_offset =
                  (handoff->nav_height > 1.f && nav_offset > 0.5f)
                      ? std::min(nav_offset, handoff->nav_height)
                      : 0.f;
            });

        // 5) 账号站内公告与底部账号入口 + 更新状态胶囊（264px 窄侧栏下账号项弹性省略、胶囊不换行挤压）
        renderAccountNotificationsStack(ctrl, pal);
        el::ui::Row(
            el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center),
            [&]() {
              el::ui::Box(el::Mod().growWeight(1.f).minSize(0.f, 0.f).clipContent(), [&]() {
                renderAccountMenuDropdown(ctrl, pal, quiet_bar, hc_group);
              });
              renderDesktopUpdateIndicator(ctrl, pal);
            });
        hc_group->endFrame();
      });
}

}  // namespace dsh::ui
