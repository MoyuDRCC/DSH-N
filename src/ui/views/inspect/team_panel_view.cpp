#include "ui/views/inspect/inspect_views.h"

#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <string_view>

namespace dsh::ui {

namespace {

void renderMenuItemSurface(const DshPalette& pal,
                           float height,
                           std::function<void()> on_click,
                           el::Slot content) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fillMaxWidth()
          .fixedHeight(height)
          .padding(8.f, 0.f)
          .gapSize(8.f)
          .alignItems(el::Align::Center)
          .cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
      [on_click = std::move(on_click)](el::Event& ev) {
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          if (on_click) on_click();
          ev.stop();
          return true;
        }
        return false;
      },
      std::move(content));
}

}  // namespace

void renderModelMenuTeamRow(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            std::function<void()> on_open_pane) {
  if (!ctrl->canConfigureTeamMode()) return;
  const bool enabled = ctrl->isTeamModeEnabled();
  const std::wstring_view state_lbl = enabled ? ctrl->tr(L"开启", L"On") : ctrl->tr(L"关闭", L"Off");

  renderMenuItemSurface(pal, 34.f, std::move(on_open_pane), [&]() {
    el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
    lf.size = 13.f;
    el::ui::TextProps lp{ctrl->tr(L"智能体团队协作", L"Agent teamwork"),
                         el::Tk::kFontBase, el::Tk::kColorTextPrimary};
    lp.fontSpec = &lf;
    el::ui::Text(lp);

    el::ui::Box(el::Mod().growWeight(1.f));
    el::FontSpec vf = el::Tok::font(el::Tk::kFontBase);
    vf.size = 12.5f;
    el::ui::TextProps vp{state_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
    vp.fontSpec = &vf;
    el::ui::Text(vp);
    renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_muted);
  });
}

void renderModelMenuTeamPane(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             std::function<void()> on_back,
                             std::function<void()> on_dismiss_popover) {
  const bool cur_on = ctrl->isTeamModeEnabled();
  auto applyToggle = [ctrl, on_dismiss_popover](bool next_on) {
    if (!next_on && !ctrl->activeSessionId().empty() &&
        (ctrl->activeTurnCount() > 0 || ctrl->isAgentRunning())) {
      if (on_dismiss_popover) on_dismiss_popover();
    }
    ctrl->requestSetTeamMode(next_on);
  };

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
    renderMenuItemSurface(pal, 30.f, std::move(on_back), [&]() {
      renderDshIcon(DshIcon::ChevronLeft, 13.5f, pal.text_secondary);
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 13.f;
      hf.weight = 600;
      el::ui::TextProps hp{ctrl->tr(L"智能体团队协作", L"Agent teamwork"),
                           el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      hp.fontSpec = &hf;
      el::ui::Text(hp);
    });

    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));

    // 左侧标签与右侧 Switch 分离响应点击，避免 Switch 滑块点击冒泡导致二次翻转
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(36.f)
            .padding(8.f, 0.f)
            .gapSize(10.f)
            .alignItems(el::Align::Center),
        el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f, {},
        [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod()
                  .growWeight(1.f)
                  .fillMaxHeight()
                  .alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), el::Color(0u), 0.f, el::Color(0u), 0.f,
              [cur_on, applyToggle](el::Event& ev) {
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  applyToggle(!cur_on);
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
                el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                lf.size = 13.f;
                lf.weight = 500;
                el::ui::TextProps lp{ctrl->tr(L"开启智能体团队协作", L"Enable agent teamwork"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                lp.fontSpec = &lf;
                el::ui::Text(lp);
              });

          el::ui::SwitchProps sw;
          sw.checked = cur_on;
          sw.onChange = [applyToggle](bool v) { applyToggle(v); };
          el::ui::Switch(sw);
        });

    el::ui::Box(el::Mod().fillMaxWidth().padding(8.f, 2.f, 8.f, 6.f), [&]() {
      el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
      df.size = 12.f;
      df.lineHeight = 18.f;
      el::ui::TextProps dp{
          ctrl->tr(L"通过共享任务板协调多个智能体的分工与进度，复杂任务表现更佳，token 开销也相应更高。",
                   L"Coordinate work and progress across agents with a shared task board for better results on complex tasks, with correspondingly higher token costs."),
          el::Tk::kFontBase, el::Tk::kColorTextSecondary};
      dp.fontSpec = &df;
      el::ui::Text(dp, el::Mod().fillMaxWidth());
    });
  });
}

void renderTeamDisableConfirmModal(const std::shared_ptr<AppController>& ctrl) {
  el::ui::DialogProps dp;
  dp.title = ctrl->tr(L"确认关闭智能体团队协作？", L"Disable agent teamwork?");
  dp.width = 440.f;
  dp.onClose = [ctrl]() { ctrl->cancelDisableTeamMode(); };
  el::ui::Dialog(
      dp,
      [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
          el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
          bf.size = 13.5f;
          bf.lineHeight = 20.f;

          el::ui::TextProps p1{
              ctrl->tr(L"对话过程中关闭智能体团队协作，将停止共享任务工具和团队协调指令。",
                       L"Disabling agent teamwork during a conversation stops the use of shared task tools and team coordination instructions."),
              el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          p1.fontSpec = &bf;
          el::ui::Text(p1, el::Mod().fillMaxWidth());

          el::ui::TextProps p2{
              ctrl->tr(L"关闭后可能影响缓存复用、增加后续 token 用量与开销，并影响当前任务的协作效果。",
                       L"Disabling it may affect cache reuse, increase subsequent token usage and costs, and affect collaboration on the current task."),
              el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          p2.fontSpec = &bf;
          el::ui::Text(p2, el::Mod().fillMaxWidth());
        });
      },
      ctrl->isTeamDisableConfirmOpen(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel_btn;
          cancel_btn.label = ctrl->tr(L"取消", L"Cancel");
          cancel_btn.onClick = [ctrl]() { ctrl->cancelDisableTeamMode(); };
          el::ui::Button(cancel_btn);

          el::ui::ButtonProps ok_btn;
          ok_btn.label = ctrl->tr(L"确认关闭", L"Disable");
          ok_btn.type = el::ui::ButtonType::Danger;
          ok_btn.onClick = [ctrl]() { ctrl->confirmDisableTeamMode(); };
          el::ui::Button(ok_btn);
        });
      });
}

}  // namespace dsh::ui
