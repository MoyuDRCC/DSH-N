#include "ui/views/chat/chat_views.h"

#include "base/time_utils.h"
#include "ui/model/process_grouper.h"
#include "ui/surface/slot_surface.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/motion_primitives.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/views/chat/action_card_view.h"
#include "ui/views/chat/chat_plugin_slots_view.h"
#include "ui/views/chat/chat_stats_view.h"
#include "ui/views/chat/session_panel_view.h"
#include "ui/views/inspect/inspect_views.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

namespace {

// 悬浮「滚到底部」圆形按钮视觉（34×34、柔和阴影、0.5px 轻描边与平滑悬停）
struct ToBottomBtnVisual : el::VisualBase {
  el::Color bg_rest;
  el::Color bg_hover;
  el::Color stroke;
  el::Color shadow;
};

void drawToBottomBtn(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ToBottomBtnVisual*>(vp);
  const float r = v.bounds.w * 0.5f;
  const el::Color fill = v.bg_rest.mix(v.bg_hover, std::clamp(v.hoverT, 0.f, 1.f));
  cv.drawShadow(v.bounds, r, 14.f, 0.f, 4.f, v.shadow, fill.a() == 255);
  cv.fillRoundRect(v.bounds, r, fill);
  cv.strokeRoundRect(v.bounds, r, v.stroke, 0.5f);
}

// 聊天宽度手柄动态态（零重组更新 pointer_y / hovering，避免鼠标滑过边缘每像素全树重组）
struct WidthGripLiveState {
  bool hovered = false;
  float hover_y = -1.f;
};

// 聊天宽度手柄视觉：跟随指针 Y 坐标绘制 72px 柔和渐隐竖条（始终使用中性灰，绝不抢占主色）
struct WidthGripVisual : el::VisualBase {
  el::Color grip_color;
  std::shared_ptr<WidthGripLiveState> live;
  bool dragging_this = false;
  float drag_y = -1.f;
};

void drawWidthGrip(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const WidthGripVisual*>(vp);
  const bool active = v.dragging_this || (v.live && v.live->hovered);
  if (!active || v.bounds.h < 24.f) return;
  const float pointer_y = v.dragging_this ? v.drag_y : (v.live ? v.live->hover_y : -1.f);
  const float h = std::min(72.f, v.bounds.h - 16.f);
  const float cy = (pointer_y >= 0.f) ? (v.bounds.y + pointer_y) : (v.bounds.y + v.bounds.h * 0.5f);
  const float top = std::clamp(cy - h * 0.5f, v.bounds.y + 8.f, v.bounds.bottom() - h - 8.f);
  const float cx = v.bounds.x + v.bounds.w * 0.5f;
  const el::Rect bar{cx - 1.f, top, 2.f, h};
  el::LinearGradient grad;
  grad.start = {bar.x, bar.y};
  grad.end = {bar.x, bar.bottom()};
  const el::Color clear = v.grip_color.withAlpha(0.f);
  const el::Color peak = v.grip_color.withAlpha(0.75f);
  grad.stops[0] = {0.f, clear};
  grad.stops[1] = {0.32f, peak};
  grad.stops[2] = {0.68f, peak};
  grad.stops[3] = {1.f, clear};
  grad.count = 4;
  cv.fillRectGradient(bar, grad);
}

// 判断单条消息行是否可由 MemoScope 安全跳过重组：
// 排除实时流式分组、展开态分组（内部遍历动态子项且依赖窗口高度）、运行中工具/命令/压缩/重试及后台工作流卡片
bool canMemoizeChatItem(const ChatDisplayItem& item, bool agent_running) noexcept {
  switch (item.kind) {
    case ChatDisplayItem::Kind::ProcessGroup:
      return !item.group_live && item.collapsed;
    case ChatDisplayItem::Kind::ToolCall:
      if (!item.tool_done && !item.interrupted && agent_running) return false;
      if (item.tool_card_type == "workflow" || item.tool_name == L"workflow" ||
          item.tool_name == L"run_workflow") {
        return false;
      }
      return true;
    case ChatDisplayItem::Kind::Command:
    case ChatDisplayItem::Kind::Compaction:
      return item.tool_done || item.interrupted || !agent_running;
    case ChatDisplayItem::Kind::ModelRetry:
      return !agent_running;
    default:
      return true;
  }
}

void renderQuotaNoticeBanner(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             float max_w,
                             float end_inset = 0.f) {
  const auto& qn = ctrl->quotaNotice();
  if (!qn.visible || qn.dismissed) return;
  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 0.f, end_inset, 0.f), [&]() {
  renderCenteredColumn(ctrl, max_w, 32.f, 0.f, [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .background(pal.warning.withAlpha(0.10f))
            .border(pal.warning.withAlpha(0.32f), 1.f)
            .radius(12.f)
            .padding(12.f, 8.f)
            .margin(el::Edges(0.f, 4.f, 0.f, 8.f))
            .gapSize(10.f)
            .alignItems(el::Align::Center),
        [&]() {
          renderDshIcon(DshIcon::InfoCircle, 16.f, pal.warning);
          el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
            el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
            tf.size = 13.f;
            tf.weight = 500;
            el::ui::TextProps tp{
                ctrl->tr(L"当前模型额度不足或配额已达上限", L"Model quota exceeded"),
                el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            tp.fontSpec = &tf;
            el::ui::Text(tp);

            if (!qn.detail.empty()) {
              el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
              df.size = 11.5f;
              el::ui::TextProps dp{qn.detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              dp.fontSpec = &df;
              dp.maxLines = 1;
              dp.ellipsis = true;
              el::ui::Text(dp);
            }
          });
          if (qn.account_billing) {
            el::ui::ButtonProps ab;
            ab.label = ctrl->tr(L"账号与充值", L"Account");
            ab.size = el::ControlSize::Sm;
            ab.onClick = [ctrl]() { ctrl->openSettings(SettingsSection::Account); };
            el::ui::Button(ab);
          }
          el::ui::ButtonProps mb;
          mb.label = ctrl->tr(L"切换模型", L"Switch model");
          mb.size = el::ControlSize::Sm;
          mb.onClick = [ctrl]() { ctrl->openSettings(SettingsSection::Models); };
          el::ui::Button(mb);

          renderSmallIconBtn(
              24.f,
              [&]() { renderDshIcon(DshIcon::WinClose, 12.f, pal.text_tertiary); },
              [ctrl]() { ctrl->dismissQuotaNotice(); });
        });
  });
  });
}

// 启动检测到近期崩溃转储时的可关闭诊断横幅
void renderCrashNoticeBanner(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             float max_w,
                             float end_inset = 0.f) {
  if (!ctrl->hasPendingCrashBanner()) return;
  el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 0.f, end_inset, 0.f), [&]() {
  renderCenteredColumn(ctrl, max_w, 32.f, 0.f, [&]() {
    el::ui::Row(
        el::Mod()
            .fillMaxWidth()
            .background(pal.danger.withAlpha(0.08f))
            .border(pal.danger.withAlpha(0.28f), 1.f)
            .radius(12.f)
            .padding(12.f, 8.f)
            .margin(el::Edges(0.f, 4.f, 0.f, 8.f))
            .gapSize(10.f)
            .alignItems(el::Align::Center),
        [&]() {
          renderDshIcon(DshIcon::InfoCircle, 16.f, pal.danger);
          el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
            el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
            tf.size = 13.f;
            tf.weight = 500;
            const std::wstring title =
                std::wstring(ctrl->tr(L"检测到 ", L"Detected ")) +
                std::to_wstring(ctrl->crashDumpCount()) +
                std::wstring(ctrl->tr(L" 份近期崩溃转储", L" recent crash dump(s)"));
            el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            tp.fontSpec = &tf;
            el::ui::Text(tp);

            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 11.5f;
            el::ui::TextProps dp{
                ctrl->tr(L"可导出诊断 ZIP 或打开崩溃目录排查异常退出原因",
                         L"Export a diagnostic ZIP or open the crash folder to inspect"),
                el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp.fontSpec = &df;
            dp.maxLines = 1;
            dp.ellipsis = true;
            el::ui::Text(dp);
          });

          el::ui::ButtonProps exp_btn;
          exp_btn.label = ctrl->tr(L"导出诊断包", L"Export ZIP");
          exp_btn.size = el::ControlSize::Sm;
          exp_btn.onClick = [ctrl]() { ctrl->exportCrashDiagnosticZip(); };
          el::ui::Button(exp_btn);

          el::ui::ButtonProps open_btn;
          open_btn.label = ctrl->tr(L"打开目录", L"Open Folder");
          open_btn.size = el::ControlSize::Sm;
          open_btn.onClick = [ctrl]() { ctrl->openCrashDumpFolder(); };
          el::ui::Button(open_btn);

          renderSmallIconBtn(
              24.f,
              [&]() { renderDshIcon(DshIcon::WinClose, 12.f, pal.text_tertiary); },
              [ctrl]() { ctrl->dismissCrashBanner(); });
        });
  });
  });
}

}  // namespace

// 输入框上方持久化发送/附加失败横幅（如会话被另一进程占用、建会失败等）
void renderSendErrorBanner(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto* notice = ctrl->activeSendErrorNotice();
  if (!notice) return;
  const el::Color tone = notice->danger ? pal.danger : pal.warning;
  const bool can_retry =
      !ctrl->isAgentRunning() && (!ctrl->composerDraft().empty() || !ctrl->pendingAttachments().empty());
  el::ui::Row(
      el::Mod()
          .fillMaxWidth()
          .background(tone.withAlpha(notice->danger ? 0.08f : 0.10f))
          .border(tone.withAlpha(notice->danger ? 0.28f : 0.34f), 1.f)
          .radius(12.f)
          .padding(12.f, 8.f)
          .margin(el::Edges(0.f, 0.f, 0.f, 4.f))
          .gapSize(10.f)
          .alignItems(el::Align::Center),
      [](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          ev.stop();
          return true;
        }
        return false;
      },
      [&]() {
        renderDshIcon(DshIcon::InfoCircle, 16.f, tone);
        el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
          tf.size = 13.f;
          tf.weight = 500;
          el::ui::TextProps tp{notice->title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          tp.fontSpec = &tf;
          tp.maxLines = 2;
          tp.ellipsis = true;
          el::ui::Text(tp);

          if (!notice->detail.empty()) {
            el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
            df.size = 11.5f;
            el::ui::TextProps dp{notice->detail, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
            dp.fontSpec = &df;
            dp.maxLines = 2;
            dp.ellipsis = true;
            el::ui::Text(dp);
          }
        });
        if (can_retry) {
          el::ui::ButtonProps rb;
          rb.label = ctrl->tr(L"重试", L"Retry");
          rb.size = el::ControlSize::Sm;
          rb.onClick = [ctrl]() { ctrl->sendPrompt(); };
          el::ui::Button(rb);
        }
        renderSmallIconBtn(
            24.f,
            [&]() { renderDshIcon(DshIcon::WinClose, 12.f, pal.text_tertiary); },
            [ctrl]() { ctrl->dismissActiveSendErrorNotice(); });
      });
}

void renderChatCenter(const std::shared_ptr<AppController>& ctrl, el::State<double> last_drag_click) {
  (void)last_drag_click;
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  const auto& items = ctrl->activeItems();
  const bool is_hero = ctrl->isSessionBlank();
  const float content_w = resolveChatContentWidth(ctrl);
  const float composer_w = content_w + 32.f;
  const std::wstring dock_shortcut = formatShortcutDisplay(ctrl->config(), "workbench.toggleDock");

  // 全聊天视口支持文件拖放（图片入附件轨，非图片本地文件转为 @path 引用）
  el::ui::Column(
      el::Mod()
          .fillMaxHeight()
          .growWeight(1.f)
          .clipContent()
          .background(pal.bg_canvas),
      [ctrl](el::Event& ev) {
        if (ev.type == el::EventType::DropFiles && ev.files && ev.fileCount > 0) {
          std::vector<std::wstring> dropped;
          dropped.reserve(static_cast<size_t>(ev.fileCount));
          for (int i = 0; i < ev.fileCount; ++i) {
            if (ev.files[i]) dropped.emplace_back(ev.files[i]);
          }
          ctrl->addDroppedFiles(dropped);
          ev.stop();
          return true;
        }
        if (ev.type == el::EventType::PointerDown) {
          ctrl->setDockFocused(false);
        }
        return false;
      },
      [&]() {
        renderChatDropAndSelectionOverlays(ctrl, pal);
        el::ui::Key(0xD509Fu, [&]() { renderChatPluginHeaderBar(ctrl, pal); });
        // 欢迎页空态：顶部保留 40px 轻顶栏与常驻右侧栏展开按钮
        if (is_hero) {
          el::ui::Row(
              el::Mod()
                  .fillMaxWidth()
                  .fixedHeight(40.f)
                  .padding(20.f, 10.f, 12.f, 0.f)
                  .gapSize(8.f)
                  .alignItems(el::Align::Center),
              [&]() {
                el::ui::Box(el::Mod().growWeight(1.f));
                if (!ctrl->isDockOpen()) {
                  el::ui::Key(0xD501u, [&]() {
                    renderDshTooltip(
                        ctrl->tr(L"打开侧边栏", L"Open sidebar"),
                        el::Placement::BelowEnd,
                        [&]() {
                          renderSmallIconBtn(
                              28.f,
                              [&]() { renderDshIcon(DshIcon::PanelRight, 15.f, pal.text_secondary); },
                              [ctrl]() { ctrl->toggleDock(); });
                        },
                        dock_shortcut, 500);
                  });
                }
              });

          renderCrashNoticeBanner(ctrl, pal, content_w);
          el::ui::Key(0xD502u, [&]() { renderWelcomeHero(ctrl, pal); });
          return;
        }

        const float panel_end_inset = resolveAnimatedSessionPanelEndInset(ctrl);

        el::ui::Key(0xD50A0u, [&]() {
          el::ui::Scope([&]() { renderChatSessionHeader(ctrl, pal, dock_shortcut); });
        });
        el::ui::Key(0xD50A1u, [&]() { renderCrashNoticeBanner(ctrl, pal, content_w, panel_end_inset); });
        el::ui::Key(0xD50A3u, [&]() { renderQuotaNoticeBanner(ctrl, pal, content_w, panel_end_inset); });

        struct ChatVlHandle {
          el::ui::VirtualListProps::Api api{};
          bool has_api = false;
          uint64_t seen_gen = 0;
          uint64_t seen_switch = 0;
          std::string active_sid;
          ConversationTab last_tab = ConversationTab::Chat;
          size_t cached_items_size = SIZE_MAX;
          std::shared_ptr<std::vector<size_t>> cached_visible = std::make_shared<std::vector<size_t>>();
          int active_turn = 1;
          uint64_t seen_submit = 0;
          uint64_t seen_focus_rev = 0;
          bool outgoing_scroll_saved = false;
          bool suppress_prefetch_scroll = false;
          uint64_t prefetch_requested_gen = 0;
          // 切换会话平滑过渡态：离场淡出 + 新会话首帧静默落位滚动 + 160ms 淡入微滑
          bool reveal_settled = true;
          uint64_t reveal_switch_seq = 0;
          std::shared_ptr<SmoothTransition> reveal_anim = std::make_shared<SmoothTransition>();
        };
        auto chat_vl_state = el::ui::UseState(std::make_shared<ChatVlHandle>());
        auto active_turn_ui = el::ui::UseState(0);
        auto at_bottom_ui = el::ui::UseState(true);
        auto chat_vl = chat_vl_state.peek();

        // 切换至轨迹标签页前保存当前阅读滚动位点（加载中或空列表时不写回 0 覆盖历史位点）
        if (chat_vl->last_tab == ConversationTab::Chat &&
            ctrl->activeConversationTab() != ConversationTab::Chat &&
            chat_vl->has_api && !chat_vl->active_sid.empty() &&
            !ctrl->isLoadingActiveSession() &&
            chat_vl->cached_visible && !chat_vl->cached_visible->empty()) {
          const float off = chat_vl->api.currentOffset ? chat_vl->api.currentOffset() : 0.f;
          const bool st = chat_vl->api.isSticking ? chat_vl->api.isSticking() : true;
          ctrl->saveSessionScrollState(chat_vl->active_sid, off, st);
          chat_vl->has_api = false;
        }
        chat_vl->last_tab = ctrl->activeConversationTab();

        if (ctrl->activeConversationTab() == ConversationTab::Statistics &&
            !ctrl->isPluginActive("session-inspector")) {
          ctrl->setConversationTab(ConversationTab::Chat);
        }

        if (ctrl->activeConversationTab() == ConversationTab::Trajectory) {
          el::ui::Key(0xD511u, [&]() { renderTrajectoryTab(ctrl, pal); });
        } else if (ctrl->activeConversationTab() == ConversationTab::Statistics) {
          el::ui::Key(0xD512u, [&]() { renderChatStatsView(ctrl, pal); });
        } else {
          el::ui::Key(0xD513u, [&]() {
          const bool switch_changed = (chat_vl->seen_switch != ctrl->sessionSwitchSeq());
          const bool gen_changed = (chat_vl->seen_gen != ctrl->chatViewGeneration());
          const bool size_changed = (chat_vl->cached_items_size != items.size());

          // 切换加载开始瞬间先保存即将离开会话的精确阅读位置，避免加载期或卸载后丢失
          if (ctrl->isLoadingActiveSession() && !chat_vl->outgoing_scroll_saved &&
              chat_vl->has_api && !chat_vl->active_sid.empty() &&
              chat_vl->active_sid != ctrl->activeSessionId() &&
              chat_vl->cached_visible && !chat_vl->cached_visible->empty()) {
            const float off = chat_vl->api.currentOffset ? chat_vl->api.currentOffset() : 0.f;
            const bool st = chat_vl->api.isSticking ? chat_vl->api.isSticking() : true;
            ctrl->saveSessionScrollState(chat_vl->active_sid, off, st);
            chat_vl->outgoing_scroll_saved = true;
          }

          if (switch_changed && !chat_vl->outgoing_scroll_saved && chat_vl->has_api &&
              !chat_vl->active_sid.empty() && chat_vl->cached_visible && !chat_vl->cached_visible->empty()) {
            const float off = chat_vl->api.currentOffset ? chat_vl->api.currentOffset() : 0.f;
            const bool st = chat_vl->api.isSticking ? chat_vl->api.isSticking() : true;
            ctrl->saveSessionScrollState(chat_vl->active_sid, off, st);
          }

          if (switch_changed || gen_changed || size_changed) {
            // 收集启用了限高内滚动的二级分组 ID（其子项由 ProcessGroup 内部渲染，不作为顶层虚拟列表行重复发射）
            std::unordered_set<uint64_t> bounded_group_ids;
            for (const auto& it : items) {
              if (it.kind == ChatDisplayItem::Kind::ProcessGroup && it.bounded_scroll_when_expanded) {
                bounded_group_ids.insert(it.stable_id);
              }
            }

            auto rebuilt = std::make_shared<std::vector<size_t>>();
            rebuilt->reserve(items.size());
            for (size_t i = 0; i < items.size(); ++i) {
              const auto& it = items[i];
              if (it.kind == ChatDisplayItem::Kind::ProcessGroup && it.group_header_hidden) continue;
              if (it.parent_group_id != 0 && bounded_group_ids.contains(it.parent_group_id)) continue;
              if (ctrl->isItemHiddenByFold(it)) continue;
              rebuilt->push_back(i);
            }
            chat_vl->cached_visible = std::move(rebuilt);
            chat_vl->cached_items_size = items.size();
            chat_vl->seen_gen = ctrl->chatViewGeneration();
          }

          if (switch_changed) {
            chat_vl->seen_switch = ctrl->sessionSwitchSeq();
            chat_vl->seen_submit = ctrl->userSubmitSeq();
            chat_vl->active_sid = ctrl->activeSessionId();
            chat_vl->has_api = false;
            chat_vl->outgoing_scroll_saved = false;
            chat_vl->prefetch_requested_gen = 0;
            chat_vl->active_turn = ctrl->activeTurnNav().empty() ? 1 : ctrl->activeTurnNav().back().turn;
            active_turn_ui.mutate() = chat_vl->active_turn;
            const auto saved = ctrl->savedSessionScrollState(chat_vl->active_sid);
            at_bottom_ui.mutate() = saved ? saved->sticking : true;
            // 热缓存命中或极速冷加载直接瞬切上屏；仅较慢冷加载保留短促淡入过渡
            const bool instant_reveal = ctrl->lastSwitchWasInstant() || el::isReducedMotion();
            if (!instant_reveal && !ctrl->isLoadingActiveSession() &&
                chat_vl->cached_visible && !chat_vl->cached_visible->empty()) {
              chat_vl->reveal_settled = false;
              chat_vl->reveal_switch_seq = chat_vl->seen_switch;
              chat_vl->reveal_anim->initialized = true;
              chat_vl->reveal_anim->active = false;
              chat_vl->reveal_anim->value = 0.f;
              chat_vl->reveal_anim->from = 0.f;
              chat_vl->reveal_anim->target = 0.f;
              const uint64_t expected_seq = chat_vl->seen_switch;
              el::postDelayed(0.016, [chat_vl, expected_seq]() {
                if (!chat_vl || chat_vl->reveal_switch_seq != expected_seq) return;
                chat_vl->reveal_settled = true;
                el::requestCompose();
              });
            } else {
              chat_vl->reveal_settled = true;
              chat_vl->reveal_anim->initialized = true;
              chat_vl->reveal_anim->active = false;
              chat_vl->reveal_anim->value = 1.f;
              chat_vl->reveal_anim->target = 1.f;
            }
          } else {
            if (!ctrl->isLoadingActiveSession() && chat_vl->active_sid != ctrl->activeSessionId()) {
              chat_vl->active_sid = ctrl->activeSessionId();
            }
            // 用户主动发送消息或插话时先开启贴底，并在 VirtualList 布局新消息后的下一拍执行平滑滚至底部
            if (chat_vl->seen_submit != ctrl->userSubmitSeq()) {
              chat_vl->seen_submit = ctrl->userSubmitSeq();
              at_bottom_ui.mutate() = true;
              if (chat_vl->has_api && chat_vl->api.setSticking) {
                chat_vl->api.setSticking(true);
              }
              el::postDelayed(0.0, [chat_vl]() {
                if (!chat_vl || !chat_vl->has_api) return;
                if (chat_vl->api.setSticking) chat_vl->api.setSticking(true);
                if (chat_vl->api.scrollToEndSmooth) {
                  chat_vl->api.scrollToEndSmooth(220);
                } else if (chat_vl->api.scrollToEnd) {
                  chat_vl->api.scrollToEnd();
                }
              });
            }
            // 轨迹准星 / 历史扩窗锚点 / 刻度轨补加载定位：按 revision 触发，支持瞬时锚定与平滑跳转
            const uint64_t focus_id = ctrl->focusedChatNodeId();
            const uint64_t focus_rev = ctrl->focusedChatNodeRev();
            const size_t cur_header_rows =
                (ctrl->unloadedTurnCount() > 0 && chat_vl->cached_visible && !chat_vl->cached_visible->empty()) ? 1u : 0u;
            if (focus_id != 0 && focus_rev != chat_vl->seen_focus_rev && chat_vl->has_api &&
                chat_vl->cached_visible) {
              for (size_t v = 0; v < chat_vl->cached_visible->size(); ++v) {
                const size_t raw_i = (*chat_vl->cached_visible)[v];
                if (raw_i < items.size() && items[raw_i].stable_id == focus_id) {
                  chat_vl->seen_focus_rev = focus_rev;
                  const size_t target_v = cur_header_rows + v;
                  const int anim_ms = ctrl->isFocusedChatNodeInstant() ? 0 : 220;
                  const float inset = (anim_ms == 0) ? 16.f : 32.f;
                  ctrl->clearFocusedChatNode();
                  const uint64_t expected_switch = chat_vl->seen_switch;
                  // 延后到 VirtualList 完成本帧高度索引扩容后再执行滚动，避免按旧 itemCount 截断索引
                  el::postDelayed(0.0, [chat_vl, target_v, inset, anim_ms, expected_switch]() {
                    if (!chat_vl || !chat_vl->has_api || chat_vl->seen_switch != expected_switch) return;
                    chat_vl->suppress_prefetch_scroll = true;
                    if (chat_vl->api.setSticking) chat_vl->api.setSticking(false);
                    if (chat_vl->api.scrollToIndexWithInset) {
                      chat_vl->api.scrollToIndexWithInset(target_v, inset, anim_ms);
                    } else if (anim_ms > 0 && chat_vl->api.scrollToIndexSmooth) {
                      chat_vl->api.scrollToIndexSmooth(target_v, anim_ms);
                    } else if (chat_vl->api.scrollToIndex) {
                      chat_vl->api.scrollToIndex(target_v);
                    }
                    chat_vl->suppress_prefetch_scroll = false;
                  });
                  break;
                }
              }
            }
          }

          auto visible_indices = chat_vl->cached_visible;
          const bool has_older_banner = ctrl->unloadedTurnCount() > 0 && !visible_indices->empty();
          const size_t header_rows = has_older_banner ? 1u : 0u;
          const bool has_streaming_tail = ctrl->isAgentRunning() || ctrl->isTailHolding();
          const size_t total_vrows = header_rows + visible_indices->size() + (has_streaming_tail || ctrl->hasLaterTurns() ? 1u : 0u);

          // 计算会话切换平滑过渡透明度与微位移：
          // 1) 加载期离场快速淡出（110ms 1→0）；2) 新会话首帧静默完成滚动定位（0）；3) 落位后 160ms 柔和淡入上滑
          const float target_reveal =
              (ctrl->isLoadingActiveSession() || !chat_vl->reveal_settled) ? 0.f : 1.f;
          const double reveal_dur = ctrl->isLoadingActiveSession() ? 110.0 : 160.0;
          const bool snap_reveal = el::isReducedMotion() || (!chat_vl->reveal_settled && !ctrl->isLoadingActiveSession());
          const float stream_opacity =
              stepSmoothTransition(chat_vl->reveal_anim, target_reveal, reveal_dur, snap_reveal);
          const float stream_slide_y =
              (!ctrl->isLoadingActiveSession() && !el::isReducedMotion() && stream_opacity < 0.999f)
                  ? (1.f - stream_opacity) * 6.f
                  : 0.f;

          auto stream_box_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
          auto scroll_dismiss_epoch = el::ui::UseState<uint64_t>(0u);
          auto last_dismiss_scroll_off = el::ui::UseState<float>(0.f);
          auto open_click_tooltips = el::ui::UseMemo<std::shared_ptr<int>>(
              0xD577ULL ^ ctrl->sessionSwitchSeq(), []() { return std::make_shared<int>(0); });
          const uint64_t cur_dismiss_epoch = scroll_dismiss_epoch.get();

          // 停靠态与覆盖态会话面板、延迟骨架屏与错误提示均内置于同一 Stack，切换期绝不改变视口高度
          stream_box_ref.mutate() = el::ui::Stack(el::Mod().fillMaxWidth().growWeight(1.f).clipContent(), [&]() {
            el::ui::Provide(ChatStreamRefContext{stream_box_ref.peek(), cur_dismiss_epoch, open_click_tooltips}, [&]() {
            el::ui::VirtualListProps cvl;
            cvl.itemCount = total_vrows;
            cvl.dataVersion = ctrl->chatViewGeneration();
            cvl.variableHeight = true;
            cvl.itemSize = 56.f;
            cvl.gap = 0.f;
            cvl.overscan = 5;
            cvl.stickToBottom = !ctrl->hasLaterTurns();
            cvl.smoothStick = true;
            cvl.stickSmoothingMs = 68.f;
            cvl.stickThreshold = 25.f;
            cvl.scrollbarGutter = el::ScrollbarGutter::Stable;
            cvl.onScroll = [ctrl, chat_vl, scroll_dismiss_epoch, last_dismiss_scroll_off,
                            open_click_tooltips](float next_off) mutable {
              // 仅存在已打开的点击态 Tooltip 且发生实际位移时递推 dismiss_epoch，常态滚动零重组开销
              if (open_click_tooltips && *open_click_tooltips > 0 &&
                  std::fabs(next_off - last_dismiss_scroll_off.peek()) > 0.5f) {
                last_dismiss_scroll_off.mutate() = next_off;
                scroll_dismiss_epoch.set(scroll_dismiss_epoch.peek() + 1u);
              } else {
                last_dismiss_scroll_off.mutate() = next_off;
              }
              // 实时记录未吸底浏览位置，确保切换到插件/计划任务等其他主页面后返回仍能精确恢复阅读位置
              const bool sticking = chat_vl->api.isSticking ? chat_vl->api.isSticking() : true;
              if (!chat_vl->suppress_prefetch_scroll && chat_vl->has_api && !chat_vl->active_sid.empty() &&
                  !ctrl->isLoadingActiveSession() && chat_vl->cached_visible && !chat_vl->cached_visible->empty()) {
                ctrl->saveSessionScrollState(chat_vl->active_sid, next_off, sticking);
              }
              // 仅在用户主动向上滚动进入顶部预取带（<= min(720px, maxScroll * 40%)）或顶到 0 时静默按页加载，
              // 直接挂载在非受控滚动回调上，彻底消除 overscan / 高卡片区间内 onVisibleRange 不触发的盲区
              if (chat_vl->suppress_prefetch_scroll || !chat_vl->has_api ||
                  ctrl->isLoadingActiveSession() || ctrl->isLoadingOlderTurns() ||
                  (ctrl->unloadedTurnCount() <= 0 && !ctrl->hasLaterTurns())) {
                return;
              }
              const float max_s = chat_vl->api.maxScroll ? chat_vl->api.maxScroll() : 0.f;
              const float prev_off = chat_vl->api.currentOffset ? chat_vl->api.currentOffset() : next_off;
              const float trigger_band = std::min(720.f, max_s * 0.4f);
              const bool upward_or_at_top =
                  (next_off < prev_off - 0.01f) || (next_off <= 1.f && prev_off <= 1.f);
              const bool downward_or_at_bottom =
                  (next_off > prev_off + 0.01f) || (next_off >= max_s - 1.f && prev_off >= max_s - 1.f);
              const bool backward = ctrl->unloadedTurnCount() > 0 && !sticking && max_s > 40.f &&
                                    upward_or_at_top && next_off <= trigger_band;
              const bool forward = ctrl->hasLaterTurns() && max_s > 40.f &&
                                   downward_or_at_bottom && next_off >= max_s - trigger_band;
              if (forward || backward) {
                const uint64_t cur_gen = ctrl->chatViewGeneration();
                if (chat_vl->prefetch_requested_gen != cur_gen) {
                  chat_vl->prefetch_requested_gen = cur_gen;
                  const uint64_t expected_switch = chat_vl->seen_switch;
                  el::postDelayed(0.0, [ctrl, chat_vl, expected_switch, forward]() {
                    if (ctrl->sessionSwitchSeq() != expected_switch) return;
                    if (forward) ctrl->loadLaterTurns();
                    else ctrl->loadEarlierTurns(8, 0);
                    // 若请求因竞态或执行态未实际发起加载，立即复位防重入闩锁避免后续预取永久停滞
                    if (!ctrl->isLoadingOlderTurns() &&
                        chat_vl->prefetch_requested_gen == ctrl->chatViewGeneration()) {
                      chat_vl->prefetch_requested_gen = 0;
                    }
                  });
                }
              }
            };
            cvl.onStickChange = [ctrl, chat_vl, at_bottom_ui](bool sticking) mutable {
              at_bottom_ui.set(sticking);
              // 与 onScroll 保持一致：程序化恢复滚动或聚焦跳转期间禁止写回旧 offset 覆盖已保存阅读位置
              if (!chat_vl->suppress_prefetch_scroll && chat_vl->has_api && !chat_vl->active_sid.empty() &&
                  !ctrl->isLoadingActiveSession() &&
                  chat_vl->cached_visible && !chat_vl->cached_visible->empty()) {
                const float off = chat_vl->api.currentOffset ? chat_vl->api.currentOffset() : 0.f;
                ctrl->saveSessionScrollState(chat_vl->active_sid, off, sticking);
              }
            };
            cvl.itemKey = [ctrl, visible_indices, header_rows, has_streaming_tail](size_t v_idx) -> uint64_t {
              if (header_rows > 0 && v_idx == 0) return 0xFFFF'FFFD'0000'0001ULL;
              const size_t vis_i = v_idx - header_rows;
              if (has_streaming_tail && vis_i >= visible_indices->size()) return 0xFFFF'FFFE'0000'0001ULL;
              const auto& cur_items = ctrl->activeItems();
              if (vis_i >= visible_indices->size() && ctrl->hasLaterTurns()) return 0xFFFF'FFFE'0000'0002ULL;
              if (vis_i >= visible_indices->size() || (*visible_indices)[vis_i] >= cur_items.size()) return 0u;
              return cur_items[(*visible_indices)[vis_i]].stable_id;
            };
            const bool program_calls_open =
                ChatPresentationPolicy::forMode(ctrl->config().step_display_mode).program_calls_open;
            cvl.estimatedHeight = [ctrl, visible_indices, header_rows, has_streaming_tail,
                                   program_calls_open](size_t v_idx) -> float {
              if (header_rows > 0 && v_idx == 0) return 46.f;
              const size_t vis_i = v_idx - header_rows;
              const auto& cur_items = ctrl->activeItems();
              if (has_streaming_tail && vis_i >= visible_indices->size()) {
                const float delta = ctrl->resolvedBodyFontSize() - 14.f;
                const auto tail = inspectStreamingTailState(*ctrl);
                float est = 80.f + delta;
                if (tail.show_stream_reasoning) est += 28.f + delta;
                if (tail.has_stream_text) {
                  est += std::clamp(44.f + static_cast<float>(ctrl->streamingText().size() / 38) * 22.f, 44.f, 480.f);
                }
                return est;
              }
              if (vis_i >= visible_indices->size() || (*visible_indices)[vis_i] >= cur_items.size()) return 56.f;
              const auto& it = cur_items[(*visible_indices)[vis_i]];
              switch (it.kind) {
                case ChatDisplayItem::Kind::Divider:
                case ChatDisplayItem::Kind::TurnTrigger:
                case ChatDisplayItem::Kind::Compaction:
                  return 42.f;
                case ChatDisplayItem::Kind::TurnProcess:
                  return 48.f;
                case ChatDisplayItem::Kind::ProcessGroup:
                  return it.collapsed ? 30.f : (it.bounded_scroll_when_expanded ? 240.f : 32.f);
                case ChatDisplayItem::Kind::Command:
                case ChatDisplayItem::Kind::ModelRetry:
                  return 44.f;
                case ChatDisplayItem::Kind::TurnError:
                case ChatDisplayItem::Kind::TurnMaxTokens:
                  return 58.f;
                case ChatDisplayItem::Kind::ContextInjection:
                case ChatDisplayItem::Kind::SystemPrompt:
                case ChatDisplayItem::Kind::Reasoning:
                  return it.collapsed ? 26.f : std::clamp(44.f + static_cast<float>(it.body.size() / 42) * 20.f, 64.f, 420.f);
                case ChatDisplayItem::Kind::ToolCall: {
                  const bool is_ptc = it.isPtcCard();
                  if (is_ptc) {
                    const bool open = program_calls_open || !it.collapsed;
                    return open ? (56.f + static_cast<float>(std::min<size_t>(it.sub_calls.size(), 20)) * 28.f) : 28.f;
                  }
                  return it.collapsed ? 28.f : 220.f;
                }
                case ChatDisplayItem::Kind::User:
                case ChatDisplayItem::Kind::Steering:
                  return std::clamp(74.f + static_cast<float>(it.body.size() / 40) * 22.f +
                                        (it.attachments.empty() ? 0.f : 110.f),
                                    74.f, 420.f);
                case ChatDisplayItem::Kind::Assistant:
                  return std::clamp(88.f + static_cast<float>(it.body.size() / 38) * 22.f, 88.f, 880.f);
                case ChatDisplayItem::Kind::TurnTail:
                  return 46.f + (it.changed_files.empty() ? 0.f : 64.f) +
                         static_cast<float>((std::min<size_t>(it.deliverables.size(), 4) + 1) / 2) * 70.f;
              }
              return 56.f;
            };
            cvl.onReady = [ctrl, chat_vl, at_bottom_ui, header_rows](const el::ui::VirtualListProps::Api& api) mutable {
              chat_vl->api = api;
              chat_vl->has_api = true;
              const uint64_t focus_id = ctrl->focusedChatNodeId();
              const uint64_t focus_rev = ctrl->focusedChatNodeRev();
              if (focus_id != 0 && focus_rev != chat_vl->seen_focus_rev && chat_vl->cached_visible) {
                const auto& cur_items = ctrl->activeItems();
                for (size_t v = 0; v < chat_vl->cached_visible->size(); ++v) {
                  const size_t raw_i = (*chat_vl->cached_visible)[v];
                  if (raw_i < cur_items.size() && cur_items[raw_i].stable_id == focus_id) {
                    chat_vl->seen_focus_rev = focus_rev;
                    ctrl->clearFocusedChatNode();
                    const size_t target_v = header_rows + v;
                    chat_vl->suppress_prefetch_scroll = true;
                    if (api.setSticking) api.setSticking(false);
                    if (api.scrollToIndexWithInset) api.scrollToIndexWithInset(target_v, 32.f, 0);
                    else if (api.scrollToIndex) api.scrollToIndex(target_v);
                    chat_vl->suppress_prefetch_scroll = false;
                    at_bottom_ui.set(false);
                    return;
                  }
                }
              }
              if (auto saved = ctrl->savedSessionScrollState(chat_vl->active_sid);
                  saved.has_value() && !saved->sticking) {
                chat_vl->suppress_prefetch_scroll = true;
                if (api.setSticking) api.setSticking(false);
                if (api.scrollTo) api.scrollTo(saved->offset);
                chat_vl->suppress_prefetch_scroll = false;
                at_bottom_ui.set(false);
              }
            };
            cvl.onVisibleRange = [ctrl, visible_indices, header_rows, chat_vl,
                                  active_turn_ui](size_t first, size_t last) mutable {
              const auto& cur_items = ctrl->activeItems();
              if (visible_indices->empty() || cur_items.empty()) return;
              const size_t v_first = (first > header_rows) ? (first - header_rows) : 0u;
              const size_t v_last = (last > header_rows) ? (last - header_rows) : 0u;
              int detected = 0;
              if (!ctrl->hasLaterTurns() && v_last >= visible_indices->size() && chat_vl->has_api && chat_vl->api.isSticking && chat_vl->api.isSticking()) {
                if (!ctrl->activeTurnNav().empty()) detected = ctrl->activeTurnNav().back().turn;
              }
              if (detected <= 0 && v_first < v_last) {
                const size_t probe = std::min(v_first + (v_last - v_first) / 3, visible_indices->size() - 1);
                for (size_t v = probe; v < std::min(v_last, visible_indices->size()); ++v) {
                  const size_t raw_i = (*visible_indices)[v];
                  if (raw_i < cur_items.size() && cur_items[raw_i].turn > 0) {
                    detected = cur_items[raw_i].turn;
                    break;
                  }
                }
                if (detected <= 0) {
                  for (size_t v = probe; v + 1 > 0; --v) {
                    const size_t raw_i = (*visible_indices)[v];
                    if (raw_i < cur_items.size() && cur_items[raw_i].turn > 0) {
                      detected = cur_items[raw_i].turn;
                      break;
                    }
                    if (v == 0) break;
                  }
                }
              }
              if (detected > 0 && detected != chat_vl->active_turn) {
                chat_vl->active_turn = detected;
                active_turn_ui.set(detected);
              }
            };
            const float pane_w = resolveCenterPaneWidth(ctrl);
            uint64_t last_user_id = 0;
            for (auto it = items.rbegin(); it != items.rend(); ++it) {
              if (it->kind == ChatDisplayItem::Kind::User || it->kind == ChatDisplayItem::Kind::Steering) {
                last_user_id = it->stable_id;
                break;
              }
            }
            const bool can_fork_active = ctrl->canForkSession(ctrl->activeSessionId());
            cvl.item = [ctrl, visible_indices, header_rows, total_vrows, has_streaming_tail, pal, content_w,
                        pane_w, panel_end_inset, last_user_id, cur_dismiss_epoch, can_fork_active](size_t v_idx) {
              // 历史滑动窗口顶部展开条：允许按批或全量展开更早轮次，且由 VirtualList 同帧锚定防跳动
              if (header_rows > 0 && v_idx == 0) {
                const int unloaded = ctrl->unloadedTurnCount();
                const bool loading_older = ctrl->isLoadingOlderTurns();
                const bool en = ctrl->isEnglish();
                el::ui::Column(
                    el::Mod().fillMaxWidth().padding(32.f, 12.f, 32.f + panel_end_inset, 4.f),
                    [&]() {
                      renderCenteredColumn(ctrl, content_w, 64.f, 0.f, [&]() {
                        el::ui::Row(
                            el::Mod()
                                .fillMaxWidth()
                                .justifyContent(el::Justify::Center)
                                .alignItems(el::Align::Center)
                                .gapSize(8.f),
                            [&]() {
                              const int batch = ctrl->nextEarlierBatchTurnCount(8);
                              const std::wstring primary_lbl =
                                  loading_older
                                      ? std::wstring(ctrl->tr(L"正在加载更早轮次…", L"Loading earlier turns…"))
                                      : (en ? (L"Load earlier " + std::to_wstring(batch) +
                                               (batch == 1 ? L" turn (" : L" turns (") +
                                               std::to_wstring(unloaded) + L" hidden)")
                                            : (L"加载更早 " + std::to_wstring(batch) + L" 轮（共 " +
                                               std::to_wstring(unloaded) + L" 轮未展开）"));
                              renderHoverSurface(
                                  el::LayoutKind::Row,
                                  el::Mod()
                                      .fixedHeight(30.f)
                                      .padding(12.f, 0.f)
                                      .gapSize(6.f)
                                      .alignItems(el::Align::Center)
                                      .cursorShape(loading_older ? el::CursorShape::Arrow : el::CursorShape::Hand),
                                  pal.bg_surface, pal.bg_hover, 15.f, pal.border_card, 1.f,
                                  el::ui::makeClickHandler([ctrl, loading_older]() {
                                    if (!loading_older) ctrl->loadEarlierTurns(8, 0);
                                  }),
                                  [&]() {
                                    el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                                    bf.size = 12.f;
                                    bf.weight = 500;
                                    el::ui::TextProps bp{primary_lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                                    bp.fontSpec = &bf;
                                    bp.wrap = false;
                                    el::ui::Text(bp);
                                  });
                              if (!loading_older && unloaded > batch && !ctrl->isAgentRunning()) {
                                renderHoverSurface(
                                    el::LayoutKind::Row,
                                    el::Mod()
                                        .fixedHeight(30.f)
                                        .padding(10.f, 0.f)
                                        .alignItems(el::Align::Center)
                                        .cursorShape(el::CursorShape::Hand),
                                    el::Color(0u), pal.bg_hover, 15.f, el::Color(0u), 0.f,
                                    el::ui::makeClickHandler([ctrl]() {
                                      // 使用有界滑窗直接跳转到首轮，避免一次性物化数百轮导致内存尖峰或尾部被立即裁掉
                                      ctrl->loadEarlierTurnsToTurn(1);
                                    }),
                                    [&]() {
                                      el::FontSpec af = el::Tok::font(el::Tk::kFontBase);
                                      af.size = 12.f;
                                      el::ui::TextProps ap{ctrl->tr(L"跳到开头", L"Jump to start"),
                                                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                                      ap.fontSpec = &af;
                                      ap.wrap = false;
                                      el::ui::Text(ap);
                                    });
                              }
                            });
                      });
                    });
                return;
              }

              const size_t vis_i = v_idx - header_rows;
              const auto& cur_items = ctrl->activeItems();
              if (!has_streaming_tail && vis_i >= visible_indices->size() && ctrl->hasLaterTurns()) {
                // 居中展示底部后续轮次加载条，与顶部历史加载条风格及加载态反馈保持一致
                const bool loading_newer = ctrl->isLoadingOlderTurns();
                const std::wstring newer_lbl =
                    loading_newer ? std::wstring(ctrl->tr(L"正在加载后续轮次…", L"Loading newer turns…"))
                                  : std::wstring(ctrl->tr(L"加载后续轮次", L"Load newer turns"));
                el::ui::Column(
                    el::Mod().fillMaxWidth().padding(32.f, 8.f, 32.f + panel_end_inset, 12.f),
                    [&]() {
                      renderCenteredColumn(ctrl, content_w, 64.f, 0.f, [&]() {
                        el::ui::Row(
                            el::Mod()
                                .fillMaxWidth()
                                .justifyContent(el::Justify::Center)
                                .alignItems(el::Align::Center),
                            [&]() {
                              renderHoverSurface(
                                  el::LayoutKind::Row,
                                  el::Mod()
                                      .fixedHeight(30.f)
                                      .padding(12.f, 0.f)
                                      .alignItems(el::Align::Center)
                                      .cursorShape(loading_newer ? el::CursorShape::Arrow : el::CursorShape::Hand),
                                  pal.bg_surface, pal.bg_hover, 15.f, pal.border_card, 1.f,
                                  el::ui::makeClickHandler([ctrl, loading_newer]() {
                                    if (!loading_newer) ctrl->loadLaterTurns();
                                  }),
                                  [&]() {
                                    el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                                    bf.size = 12.f;
                                    bf.weight = 500;
                                    el::ui::TextProps label{newer_lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                                    label.fontSpec = &bf;
                                    label.wrap = false;
                                    el::ui::Text(label);
                                  });
                            });
                      });
                    });
                return;
              }
              auto kindAt = [&](size_t idx) -> std::optional<ChatDisplayItem::Kind> {
                if (idx < visible_indices->size() && (*visible_indices)[idx] < cur_items.size()) {
                  return cur_items[(*visible_indices)[idx]].kind;
                }
                return std::nullopt;
              };

              // 相邻对话节点间距规则：
              // 普通过程行 4px、Assistant 上下 12px、TurnProcess 上下 16px、RunningStatus 上方 12px
              float top_pad = 16.f;
              if (vis_i > 0) {
                const auto prev_k = kindAt(vis_i - 1);
                const bool is_stream = has_streaming_tail && vis_i >= visible_indices->size();
                if (is_stream) {
                  // 与 renderStreamingTailRow 共用同一可见态判定，杜绝 standard 模式下隐藏流式思考时顶距在 4/8px 间跳动
                  const auto tail = inspectStreamingTailState(*ctrl);
                  if (tail.show_stream_reasoning) {
                    if (prev_k == ChatDisplayItem::Kind::TurnProcess) {
                      top_pad = 16.f;
                    } else if (prev_k == ChatDisplayItem::Kind::Assistant) {
                      top_pad = 12.f;
                    } else {
                      top_pad = 4.f;
                    }
                  } else if (tail.has_stream_text) {
                    top_pad = (prev_k == ChatDisplayItem::Kind::TurnProcess) ? 16.f : 12.f;
                  } else {
                    // 纯 RunningStatus 时内部 Row 自带 8px 顶偏，外层固定 8px（含 TurnProcess/Assistant 之后）
                    top_pad = 8.f;
                  }
                } else if (const auto cur_k = kindAt(vis_i); cur_k.has_value()) {
                  const auto& cur_it = cur_items[(*visible_indices)[vis_i]];
                  top_pad = 4.f;
                  if (*cur_k == ChatDisplayItem::Kind::Steering && cur_it.steering_batch_start) {
                    // 批次首条插话上方预留 44+delta 尾槽防止滚动跳动
                    top_pad = 44.f + (ctrl->resolvedBodyFontSize() - 14.f);
                  } else if (*cur_k == ChatDisplayItem::Kind::TurnProcess ||
                             prev_k == ChatDisplayItem::Kind::TurnProcess) {
                    top_pad = 16.f;
                  } else if (*cur_k == ChatDisplayItem::Kind::Assistant ||
                             prev_k == ChatDisplayItem::Kind::Assistant) {
                    top_pad = 12.f;
                  } else if (*cur_k == ChatDisplayItem::Kind::User ||
                             *cur_k == ChatDisplayItem::Kind::Steering) {
                    top_pad = (prev_k == ChatDisplayItem::Kind::TurnTail) ? 4.f : 12.f;
                  } else if (*cur_k == ChatDisplayItem::Kind::TurnTrigger ||
                             prev_k == ChatDisplayItem::Kind::TurnTrigger) {
                    top_pad = 12.f;
                  }
                }
              }
              const float bot_pad = (v_idx + 1 == total_vrows) ? 36.f : 0.f;
              const bool is_streaming_row = (has_streaming_tail && vis_i >= visible_indices->size());
              auto emitRow = [&]() {
                el::ui::Column(
                    el::Mod().fillMaxWidth().padding(32.f, top_pad, 32.f + panel_end_inset, bot_pad),
                    [&]() {
                      renderCenteredColumn(ctrl, content_w, 64.f, 0.f, [&]() {
                        if (is_streaming_row) {
                          renderStreamingTailRow(ctrl, pal, *visible_indices);
                        } else if (vis_i < visible_indices->size() && (*visible_indices)[vis_i] < cur_items.size()) {
                          renderChatItem(ctrl, cur_items[(*visible_indices)[vis_i]], pal);
                        }
                      });
                    });
              };
              if (!is_streaming_row && vis_i < visible_indices->size() && (*visible_indices)[vis_i] < cur_items.size()) {
                // 所有非流式行统一保持固定 MemoScope 槽位深度（活态→定型切换零 Hook 状态重置）：
                // 实时/动态依赖外部状态的行分配单调递增键强制重跑，已定型历史行按完整依赖哈希跳过重组
                const auto& item = cur_items[(*visible_indices)[vis_i]];
                const bool agent_running = ctrl->isAgentRunning();
                uint64_t h = 0;
                if (canMemoizeChatItem(item, agent_running)) {
                  const auto& cfg = ctrl->config();
                  h = 14695981039346656037ULL;
                  auto mix = [&](uint64_t v) noexcept {
                    h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
                  };
                  mix(ctrl->chatViewGeneration());
                  mix(ctrl->uiPluginHost().chatPluginUiGeneration());
                  mix(ctrl->sessionSwitchSeq());
                  mix(item.stable_id);
                  mix(item.revision);
                  mix(static_cast<uint64_t>(item.collapsed) |
                      (static_cast<uint64_t>(item.is_final_turn) << 1) |
                      (static_cast<uint64_t>(item.group_live) << 2) |
                      (static_cast<uint64_t>(item.interrupted) << 3) |
                      (static_cast<uint64_t>(item.stable_id == last_user_id) << 4) |
                      (static_cast<uint64_t>(item.feedback + 2) << 5));
                  mix(static_cast<uint64_t>(agent_running) |
                      (static_cast<uint64_t>(ctrl->isDarkTheme()) << 1) |
                      (static_cast<uint64_t>(ctrl->isEnglish()) << 2) |
                      (static_cast<uint64_t>(cfg.show_code_work_view) << 3) |
                      (static_cast<uint64_t>(cfg.show_usage_stats) << 4) |
                      (static_cast<uint64_t>(cfg.action_cards_enabled) << 5) |
                      (static_cast<uint64_t>(ctrl->isActionCardNoticeDismissed()) << 6) |
                      (static_cast<uint64_t>(ctrl->isActiveWorkspaceRemote()) << 7) |
                      (static_cast<uint64_t>(ctrl->activeSubagentLineage().is_subagent) << 8) |
                      (static_cast<uint64_t>(ctrl->focusedChatNodeId() == item.stable_id) << 9) |
                      (static_cast<uint64_t>(can_fork_active) << 10));
                  mix(cur_dismiss_epoch);
                  mix((static_cast<uint64_t>(pal.bg_canvas.argb) << 32) | static_cast<uint64_t>(pal.accent.argb));
                  mix(static_cast<uint64_t>(pal.text_primary.argb));
                  mix(std::hash<std::string>{}(cfg.step_display_mode));
                  mix(static_cast<uint64_t>(std::lround(ctrl->resolvedBodyFontSize() * 10.f)));
                  mix(static_cast<uint64_t>(std::lround(ctrl->codeFontSizePx() * 10.f)));
                  mix(ctrl->chatInlineCodeResolverKey());
                  mix(static_cast<uint64_t>(std::lround(content_w * 2.f)));
                  mix(static_cast<uint64_t>(std::lround(pane_w * 2.f)));
                  mix(static_cast<uint64_t>(std::lround(panel_end_inset * 2.f)));
                  mix(static_cast<uint64_t>(std::lround(top_pad * 2.f)));
                  mix(static_cast<uint64_t>(std::lround(bot_pad * 2.f)));
                  h &= ~(1ULL << 63);
                } else {
                  static uint64_t s_live_row_nonce = 0;
                  h = (++s_live_row_nonce) | (1ULL << 63);
                }
                el::ui::MemoScope(h, emitRow);
              } else {
                emitRow();
              }
            };

            el::ui::Key(ctrl->sessionSwitchSeq(), [&]() {
              // Scope 隔离 VirtualList 内部滚动与流式对话版本槽，防止脏读泄漏到标题栏/侧栏/输入框/右侧栏 Scope
              el::ui::Scope([&]() {
                ctrl->observeChatStream();
                el::Modifier vl_mod = el::Mod().fillMaxSize().clipContent();
                if (stream_opacity < 0.999f) {
                  vl_mod.opacity(stream_opacity);
                  if (stream_slide_y > 0.05f) vl_mod.translate(0.f, stream_slide_y);
                }
                el::ui::VirtualList(cvl, std::move(vl_mod));
              });
            });

            // 仅当超大历史会话加载超过 140ms 时平滑淡入骨架屏覆盖层（普通会话零闪烁）
            el::ui::Key(0xD514u, [&]() {
              const bool show_skeleton = ctrl->isSessionLoadSkeletonVisible() && visible_indices->empty();
              renderPresenceFadeSlide(
                  show_skeleton, 6.f, el::Mod().fillMaxSize(),
                  [&]() {
                    renderCenteredColumn(ctrl, content_w, 64.f, 0.f, [&]() {
                      el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 24.f).gapSize(18.f), [&]() {
                        el::ui::Row(
                            el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center),
                            [&]() {
                              renderStatusPulseDot(7.f, pal.accent, true);
                              el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                              lf.size = 13.f;
                              el::ui::TextProps lp{ctrl->tr(L"正在加载历史对话…", L"Loading conversation history…"),
                                                   el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                              lp.fontSpec = &lf;
                              el::ui::Text(lp);
                            });

                        const bool dark = ctrl->isDarkTheme();
                        el::ui::Key(0x534B4C54ULL, [&]() {
                          auto sk_tick = usePaintTick();
                          el::ui::PaintBoxProps sk_pb;
                          sk_pb.paint = [dark, sk_tick](el::Canvas& cv, const el::Rect& r) {
                            if (r.w < 40.f || r.h < 40.f) return;
                            const el::Color base = dark ? el::Color(0x18FFFFFFu) : el::Color(0x0D0F1115u);
                            const el::Color hi = dark ? el::Color(0x28FFFFFFu) : el::Color(0x180F1115u);
                            const float phase = el::isReducedMotion()
                                                    ? -1.f
                                                    : static_cast<float>(std::fmod(el::animationNowMs(), 1400.0) / 1400.0);
                            auto drawBar = [&](float x, float y, float w, float h, float rad) {
                              const el::Rect br{r.x + x, r.y + y, std::max(0.f, w), h};
                              cv.fillRoundRect(br, rad, base);
                              if (phase >= 0.f && br.w > 8.f) {
                                cv.pushRoundRectClip(br, rad);
                                const float band_w = std::max(64.f, r.w * 0.35f);
                                const float bx = r.x - band_w + phase * (r.w + band_w * 2.f);
                                const el::Rect strip{bx, br.y, band_w, br.h};
                                el::LinearGradient grad =
                                    el::LinearGradient::horizontal(strip, hi.withAlpha(0.f), hi.withAlpha(0.f));
                                grad.stops[0] = {0.f, hi.withAlpha(0.f)};
                                grad.stops[1] = {0.5f, hi};
                                grad.stops[2] = {1.f, hi.withAlpha(0.f)};
                                grad.count = 3;
                                cv.fillRectGradient(strip, grad);
                                cv.popClip();
                              }
                            };
                            const float uw = std::min(r.w * 0.42f, 280.f);
                            drawBar(r.w - uw, 0.f, uw, 34.f, 12.f);
                            drawBar(0.f, 54.f, r.w * 0.88f, 14.f, 6.f);
                            drawBar(0.f, 78.f, r.w * 0.72f, 14.f, 6.f);
                            drawBar(0.f, 102.f, r.w * 0.56f, 14.f, 6.f);
                            drawBar(0.f, 136.f, r.w * 0.32f, 24.f, 8.f);
                            drawBar(0.f, 174.f, r.w * 0.82f, 14.f, 6.f);
                            drawBar(0.f, 198.f, r.w * 0.64f, 14.f, 6.f);
                            if (phase >= 0.f) schedulePaintTick(sk_tick, r, 1.f, 1.0 / 30.0);
                          };
                          el::ui::PaintBox(sk_pb, el::Mod().fillMaxWidth().fixedHeight(220.f));
                        });
                      });
                    });
                  },
                  150, 90);
            });

            if (!ctrl->isLoadingActiveSession() && !ctrl->activeSessionLoadError().empty() &&
                visible_indices->empty()) {
              el::ui::Key(0xD515u, [&]() {
                el::ui::Box(el::Mod().fillMaxWidth().padding(0.f, 0.f, panel_end_inset, 0.f), [&]() {
                  renderCenteredColumn(ctrl, content_w, 64.f, 0.f, [&]() {
                    el::ui::Row(
                        el::Mod().fillMaxWidth().padding(12.f, 10.f).margin(el::Edges(0.f, 16.f, 0.f, 0.f))
                            .background(pal.danger.withAlpha(0.08f)).border(pal.danger.withAlpha(0.28f), 1.f)
                            .radius(12.f).gapSize(8.f).alignItems(el::Align::Center),
                        [&]() {
                          renderDshIcon(DshIcon::InfoCircle, 15.f, pal.danger);
                          el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
                          ef.size = 13.f;
                          el::ui::TextProps ep{ctrl->activeSessionLoadError(), el::Tk::kFontBase, el::Tk::kColorDanger};
                          ep.fontSpec = &ef;
                          ep.selectable = true;
                          el::ui::Text(ep, el::Mod().growWeight(1.f));
                        });
                  });
                });
              });
            }

            // 左侧居中轮次刻度导航条：独立 Key 隔离 Hook 槽位，避免跨 2 轮或 900px 阈值时破坏后续 WidthDragState
            const int cur_active_turn = active_turn_ui.get() > 0 ? active_turn_ui.get() : chat_vl->active_turn;
            el::ui::Key(0xD5A01u, [&]() {
              renderTurnNavigator(
                  ctrl, pal, cur_active_turn, panel_end_inset,
                  [ctrl, visible_indices, header_rows, chat_vl, active_turn_ui](const TurnNavItem& nav) mutable {
                    if (!nav.loaded) {
                      ctrl->loadEarlierTurnsToTurn(nav.turn);
                      return;
                    }
                    if (visible_indices->empty()) return;
                    auto it = std::lower_bound(visible_indices->begin(), visible_indices->end(), nav.anchor_item_index);
                    size_t v_idx = 0;
                    if (it != visible_indices->end()) {
                      v_idx = static_cast<size_t>(std::distance(visible_indices->begin(), it));
                    } else {
                      v_idx = visible_indices->size() - 1;
                    }
                    const size_t target_v = header_rows + v_idx;
                    chat_vl->active_turn = nav.turn;
                    active_turn_ui.set(nav.turn);
                    if (chat_vl->has_api) {
                      if (chat_vl->api.setSticking) chat_vl->api.setSticking(false);
                      if (chat_vl->api.scrollToIndexWithInset) {
                        chat_vl->api.scrollToIndexWithInset(target_v, 24.f, 220);
                      } else if (chat_vl->api.scrollToIndexSmooth) {
                        chat_vl->api.scrollToIndexSmooth(target_v, 220);
                      } else if (chat_vl->api.scrollToIndex) {
                        chat_vl->api.scrollToIndex(target_v);
                      }
                    }
                  });
            });

            // 底部 36px 非交互穿透线性渐隐遮罩
            renderBottomFadeOverlay(pal.bg_canvas, 36.f);

            // 左右 10px 聊天列拖拽调宽手柄（正文外扩 24px，最小 640px，边留白 176px，滚轮透传，松手持久化，双击复位，失焦取消恢复）
            const float side_x = std::max(0.f, (pane_w - panel_end_inset - content_w) * 0.5f);
            struct WidthDragState {
              bool dragging = false;
              bool moved = false;
              bool right_side = false;
              float start_x = 0.f;
              float start_w = 0.f;
              float start_saved_w = 0.f;
              float start_scale = 2.f;
              float live_w = 0.f;
              float pointer_y = -1.f;
              int64_t last_click_ms = 0;
            };
            auto wdrag = el::ui::UseMemo<std::shared_ptr<WidthDragState>>(
                1u, []() { return std::make_shared<WidthDragState>(); });
            auto handleDragMoveOrUp = [ctrl, wdrag, pane_w](el::Event& ev) -> bool {
              if (ev.type == el::EventType::PointerMove && wdrag->dragging) {
                const float dx = ev.windowPos.x - wdrag->start_x;
                if (std::abs(dx) > 1.f) wdrag->moved = true;
                // 按起手时是否处于停靠让位态锁定缩放比例（1x / 2x），防止跨阈值拖拽宽度跳变
                const float delta = wdrag->right_side ? (dx * wdrag->start_scale) : (-dx * wdrag->start_scale);
                const float max_w = std::max(640.f, pane_w - 176.f);
                wdrag->live_w = std::clamp(wdrag->start_w + delta, 640.f, max_w);
                wdrag->pointer_y = ev.pos.y;
                ctrl->setChatContentWidth(wdrag->live_w, false);
                ev.stop();
                return true;
              }
              if (ev.type == el::EventType::PointerUp && wdrag->dragging) {
                wdrag->dragging = false;
                // 窗口失焦或异常取消拖拽时引擎会合成哨兵坐标（< -1e5），恢复拖拽前宽度且不落盘
                if (ev.windowPos.x < -1e5f) {
                  ctrl->setChatContentWidth(wdrag->start_saved_w, false);
                } else if (wdrag->moved && wdrag->live_w > 0.f) {
                  ctrl->setChatContentWidth(wdrag->live_w, true);
                }
                wdrag->moved = false;
                ev.stop();
                return true;
              }
              return false;
            };
            // 左右调宽手柄各自按本侧留白独立计算宽度与显隐
            // 停靠面板让位期间即使左侧留白 <= 48px 隐藏左手柄，右手柄仍以 10px 保留在正文与面板之间
            const float left_handle_w = std::clamp((pane_w - panel_end_inset - content_w) * 0.5f - 48.f, 0.f, 10.f);
            const float right_handle_w = std::clamp((pane_w + panel_end_inset - content_w) * 0.5f - 48.f, 0.f, 10.f);
            auto renderResizeStrip = [&](bool is_right, float strip_w) {
              auto grip_live = el::ui::UseMemo<std::shared_ptr<WidthGripLiveState>>(
                  is_right ? 0x574752u : 0x57474Cu,
                  []() { return std::make_shared<WidthGripLiveState>(); });
              const float eff_w = std::max(1.f, strip_w);
              const float left_pad = is_right ? std::min(pane_w - eff_w, side_x + content_w + 24.f)
                                              : std::max(0.f, side_x - 24.f - eff_w);
              el::EmitSpec strip_wrap;
              strip_wrap.kind = el::ComponentKind::Box;
              strip_wrap.layout = el::LayoutKind::Stack;
              strip_wrap.hitTestable = false;
              strip_wrap.inert = false;
              el::Emit(
                  strip_wrap,
                  el::Mod()
                      .fillMaxSize()
                      .padding(left_pad, 0.f, 0.f, 0.f)
                      .alignItems(el::Align::Start)
                      .justifyContent(el::Justify::Start),
                  [&]() {
                    auto gvis = std::make_shared<WidthGripVisual>();
                    gvis->grip_color = pal.text_muted;
                    gvis->live = grip_live;
                    gvis->dragging_this = (wdrag->dragging && wdrag->right_side == is_right);
                    gvis->drag_y = wdrag->pointer_y;

                    el::EmitSpec grip_spec;
                    grip_spec.kind = el::ComponentKind::PaintBox;
                    grip_spec.layout = el::LayoutKind::Stack;
                    grip_spec.visual = gvis;
                    grip_spec.draw = drawWidthGrip;
                    grip_spec.hitTestable = true;
                    grip_spec.onEvent = [ctrl, chat_vl, wdrag, grip_live, is_right, content_w,
                                         panel_end_inset, handleDragMoveOrUp](el::Event& ev) mutable {
                      if (ev.type == el::EventType::Wheel && !ev.ctrl && ev.wheel != 0.f &&
                          chat_vl->has_api && chat_vl->api.scrollBy) {
                        chat_vl->api.scrollBy(-ev.wheel * 48.f);
                        ev.stop();
                        return true;
                      }
                      if (ev.type == el::EventType::PointerEnter) {
                        grip_live->hovered = true;
                        grip_live->hover_y = ev.pos.y;
                        el::requestPaintRect(ev.bounds);
                        return false;
                      }
                      if (ev.type == el::EventType::PointerLeave) {
                        if (grip_live->hovered) {
                          grip_live->hovered = false;
                          el::requestPaintRect(ev.bounds);
                        }
                        return false;
                      }
                      if (ev.type == el::EventType::PointerMove && !wdrag->dragging && grip_live->hovered) {
                        if (std::abs(ev.pos.y - grip_live->hover_y) >= 1.f) {
                          grip_live->hover_y = ev.pos.y;
                          el::requestPaintRect(ev.bounds);
                        }
                        return false;
                      }
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        const int64_t now = nowEpochMs();
                        if (now - wdrag->last_click_ms < 320) {
                          ctrl->setChatContentWidth(0.f, true);
                          wdrag->dragging = false;
                          wdrag->moved = false;
                          wdrag->live_w = 0.f;
                          wdrag->last_click_ms = 0;
                          ev.stop();
                          return true;
                        }
                        wdrag->last_click_ms = now;
                        wdrag->dragging = true;
                        wdrag->moved = false;
                        wdrag->right_side = is_right;
                        wdrag->start_x = ev.windowPos.x;
                        wdrag->start_w = content_w;
                        wdrag->start_saved_w = ctrl->chatContentWidth();
                        wdrag->start_scale = (panel_end_inset > 0.5f) ? 1.f : 2.f;
                        wdrag->live_w = content_w;
                        wdrag->pointer_y = ev.pos.y;
                        el::requestCompose();
                        ev.stop();
                        return true;
                      }
                      return handleDragMoveOrUp(ev);
                    };
                    el::Emit(
                        grip_spec,
                        el::Mod().fixedWidth(eff_w).fillMaxHeight().cursorShape(el::CursorShape::SizeWE),
                        [&]() {});
                  });
            };
            el::ui::Key(0xD591u, [&]() {
              if (left_handle_w >= 1.f || (wdrag->dragging && !wdrag->right_side)) {
                renderResizeStrip(false, left_handle_w >= 1.f ? left_handle_w : 10.f);
              }
            });
            el::ui::Key(0xD592u, [&]() {
              if (right_handle_w >= 1.f || (wdrag->dragging && wdrag->right_side)) {
                renderResizeStrip(true, right_handle_w >= 1.f ? right_handle_w : 10.f);
              }
            });
            if (wdrag->dragging) {
              el::ui::Key(0xD593u, [&]() {
                el::ui::Stack(
                    el::Mod().fillMaxSize().cursorShape(el::CursorShape::SizeWE),
                    handleDragMoveOrUp,
                    [&]() {});
              });
            }

            // 悬浮「回到底部」圆形按钮（仅当实际可滚动且距底超过 25px 时显现，避免短列表误显）
            const bool show_to_bottom = ctrl->hasLaterTurns() || (
                !at_bottom_ui.get() &&
                (!chat_vl->has_api || !chat_vl->api.maxScroll || !chat_vl->api.currentOffset ||
                 (chat_vl->api.maxScroll() - chat_vl->api.currentOffset()) > 25.f));
            const float right_pad = std::max(32.f + panel_end_inset, (pane_w - content_w + panel_end_inset) * 0.5f);
            el::EmitSpec to_bot_wrap;
            to_bot_wrap.kind = el::ComponentKind::Box;
            to_bot_wrap.layout = el::LayoutKind::Stack;
            to_bot_wrap.hitTestable = false;
            to_bot_wrap.inert = false;
            el::Emit(
                to_bot_wrap,
                el::Mod()
                    .fillMaxSize()
                    .padding(0.f, 0.f, right_pad, 16.f)
                    .justifyContent(el::Justify::End)
                    .alignItems(el::Align::End),
                [&]() {
                  renderPresenceFadeSlide(
                      show_to_bottom, 8.f, el::Mod(),
                      [&]() {
                        auto vis = std::make_shared<ToBottomBtnVisual>();
                        vis->bg_rest = pal.bg_elevated;
                        vis->bg_hover = pal.bg_elevated_btn_hover;
                        vis->stroke = pal.border_card;
                        vis->shadow = ctrl->isDarkTheme() ? el::Color(0x40000000u) : el::Color(0x160F1115u);

                        el::EmitSpec spec;
                        spec.kind = el::ComponentKind::Box;
                        spec.layout = el::LayoutKind::Row;
                        spec.visual = vis;
                        spec.draw = drawToBottomBtn;
                        spec.interactionPaint = el::InteractionPaintPolicy::Animated;
                        spec.hitTestable = true;
                        spec.onEvent = el::ui::makeClickHandler([ctrl, chat_vl]() {
                          if (ctrl->hasLaterTurns()) {
                            // 回到最新尾窗为异步重载，待尾窗落盘投影应用完成后再自动贴底滚动
                            ctrl->returnToLatestTurns();
                            return;
                          }
                          if (chat_vl->has_api) {
                            if (chat_vl->api.scrollToEndSmooth) chat_vl->api.scrollToEndSmooth(220);
                            else if (chat_vl->api.scrollToEnd) chat_vl->api.scrollToEnd();
                          }
                        });
                        el::Emit(
                            spec,
                            el::Mod()
                                .fixedWidth(34.f)
                                .fixedHeight(34.f)
                                .alignItems(el::Align::Center)
                                .justifyContent(el::Justify::Center)
                                .cursorShape(el::CursorShape::Hand),
                            [&]() { renderVecIcon(L"chevron-down", 16.f, pal.text_primary); });
                      });
                });
            el::ui::Key(0xD5A08u, [&]() { renderSessionPanelDocked(ctrl, pal); });
            el::ui::Key(0xD5A09u, [&]() { renderSessionPanelOverlay(ctrl, pal); });
            el::ui::Key(0xD5A0Au, [&]() { renderChatPluginCornerOverlays(ctrl, pal, panel_end_inset); });
            });
          });
          });
        }

        // 底部统一输入席位分发与状态栏（与消息流共享同一 160ms 平滑 panel_end_inset）
        const bool has_inner_scroll_seat =
            ctrl->pendingApproval().has_value() || ctrl->pendingUserQuestion().has_value();
        el::ui::Column(
            el::Mod().fillMaxWidth().padding(16.f, 0.f, 16.f + panel_end_inset, 4.f).gapSize(4.f),
            [chat_vl, has_inner_scroll_seat](el::Event& ev) {
              if (!has_inner_scroll_seat && ev.type == el::EventType::Wheel && !ev.shift && !ev.ctrl &&
                  ev.wheel != 0.f && chat_vl->has_api && chat_vl->api.scrollBy) {
                chat_vl->api.scrollBy(-ev.wheel * 48.f);
                ev.stop();
                return true;
              }
              return false;
            },
            [&]() {
              el::ui::Scope([&]() {
                const float effective_composer_w =
                    std::min(composer_w, std::max(280.f, resolveCenterPaneWidth(ctrl) - 32.f - panel_end_inset));
                renderCenteredColumn(ctrl, composer_w, 32.f, 4.f, [&]() {
                  renderSendErrorBanner(ctrl, pal);
                  // React 座位 conversation.input.overlay（无条目时不占位）
                  if (ctrl->uiPluginHost().seatHasEntries("conversation.input.overlay")) {
                    if (auto seat = ctrl->uiPluginHost().seatSurface("conversation.input.overlay")) {
                      seat->bindToCurrentWindow();
                      el::ui::Key(0x53494F56u, [seat]() {
                        el::ui::NativeWebViewProps wp;
                        wp.controller = seat->controller();
                        wp.visible = true;
                        wp.showToolbar = false;
                        wp.devTools = true;
                        wp.airspaceAutoHide = true;
                        el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().fixedHeight(36.f));
                      });
                    }
                  }
                  renderComposerCard(ctrl, pal, effective_composer_w, false);
                  renderComposerStatusDock(ctrl, pal);
                });
              });
            });
      });
}

}  // namespace dsh::ui
