#include "ui/views/shell/recovery_banner_view.h"
#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "plugin/services/session_auto_resume_service.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <unordered_set>

namespace dsh::ui {

namespace {

// 顶层恢复浮卡背景与 lv3 阴影表面绘制
struct RecoveryCardVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  float radius = 12.f;
};

void drawRecoveryCardSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const RecoveryCardVisual*>(vp);
  const bool dark = el::Theme::current().dark();
  const el::Color black(0xFF000000u);
  cv.drawShadow(v.bounds, v.radius, 18.f, 0.f, 6.f, black.withAlpha(dark ? 0.36f : 0.14f));
  cv.drawShadow(v.bounds, v.radius, 4.f, 0.f, 1.5f, black.withAlpha(dark ? 0.16f : 0.06f));
  cv.fillRoundRect(v.bounds, v.radius, v.bg);
  cv.strokeRoundRect(v.bounds, v.radius, v.border, 1.f);
}

// 恢复进度条绘制
struct ProgressBarVisual : el::VisualBase {
  el::Color track;
  el::Color fill;
  float ratio = 0.f;
};

void drawProgressBar(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ProgressBarVisual*>(vp);
  const float r = v.bounds.h * 0.5f;
  cv.fillRoundRect(v.bounds, r, v.track);
  const float fill_w = std::clamp(v.ratio, 0.f, 1.f) * v.bounds.w;
  if (fill_w > 0.5f) {
    cv.fillRoundRect(el::Rect{v.bounds.x, v.bounds.y, std::max(v.bounds.h, fill_w), v.bounds.h}, r, v.fill);
  }
}

void renderProgressBar(float ratio, el::Color track, el::Color fill) {
  auto vis = std::make_shared<ProgressBarVisual>();
  vis->track = track;
  vis->fill = fill;
  vis->ratio = ratio;

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Leaf;
  spec.visual = std::move(vis);
  spec.draw = drawProgressBar;
  spec.hitTestable = false;
  el::Emit(spec, el::Mod().fillMaxWidth().fixedHeight(4.f));
}

void renderStatusDot(el::Color col) {
  el::ui::Box(el::Mod().fixedWidth(7.f).fixedHeight(7.f).background(col).radius(3.5f));
}

void renderPillAction(std::wstring_view label,
                      el::Color rest_bg,
                      el::Color hover_bg,
                      el::TokenId fg_tok,
                      el::Color border_col,
                      bool disabled,
                      std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(26.f)
          .padding(10.f, 0.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand)
          .opacity(disabled ? 0.45f : 1.f),
      rest_bg, hover_bg, 6.f, border_col, border_col.a() > 0 ? 1.f : 0.f,
      [disabled, cb = std::move(on_click)](el::Event& ev) {
        if (disabled || ev.type != el::EventType::PointerDown || ev.button != 0) return false;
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
      },
      el::Color(0u), false, disabled);
}

void renderSessionLinkTitle(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            const std::string& session_id,
                            std::wstring_view title) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .growWeight(1.f)
          .padding(4.f, 2.f)
          .alignItems(el::Align::Center)
          .cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 5.f, el::Color(0u), 0.f,
      [ctrl, session_id](el::Event& ev) {
        if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
        if (ctrl->isSettingsOpen()) ctrl->setSettingsOpen(false);
        ctrl->selectSession(session_id);
        ev.stop();
        return true;
      },
      [&]() {
        el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
        fs.size = 12.5f;
        el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        tp.fontSpec = &fs;
        tp.maxLines = 1;
        tp.ellipsis = true;
        tp.wrap = false;
        el::ui::Text(tp, el::Mod().growWeight(1.f));
      });
}

std::wstring resolveSessionLabel(const std::shared_ptr<AppController>& ctrl, const std::string& title) {
  if (!title.empty()) return utf::utf8ToWide(title);
  return std::wstring(ctrl->tr(L"未命名会话", L"Untitled session"));
}

// 精准本地化错误原因（区分 session/agent-busy、session/writer-held、session/not-found、未刷盘与通用错误）
std::wstring localizeFailureReason(bool en,
                                   bool is_failed,
                                   const std::string& error_code,
                                   const std::string& error_msg) {
  if (error_code == "session/agent-busy") {
    return en ? L"The session is busy. Try continuing it later." : L"会话正忙，请稍后再继续";
  }
  if (error_code == "session/writer-held") {
    return en ? L"Another instance of the app is using this session." : L"另一个应用实例正在使用此会话";
  }
  if (error_code == "session/not-found") {
    return en ? L"This session no longer exists." : L"会话已不存在";
  }
  if (error_code == "SESSION_AUTO_RESUME_UNFLUSHED") {
    return en ? L"The continuation message may not have been saved." : L"继续消息可能未保存";
  }
  if (!is_failed) return {};
  const std::wstring detail = error_msg.empty()
                                  ? (en ? L"Unknown error" : L"未知错误")
                                  : utf::utf8ToWide(error_msg);
  return en ? (L"Could not continue: " + detail) : (L"无法继续：" + detail);
}

std::wstring formatRestartTime(int64_t epoch_ms) {
  if (epoch_ms <= 0) return {};
  const std::time_t sec = static_cast<std::time_t>(epoch_ms / 1000);
  std::tm local_tm{};
#if defined(_WIN32)
  localtime_s(&local_tm, &sec);
#else
  localtime_r(&sec, &local_tm);
#endif
  char buf[32] = {};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d",
                local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                local_tm.tm_hour, local_tm.tm_min);
  return utf::utf8ToWide(buf);
}

std::wstring buildSummaryText(bool en, size_t total, size_t resumed, size_t failed) {
  const size_t done = resumed + failed;
  if (done < total) {
    return en ? (L"Continuing sessions " + std::to_wstring(done) + L"/" + std::to_wstring(total))
              : (L"正在继续会话 " + std::to_wstring(done) + L"/" + std::to_wstring(total));
  }
  if (failed > 0) {
    return en ? (std::to_wstring(resumed) + L" of " + std::to_wstring(total) + L" continued, " +
                 std::to_wstring(failed) + L" failed")
              : (L"已继续 " + std::to_wstring(resumed) + L"/" + std::to_wstring(total) + L" 个会话，" +
                 std::to_wstring(failed) + L" 个失败");
  }
  if (en) {
    return resumed == 1 ? L"Continued 1 session" : (L"Continued " + std::to_wstring(resumed) + L" sessions");
  }
  return L"已继续 " + std::to_wstring(resumed) + L" 个会话";
}

void renderProgressRow(const std::shared_ptr<AppController>& ctrl,
                       const DshPalette& pal,
                       const plugin::AutoResumeProgressItem& item) {
  const bool en = ctrl->isEnglish();
  el::Color dot_col = pal.text_muted;
  el::TokenId st_tok = el::Tk::kColorTextSecondary;
  std::wstring_view st_text;
  switch (item.status) {
    case plugin::AutoResumeItemStatus::Queued:
      dot_col = pal.text_muted;
      st_tok = el::Tk::kColorTextSecondary;
      st_text = en ? L"Queued" : L"排队中";
      break;
    case plugin::AutoResumeItemStatus::Resuming:
      dot_col = pal.accent;
      st_tok = el::Tk::kColorPrimary;
      st_text = en ? L"Resuming" : L"恢复中";
      break;
    case plugin::AutoResumeItemStatus::Resumed:
      dot_col = pal.success;
      st_tok = el::Tk::kColorSuccess;
      st_text = en ? L"Resumed" : L"已恢复";
      break;
    case plugin::AutoResumeItemStatus::Failed:
      dot_col = pal.danger;
      st_tok = el::Tk::kColorDanger;
      st_text = en ? L"Failed" : L"失败";
      break;
    case plugin::AutoResumeItemStatus::AwaitingDecision:
      return;
  }

  const std::wstring label = resolveSessionLabel(ctrl, item.title);
  const std::wstring reason = localizeFailureReason(
      en, item.status == plugin::AutoResumeItemStatus::Failed, item.error_code, item.error);

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(6.f), [&]() {
      renderStatusDot(dot_col);
      renderSessionLinkTitle(ctrl, pal, item.session_id, label);
      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
      sf.size = 11.5f;
      el::ui::TextProps stp{st_text, el::Tk::kFontBase, st_tok};
      stp.fontSpec = &sf;
      stp.maxLines = 1;
      stp.wrap = false;
      el::ui::Text(stp);
    });
    if (!reason.empty()) {
      el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
      rf.size = 11.5f;
      el::ui::TextProps rtp{reason, el::Tk::kFontBase,
                            item.status == plugin::AutoResumeItemStatus::Failed
                                ? el::Tk::kColorDanger
                                : el::Tk::kColorTextSecondary};
      rtp.fontSpec = &rf;
      el::ui::Text(rtp, el::Mod().padding(15.f, 0.f, 0.f, 2.f));
    }
  });
}

void renderAskSection(const std::shared_ptr<AppController>& ctrl,
                      const DshPalette& pal,
                      const std::shared_ptr<plugin::SessionAutoResumeService>& svc,
                      const plugin::AutoResumeSnapshot& snap,
                      el::State<std::unordered_set<std::string>> excluded_st) {
  const bool en = ctrl->isEnglish();
  const auto& awaiting = snap.awaiting_decision;
  const int limit = std::max(1, snap.selection_limit);
  const bool bulk_mode = static_cast<int>(awaiting.size()) > limit;

  // 清理已经离开待确认列表的旧勾选排除记录
  std::unordered_set<std::string> awaiting_ids;
  awaiting_ids.reserve(awaiting.size());
  for (const auto& item : awaiting) awaiting_ids.insert(item.session_id);
  {
    auto& excl = excluded_st.mutate();
    for (auto it = excl.begin(); it != excl.end();) {
      if (awaiting_ids.count(*it) == 0) it = excl.erase(it);
      else ++it;
    }
  }
  const auto& excluded = excluded_st.peek();

  std::vector<std::string> selected_ids;
  selected_ids.reserve(awaiting.size());
  for (const auto& item : awaiting) {
    if (excluded.count(item.session_id) == 0) selected_ids.push_back(item.session_id);
  }

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
    // 标题行
    el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(6.f), [&]() {
      renderDshIcon(DshIcon::Refresh, 15.f, pal.accent);
      const std::wstring heading =
          en ? (awaiting.size() == 1
                    ? L"1 session was interrupted by a restart"
                    : (std::to_wstring(awaiting.size()) + L" sessions were interrupted by a restart"))
             : (std::to_wstring(awaiting.size()) + L" 个会话因重启中断");
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 13.5f;
      hf.weight = 600;
      el::ui::TextProps htp{heading, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      htp.fontSpec = &hf;
      el::ui::Text(htp, el::Mod().growWeight(1.f));
    });

    // 策略说明文案
    const std::wstring_view hint =
        (!snap.previous_run_settled || snap.crash_loop_guarded)
            ? ctrl->tr(L"上次启动后很快就退出了，因此没有自动继续会话。请选择要继续的会话。",
                       L"The app quit soon after it last started, so sessions were not continued automatically. Choose which to continue.")
            : ctrl->tr(L"继续时会告知模型发生过重启。",
                       L"The model in each continued session is told about the restart.");
    {
      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
      tf.size = 12.f;
      el::ui::TextProps tp{hint, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
      tp.fontSpec = &tf;
      el::ui::Text(tp);
    }

    if (bulk_mode) {
      const std::wstring bulk_hint =
          en ? (L"More than " + std::to_wstring(limit) + L" sessions are waiting; you can only continue all or dismiss all.")
             : (L"待确认会话超过 " + std::to_wstring(limit) + L" 条上限，仅支持全部继续或全部忽略。");
      el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
      bf.size = 12.f;
      el::ui::TextProps btp{bulk_hint, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      btp.fontSpec = &bf;
      el::ui::Text(btp);
    } else {
      // 多条待确认时提供三态全选切换
      if (awaiting.size() > 1) {
        el::ui::CheckboxProps all_cb;
        all_cb.checked = (selected_ids.size() == awaiting.size());
        all_cb.indeterminate = (!selected_ids.empty() && selected_ids.size() < awaiting.size());
        all_cb.size = el::ControlSize::Sm;
        all_cb.label = ctrl->tr(L"全选", L"Select all");
        all_cb.onChange = [excluded_st, awaiting](bool checked) mutable {
          std::unordered_set<std::string> next;
          if (!checked) {
            for (const auto& item : awaiting) next.insert(item.session_id);
          }
          excluded_st.set(std::move(next));
        };
        el::ui::Checkbox(all_cb);
      }

      // 可滚动列出全部待确认会话（无数量截断）
      renderBoundedScrollContainer(232.f, true, pal.bg_elevated, 14.f, 4.f, 4.f, [&]() {
        for (const auto& item : awaiting) {
          const uint64_t row_key = std::hash<std::string>{}(item.session_id);
          el::ui::Key(row_key, [&]() {
            const std::wstring label = resolveSessionLabel(ctrl, item.title);
            const bool checked = (excluded.count(item.session_id) == 0);
            el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(4.f), [&]() {
              el::ui::CheckboxProps cb;
              cb.checked = checked;
              cb.size = el::ControlSize::Sm;
              cb.onChange = [excluded_st, sid = item.session_id](bool next_checked) mutable {
                auto next = excluded_st.peek();
                if (next_checked) next.erase(sid);
                else next.insert(sid);
                excluded_st.set(std::move(next));
              };
              el::ui::Checkbox(cb);

              renderSessionLinkTitle(ctrl, pal, item.session_id, label);

              renderDshTooltip(
                  ctrl->tr(L"忽略此会话", L"Dismiss session"),
                  el::Placement::AboveEnd,
                  [&]() {
                    renderRowInlineIconBtn(
                        22.f, DshIcon::WinClose, 11.f, pal.text_tertiary, pal.text_primary,
                        [svc, sid = item.session_id]() { svc->dismissPending(sid); });
                  },
                  {}, 450);
            });
          });
        }
      });
    }

    // 底部操作区
    el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::End).gapSize(8.f).padding(0.f, 4.f, 0.f, 0.f),
                [&]() {
                  renderPillAction(
                      ctrl->tr(L"全部忽略", L"Dismiss all"),
                      pal.bg_card_fill, pal.bg_hover, el::Tk::kColorTextSecondary, pal.border_card, false,
                      [svc]() { svc->dismissAllPending(); });
                  if (bulk_mode) {
                    const std::wstring resume_all_lbl =
                        en ? (L"Continue all (" + std::to_wstring(awaiting.size()) + L")")
                           : (L"全部继续 (" + std::to_wstring(awaiting.size()) + L")");
                    renderPillAction(
                        resume_all_lbl,
                        pal.accent, pal.accent_hover, el::Tk::kColorTextOnPrimary, el::Color(0u), false,
                        [svc]() { svc->resumeAllPending(); });
                  } else {
                    const std::wstring resume_sel_lbl =
                        en ? (L"Continue selected (" + std::to_wstring(selected_ids.size()) + L")")
                           : (L"恢复选中 (" + std::to_wstring(selected_ids.size()) + L")");
                    renderPillAction(
                        resume_sel_lbl,
                        pal.accent, pal.accent_hover, el::Tk::kColorTextOnPrimary, el::Color(0u),
                        selected_ids.empty(),
                        [svc, selected_ids]() { svc->resumeSelected(selected_ids); });
                  }
                });
  });
}

void renderProgressSection(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           const std::shared_ptr<plugin::SessionAutoResumeService>& svc,
                           const std::vector<plugin::AutoResumeProgressItem>& progress) {
  const bool en = ctrl->isEnglish();
  size_t resumed_cnt = 0;
  size_t failed_cnt = 0;
  size_t resuming_cnt = 0;
  for (const auto& item : progress) {
    if (item.status == plugin::AutoResumeItemStatus::Resumed) ++resumed_cnt;
    else if (item.status == plugin::AutoResumeItemStatus::Failed) ++failed_cnt;
    else if (item.status == plugin::AutoResumeItemStatus::Resuming) ++resuming_cnt;
  }
  const size_t total = progress.size();
  const size_t done = resumed_cnt + failed_cnt;
  const bool finished = (done == total);

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
      const std::wstring hdr = buildSummaryText(en, total, resumed_cnt, failed_cnt);
      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
      hf.size = 13.f;
      hf.weight = 600;
      el::ui::TextProps htp{hdr, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      htp.fontSpec = &hf;
      el::ui::Text(htp, el::Mod().growWeight(1.f));

      if (finished) {
        renderPillAction(
            ctrl->tr(L"关闭", L"Close"),
            pal.bg_card_fill, pal.bg_hover, el::Tk::kColorTextSecondary, pal.border_card, false,
            [svc]() { svc->dismissReport(); });
      }
    });

    if (!finished) {
      float ratio = total > 0 ? (static_cast<float>(done) / static_cast<float>(total)) : 0.f;
      if (done == 0 && resuming_cnt > 0) ratio = 0.08f;
      renderProgressBar(ratio, pal.border_l1, pal.accent);
    }

    renderBoundedScrollContainer(200.f, true, pal.bg_elevated, 12.f, 4.f, 4.f, [&]() {
      for (const auto& item : progress) {
        const uint64_t row_key = std::hash<std::string>{}(item.session_id) ^ 0x50524F47ULL;
        el::ui::Key(row_key, [&]() { renderProgressRow(ctrl, pal, item); });
      }
    });
  });
}

void renderEarlierRunsSection(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const std::shared_ptr<plugin::SessionAutoResumeService>& svc,
                              const std::vector<plugin::AutoResumeEarlierRun>& runs) {
  const bool en = ctrl->isEnglish();
  renderBoundedScrollContainer(180.f, true, pal.bg_elevated, 12.f, 4.f, 10.f, [&]() {
    for (size_t idx = 0; idx < runs.size(); ++idx) {
      const auto& run = runs[idx];
      const uint64_t rkey = std::hash<std::string>{}(run.run_id) ^ 0x4541524CULL;
      el::ui::Key(rkey, [&]() {
        if (idx > 0) {
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
        }
        size_t ok = 0;
        size_t fail = 0;
        for (const auto& r : run.items) {
          if (r.resumed) ++ok;
          else ++fail;
        }
        el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
            const std::wstring ts = formatRestartTime(run.started_at_ms);
            const std::wstring title =
                ts.empty()
                    ? std::wstring(ctrl->tr(L"上次重启后的恢复", L"Previous restart recovery"))
                    : (en ? (L"Restart at " + ts) : (ts + L" 重启后的恢复"));
            el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
            hf.size = 12.5f;
            hf.weight = 600;
            el::ui::TextProps htp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            htp.fontSpec = &hf;
            el::ui::Text(htp, el::Mod().growWeight(1.f));

            renderPillAction(
                ctrl->tr(L"关闭", L"Close"),
                pal.bg_card_fill, pal.bg_hover, el::Tk::kColorTextSecondary, pal.border_card, false,
                [svc, rid = run.run_id]() { svc->acknowledgeEarlierRun(rid); });
          });

          const std::wstring sub = buildSummaryText(en, run.items.size(), ok, fail);
          el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
          sf.size = 12.f;
          el::ui::TextProps stp{sub, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          stp.fontSpec = &sf;
          el::ui::Text(stp);

          for (const auto& r : run.items) {
            plugin::AutoResumeProgressItem pi;
            pi.session_id = r.session_id;
            pi.title = r.title;
            pi.status = r.resumed ? plugin::AutoResumeItemStatus::Resumed : plugin::AutoResumeItemStatus::Failed;
            pi.error = r.error;
            pi.error_code = r.error_code;
            renderProgressRow(ctrl, pal, pi);
          }
        });
      });
    }
  });
}

}  // namespace

// 自动恢复提示由全局右上角浮卡（renderAutoResumeOverlay）承载，聊天区顶部横幅入口保持空操作
void renderAutoResumeBanner(const std::shared_ptr<AppController>&, const DshPalette&, float, float) {}

void renderAutoResumeOverlay(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  auto excluded_st = el::ui::UseState<std::unordered_set<std::string>>({});

  auto svc = ctrl->autoResumeService();
  if (!svc) return;
  const auto snap = svc->snapshot();
  const bool has_ask = !snap.awaiting_decision.empty();
  const bool has_progress = !snap.progress_items.empty();
  const bool has_earlier = !snap.earlier_runs.empty();
  if (!snap.enabled || (!has_ask && !has_progress && !has_earlier)) return;

  const el::Size win = el::currentWindow() ? el::currentWindow()->size() : el::Size{1440.f, 900.f};
  const float win_w = win.w > 1.f ? win.w : 1440.f;
  const float win_h = win.h > 1.f ? win.h : 900.f;
  const float card_w = std::min(360.f, std::max(280.f, win_w - 32.f));
  const float max_card_h = std::max(200.f, win_h - 68.f);

  // 整窗穿透外壳 + 右上角贴边浮卡（位于标题栏 40px 下方 12px，跨页面始终可见）
  el::EmitSpec root_spec;
  root_spec.kind = el::ComponentKind::Notification;
  root_spec.layout = el::LayoutKind::Stack;
  root_spec.hitTestable = false;

  el::OverlaySpec os;
  os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZMessage)) - 1;
  os.placement = el::Placement::Center;
  os.modal = false;
  os.margin = 0.f;
  os.dismissOnOutsideClick = false;

  auto card_vis = std::make_shared<RecoveryCardVisual>();
  card_vis->bg = pal.bg_elevated;
  card_vis->border = has_ask ? pal.accent.withAlpha(0.55f) : pal.border_card;
  card_vis->radius = 12.f;

  el::EmitSpec card_spec;
  card_spec.kind = el::ComponentKind::Box;
  card_spec.layout = el::LayoutKind::Column;
  card_spec.visual = std::move(card_vis);
  card_spec.draw = drawRecoveryCardSurface;
  card_spec.hitTestable = true;

  el::EmitOverlay(
      os, root_spec,
      el::Mod()
          .fixedWidth(win_w)
          .fixedHeight(win_h)
          .alignItems(el::Align::End)
          .justifyContent(el::Justify::Start)
          .padding(el::Edges{16.f, 52.f, 16.f, 16.f}),
      [&]() {
        el::Emit(
            card_spec,
            el::Mod()
                .fixedWidth(card_w)
                .maxSize(card_w, max_card_h)
                .padding(16.f)
                .gapSize(12.f),
            [&]() {
              bool need_div = false;
              if (has_ask) {
                el::ui::Key(0x41534Bu, [&]() { renderAskSection(ctrl, pal, svc, snap, excluded_st); });
                need_div = true;
              }
              if (has_progress) {
                if (need_div) {
                  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
                }
                el::ui::Key(0x50524Fu, [&]() { renderProgressSection(ctrl, pal, svc, snap.progress_items); });
                need_div = true;
              }
              if (has_earlier) {
                if (need_div) {
                  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
                }
                el::ui::Key(0x454152u, [&]() { renderEarlierRunsSection(ctrl, pal, svc, snap.earlier_runs); });
              }
            });
      });
}

}  // namespace dsh::ui
