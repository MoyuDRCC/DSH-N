#pragma once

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

namespace chat_center_detail {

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

void renderChatCenterToBottom(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const std::shared_ptr<ChatVlHandle>& chat_vl,
                              bool at_bottom,
                              float pane_w,
                              float content_w,
                              float panel_end_inset);

void renderChatCenterComposer(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const std::shared_ptr<ChatVlHandle>& chat_vl,
                              float composer_w,
                              float panel_end_inset);

}  // namespace chat_center_detail

}  // namespace dsh::ui
