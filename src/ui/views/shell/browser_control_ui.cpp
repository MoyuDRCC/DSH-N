#include "ui/views/shell/browser_control_ui.h"

#include "el/ui.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <chrono>
#include <string>

namespace dsh::ui {

namespace {

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

el::Color accentCobalt() noexcept {
  return el::Color::rgb(0x6BA9FAu);
}

el::Color accentAmber() noexcept {
  return el::Color::rgb(0xF59E0Bu);
}

el::Color accentDanger() noexcept {
  return el::Color::rgb(0xEF4444u);
}

// 轻量药丸按钮：基于 renderHoverSurface 实现零额外 Hook 的平滑悬停态与点击反馈
void renderMiniPillBtn(const std::wstring& label,
                       DshIcon icon,
                       el::Color fg,
                       el::Color rest_bg,
                       el::Color hover_bg,
                       el::Color border_col,
                       std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(20.f)
          .padding(6.f, 0.f)
          .gapSize(4.f)
          .alignItems(el::Align::Center)
          .cursorShape(el::CursorShape::Hand),
      rest_bg, hover_bg, 10.f, border_col, 1.f, el::ui::makeClickHandler(std::move(on_click)),
      [&]() {
        renderDshIcon(icon, 10.5f, fg);
        if (!label.empty()) {
          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
          tf.size = 11.f;
          tf.weight = 500;
          el::ui::TextProps tp{label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          tp.fontSpec = &tf;
          tp.wrap = false;
          el::ui::Text(tp);
        }
      });
}

// 在所有归属页签中找出当前会话处于活跃视觉操控或最近使用的浏览器页签
struct ActiveSessionBrowserHit {
  std::wstring content_id;
  std::shared_ptr<BrowserVisualState> visual;
  plugin::visual::PresencePhase phase;
};

ActiveSessionBrowserHit findActiveSessionBrowser(AppController& ctrl, std::string_view sid) {
  ActiveSessionBrowserHit best;
  const int64_t now = steadyNowMs();
  const bool animated = !el::isReducedMotion();
  auto list = ctrl.dockState().listSessionBrowsers(sid);
  for (const auto& ref : list) {
    if (!ref.state) continue;
    if (best.content_id.empty() && ref.active) {
      best.content_id = ref.content_id;
      best.visual = ref.state->visual_state;
    }
    if (!ref.state->visual_state) continue;
    const auto ph = ref.state->visual_state->border_presence.peek(now, animated);
    if (ph.stage != plugin::visual::PresenceStage::Gone) {
      if (best.phase.stage == plugin::visual::PresenceStage::Gone ||
          ph.stage == plugin::visual::PresenceStage::Shown || ref.active) {
        best.content_id = ref.content_id;
        best.visual = ref.state->visual_state;
        best.phase = ph;
      }
    }
  }
  if (best.content_id.empty() && !list.empty()) {
    best.content_id = list.front().content_id;
    if (list.front().state) best.visual = list.front().state->visual_state;
  }
  return best;
}

}  // namespace

void renderBrowserToolbarControlBar(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    std::string_view owner_session_id,
                                    const std::shared_ptr<BrowserVisualState>& visual_state,
                                    bool compact) {
  // 无条件持有节流绘制钩子，避免徽章显隐切换时触发 elcpp Hook 顺序错位
  auto badge_tick = usePaintTick();
  if (!ctrl) return;
  const auto bridge = ctrl->uiPluginHost().dockBrowserBridge();
  const std::string sid =
      owner_session_id.empty() ? ctrl->dockState().currentSessionKey() : std::string(owner_session_id);
  const plugin::BrowserControlState cs = bridge ? bridge->queryControlState(sid) : plugin::BrowserControlState{};
  const bool has_ctrl_state = cs.paused || cs.manual_takeover || cs.emergency_stopped;

  const int64_t now = steadyNowMs();
  const bool animated = !el::isReducedMotion();
  plugin::visual::PresencePhase phase;
  if (visual_state) {
    // DComp 模式下由视口叠层推进状态机，顶栏仅只读 peek；HWND 模式或无视口叠层时由顶栏推进淡出归零
    phase = compact ? visual_state->border_presence.peek(now, animated)
                    : visual_state->border_presence.evaluate(now, animated);
  }
  if (!has_ctrl_state && phase.stage == plugin::visual::PresenceStage::Gone) {
    if (visual_state) visual_state->toolbar_badge_mounted = false;
    return;
  }
  if (visual_state) visual_state->toolbar_badge_mounted = true;

  const bool en = ctrl->isEnglish();
  const bool active = has_ctrl_state || (phase.stage == plugin::visual::PresenceStage::Shown);
  const float alpha = has_ctrl_state ? 1.f : phase.opacity;
  const el::Color tone = cs.emergency_stopped ? accentDanger()
                       : ((cs.manual_takeover || cs.paused) ? accentAmber() : accentCobalt());

  el::ui::Stack(el::Mod(), [&]() {
    el::ui::Row(
        el::Mod()
            .fixedHeight(24.f)
            .padding(7.f, 0.f)
            .gapSize(5.f)
            .radius(12.f)
            .background(tone.withAlpha((active ? 0.14f : 0.08f) * alpha))
            .border(tone.withAlpha((active ? 0.44f : 0.24f) * alpha), 1.f)
            .alignItems(el::Align::Center),
        [&]() {
          renderStatusPulseDot(6.f, tone.withAlpha(alpha), active && !cs.emergency_stopped);

        std::wstring label;
        if (cs.emergency_stopped) {
          label = en ? L"Stopped" : L"已急停";
        } else if (cs.manual_takeover) {
          label = en ? L"Takeover" : L"人工接管中";
        } else if (cs.paused) {
          label = en ? L"Paused" : L"已暂停";
        } else if (compact) {
          label = L"AI";
        } else {
          label = en ? L"AI Control" : L"AI 操控中";
          if (visual_state && active && visual_state->status_until_ms > now && !visual_state->status_label.empty()) {
            label = formatBrowserActionSummary(*visual_state, en);
            if (label.size() > 16) label = label.substr(0, 15) + L"…";
          }
        }
        el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
        tf.size = 11.f;
        tf.weight = 600;
        el::ui::TextProps tp{label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &tf;
        tp.maxLines = 1;
        tp.ellipsis = true;
        el::ui::Text(tp, el::Mod().maxSize(compact && !has_ctrl_state ? 26.f : 120.f, 18.f));

        if (!bridge) return;
        const el::Color subtle_bg = pal.bg_surface.withAlpha(0.75f);
        const el::Color subtle_hover = pal.bg_hover;

        if (cs.emergency_stopped) {
          el::ui::Key(0x4252435401ULL, [&]() {
            renderMiniPillBtn(en ? L"Resume" : L"恢复", DshIcon::PlayTriangle, tone,
                              subtle_bg, subtle_hover, tone.withAlpha(0.45f),
                              [bridge, sid]() { bridge->setSessionPaused(sid, false); });
          });
        } else if (cs.manual_takeover) {
          el::ui::Key(0x4252435402ULL, [&]() {
            renderMiniPillBtn(en ? L"Resume AI" : L"继续操控", DshIcon::PlayTriangle, tone,
                              subtle_bg, subtle_hover, tone.withAlpha(0.50f),
                              [bridge, sid]() { bridge->setSessionTakeover(sid, false); });
          });
          el::ui::Key(0x4252435403ULL, [&]() {
            renderMiniPillBtn(L"", DshIcon::StopSquare, accentDanger(),
                              subtle_bg, accentDanger().withAlpha(0.16f), accentDanger().withAlpha(0.45f),
                              [bridge, sid]() { bridge->requestSessionStop(sid); });
          });
        } else if (cs.paused) {
          el::ui::Key(0x4252435404ULL, [&]() {
            renderMiniPillBtn(en ? L"Resume" : L"继续", DshIcon::PlayTriangle, tone,
                              subtle_bg, subtle_hover, tone.withAlpha(0.50f),
                              [bridge, sid]() { bridge->setSessionPaused(sid, false); });
          });
          el::ui::Key(0x4252435405ULL, [&]() {
            renderMiniPillBtn(en ? L"Takeover" : L"接管", DshIcon::UserOutline, pal.text_primary,
                              subtle_bg, subtle_hover, pal.border_hairline,
                              [bridge, sid]() { bridge->setSessionTakeover(sid, true); });
          });
          el::ui::Key(0x4252435406ULL, [&]() {
            renderMiniPillBtn(L"", DshIcon::StopSquare, accentDanger(),
                              subtle_bg, accentDanger().withAlpha(0.16f), accentDanger().withAlpha(0.45f),
                              [bridge, sid]() { bridge->requestSessionStop(sid); });
          });
        } else {
          // 正常 AI 操控态：提供一键暂停、人工接管与急停按钮
          el::ui::Key(0x4252435407ULL, [&]() {
            renderMiniPillBtn(L"", DshIcon::PauseBars, pal.text_primary,
                              subtle_bg, subtle_hover, pal.border_hairline,
                              [bridge, sid]() { bridge->setSessionPaused(sid, true); });
          });
          el::ui::Key(0x4252435408ULL, [&]() {
            renderMiniPillBtn(en ? L"Takeover" : L"接管", DshIcon::UserOutline, pal.text_primary,
                              subtle_bg, subtle_hover, pal.border_hairline,
                              [bridge, sid]() { bridge->setSessionTakeover(sid, true); });
          });
          el::ui::Key(0x4252435409ULL, [&]() {
            renderMiniPillBtn(L"", DshIcon::StopSquare, accentDanger(),
                              subtle_bg, accentDanger().withAlpha(0.16f), accentDanger().withAlpha(0.45f),
                              [bridge, sid]() { bridge->requestSessionStop(sid); });
          });
        }
        });
    // 非零 2x2 透明哨兵置于 Stack 内（不撑大容器且满足 elcpp paintNodeRec 非零尺寸判定），驱动 HWND 模式淡出归零
    if (!compact && !has_ctrl_state && visual_state) {
      el::ui::PaintBoxProps watcher;
      watcher.paint = [st = visual_state, badge_tick](el::Canvas&, const el::Rect& rr) {
        const auto p = st->border_presence.evaluate(steadyNowMs(), !el::isReducedMotion());
        if (p.stage == plugin::visual::PresenceStage::Gone) {
          if (st->toolbar_badge_mounted) {
            st->toolbar_badge_mounted = false;
            el::requestCompose();
          }
        } else if (p.stage == plugin::visual::PresenceStage::Fading) {
          schedulePaintTick(badge_tick, rr, 0.f, 1.0 / 20.0);
        } else {
          schedulePaintTick(badge_tick, rr, 0.f, 0.4);
        }
      };
      el::ui::PaintBox(watcher, el::Mod().fixedWidth(2.f).fixedHeight(2.f));
    }
  });
}

void renderCollapsedBrowserMiniPill(const std::shared_ptr<AppController>& ctrl,
                                    const DshPalette& pal,
                                    bool visible) {
  // 无条件持有节流绘制钩子，保证与外层 Key 槽位稳定一致
  auto pill_tick = usePaintTick();
  if (!visible || !ctrl) return;
  const std::string sid = ctrl->dockState().currentSessionKey();
  const auto bridge = ctrl->uiPluginHost().dockBrowserBridge();
  const plugin::BrowserControlState cs = bridge ? bridge->queryControlState(sid) : plugin::BrowserControlState{};
  const bool has_ctrl_state = cs.paused || cs.manual_takeover || cs.emergency_stopped;

  const ActiveSessionBrowserHit hit = findActiveSessionBrowser(*ctrl, sid);
  const bool vis_live = (hit.phase.stage != plugin::visual::PresenceStage::Gone);
  if (!has_ctrl_state && !vis_live) return;

  const bool en = ctrl->isEnglish();
  const int64_t now = steadyNowMs();
  const float alpha = has_ctrl_state ? 1.f : hit.phase.opacity;
  const el::Color tone = cs.emergency_stopped ? accentDanger()
                       : ((cs.manual_takeover || cs.paused) ? accentAmber() : accentCobalt());

  std::wstring summary;
  if (cs.emergency_stopped) {
    summary = en ? L"Browser · Stopped" : L"浏览器 · 已急停";
  } else if (cs.manual_takeover) {
    summary = en ? L"Browser · Manual takeover" : L"浏览器 · 人工接管中";
  } else if (cs.paused) {
    summary = en ? L"Browser · Paused" : L"浏览器 · 已暂停";
  } else if (hit.visual && hit.visual->status_until_ms > now && !hit.visual->status_label.empty()) {
    summary = (en ? L"Browser · " : L"浏览器 · ") + formatBrowserActionSummary(*hit.visual, en);
  } else {
    summary = en ? L"Browser · AI running" : L"浏览器 · AI 操控中";
  }

  // 外层穿透定位容器锚定在聊天画布右下角（避开底部输入框）
  el::EmitSpec wrap;
  wrap.kind = el::ComponentKind::Box;
  wrap.layout = el::LayoutKind::Row;
  wrap.hitTestable = false;
  el::Emit(wrap,
           el::Mod()
               .fillMaxSize()
               .padding(0.f, 0.f, 18.f, 92.f)
               .justifyContent(el::Justify::End)
               .alignItems(el::Align::End),
           [&]() {
             el::ui::Stack(el::Mod(), [&]() {
               el::ui::Row(
                   el::Mod()
                       .fixedHeight(34.f)
                       .padding(10.f, 0.f)
                       .gapSize(7.f)
                       .radius(17.f)
                       .background(pal.bg_elevated.withAlpha(0.95f * alpha))
                       .border(tone.withAlpha(0.55f * alpha), 1.f)
                       .alignItems(el::Align::Center),
                   [&]() {
                     renderStatusPulseDot(6.5f, tone.withAlpha(alpha), !cs.emergency_stopped);
                   renderDshIcon(DshIcon::GlobeBrowser, 13.5f, tone.withAlpha(alpha));

                   el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                   tf.size = 12.f;
                   tf.weight = 500;
                   el::ui::TextProps tp{summary, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                   tp.fontSpec = &tf;
                   tp.maxLines = 1;
                   tp.ellipsis = true;
                   el::ui::Text(tp, el::Mod().maxSize(210.f, 20.f));

                   const el::Color subtle_bg = pal.bg_surface.withAlpha(0.85f);
                   const el::Color subtle_hover = pal.bg_hover;

                   el::ui::Key(0x42524D4E01ULL, [&]() {
                     renderMiniPillBtn(en ? L"Open" : L"展开", DshIcon::PanelRight, pal.accent,
                                       subtle_bg, subtle_hover, pal.accent.withAlpha(0.45f),
                                       [ctrl, sid, cid = hit.content_id]() {
                                         if (!cid.empty()) (void)ctrl->dockState().selectSessionBrowser(sid, cid);
                                         ctrl->setDockOpen(true);
                                       });
                   });

                   if (bridge) {
                     if (cs.manual_takeover || cs.paused || cs.emergency_stopped) {
                       el::ui::Key(0x42524D4E02ULL, [&]() {
                         renderMiniPillBtn(en ? L"Resume" : L"继续", DshIcon::PlayTriangle, tone,
                                           subtle_bg, subtle_hover, tone.withAlpha(0.50f),
                                           [bridge, sid]() { bridge->setSessionTakeover(sid, false); });
                       });
                     } else {
                       el::ui::Key(0x42524D4E03ULL, [&]() {
                         renderMiniPillBtn(en ? L"Takeover" : L"接管", DshIcon::UserOutline, pal.text_primary,
                                           subtle_bg, subtle_hover, pal.border_hairline,
                                           [ctrl, bridge, sid, cid = hit.content_id]() {
                                             bridge->setSessionTakeover(sid, true);
                                             if (!cid.empty()) (void)ctrl->dockState().selectSessionBrowser(sid, cid);
                                             ctrl->setDockOpen(true);
                                           });
                       });
                     }
                     if (!cs.emergency_stopped) {
                       el::ui::Key(0x42524D4E04ULL, [&]() {
                         renderMiniPillBtn(L"", DshIcon::StopSquare, accentDanger(),
                                           subtle_bg, accentDanger().withAlpha(0.16f), accentDanger().withAlpha(0.45f),
                                           [bridge, sid]() { bridge->requestSessionStop(sid); });
                       });
                     }
                   }
                   });
               // 侧栏折叠期间视口叠层未绘制，通过非零 2x2 透明哨兵推进视觉归属淡出归零并自动卸载胶囊
               if (!has_ctrl_state && hit.visual) {
                 el::ui::PaintBoxProps watcher;
                 watcher.paint = [st = hit.visual, pill_tick](el::Canvas&, const el::Rect& rr) {
                   const auto p = st->border_presence.evaluate(steadyNowMs(), !el::isReducedMotion());
                   if (p.stage == plugin::visual::PresenceStage::Gone) {
                     el::requestCompose();
                   } else if (p.stage == plugin::visual::PresenceStage::Fading) {
                     schedulePaintTick(pill_tick, rr, 0.f, 1.0 / 20.0);
                   } else {
                     schedulePaintTick(pill_tick, rr, 0.f, 0.4);
                   }
                 };
                 el::ui::PaintBox(watcher, el::Mod().fixedWidth(2.f).fixedHeight(2.f));
               }
             });
           });
}

}  // namespace dsh::ui
