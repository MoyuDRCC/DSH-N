#include "ui/views/inspect/jobs_panel_view.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/runtime/job_manager.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>
#include <unordered_set>

namespace dsh::ui {

namespace {

constexpr size_t kJobsFoldLimit = 5;

std::wstring formatElapsed(int64_t ms) {
  const int64_t s = std::max<int64_t>(0, ms / 1000);
  if (s < 60) return std::to_wstring(s) + L"s";
  const int64_t m = s / 60;
  const int64_t rs = s % 60;
  return std::to_wstring(m) + L"m " + std::to_wstring(rs) + L"s";
}

}  // namespace

int countRunningSessionJobs(const std::string& session_id) {
  int cnt = 0;
  for (const auto& j : exec::BackgroundJobManager::shared().listJobs(session_id)) {
    if (j.isRunning()) ++cnt;
  }
  return cnt;
}

void renderJobsSection(const std::shared_ptr<AppController>& ctrl,
                       const DshPalette& pal,
                       bool in_dock) {
  (void)in_dock;
  const std::string sid = ctrl->activeSessionId();
  // 按会话 ID 隔离 Key，避免切换会话串台与父 Popover 邻近条件区偏移槽位
  el::ui::Key(0x6A6F62730000ULL ^ std::hash<std::string>{}(sid), [&]() {
  const auto jobs = exec::BackgroundJobManager::shared().listJobs(sid);

  auto expanded_job_id = el::ui::UseState(std::string{});
  auto armed_kill_job = el::ui::UseState(std::string{});
  auto armed_kill_until_ms = el::ui::UseState<int64_t>(0);
  auto show_settled = el::ui::UseState(false);
  auto fold_expanded = el::ui::UseState(false);
  auto live_tick_pending = el::ui::UseState(false);

  std::vector<exec::JobView> live;
  std::vector<exec::JobView> settled;
  for (const auto& j : jobs) {
    if (j.isRunning()) {
      live.push_back(j);
    } else if (!ctrl->isSettledJobCleared(sid, j.job_id)) {
      settled.push_back(j);
    }
  }

  // 存在运行中作业时用 postDelayed(1.0s) 驱动重组刷新耗时与实时输出，无运行作业时零定时器零唤醒
  if (!live.empty() && !live_tick_pending.peek()) {
    live_tick_pending.mutate() = true;
    el::postDelayed(1.0, [live_tick_pending]() mutable {
      if (!live_tick_pending.valid()) return;
      live_tick_pending.mutate() = false;
      el::requestCompose();
    });
  }

  const int64_t now_ms = nowEpochMs();
  if (!armed_kill_job.peek().empty() && now_ms > armed_kill_until_ms.peek()) {
    armed_kill_job.mutate().clear();
    armed_kill_until_ms.mutate() = 0;
  }

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
    // 分区标题与 Settled 切换 / 清理按钮（对齐原版 JobsSection.module.css）
    el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(24.f).padding(6.f, 0.f).gapSize(6.f).alignItems(el::Align::Center), [&]() {
      renderDshIcon(DshIcon::TerminalPrompt, 13.f, pal.text_secondary);
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 12.f;
      hf.weight = 500;
      const std::wstring hdr = ctrl->isEnglish()
                                   ? (L"Background jobs (" + std::to_wstring(live.size()) + L" live)")
                                   : (L"后台任务（" + std::to_wstring(live.size()) + L" 运行中）");
      el::ui::TextProps hp{hdr, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
      hp.fontSpec = &hf;
      el::ui::Text(hp, el::Mod().growWeight(1.f));

      if (!settled.empty()) {
        if (show_settled.get()) {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedHeight(20.f).padding(6.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
              el::ui::makeActivatableHandler([ctrl, sid, settled, show_settled]() mutable {
                std::vector<std::string> ids;
                ids.reserve(settled.size());
                for (const auto& j : settled) ids.push_back(j.job_id);
                ctrl->markSettledJobsCleared(sid, ids);
                show_settled.set(false);
              }),
              [&]() {
                el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                cf.size = 11.f;
                el::ui::TextProps cp{ctrl->tr(L"清空", L"Clear"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                cp.fontSpec = &cf;
                el::ui::Text(cp);
              },
              pal.bg_active, true);
        }

        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fixedHeight(20.f).padding(6.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
            el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
            el::ui::makeActivatableHandler([show_settled]() mutable { show_settled.set(!show_settled.peek()); }),
            [&]() {
              el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
              sf.size = 11.f;
              const std::wstring lbl = show_settled.get()
                                           ? std::wstring(ctrl->tr(L"隐藏已完成", L"Hide settled"))
                                           : (ctrl->isEnglish() ? (L"Settled (" + std::to_wstring(settled.size()) + L")")
                                                                : (L"已完成 (" + std::to_wstring(settled.size()) + L")"));
              el::ui::TextProps sp{lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              sp.fontSpec = &sf;
              el::ui::Text(sp);
            },
            pal.bg_active, true);
      }
    });

    if (live.empty() && settled.empty()) {
      el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
      ef.size = 12.f;
      el::ui::TextProps ep{ctrl->tr(L"当前会话无后台任务", L"No background jobs in this session"),
                           el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      ep.fontSpec = &ef;
      el::ui::Text(ep, el::Mod().padding(6.f, 4.f));
      return;
    }

    auto renderJobRow = [&](const exec::JobView& j) {
      auto row_hover = el::ui::UseState(false);
      const bool expanded = (expanded_job_id.get() == j.job_id);
      const bool armed = (armed_kill_job.get() == j.job_id && now_ms <= armed_kill_until_ms.peek());
      const int64_t dur = j.isRunning() ? (now_ms - j.started_at_ms) : std::max<int64_t>(0, j.finished_at_ms - j.started_at_ms);
      const SessionDotState dot_st =
          j.isRunning() ? SessionDotState::Ongoing
                        : (j.wasCanceled() ? SessionDotState::Warning
                                : (j.exit_code == 0 ? SessionDotState::Done : SessionDotState::Error));
      const el::Color dot_col =
          j.isRunning() ? pal.accent
                        : (j.wasCanceled() ? pal.warning
                                : (j.exit_code == 0 ? pal.success : pal.danger));

      el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
        // 扁平 28px 无框行（对齐 JobsSection.module.css：13px 悬停 Marquee 标题 + 12px 等宽耗时 + 图标终止按钮）
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(28.f)
                .padding(6.f, 0.f)
                .gapSize(8.f)
                .alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            expanded ? pal.bg_hover : el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
            makeHoverClickHandler(row_hover, true, [expanded_job_id, jid = j.job_id]() mutable {
              expanded_job_id.set(expanded_job_id.peek() == jid ? std::string{} : jid);
            }),
            [&]() {
              renderStateDot(dot_st, dot_col, 14.f);

              const std::wstring title_w = utf::utf8ToWide(!j.description.empty() ? j.description : j.command);
              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
              tf.size = 13.f;
              tf.lineHeight = 20.f;
              renderHoverMarqueeText(title_w, tf, el::Tk::kColorTextPrimary, row_hover.get(),
                                     el::Mod().growWeight(1.f), pal.bg_hover);

              el::FontSpec df = el::Tok::font(el::Tk::kFontMono);
              df.size = 12.f;
              df.tabularNums = true;
              const std::wstring elapsed_w = formatElapsed(dur);
              el::ui::TextProps dp{elapsed_w, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
              dp.fontSpec = &df;
              el::ui::Text(dp);

              el::ui::Key(0x6A6B696CULL ^ (armed ? 1ULL : 0ULL), [&]() {
              if (j.lifecycle == exec::JobLifecycle::Running) {
                if (armed) {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fixedHeight(20.f).padding(7.f, 0.f).alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      pal.danger.withAlpha(0.16f), pal.danger.withAlpha(0.24f), 999.f,
                      pal.danger.withAlpha(0.35f), 0.5f,
                      el::ui::makeActivatableHandler([armed_kill_job, armed_kill_until_ms, jid = j.job_id, sid]() mutable {
                        (void)exec::BackgroundJobManager::shared().requestStopJob(jid, sid);
                        armed_kill_job.set(std::string{});
                        armed_kill_until_ms.set(0);
                      }),
                      [&]() {
                        el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
                        kf.size = 11.f;
                        kf.weight = 600;
                        el::ui::TextProps kp{ctrl->tr(L"再次点击停止", L"Click again to stop"), el::Tk::kFontBase, el::Tk::kColorDanger};
                        kp.fontSpec = &kf;
                        el::ui::Text(kp);
                      },
                      pal.danger.withAlpha(0.30f), true);
                } else {
                  renderDshTooltip(
                      ctrl->tr(L"停止任务", L"Stop job"), el::Placement::AboveCenter,
                      [&]() {
                        renderRowInlineIconBtn(
                            20.f, DshIcon::StopSquare, 12.f, pal.text_tertiary, pal.danger,
                            [armed_kill_job, armed_kill_until_ms, jid = j.job_id]() mutable {
                              const int64_t until = nowEpochMs() + 3000;
                              armed_kill_job.set(jid);
                              armed_kill_until_ms.set(until);
                              el::postDelayed(3.05, [armed_kill_job, armed_kill_until_ms, until]() mutable {
                                if (!armed_kill_job.valid() || !armed_kill_until_ms.valid()) return;
                                if (armed_kill_until_ms.peek() == until) {
                                  armed_kill_job.set(std::string{});
                                  armed_kill_until_ms.set(0);
                                }
                              });
                            });
                      },
                      {}, 300);
                }
              }
              });
            },
            pal.bg_active, true);

        // 展开后的限高 240px 等宽终端输出预览（复制保留未截断原文并带绿勾反馈）
        renderAnimatedDisclosure(expanded, [&]() {
          std::string raw_output = j.combined_output_preview;
          if (auto chunk = exec::BackgroundJobManager::shared().peekOutput(j.job_id, sid); chunk) {
            raw_output = chunk.value().stdout_delta;
            if (!chunk.value().stderr_delta.empty()) {
              if (!raw_output.empty()) raw_output.push_back('\n');
              raw_output += chunk.value().stderr_delta;
            }
          }
          std::string out_preview = raw_output;
          if (out_preview.size() > 4000) {
            size_t start = out_preview.size() - 4000;
            while (start < out_preview.size() &&
                   (static_cast<unsigned char>(out_preview[start]) & 0xC0u) == 0x80u) {
              ++start;
            }
            out_preview = "…\n" + out_preview.substr(start);
          }
          const std::wstring out_w = utf::utf8ToWide(out_preview);
          const std::wstring full_copy_w = utf::utf8ToWide(raw_output);
          el::ui::Column(
              el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_l1, 0.5f)
                  .radius(12.f).padding(10.f, 8.f).gapSize(4.f),
              [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
                  const std::wstring cmd_w = L"$ " + utf::utf8ToWide(j.command);
                  el::FontSpec cf = el::Tok::font(el::Tk::kFontMono);
                  cf.size = 11.f;
                  el::ui::TextProps cp{cmd_w, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                  cp.fontSpec = &cf;
                  cp.maxLines = 1;
                  cp.ellipsis = true;
                  el::ui::Text(cp, el::Mod().growWeight(1.f));
                  el::ui::Key(0x6A637079ULL, [&]() {
                    if (!full_copy_w.empty()) {
                      renderCopyFeedbackIconBtn(
                          ctrl, full_copy_w,
                          ctrl->tr(L"复制输出", L"Copy output"),
                          ctrl->tr(L"已复制", L"Copied"),
                          20.f, 12.f, pal.text_tertiary, pal.text_primary, pal.success, 1.2);
                    }
                  });
                });
                el::ui::Scroll(
                    el::ui::ScrollProps{},
                    el::Mod().fillMaxWidth().maxSize(10000.f, 240.f),
                    [&]() {
                      el::FontSpec of = el::Tok::font(el::Tk::kFontMono);
                      of.size = static_cast<float>(ctrl->codeFontSizePx());
                      of.lineHeight = 18.f;
                      el::ui::TextProps op{
                          out_w.empty() ? ctrl->tr(L"（暂无输出）", L"(no output yet)") : out_w,
                          el::Tk::kFontMono, el::Tk::kColorTextSecondary};
                      op.fontSpec = &of;
                      op.selectable = true;
                      el::ui::Text(op, el::Mod().fillMaxWidth());
                    });
              });
        });
      });
    };

    std::vector<const exec::JobView*> visible_jobs;
    for (const auto& j : live) visible_jobs.push_back(&j);
    if (show_settled.get()) {
      for (const auto& j : settled) visible_jobs.push_back(&j);
    }

    const bool can_fold = (visible_jobs.size() >= kJobsFoldLimit + 2);
    const size_t shown_cnt = (can_fold && !fold_expanded.get()) ? kJobsFoldLimit : visible_jobs.size();
    for (size_t i = 0; i < shown_cnt; ++i) {
      const auto* jp = visible_jobs[i];
      el::ui::Key(static_cast<uint64_t>(std::hash<std::string>{}("job:" + jp->job_id)), [&]() { renderJobRow(*jp); });
    }
    if (can_fold) {
      const size_t hidden_n = visible_jobs.size() - kJobsFoldLimit;
      const std::wstring fold_lbl =
          fold_expanded.get()
              ? std::wstring(ctrl->tr(L"收起", L"Show less"))
              : (ctrl->isEnglish() ? (L"Show " + std::to_wstring(hidden_n) + L" more")
                                   : (L"显示其余 " + std::to_wstring(hidden_n) + L" 项"));
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fillMaxWidth().fixedHeight(28.f).padding(6.f, 0.f).gapSize(6.f)
              .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
          el::ui::makeActivatableHandler([fold_expanded]() mutable { fold_expanded.set(!fold_expanded.peek()); }),
          [&]() {
            renderDshIcon(fold_expanded.get() ? DshIcon::ChevronUp : DshIcon::ChevronDown, 13.f, pal.text_tertiary);
            el::FontSpec ff = el::Tok::font(el::Tk::kFontBase);
            ff.size = 12.f;
            el::ui::TextProps fp{fold_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            fp.fontSpec = &ff;
            el::ui::Text(fp);
          },
          pal.bg_active, true);
    }
  });
  });
}

}  // namespace dsh::ui
