#include "ui/views/schedules/schedule_editor_fields.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/schedules/schedule_pickers.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <vector>

namespace dsh::ui {

namespace {

const SessionListRow* findSessionForEditor(const std::shared_ptr<AppController>& ctrl,
                                           std::string_view sid) {
  if (sid.empty()) return nullptr;
  for (const auto& s : ctrl->sessions()) {
    if (s.id == sid) return &s;
  }
  return nullptr;
}

bool isMondayToFridayShortcut(const ScheduleEditorDraft& draft) {
  static const std::vector<int> kWeekdays = {1, 2, 3, 4, 5};
  return draft.frequency == ScheduleFrequencyPreset::Weekly &&
         draft.interval == 1 && draft.weekdays == kWeekdays;
}

std::string repeatDropdownValue(const ScheduleEditorDraft& draft) {
  if (isMondayToFridayShortcut(draft)) return "weekdays";
  switch (draft.frequency) {
    case ScheduleFrequencyPreset::Once: return "once";
    case ScheduleFrequencyPreset::Minutely: return "minutely";
    case ScheduleFrequencyPreset::Hourly: return "hourly";
    case ScheduleFrequencyPreset::Daily: return "daily";
    case ScheduleFrequencyPreset::Weekly: return "weekly";
    case ScheduleFrequencyPreset::Monthly: return "monthly";
    case ScheduleFrequencyPreset::Advanced: return "advanced";
  }
  return "once";
}

std::wstring repeatDropdownLabel(std::string_view key, bool en) {
  if (key == "once") return en ? L"Once" : L"仅一次";
  if (key == "minutely") return en ? L"Every minute" : L"每分钟";
  if (key == "hourly") return en ? L"Every hour" : L"每小时";
  if (key == "daily") return en ? L"Daily" : L"每天";
  if (key == "weekdays") return en ? L"Monday to Friday" : L"周一至周五";
  if (key == "weekly") return en ? L"Weekly" : L"每周";
  if (key == "monthly") return en ? L"Monthly" : L"每月";
  return en ? L"Custom" : L"自定义";
}

std::wstring targetKindLabel(std::string_view kind, bool en) {
  if (kind == "new") return en ? L"New for every run" : L"每次新建";
  if (kind == "session") return en ? L"Existing session" : L"指定现有会话";
  return en ? L"Create and reuse" : L"新建并复用";
}

bool isCustomRuleEmbeddedTzRRule(std::string_view rule) {
  size_t i = 0;
  while (i < rule.size() && (rule[i] == ' ' || rule[i] == '\t' || rule[i] == '\r' || rule[i] == '\n')) ++i;
  return rule.substr(i).starts_with("DTSTART");
}

void renderSectionHeading(std::wstring_view label) {
  renderScheduleText(label, 12.f, 500, el::Tk::kColorTextSecondary,
                     el::Mod().padding(2.f, 0.f, 0.f, 4.f));
}

void renderCardDivider(const DshPalette& pal) {
  el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f)
                  .margin(el::Edges{0.f, 12.f, 0.f, 12.f})
                  .background(pal.border_hairline));
}

}  // namespace

void renderScheduleEditorFields(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                const ScheduledItemView* task,
                                const std::string& draft_key,
                                ScheduleEditorDraft& draft,
                                bool read_only) {
  const bool en = ctrl->isEnglish();
  const auto mutateDraft = [ctrl, draft_key](auto fn) {
    auto& e = ctrl->scheduleDraftStore().entry(draft_key);
    fn(e.draft);
    e.error.clear();
    ctrl->requestRecompose();
  };

  // 1) 名称（上限 120 字符）
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    renderSectionHeading(ctrl->tr(L"名称", L"Name"));
    el::ui::InputProps ni;
    ni.value = draft.title;
    ni.placeholder = ctrl->tr(L"例如：每日构建健康检查", L"e.g. Daily build health check");
    ni.maxLength = 120;
    ni.disabled = read_only;
    ni.onChange = [mutateDraft](std::wstring v) {
      mutateDraft([v = std::move(v)](ScheduleEditorDraft& d) mutable { d.title = std::move(v); });
    };
    el::ui::Input(ni, el::Mod().fillMaxWidth());
  });

  // 2) 内容（多行自适应）
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    renderSectionHeading(ctrl->tr(L"内容", L"Instruction"));
    el::ui::InputProps pi;
    pi.value = draft.prompt;
    pi.placeholder = ctrl->tr(L"描述到期后需要智能体执行的任务…", L"Describe what the agent should do…");
    pi.multiline = true;
    pi.autosize = true;
    pi.minLines = 4;
    pi.maxLines = 8;
    pi.minHeight = 104.f;
    pi.disabled = read_only;
    pi.onChange = [mutateDraft](std::wstring v) {
      mutateDraft([v = std::move(v)](ScheduleEditorDraft& d) mutable { d.prompt = std::move(v); });
    };
    el::ui::Input(pi, el::Mod().fillMaxWidth());
  });

  // 3) 运行位置（会话与工作区卡片）
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    renderSectionHeading(ctrl->tr(L"运行位置", L"Run location"));
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_surface)
            .border(pal.border_hairline, 1.f)
            .radius(12.f),
        [&]() {
          std::vector<RuleSelectOption> tgt_opts = {
              {"new_once",
               std::wstring(ctrl->tr(L"新建并复用", L"Create and reuse")),
               std::wstring(ctrl->tr(L"首次触发时创建独立会话，后续持续复用",
                                     L"Creates one session on first run and reuses it"))},
              {"new",
               std::wstring(ctrl->tr(L"每次新建", L"New for every run")),
               std::wstring(ctrl->tr(L"每次触发均在全新会话中运行，互不干扰",
                                     L"Starts a fresh session on every trigger"))},
              {"session",
               std::wstring(ctrl->tr(L"指定现有会话", L"Existing session")),
               std::wstring(ctrl->tr(L"将指令投递至已有的未归档会话",
                                     L"Delivers into a chosen active session"))},
          };
          renderRuleSelectRow(
              0x544754u, pal,
              ctrl->tr(L"会话", L"Session"),
              targetKindLabel(draft.target_kind, en),
              draft.target_kind, tgt_opts, 320.f, read_only,
              [ctrl, mutateDraft](std::string next_kind) {
                mutateDraft([ctrl, next_kind = std::move(next_kind)](ScheduleEditorDraft& d) {
                  d.target_kind = next_kind;
                  if (d.target_kind == "session" && d.session_id.empty()) {
                    if (!ctrl->activeSessionId().empty()) {
                      d.session_id = ctrl->activeSessionId();
                    } else {
                      for (const auto& s : ctrl->sessions()) {
                        if (!s.archived && s.origin != "subagent" && s.origin != "side") {
                          d.session_id = s.id;
                          break;
                        }
                      }
                    }
                  }
                  if (d.target_kind != "session" && d.workspace_id.empty() && d.cwd.empty()) {
                    const auto& workspaces = ctrl->knownWorkspaces();
                    if (!workspaces.empty()) d.workspace_id = workspaces.front().id;
                  }
                });
              });

          if (draft.target_kind == "session") {
            el::ui::Key(0x544753u, [&]() {
              renderCardDivider(pal);
              std::vector<RuleSelectOption> sess_opts;
              std::wstring cur_sess_label(ctrl->tr(L"请选择会话", L"Select session"));
              for (const auto& s : ctrl->sessions()) {
                if (s.archived || s.origin == "subagent" || s.origin == "side") continue;
                const std::wstring title = !s.title.empty() ? s.title : utf::utf8ToWide(s.id);
                const std::wstring desc = !s.cwd.empty() ? ctrl->formatAbbreviatedPath(s.cwd) : L"";
                if (s.id == draft.session_id) cur_sess_label = title;
                sess_opts.push_back({s.id, title, desc});
              }
              if (sess_opts.empty()) {
                sess_opts.push_back({"", std::wstring(ctrl->tr(L"暂无可选活跃会话", L"No active sessions")), L"", true});
              }
              renderRuleSelectRow(
                  0x534553u, pal,
                  ctrl->tr(L"目标会话", L"Target session"),
                  cur_sess_label, draft.session_id, sess_opts, 320.f, read_only,
                  [mutateDraft](std::string sid) {
                    mutateDraft([sid = std::move(sid)](ScheduleEditorDraft& d) mutable { d.session_id = std::move(sid); });
                  });
            });
          } else {
            el::ui::Key(0x544757u, [&]() {
              renderCardDivider(pal);
              std::vector<RuleSelectOption> ws_opts = {
                  {"", std::wstring(ctrl->tr(L"不归属工作区", L"Ungrouped")),
                   std::wstring(ctrl->tr(L"不归属工作区，运行时使用默认项目目录",
                                         L"No workspace; runs in the default project directory"))},
              };
              std::wstring cur_ws_label;
              for (const auto& ws : ctrl->knownWorkspaces()) {
                const std::wstring title = !ws.title.empty() ? utf::utf8ToWide(ws.title)
                                                             : ctrl->formatAbbreviatedPath(ws.path);
                const std::wstring abbr = ctrl->formatAbbreviatedPath(ws.path);
                if (ws.id == draft.workspace_id) {
                  cur_ws_label = title;
                }
                ws_opts.push_back({ws.id, title, abbr});
              }
              if (!draft.workspace_id.empty()) {
                if (cur_ws_label.empty()) {
                  cur_ws_label = std::wstring(ctrl->tr(L"工作区已删除", L"Deleted workspace"));
                }
              } else if (!draft.cwd.empty()) {
                cur_ws_label = ctrl->formatAbbreviatedPath(draft.cwd);
              } else {
                cur_ws_label = std::wstring(ctrl->tr(L"默认项目目录", L"Default project directory"));
              }
              renderRuleSelectRow(
                  0x575350u, pal,
                  ctrl->tr(L"工作区", L"Workspace"),
                  cur_ws_label, draft.workspace_id, ws_opts, 320.f, read_only,
                  [mutateDraft](std::string workspace_id) {
                    mutateDraft([workspace_id = std::move(workspace_id)](ScheduleEditorDraft& d) mutable {
                      d.workspace_id = std::move(workspace_id);
                    });
                  });
            });
          }
        });

    if (draft.target_kind == "new") {
      const int min_sec = ctrl->scheduleDeliveryLimits().new_session_interval_sec;
      const std::wstring lim_msg =
          en ? (L"To prevent rapid session bursts, consecutive runs for New for every run are spaced at least " +
                std::to_wstring(min_sec) + L" seconds apart.")
             : (L"为避免频繁创建新会话，每次新建的最小触发间隔为 " +
                std::to_wstring(min_sec) + L" 秒。");
      renderScheduleText(lim_msg, 11.5f, 400, el::Tk::kColorTextPlaceholder,
                         el::Mod().fillMaxWidth().padding(4.f, 2.f, 4.f, 0.f), false);
    }
  });

  // 4) 运行时间规则卡片（支持 8 项引导预设：含周一至周五快捷预设）
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    renderSectionHeading(ctrl->tr(L"运行时间", L"Run time"));
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(pal.bg_surface)
            .border(pal.border_hairline, 1.f)
            .radius(12.f),
        [&]() {
          const std::string rep_val = repeatDropdownValue(draft);
          std::vector<RuleSelectOption> freq_opts = {
              {"once", repeatDropdownLabel("once", en), L""},
              {"minutely", repeatDropdownLabel("minutely", en), L""},
              {"hourly", repeatDropdownLabel("hourly", en), L""},
              {"daily", repeatDropdownLabel("daily", en), L""},
              {"weekdays", repeatDropdownLabel("weekdays", en), L""},
              {"weekly", repeatDropdownLabel("weekly", en), L""},
              {"monthly", repeatDropdownLabel("monthly", en), L""},
              {"advanced", repeatDropdownLabel("advanced", en), L""},
          };
          renderRuleSelectRow(
              0x465251u, pal,
              ctrl->tr(L"重复频率", L"Repeat"),
              repeatDropdownLabel(rep_val, en),
              rep_val, freq_opts, 236.f, read_only,
              [mutateDraft](std::string fk) {
                mutateDraft([fk](ScheduleEditorDraft& d) {
                  if (fk == "advanced") {
                    if (d.frequency != ScheduleFrequencyPreset::Advanced) {
                      const std::string prefill = buildRRuleFromDraft(d, false);
                      d.custom_rule = prefill.empty() ? "0 9 * * 1-5" : prefill;
                    }
                    d.frequency = ScheduleFrequencyPreset::Advanced;
                  } else if (fk == "weekdays") {
                    d.frequency = ScheduleFrequencyPreset::Weekly;
                    d.interval = 1;
                    d.weekdays = {1, 2, 3, 4, 5};
                  } else if (fk == "once") {
                    d.frequency = ScheduleFrequencyPreset::Once;
                  } else if (fk == "minutely") {
                    d.frequency = ScheduleFrequencyPreset::Minutely;
                  } else if (fk == "hourly") {
                    d.frequency = ScheduleFrequencyPreset::Hourly;
                  } else if (fk == "daily") {
                    d.frequency = ScheduleFrequencyPreset::Daily;
                  } else if (fk == "weekly") {
                    d.frequency = ScheduleFrequencyPreset::Weekly;
                    if (d.weekdays.empty()) d.weekdays = {1, 2, 3, 4, 5};
                  } else if (fk == "monthly") {
                    d.frequency = ScheduleFrequencyPreset::Monthly;
                  }
                  d.retained_timing.reset();
                  if (d.interval < 1) d.interval = 1;
                });
              });

          // 各频率分支使用独立 Key 隔离，避免切换模式时复用旧状态槽
          const auto row_label_mod = read_only ? el::Mod().opacity(0.55f) : el::Mod();
          el::ui::Key(0x465100u + static_cast<uint64_t>(draft.frequency), [&]() {
            if (draft.frequency == ScheduleFrequencyPreset::Once) {
              // 拆分日期与时间两行，防止窄详情栏（360px）或大字号下单行横向挤压溢出
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"日期", L"Date"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    renderDatePickerChip(
                        0x44504Bu, pal, draft.start_date, en, read_only,
                        [mutateDraft](std::string ymd) {
                          mutateDraft([ymd = std::move(ymd)](ScheduleEditorDraft& d) mutable {
                            d.start_date = std::move(ymd);
                            d.retained_timing.reset();
                          });
                        });
                  });
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"时间", L"Time"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    renderClockPickerChip(
                        0x43504Bu, pal, draft.start_time, true, en, read_only,
                        [mutateDraft](std::string hms) {
                          mutateDraft([hms = std::move(hms)](ScheduleEditorDraft& d) mutable {
                            d.start_time = std::move(hms);
                            d.retained_timing.reset();
                          });
                        });
                  });
            } else if (draft.frequency == ScheduleFrequencyPreset::Minutely ||
                       draft.frequency == ScheduleFrequencyPreset::Hourly) {
              const bool is_min = (draft.frequency == ScheduleFrequencyPreset::Minutely);
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"间隔", L"Every"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    renderRuleStepper(
                        0x494E54u, pal, draft.interval, 1, 9999,
                        is_min ? ctrl->tr(L"分钟", L"min") : ctrl->tr(L"小时", L"hr"),
                        read_only,
                        [mutateDraft](int v) {
                          mutateDraft([v](ScheduleEditorDraft& d) {
                            d.interval = v;
                            d.retained_timing.reset();
                          });
                        });
                  });
            } else if (draft.frequency == ScheduleFrequencyPreset::Daily) {
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"间隔", L"Every"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    renderRuleStepper(
                        0x44494Eu, pal, draft.interval, 1, 9999, ctrl->tr(L"天", L"day"), read_only,
                        [mutateDraft](int v) {
                          mutateDraft([v](ScheduleEditorDraft& d) {
                            d.interval = v;
                            d.retained_timing.reset();
                          });
                        });
                  });
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"时间", L"Time"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    renderClockPickerChip(
                        0x44434Cu, pal, draft.daily_time, false, en, read_only,
                        [mutateDraft](std::string hm) {
                          mutateDraft([hm = std::move(hm)](ScheduleEditorDraft& d) mutable {
                            d.daily_time = std::move(hm);
                            d.retained_timing.reset();
                          });
                        });
                  });
            } else if (draft.frequency == ScheduleFrequencyPreset::Weekly) {
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"间隔", L"Every"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    renderRuleStepper(
                        0x57494Eu, pal, draft.interval, 1, 9999, ctrl->tr(L"周", L"wk"), read_only,
                        [mutateDraft](int v) {
                          mutateDraft([v](ScheduleEditorDraft& d) {
                            d.interval = v;
                            d.retained_timing.reset();
                          });
                        });
                  });
              renderCardDivider(pal);
              el::ui::Column(el::Mod().fillMaxWidth().padding(12.f, 8.f).gapSize(8.f), [&]() {
                renderScheduleText(ctrl->tr(L"星期", L"Days"), 13.f, 400,
                                   el::Tk::kColorTextPrimary, row_label_mod);
                renderWeekdayRow(pal, draft.weekdays, en, read_only,
                                 [mutateDraft](std::vector<int> days) {
                                   mutateDraft([days = std::move(days)](ScheduleEditorDraft& d) mutable {
                                     d.weekdays = std::move(days);
                                     d.retained_timing.reset();
                                   });
                                 });
              });
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"时间", L"Time"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    // Weekly 绑定 start_time（HH:MM:SS），与 buildRRuleFromDraft 保持一致
                    renderClockPickerChip(
                        0x57434Cu, pal, draft.start_time, true, en, read_only,
                        [mutateDraft](std::string hms) {
                          mutateDraft([hms = std::move(hms)](ScheduleEditorDraft& d) mutable {
                            d.start_time = std::move(hms);
                            d.retained_timing.reset();
                          });
                        });
                  });
            } else if (draft.frequency == ScheduleFrequencyPreset::Monthly) {
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"间隔", L"Every"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    renderRuleStepper(
                        0x4D494Eu, pal, draft.interval, 1, 9999, ctrl->tr(L"月", L"mo"), read_only,
                        [mutateDraft](int v) {
                          mutateDraft([v](ScheduleEditorDraft& d) {
                            d.interval = v;
                            d.retained_timing.reset();
                          });
                        });
                  });
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"日期", L"Day of month"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    renderRuleStepper(
                        0x4D4441u, pal, draft.month_day, 1, 31, ctrl->tr(L"日", L""), read_only,
                        [mutateDraft](int v) {
                          mutateDraft([v](ScheduleEditorDraft& d) {
                            d.month_day = v;
                            d.retained_timing.reset();
                          });
                        });
                  });
              renderCardDivider(pal);
              el::ui::Row(
                  el::Mod().fillMaxWidth().minSize(0.f, 44.f).padding(12.f, 6.f).gapSize(8.f)
                      .alignItems(el::Align::Center),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"时间", L"Time"), 13.f, 400,
                                       el::Tk::kColorTextPrimary, row_label_mod);
                    el::ui::Box(el::Mod().growWeight(1.f));
                    // Monthly 绑定 start_time（HH:MM:SS），与 buildRRuleFromDraft 保持一致
                    renderClockPickerChip(
                        0x4D434Cu, pal, draft.start_time, true, en, read_only,
                        [mutateDraft](std::string hms) {
                          mutateDraft([hms = std::move(hms)](ScheduleEditorDraft& d) mutable {
                            d.start_time = std::move(hms);
                            d.retained_timing.reset();
                          });
                        });
                  });
            } else {
              renderCardDivider(pal);
              el::ui::Column(el::Mod().fillMaxWidth().padding(12.f, 8.f).gapSize(6.f), [&]() {
                // 自定义标签与占位不暴露底层定时规则语法名称
                renderScheduleText(ctrl->tr(L"自定义", L"Custom"),
                                   12.f, 400, el::Tk::kColorTextSecondary, row_label_mod);
                el::ui::InputProps ci;
                ci.value = utf::utf8ToWide(draft.custom_rule);
                ci.placeholder = ctrl->tr(L"输入自定义时间规则…", L"Enter custom schedule rule…");
                ci.multiline = true;
                ci.autosize = true;
                ci.minLines = 2;
                ci.maxLines = 4;
                ci.disabled = read_only;
                ci.onChange = [mutateDraft](std::wstring v) {
                  mutateDraft([v = utf::wideToUtf8(v)](ScheduleEditorDraft& d) mutable {
                    d.custom_rule = std::move(v);
                    d.retained_timing.reset();
                  });
                };
                el::ui::Input(ci, el::Mod().fillMaxWidth());
              });
            }
          });

          // 高级模式为空或已内嵌 DTSTART/TZID 时隐藏外部时区选择器，避免清空规则时界面抖动
          const bool custom_empty =
              (draft.custom_rule.find_first_not_of(" \t\r\n") == std::string::npos);
          const bool hide_tz =
              (draft.frequency == ScheduleFrequencyPreset::Advanced &&
               (custom_empty || isCustomRuleEmbeddedTzRRule(draft.custom_rule)));
          if (!hide_tz) {
            renderCardDivider(pal);
            renderTimeZonePickerRow(
                0x545A52u, ctrl, pal, draft.time_zone, read_only,
                [mutateDraft](std::string tz) {
                  mutateDraft([tz = std::move(tz)](ScheduleEditorDraft& d) mutable {
                    d.time_zone = std::move(tz);
                    d.retained_timing.reset();
                  });
                });
          }
        });
  });

  // 5) 关联会话入口（仅编辑已有任务时显示）
  if (task) {
    const std::string linked_sid = taskLinkedSessionId(*task);
    const bool is_fresh = (task->target_kind == "new");
    const std::wstring_view heading = is_fresh
                                          ? ctrl->tr(L"最近运行会话", L"Latest run session")
                                          : ctrl->tr(L"关联会话", L"Linked session");
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      renderSectionHeading(heading);
      if (linked_sid.empty()) {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(40.f)
                .padding(12.f, 0.f)
                .background(pal.bg_surface)
                .border(pal.border_hairline, 1.f)
                .radius(12.f)
                .alignItems(el::Align::Center),
            [&]() {
              renderScheduleText(ctrl->tr(L"待首次运行时创建", L"Will be created on first run"),
                                 13.f, 400, el::Tk::kColorTextPlaceholder);
            });
      } else {
        const auto* srow = findSessionForEditor(ctrl, linked_sid);
        const std::wstring title = (srow && !srow->title.empty()) ? srow->title : utf::utf8ToWide(linked_sid);
        const bool clickable = (srow != nullptr && !srow->archived);
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(40.f)
                .padding(12.f, 0.f)
                .gapSize(8.f)
                .alignItems(el::Align::Center)
                .cursorShape(clickable ? el::CursorShape::Hand : el::CursorShape::Arrow)
                .opacity(clickable ? 1.f : 0.65f),
            pal.bg_surface, clickable ? pal.bg_hover : pal.bg_surface, 12.f, pal.border_hairline, 1.f,
            clickable
                ? el::ui::makeClickHandler([ctrl, linked_sid]() {
                    ctrl->setActivePage(MainPage::Chat);
                    ctrl->selectSession(linked_sid);
                  })
                : el::EventFn{},
            [&]() {
              renderScheduleText(title, 13.f, 400, el::Tk::kColorTextPrimary,
                                 el::Mod().growWeight(1.f));
              if (srow && srow->archived) {
                renderScheduleText(ctrl->tr(L"已归档", L"Archived"), 11.5f, 400,
                                   el::Tk::kColorTextPlaceholder);
              }
              if (clickable) {
                renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_tertiary);
              }
            });
      }
    });
  }
}

}  // namespace dsh::ui
