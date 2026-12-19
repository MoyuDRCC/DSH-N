#include "ui/views/chat/workflow_run_view.h"

#include "base/utf.h"
#include "llm/types.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace dsh::ui {

namespace {

enum class WfStatus : uint8_t { Running, Completed, Failed, Cancelled, Pending };

WfStatus parseWfStatus(std::string_view s, WfStatus fallback) noexcept {
  if (s == "running" || s == "in_progress" || s == "active") return WfStatus::Running;
  if (s == "completed" || s == "done" || s == "succeeded") return WfStatus::Completed;
  if (s == "failed" || s == "error") return WfStatus::Failed;
  if (s == "cancelled" || s == "interrupted" || s == "stopped") return WfStatus::Cancelled;
  if (s == "pending" || s == "queued") return WfStatus::Pending;
  return fallback;
}

SessionDotState dotForWfStatus(WfStatus st) noexcept {
  switch (st) {
    case WfStatus::Running:   return SessionDotState::Ongoing;
    case WfStatus::Completed: return SessionDotState::Done;
    case WfStatus::Failed:    return SessionDotState::Error;
    case WfStatus::Cancelled: return SessionDotState::Warning;
    case WfStatus::Pending:   return SessionDotState::Idle;
  }
  return SessionDotState::Idle;
}

el::Color colorForWfStatus(WfStatus st, const DshPalette& pal) noexcept {
  switch (st) {
    case WfStatus::Running:   return pal.accent;
    case WfStatus::Completed: return pal.success;
    case WfStatus::Failed:    return pal.danger;
    case WfStatus::Cancelled: return pal.warning;
    case WfStatus::Pending:   return pal.text_muted;
  }
  return pal.text_muted;
}

std::wstring_view labelForWfStatus(WfStatus st, const std::shared_ptr<AppController>& ctrl) {
  switch (st) {
    case WfStatus::Running:   return ctrl->tr(L"运行中", L"Running");
    case WfStatus::Completed: return ctrl->tr(L"已完成", L"Completed");
    case WfStatus::Failed:    return ctrl->tr(L"失败", L"Failed");
    case WfStatus::Cancelled: return ctrl->tr(L"已中断", L"Cancelled");
    case WfStatus::Pending:   return ctrl->tr(L"待运行", L"Pending");
  }
  return L"";
}

std::wstring fmtDurationShort(int64_t ms) {
  if (ms <= 0) return L"";
  if (ms < 1000) return std::to_wstring(ms) + L"ms";
  wchar_t buf[32]{};
  std::swprintf(buf, 32, L"%.1fs", static_cast<double>(ms) / 1000.0);
  return buf;
}

struct WfMember {
  std::wstring label;
  WfStatus status = WfStatus::Completed;
  std::string child_session_id;
};

struct WfPhase {
  std::wstring title;
  WfStatus status = WfStatus::Completed;
  std::vector<WfMember> members;
};

void renderSepDot2px(const DshPalette& pal) {
  el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).radius(1.f).background(pal.text_muted));
}

}  // namespace

void renderWorkflowRunCard(const std::shared_ptr<AppController>& ctrl,
                           const ChatDisplayItem& item,
                           const DshPalette& pal) {
  const nlohmann::json meta = item.hasToolMeta() ? item.parseToolMeta() : nlohmann::json::object();
  const std::string desc = llm::jsonStrOr(meta, "description", utf::wideToUtf8(item.tool_summary));
  const int agent_calls =
      (meta.contains("agentCalls") && meta["agentCalls"].is_number_integer()) ? meta["agentCalls"].get<int>() : 0;
  const int64_t dur_ms =
      (meta.contains("durationMs") && meta["durationMs"].is_number_integer()) ? meta["durationMs"].get<int64_t>() : 0;

  const bool is_background = meta.value("background", false);
  const std::string bg_job_id = llm::jsonStrOr(meta, "jobId");
  // 后台工作流联动实时后台作业状态，作业结束后自动停止旋转并转为完成/失败
  std::optional<SessionActivityStatus> bg_live_status;
  if (is_background && !bg_job_id.empty()) {
    const auto snap = ctrl->buildActiveSessionPanelSnapshot();
    for (const auto& sec : snap.sections) {
      if (sec.id != "background-jobs") continue;
      for (const auto& r : sec.rows) {
        if (r.id == bg_job_id || r.target_id == bg_job_id) {
          bg_live_status = r.status;
          break;
        }
      }
      if (bg_live_status.has_value()) break;
    }
  }
  const bool bg_still_running =
      is_background && !item.is_error && !item.interrupted &&
      (!bg_live_status.has_value() || isActivityInProgress(*bg_live_status));
  const bool running = (!item.tool_done && !item.interrupted && ctrl->isAgentRunning()) || bg_still_running;
  const bool bg_failed = bg_live_status.has_value() && (*bg_live_status == SessionActivityStatus::Failed);
  const WfStatus run_status =
      running ? WfStatus::Running
              : (item.interrupted ? WfStatus::Cancelled
                                  : ((item.is_error || bg_failed) ? WfStatus::Failed : WfStatus::Completed));
  const bool abnormal_or_running = (run_status != WfStatus::Completed);

  // 单一真源展开态：用户手动点击持久化到 AppController，避免 VirtualList 回收后状态反转
  auto collapsed_phases = el::ui::UseState(std::unordered_set<int>{});
  auto prev_phase_status = el::ui::UseState(std::unordered_map<int, int>{});
  auto output_open = el::ui::UseState(false);
  const bool run_open = ctrl->hasUserCollapsedOverride(item.stable_id)
                            ? !item.collapsed
                            : (abnormal_or_running || !item.collapsed);

  // 解析三级结构（Run -> Phase -> Member），兼容结构化对象数组、纯阶段名数组与 structured steps 模式
  std::vector<WfPhase> phases;
  if (meta.contains("phases") && meta["phases"].is_array()) {
    const auto& arr = meta["phases"];
    for (size_t i = 0; i < arr.size(); ++i) {
      const auto& ph = arr[i];
      WfPhase p;
      const bool is_last = (i + 1 == arr.size());
      const WfStatus default_ps =
          (running && is_last) ? WfStatus::Running
                               : ((item.is_error && is_last) ? WfStatus::Failed
                                                             : ((item.interrupted && is_last) ? WfStatus::Cancelled
                                                                                              : WfStatus::Completed));
      if (ph.is_string()) {
        p.title = utf::utf8ToWide(ph.get<std::string>());
        p.status = default_ps;
      } else if (ph.is_object()) {
        p.title = utf::utf8ToWide(llm::jsonStrOr(ph, "title", llm::jsonStrOr(ph, "name")));
        p.status = parseWfStatus(llm::jsonStrOr(ph, "status"), default_ps);
        if (ph.contains("members") && ph["members"].is_array()) {
          for (const auto& m : ph["members"]) {
            if (!m.is_object()) continue;
            WfMember wm;
            wm.label = utf::utf8ToWide(llm::jsonStrOr(m, "label", llm::jsonStrOr(m, "task", llm::jsonStrOr(m, "name"))));
            wm.status = parseWfStatus(llm::jsonStrOr(m, "status"), p.status);
            wm.child_session_id = llm::jsonStrOr(m, "childSessionId", llm::jsonStrOr(m, "sessionId"));
            if (!wm.label.empty()) p.members.push_back(std::move(wm));
          }
        }
      }
      if (!p.title.empty()) phases.push_back(std::move(p));
    }
  } else if (meta.contains("steps") && meta["steps"].is_array() && !meta["steps"].empty()) {
    WfPhase sp;
    sp.title = std::wstring(ctrl->tr(L"顺序步骤", L"Pipeline steps"));
    sp.status = run_status;
    for (const auto& st_item : meta["steps"]) {
      if (!st_item.is_object()) continue;
      WfMember wm;
      const std::string sid_s = llm::jsonStrOr(st_item, "id");
      const std::string t_s = llm::jsonStrOr(st_item, "tool");
      wm.label = utf::utf8ToWide(!sid_s.empty() && !t_s.empty() ? (sid_s + " · " + t_s)
                                                                : (!t_s.empty() ? t_s : sid_s));
      wm.status = st_item.value("isError", false) ? WfStatus::Failed : WfStatus::Completed;
      if (!wm.label.empty()) sp.members.push_back(std::move(wm));
    }
    if (!sp.members.empty()) phases.push_back(std::move(sp));
  } else if (is_background && !bg_job_id.empty()) {
    WfPhase bp;
    bp.title = std::wstring(ctrl->tr(L"后台作业", L"Background job")) + L" · " + utf::utf8ToWide(bg_job_id);
    bp.status = run_status;
    phases.push_back(std::move(bp));
  }

  // 若子调用列表存在且未在阶段内显式列出成员，将其挂载至末阶段作为成员明细
  if (!item.sub_calls.empty()) {
    bool has_any_members = false;
    for (const auto& p : phases) {
      if (!p.members.empty()) { has_any_members = true; break; }
    }
    if (!has_any_members) {
      if (phases.empty()) {
        WfPhase def_ph;
        def_ph.title = std::wstring(ctrl->tr(L"执行阶段", L"Execution"));
        def_ph.status = run_status;
        phases.push_back(std::move(def_ph));
      }
      for (const auto& sc : item.sub_calls) {
        WfMember wm;
        wm.label = !sc.summary.empty() ? sc.summary : sc.name;
        wm.status = sc.running ? WfStatus::Running : (sc.is_error ? WfStatus::Failed : WfStatus::Completed);
        phases.back().members.push_back(std::move(wm));
      }
    }
  }

  int total_members = 0;
  for (const auto& p : phases) total_members += static_cast<int>(p.members.size());
  if (total_members == 0) total_members = agent_calls;

  // 阶段从运行中/异常转入全部完成时自动折叠（对齐原版 WorkflowRunView）
  {
    auto& prev_map = prev_phase_status.mutate();
    bool need_collapse_update = false;
    auto next_collapsed = collapsed_phases.peek();
    for (size_t pi = 0; pi < phases.size(); ++pi) {
      const int p_idx = static_cast<int>(pi);
      const int cur_st = static_cast<int>(phases[pi].status);
      auto it = prev_map.find(p_idx);
      if (it != prev_map.end() && it->second != static_cast<int>(WfStatus::Completed) &&
          cur_st == static_cast<int>(WfStatus::Completed) && !phases[pi].members.empty()) {
        next_collapsed.insert(p_idx);
        need_collapse_update = true;
      }
      prev_map[p_idx] = cur_st;
    }
    if (need_collapse_update) {
      collapsed_phases.set(std::move(next_collapsed));
    }
  }

  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    // 1) Level 1：Run Header（32px 高、r12、bg_module_platform、8px 水平内边距）
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod()
            .fillMaxWidth()
            .fixedHeight(32.f)
            .padding(8.f, 0.f)
            .gapSize(8.f)
            .alignItems(el::Align::Center)
            .cursorShape(el::CursorShape::Hand),
        pal.bg_module_platform, pal.bg_hover, 12.f, el::Color(0u), 0.f,
        el::ui::makeActivatableHandler([run_open, ctrl, sid = item.stable_id]() {
          ctrl->setItemCollapsed(sid, run_open);
        }),
        [&]() {
          renderSpringChevron(run_open, 13.f, pal.text_tertiary, true);

          el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
          tf.size = 13.f;
          tf.weight = 500;
          const std::wstring desc_w = desc.empty() ? std::wstring{} : utf::utf8ToWide(desc);
          el::ui::TextProps tp{
              desc_w.empty() ? ctrl->tr(L"编排工作流", L"Workflow run") : std::wstring_view(desc_w),
              el::Tk::kFontBase, el::Tk::kColorTextPrimary};
          tp.fontSpec = &tf;
          tp.maxLines = 1;
          tp.ellipsis = true;
          el::ui::Text(tp, el::Mod().maxSize(280.f, 22.f));

          if (total_members > 0) {
            renderSepDot2px(pal);
            const std::wstring m_cnt =
                std::to_wstring(total_members) + (ctrl->isEnglish() ? L" members" : L" 成员");
            el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
            mf.size = 12.f;
            el::ui::TextProps mp{m_cnt, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            mp.fontSpec = &mf;
            el::ui::Text(mp);
          }

          el::ui::Box(el::Mod().growWeight(1.f));

          if (const std::wstring ds = fmtDurationShort(dur_ms); !ds.empty()) {
            el::FontSpec df = el::Tok::font(el::Tk::kFontMono);
            df.size = 11.5f;
            df.tabularNums = true;
            el::ui::TextProps dp{ds, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
            dp.fontSpec = &df;
            el::ui::Text(dp);
          }

          el::ui::Row(el::Mod().gapSize(5.f).alignItems(el::Align::Center), [&]() {
            renderStateDot(dotForWfStatus(run_status), colorForWfStatus(run_status, pal), 14.f);
            el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
            sf.size = 12.f;
            sf.weight = 500;
            const el::TokenId st_tok =
                (run_status == WfStatus::Failed)
                    ? el::Tk::kColorDanger
                    : (run_status == WfStatus::Cancelled
                           ? el::Tk::kColorWarning
                           : (run_status == WfStatus::Running ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary));
            el::ui::TextProps sp{labelForWfStatus(run_status, ctrl), el::Tk::kFontBase, st_tok};
            sp.fontSpec = &sf;
            el::ui::Text(sp);
          });
        },
        pal.bg_active, true);

    // 2) Level 2 & Level 3：Phase 列表 + Member 成员行（缩进 22px + 0.5px 左侧细引导线）
    renderAnimatedDisclosure(run_open, [&]() {
      el::ui::Column(el::Mod().fillMaxWidth().padding(14.f, 2.f, 0.f, 2.f).gapSize(4.f), [&]() {
        for (size_t pi = 0; pi < phases.size(); ++pi) {
          const auto& ph = phases[pi];
          const int p_idx = static_cast<int>(pi);
          const bool ph_open = !collapsed_phases.get().contains(p_idx);

          // 统计阶段内成员状态聚合文案（如 "2 running · 1 failed"）
          int n_run = 0, n_fail = 0, n_done = 0;
          for (const auto& m : ph.members) {
            if (m.status == WfStatus::Running) ++n_run;
            else if (m.status == WfStatus::Failed) ++n_fail;
            else if (m.status == WfStatus::Completed) ++n_done;
          }
          std::wstring ph_summary;
          if (!ph.members.empty()) {
            if (n_run > 0) {
              ph_summary += std::to_wstring(n_run) + (ctrl->isEnglish() ? L" running" : L" 运行中");
            }
            if (n_fail > 0) {
              if (!ph_summary.empty()) ph_summary += L" · ";
              ph_summary += std::to_wstring(n_fail) + (ctrl->isEnglish() ? L" failed" : L" 失败");
            }
            if (ph_summary.empty() && n_done > 0) {
              ph_summary = std::to_wstring(n_done) + L"/" + std::to_wstring(ph.members.size()) +
                           (ctrl->isEnglish() ? L" done" : L" 完成");
            }
          } else {
            ph_summary = std::wstring(labelForWfStatus(ph.status, ctrl));
          }

          el::ui::Key(static_cast<uint64_t>(0x57465000u + pi), [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
              const bool is_bg_job_phase = (is_background && !bg_job_id.empty() && ph.members.empty());
              const bool ph_clickable = !ph.members.empty() || is_bg_job_phase;
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod()
                      .fillMaxWidth()
                      .fixedHeight(30.f)
                      .padding(8.f, 0.f)
                      .gapSize(8.f)
                      .alignItems(el::Align::Center)
                      .cursorShape(ph_clickable ? el::CursorShape::Hand : el::CursorShape::Arrow),
                  el::Color(0u), ph_clickable ? pal.bg_hover : el::Color(0u), 8.f, el::Color(0u), 0.f,
                  !ph.members.empty()
                      ? el::ui::makeActivatableHandler([collapsed_phases, p_idx]() mutable {
                          auto next = collapsed_phases.peek();
                          if (next.contains(p_idx)) next.erase(p_idx);
                          else next.insert(p_idx);
                          collapsed_phases.set(std::move(next));
                        })
                      : (is_bg_job_phase
                             ? el::ui::makeActivatableHandler([ctrl]() {
                                 ctrl->openDockTab(L"terminal", ctrl->tr(L"终端", L"Terminal"));
                               })
                             : el::EventFn{}),
                  [&]() {
                    if (!ph.members.empty()) {
                      renderSpringChevron(ph_open, 12.f, pal.text_tertiary, true);
                    } else {
                      renderStateDot(dotForWfStatus(ph.status), colorForWfStatus(ph.status, pal), 14.f);
                    }

                    el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                    pf.size = 13.f;
                    pf.weight = 500;
                    el::ui::TextProps pp{ph.title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                    pp.fontSpec = &pf;
                    pp.maxLines = 1;
                    pp.ellipsis = true;
                    el::ui::Text(pp, el::Mod().growWeight(1.f));

                    if (!ph.members.empty()) {
                      renderSepDot2px(pal);
                      el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                      cf.size = 11.5f;
                      const std::wstring cnt_w = std::to_wstring(ph.members.size());
                      el::ui::TextProps cp{cnt_w, el::Tk::kFontBase,
                                           el::Tk::kColorTextPlaceholder};
                      cp.fontSpec = &cf;
                      el::ui::Text(cp);
                    }

                    el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                    sf.size = 11.5f;
                    const el::TokenId st_tok =
                        (n_fail > 0 || ph.status == WfStatus::Failed)
                            ? el::Tk::kColorDanger
                            : ((n_run > 0 || ph.status == WfStatus::Running) ? el::Tk::kColorPrimary
                                                                             : el::Tk::kColorTextPlaceholder);
                    el::ui::TextProps sp{ph_summary, el::Tk::kFontBase, st_tok};
                    sp.fontSpec = &sf;
                    el::ui::Text(sp);
                  },
                  ph.members.empty() ? el::Color(0u) : pal.bg_active, !ph.members.empty());

              // Level 3：Member 行（左侧 22px 缩进 + 16px StateDot + 13.5px 任务名 + 64px 状态尾）
              if (!ph.members.empty()) {
                renderAnimatedDisclosure(ph_open, [&]() {
                  el::ui::Row(el::Mod().fillMaxWidth().padding(14.f, 0.f, 0.f, 2.f), [&]() {
                    el::ui::Box(el::Mod().fixedWidth(0.5f).fillMaxHeight().background(pal.border_hairline));
                    el::ui::Column(el::Mod().growWeight(1.f).padding(12.f, 2.f, 0.f, 2.f).gapSize(3.f), [&]() {
                      for (size_t mi = 0; mi < ph.members.size(); ++mi) {
                        const auto& mem = ph.members[mi];
                        const bool clickable = !mem.child_session_id.empty();
                        el::ui::Key(static_cast<uint64_t>(0x57464D0000ULL ^ (pi << 12) ^ mi), [&]() {
                        el::ui::Row(
                            el::Mod().fillMaxWidth().minSize(0.f, 24.f).gapSize(10.f).alignItems(el::Align::Center),
                            [&]() {
                              renderStateDot(dotForWfStatus(mem.status), colorForWfStatus(mem.status, pal), 16.f);
                              if (clickable) {
                                renderHoverSurface(
                                    el::LayoutKind::Row,
                                    el::Mod().growWeight(1.f).padding(4.f, 1.f).alignItems(el::Align::Center)
                                        .cursorShape(el::CursorShape::Hand),
                                    el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                                    el::ui::makeActivatableHandler([ctrl, csid = mem.child_session_id, lbl = mem.label]() {
                                      ctrl->openSessionInDock(csid, lbl);
                                    }),
                                    [&]() {
                                      el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                                      mf.size = 13.5f;
                                      el::ui::TextProps mp{mem.label, el::Tk::kFontBase, el::Tk::kColorPrimary};
                                      mp.fontSpec = &mf;
                                      mp.maxLines = 1;
                                      mp.ellipsis = true;
                                      el::ui::Text(mp);
                                    },
                                    pal.bg_active, true);
                              } else {
                                el::FontSpec mf = el::Tok::font(el::Tk::kFontBase);
                                mf.size = 13.5f;
                                el::ui::TextProps mp{mem.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                                mp.fontSpec = &mf;
                                mp.maxLines = 1;
                                mp.ellipsis = true;
                                el::ui::Text(mp, el::Mod().growWeight(1.f));
                              }

                              el::FontSpec msf = el::Tok::font(el::Tk::kFontBase);
                              msf.size = 11.5f;
                              el::ui::TextProps msp{labelForWfStatus(mem.status, ctrl), el::Tk::kFontBase,
                                                    el::Tk::kColorTextPlaceholder};
                              msp.fontSpec = &msf;
                              el::ui::Text(msp, el::Mod().minSize(56.f, 0.f));
                            });
                        });
                      }
                    });
                  });
                });
              }
            });
          });
        }

        // 可折叠工作流最终输出详情（按 item.revision 缓存 UTF-8 -> UTF-16 避免每帧重复解码）
        const auto output_text_ptr = el::ui::UseMemo<std::shared_ptr<std::wstring>>(
            (item.revision << 1) ^ 0x77666F7574ULL,
            [&]() { return std::make_shared<std::wstring>(utf::utf8ToWide(item.tool_output_utf8)); });
        const std::wstring& output_text = *output_text_ptr;
        if (!output_text.empty()) {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedHeight(24.f).padding(6.f, 0.f).gapSize(6.f)
                  .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
              el::ui::makeActivatableHandler([output_open]() mutable { output_open.set(!output_open.peek()); }),
              [&]() {
                renderSpringChevron(output_open.get(), 11.f, pal.text_tertiary, true);
                el::FontSpec of = el::Tok::font(el::Tk::kFontBase);
                of.size = 12.f;
                el::ui::TextProps op{ctrl->tr(L"查看工作流输出", L"Workflow output"),
                                     el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                op.fontSpec = &of;
                el::ui::Text(op);
              },
              pal.bg_active, true);

          renderAnimatedDisclosure(output_open.get(), [&]() {
            el::ui::Scroll(
                el::ui::ScrollProps{},
                el::Mod().fillMaxWidth().maxSize(10000.f, 240.f).background(pal.bg_subtle)
                    .border(pal.border_l1, 0.5f).radius(12.f).padding(10.f, 8.f),
                [&]() {
                  el::FontSpec bf = el::Tok::font(el::Tk::kFontMono);
                  bf.size = static_cast<float>(ctrl->codeFontSizePx());
                  el::ui::TextProps bp{output_text, el::Tk::kFontMono,
                                       item.is_error ? el::Tk::kColorDanger : el::Tk::kColorTextSecondary};
                  bp.fontSpec = &bf;
                  bp.selectable = true;
                  el::ui::Text(bp, el::Mod().fillMaxWidth());
                });
          });
        }
      });
    });
  });
}

}  // namespace dsh::ui
