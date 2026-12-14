#include "ui/views/shell/recovery_banner_view.h"

#include "base/utf.h"
#include "plugin/services/session_auto_resume_service.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>

namespace dsh::ui {

namespace {

void renderPillAction(std::wstring_view label,
                      el::Color rest_bg,
                      el::Color hover_bg,
                      el::TokenId fg_tok,
                      el::Color border_col,
                      std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(24.f)
          .padding(10.f, 0.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(el::CursorShape::Hand),
      rest_bg, hover_bg, 6.f, border_col, 1.f,
      [cb = std::move(on_click)](el::Event& ev) {
        if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
        if (cb) cb();
        ev.stop();
        return true;
      },
      [&]() {
        el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
        fs.size = 12.f;
        fs.weight = 500;
        el::ui::TextProps tp{label, el::Tk::kFontBase, fg_tok};
        tp.fontSpec = &fs;
        tp.maxLines = 1;
        el::ui::Text(tp);
      });
}

}  // namespace

void renderAutoResumeBanner(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            float content_width,
                            float end_inset) {
  auto svc = ctrl->autoResumeService();
  if (!svc) return;
  const auto snap = svc->snapshot();
  if (!snap.enabled || (snap.awaiting_decision.empty() && snap.last_report.empty())) return;

  const bool en = ctrl->isEnglish();
  const float card_w = std::max(320.f, std::min(content_width, 760.f));

  el::ui::Row(
      el::Mod().fillMaxWidth().justifyContent(el::Justify::Center).padding(12.f, 6.f, 12.f + end_inset, 2.f),
      [&]() {
        el::ui::Column(
            el::Mod()
                .fixedWidth(card_w)
                .background(pal.bg_surface)
                .border(snap.awaiting_decision.empty() ? pal.border_card : pal.accent, 1.f)
                .radius(10.f)
                .padding(14.f, 10.f)
                .gapSize(8.f),
            [&]() {
              if (!snap.awaiting_decision.empty()) {
                el::ui::Row(
                    el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f),
                    [&]() {
                      renderDshIcon(DshIcon::InfoCircle, 15.f, pal.accent);
                      const std::wstring hdr =
                          en ? (L"Previous restart exited quickly — " +
                                std::to_wstring(snap.awaiting_decision.size()) +
                                L" interrupted session(s) awaiting confirmation")
                             : (L"检测到上一次进程异常快速退出，有 " +
                                std::to_wstring(snap.awaiting_decision.size()) +
                                L" 个中断会话等待确认是否续跑");
                      el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
                      fs.size = 12.5f;
                      fs.weight = 600;
                      el::ui::TextProps tp{hdr, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &fs;
                      el::ui::Text(tp, el::Mod().growWeight(1.f));

                      renderPillAction(
                          ctrl->tr(L"全部继续", L"Resume all"),
                          pal.accent_soft, pal.bg_hover, el::Tk::kColorPrimary, pal.accent,
                          [svc]() { svc->resumeAllPending(); });
                      renderPillAction(
                          ctrl->tr(L"忽略", L"Dismiss"),
                          pal.bg_card_fill, pal.bg_hover, el::Tk::kColorTextSecondary, pal.border_card,
                          [svc]() { svc->dismissAllPending(); });
                    });

                for (size_t i = 0; i < snap.awaiting_decision.size() && i < 4; ++i) {
                  const auto& item = snap.awaiting_decision[i];
                  const std::wstring label = item.title.empty()
                                                 ? utf::utf8ToWide(item.session_id)
                                                 : utf::utf8ToWide(item.title);
                  el::ui::Row(
                      el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f).padding(4.f, 2.f),
                      [&]() {
                        el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
                        fs.size = 12.f;
                        el::ui::TextProps tp{label, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        tp.fontSpec = &fs;
                        tp.maxLines = 1;
                        tp.ellipsis = true;
                        el::ui::Text(tp, el::Mod().growWeight(1.f));
                        renderPillAction(
                            ctrl->tr(L"继续", L"Resume"),
                            pal.bg_card_fill, pal.bg_hover, el::Tk::kColorTextPrimary, pal.border_card,
                            [svc, sid = item.session_id]() { svc->resumeSession(sid); });
                        renderPillAction(
                            ctrl->tr(L"打开", L"Open"),
                            el::Color(0u), pal.bg_hover, el::Tk::kColorTextSecondary, pal.border_card,
                            [ctrl, sid = item.session_id]() { ctrl->selectSession(sid); });
                      });
                }
              } else if (!snap.last_report.empty()) {
                int ok_cnt = 0;
                int fail_cnt = 0;
                for (const auto& r : snap.last_report) {
                  if (r.resumed) ++ok_cnt;
                  else ++fail_cnt;
                }
                el::ui::Row(
                    el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f),
                    [&]() {
                      renderDshIcon(DshIcon::CheckMark, 14.f, pal.accent);
                      const std::wstring summary =
                          en ? (L"Auto-resumed " + std::to_wstring(ok_cnt) + L" interrupted session(s)" +
                                (fail_cnt > 0 ? (L", " + std::to_wstring(fail_cnt) + L" failed") : L""))
                             : (L"已自动续跑 " + std::to_wstring(ok_cnt) + L" 个被重启中断的会话" +
                                (fail_cnt > 0 ? (L"，" + std::to_wstring(fail_cnt) + L" 个失败") : L""));
                      el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
                      fs.size = 12.5f;
                      el::ui::TextProps tp{summary, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &fs;
                      el::ui::Text(tp, el::Mod().growWeight(1.f));

                      if (snap.last_report.size() == 1 && snap.last_report[0].resumed) {
                        renderPillAction(
                            ctrl->tr(L"查看会话", L"View"),
                            pal.bg_card_fill, pal.bg_hover, el::Tk::kColorTextPrimary, pal.border_card,
                            [ctrl, sid = snap.last_report[0].session_id]() { ctrl->selectSession(sid); });
                      }
                      renderPillAction(
                          ctrl->tr(L"关闭", L"Close"),
                          el::Color(0u), pal.bg_hover, el::Tk::kColorTextSecondary, pal.border_card,
                          [svc]() { svc->dismissReport(); });
                    });
              }
            });
      });
}

}  // namespace dsh::ui
