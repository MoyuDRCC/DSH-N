#include "ui/views/shell/shell_views.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

// 格式化双语任务频率摘要（不依赖后端硬编码中文 status）
std::wstring formatScheduleSummary(const std::shared_ptr<AppController>& ctrl,
                                   const ScheduledItemView& t) {
  const bool en = ctrl->isEnglish();
  if (t.finished) return en ? L"Ended" : L"已结束";
  std::wstring freq;
  if (t.rule_kind == "every") {
    if (t.interval_sec >= 3600 && (t.interval_sec % 3600) == 0) {
      const int h = t.interval_sec / 3600;
      freq = en ? (L"Every " + std::to_wstring(h) + (h == 1 ? L" hour" : L" hours"))
                : (L"每 " + std::to_wstring(h) + L" 小时");
    } else if (t.interval_sec >= 60 && (t.interval_sec % 60) == 0) {
      const int m = t.interval_sec / 60;
      freq = en ? (L"Every " + std::to_wstring(m) + (m == 1 ? L" min" : L" mins"))
                : (L"每 " + std::to_wstring(m) + L" 分钟");
    } else {
      freq = en ? (L"Every " + std::to_wstring(t.interval_sec) + L"s")
                : (L"每 " + std::to_wstring(t.interval_sec) + L" 秒");
    }
  } else if (t.rule_kind == "daily") {
    freq = (en ? L"Daily " : L"每日 ") + t.rule_detail;
  } else if (t.rule_kind == "weekly") {
    freq = (en ? L"Weekly " : L"每周 ") + t.rule_detail;
  } else if (t.rule_kind == "cron") {
    freq = L"Cron [" + t.rule_detail + L"]";
  } else if (t.rule_kind == "rrule") {
    freq = L"RRULE";
  } else if (t.rule_kind == "at") {
    freq = en ? L"One-shot" : L"定点单次";
  } else {
    freq = en ? L"One-shot delay" : L"单次延迟";
  }

  if (t.paused) {
    return (en ? L"Paused · " : L"已暂停 · ") + freq;
  }
  if (t.next_run_ms > 0) {
    const std::wstring next_dt = ctrl->formatAbsoluteDateTime(t.next_run_ms);
    if (!next_dt.empty()) {
      return freq + (en ? L" · Next: " : L" · 下次 ") + next_dt;
    }
  }
  return freq;
}

std::wstring_view targetModeLabel(const std::shared_ptr<AppController>& ctrl,
                                  const std::string& kind) {
  if (kind == "new") return ctrl->tr(L"每次新建会话", L"Fresh session each run");
  if (kind == "session") return ctrl->tr(L"投递指定会话", L"Linked session");
  return ctrl->tr(L"独立固定会话", L"Dedicated session");
}

void renderScheduleText(std::wstring_view text,
                        float size,
                        int weight,
                        el::TokenId color_tok,
                        el::Modifier mod = {},
                        bool single_line = true,
                        el::TokenId font_tok = el::Tk::kFontBase) {
  el::FontSpec fs = el::Tok::font(font_tok);
  fs.size = size;
  fs.weight = weight;
  el::ui::TextProps tp{text, font_tok, color_tok};
  tp.fontSpec = &fs;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
    tp.wrap = false;
  }
  el::ui::Text(tp, std::move(mod));
}

// 渲染右侧 Master-Detail 任务详情抽屉（对齐原版 TaskDetail.tsx：规则 + 执行记录双 Tab + 关联会话跳转）
void renderScheduleDetailPane(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const ScheduledItemView& task,
                              el::State<std::string> selected_id,
                              el::State<std::wstring> detail_tab,
                              el::State<std::string> confirm_delete_id) {
  el::ui::Column(
      el::Mod()
          .fixedWidth(360.f)
          .fillMaxHeight()
          .background(pal.bg_surface)
          .border(pal.border_hairline, 1.f)
          .radius(16.f)
          .clipContent(),
      [&]() {
        // 详情头部
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(16.f, 14.f, 12.f, 12.f).gapSize(8.f).alignItems(el::Align::Center),
            [&]() {
              renderScheduleText(task.title.empty() ? task.prompt : task.title,
                                 15.f, 600, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
              renderSmallIconBtn(
                  26.f,
                  [&]() { renderDshIcon(DshIcon::WinClose, 11.f, pal.text_secondary); },
                  [selected_id]() mutable { selected_id.set(""); });
            });

        // 规则 / 执行记录 分段切换
        el::ui::Box(el::Mod().fillMaxWidth().padding(16.f, 0.f, 16.f, 10.f), [&]() {
          const std::wstring rec_lbl =
              std::wstring(ctrl->tr(L"执行记录", L"Records")) +
              (task.runs_done > 0 ? (L" (" + std::to_wstring(task.runs_done) + L")") : L"");
          const std::vector<el::ui::SegmentedOption> tabs = {
              {L"rules", std::wstring(ctrl->tr(L"规则", L"Rules"))},
              {L"records", rec_lbl},
          };
          el::ui::SegmentedProps sp;
          sp.value = detail_tab.get();
          sp.options = &tabs;
          sp.block = true;
          sp.onChange = [detail_tab](std::wstring v) mutable { detail_tab.set(std::move(v)); };
          el::ui::Segmented(sp, el::Mod().fillMaxWidth());
        });

        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));

        // 详情主体滚动区
        el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f).padding(16.f, 12.f), [&]() {
          if (detail_tab.get() == L"records") {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
              if (task.delivery_history.empty()) {
                renderScheduleText(ctrl->tr(L"暂无执行记录", L"No delivery records yet"),
                                   13.f, 400, el::Tk::kColorTextPlaceholder,
                                   el::Mod().padding(0.f, 24.f), false);
                return;
              }
              // 按最新记录倒序展示
              for (auto it = task.delivery_history.rbegin(); it != task.delivery_history.rend(); ++it) {
                const auto& rec = *it;
                el::ui::Column(
                    el::Mod()
                        .fillMaxWidth()
                        .background(pal.bg_canvas)
                        .border(pal.border_hairline, 1.f)
                        .radius(10.f)
                        .padding(12.f, 9.f)
                        .gapSize(4.f),
                    [&]() {
                      renderScheduleText(rec.delivered_at.empty() ? rec.scheduled_at : rec.delivered_at,
                                         12.f, 500, el::Tk::kColorTextPrimary, {}, true, el::Tk::kFontMono);
                      if (!rec.target_session_id.empty()) {
                        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(6.f), [&]() {
                          renderScheduleText(utf::utf8ToWide(rec.target_session_id),
                                             11.5f, 400, el::Tk::kColorTextPlaceholder,
                                             el::Mod().growWeight(1.f), true, el::Tk::kFontMono);
                          el::ui::ButtonProps jb;
                          jb.label = ctrl->tr(L"打开会话", L"Open");
                          jb.type = el::ui::ButtonType::Text;
                          jb.size = el::ControlSize::Sm;
                          jb.onClick = [ctrl, sid = rec.target_session_id]() {
                            ctrl->setActivePage(MainPage::Chat);
                            ctrl->selectSession(sid);
                          };
                          el::ui::Button(jb);
                        });
                      }
                    });
              }
            });
          } else {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
              auto renderMetaItem = [&](std::wstring_view label, std::wstring_view val, bool mono = false) {
                el::ui::Column(el::Mod().fillMaxWidth().gapSize(3.f), [&]() {
                  renderScheduleText(label, 11.5f, 500, el::Tk::kColorTextPlaceholder);
                  renderScheduleText(val, 13.f, 400, el::Tk::kColorTextPrimary,
                                     el::Mod().fillMaxWidth(), false,
                                     mono ? el::Tk::kFontMono : el::Tk::kFontBase);
                });
              };

              renderMetaItem(ctrl->tr(L"调度计划", L"Schedule"), formatScheduleSummary(ctrl, task));
              renderMetaItem(ctrl->tr(L"投递目标", L"Delivery target"), targetModeLabel(ctrl, task.target_kind));
              if (!task.time_zone.empty()) {
                renderMetaItem(ctrl->tr(L"时区", L"Time zone"), task.time_zone, true);
              }
              renderMetaItem(ctrl->tr(L"执行指令", L"Instruction"), task.prompt);

              if (!task.session_id.empty()) {
                el::ui::ButtonProps open_sess;
                open_sess.label = ctrl->tr(L"打开关联会话", L"Open linked session");
                open_sess.size = el::ControlSize::Sm;
                open_sess.onClick = [ctrl, sid = task.session_id]() {
                  ctrl->setActivePage(MainPage::Chat);
                  ctrl->selectSession(sid);
                };
                el::ui::Button(open_sess);
              }
            });
          }
        });

        // 底部动作栏
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(14.f, 10.f).gapSize(8.f).alignItems(el::Align::Center),
            [&]() {
              if (!task.finished) {
                el::ui::ButtonProps run_b;
                run_b.label = ctrl->tr(L"立即运行", L"Run now");
                run_b.size = el::ControlSize::Sm;
                run_b.onClick = [ctrl, id = task.id]() { ctrl->runScheduledTaskNow(id); };
                el::ui::Button(run_b);

                el::ui::ButtonProps pause_b;
                pause_b.label = task.paused ? ctrl->tr(L"恢复", L"Resume") : ctrl->tr(L"暂停", L"Pause");
                pause_b.size = el::ControlSize::Sm;
                pause_b.onClick = [ctrl, id = task.id]() { ctrl->togglePauseScheduledTask(id); };
                el::ui::Button(pause_b);
              }
              el::ui::Box(el::Mod().growWeight(1.f));
              el::ui::ButtonProps del_b;
              del_b.label = ctrl->tr(L"删除", L"Delete");
              del_b.type = el::ui::ButtonType::Danger;
              del_b.size = el::ControlSize::Sm;
              del_b.onClick = [confirm_delete_id, id = task.id]() mutable { confirm_delete_id.set(id); };
              el::ui::Button(del_b);
            });
      });
}

}  // namespace

void renderSchedulesCenter(const std::shared_ptr<AppController>& ctrl, el::State<double> last_drag_click) {
  auto selected_id = el::ui::UseState(std::string{});
  auto detail_tab = el::ui::UseState(std::wstring(L"rules"));
  auto confirm_delete_id = el::ui::UseState(std::string{});

  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  const std::wstring& cur_status = ctrl->scheduleFilterStatus();
  const std::wstring& q = ctrl->scheduleSearchQuery();
  const auto& all_tasks = ctrl->scheduledItems();

  // 解析当前选中与待删除确认任务
  const ScheduledItemView* selected_task = nullptr;
  const ScheduledItemView* delete_target = nullptr;
  for (const auto& t : all_tasks) {
    if (t.id == selected_id.get()) selected_task = &t;
    if (t.id == confirm_delete_id.get()) delete_target = &t;
  }

  std::vector<const ScheduledItemView*> visible;
  for (const auto& t : all_tasks) {
    if (cur_status == L"active" && (t.paused || t.finished)) continue;
    if (cur_status == L"paused" && !t.paused) continue;
    if (cur_status == L"done" && !t.finished) continue;
    if (!q.empty() && !containsInsensitiveW(t.prompt, q) && !containsInsensitiveW(t.title, q) &&
        !containsInsensitiveW(utf::utf8ToWide(t.session_id), q)) {
      continue;
    }
    visible.push_back(&t);
  }
  // 按下次执行时间升序排列（进行中优先，已结束置底，对齐 TaskManagerPage.tsx）
  std::stable_sort(visible.begin(), visible.end(), [](const ScheduledItemView* a, const ScheduledItemView* b) {
    if (a->finished != b->finished) return !a->finished;
    if (a->paused != b->paused) return !a->paused;
    if (a->next_run_ms > 0 && b->next_run_ms > 0) return a->next_run_ms < b->next_run_ms;
    return a->next_run_ms > b->next_run_ms;
  });

  el::ui::Column(
      el::Mod().fillMaxHeight().growWeight(1.f).background(pal.bg_canvas).clipContent(),
      [&]() {
        (void)last_drag_click;
        el::ui::Column(el::Mod().fillMaxWidth().growWeight(1.f).padding(24.f, 24.f, 24.f, 16.f).gapSize(14.f), [&]() {
          renderCenteredColumn(ctrl, 960.f, 48.f, 12.f, [&]() {
            // 顶部标题与「+ 新建」按钮（对齐 TaskManagerPage.module.css: 960px, 20px/500）
            el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
              renderScheduleText(ctrl->tr(L"自动化任务", L"Automation tasks"),
                                 20.f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));

              el::ui::ButtonProps new_btn;
              new_btn.label = ctrl->tr(L"+ 新建", L"+ New");
              new_btn.type = el::ui::ButtonType::Primary;
              new_btn.size = el::ControlSize::Sm;
              new_btn.onClick = [ctrl]() { ctrl->setCreateScheduleModalOpen(true); };
              el::ui::Button(new_btn);
            });

            // 矩形状态筛选条（独立一行，对齐 TaskManagerPage.module.css）
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
              struct FilterChip {
                const wchar_t* key;
                const wchar_t* zh;
                const wchar_t* en;
              };
              static constexpr FilterChip kChips[] = {
                  {L"active", L"已开启", L"Enabled"},
                  {L"paused", L"已暂停", L"Paused"},
                  {L"done", L"已结束", L"Ended"},
                  {L"all", L"全部", L"All"},
              };
              for (const auto& c : kChips) {
                const bool active = (cur_status == c.key);
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod()
                        .fixedHeight(28.f)
                        .padding(12.f, 0.f)
                        .alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    active ? pal.bg_active : el::Color(0u),
                    active ? pal.bg_active : pal.bg_hover,
                    8.f, el::Color(0u), 0.f,
                    [ctrl, k = std::wstring(c.key)](el::Event& ev) {
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                        ctrl->setScheduleFilterStatus(k);
                        ev.stop();
                        return true;
                      }
                      return false;
                    },
                    [&]() {
                      renderScheduleText(ctrl->tr(c.zh, c.en), 13.5f, active ? 500 : 400,
                                         active ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary);
                    });
              }
            });

            // 独立通栏搜索框（匹配标题、提示词与关联会话 ID）
            el::ui::InputProps si;
            si.value = q;
            si.placeholder = ctrl->tr(L"搜索自动化任务或关联会话…", L"Search automation tasks or linked sessions…");
            si.prefixIcon = L"search";
            si.clearable = true;
            si.size = el::ControlSize::Md;
            si.onChange = [ctrl](std::wstring v) { ctrl->setScheduleSearchQuery(std::move(v)); };
            el::ui::Input(si, el::Mod().fillMaxWidth());
          });

          // 下方 Master-Detail 主体区
          el::ui::Row(
              el::Mod().fillMaxWidth().growWeight(1.f).gapSize(16.f).justifyContent(el::Justify::Center),
              [&]() {
                el::ui::Row(
                    el::Mod().fillMaxWidth().maxSize(960.f, 10000.f).fillMaxHeight().gapSize(16.f),
                    [&]() {
                      // 左侧任务列表
                      el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().growWeight(1.f).fillMaxHeight(), [&]() {
                        el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f).padding(0.f, 0.f, 0.f, 20.f), [&]() {
                          if (visible.empty()) {
                            const std::wstring_view empty_title =
                                !q.empty()
                                    ? ctrl->tr(L"没有匹配的自动化任务", L"No matching automation tasks")
                                    : (cur_status == L"paused"
                                           ? ctrl->tr(L"没有已暂停的自动化任务", L"No paused automation tasks")
                                           : (cur_status == L"done"
                                                  ? ctrl->tr(L"没有已结束的自动化任务", L"No ended automation tasks")
                                                  : ctrl->tr(L"暂无自动化任务", L"No automation tasks yet")));

                            el::ui::Column(
                                el::Mod()
                                    .fillMaxWidth()
                                    .padding(0.f, 44.f, 0.f, 20.f)
                                    .gapSize(10.f)
                                    .alignItems(el::Align::Center),
                                [&]() {
                                  renderDshIcon(DshIcon::CalendarClock, 30.f, pal.text_muted);
                                  renderScheduleText(empty_title, 15.f, 500, el::Tk::kColorTextPrimary);
                                  el::ui::ButtonProps create_b;
                                  create_b.label = ctrl->tr(L"新建自动化任务", L"New automation task");
                                  create_b.size = el::ControlSize::Sm;
                                  create_b.onClick = [ctrl]() { ctrl->setCreateScheduleModalOpen(true); };
                                  el::ui::Button(create_b);
                                });

                            // 无任务时展示双列推荐示例卡片（对齐 ScheduleRecommendations.tsx）
                            if (all_tasks.empty() && q.empty()) {
                              struct RecItem {
                                const wchar_t* title_zh;
                                const wchar_t* title_en;
                                const wchar_t* prompt_zh;
                                const wchar_t* prompt_en;
                              };
                              static constexpr RecItem kRecs[] = {
                                  {L"每日工作区晨报", L"Daily workspace brief",
                                   L"每天早上 9 点帮我检查当前仓库的 git status、未提交变更和待办事项并汇总。",
                                   L"Every day at 9:00 AM, check git status, uncommitted changes, and open TODOs in this workspace and summarize."},
                                  {L"每周项目进度回顾", L"Weekly progress review",
                                   L"每周五下午 5 点整理本周提交记录与关键改动，生成一份简洁周报。",
                                   L"Every Friday at 5:00 PM, summarize this week's commits and key changes into a concise status report."},
                                  {L"定期构建与测试巡检", L"Periodic build & test check",
                                   L"每隔 4 小时运行一次项目增量构建与回归测试，如有失败立即汇总错误原因。",
                                   L"Every 4 hours, run an incremental build and regression tests; summarize any failure immediately."},
                                  {L"依赖与过期分支清理提醒", L"Branch & dependency hygiene",
                                   L"每周一早上检查已合并但未删除的本地分支以及过期的依赖项并给出清理建议。",
                                   L"Every Monday morning, check merged local branches and outdated dependencies and suggest cleanups."},
                              };
                              el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 8.f).gapSize(8.f), [&]() {
                                renderScheduleText(ctrl->tr(L"推荐自动化模板（点击在对话中创建）",
                                                            L"Recommended templates (click to set up in chat)"),
                                                   12.5f, 500, el::Tk::kColorTextPlaceholder);
                                for (size_t i = 0; i < std::size(kRecs); i += 2) {
                                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
                                    for (size_t col = 0; col < 2 && (i + col) < std::size(kRecs); ++col) {
                                      const auto& r = kRecs[i + col];
                                      renderHoverSurface(
                                          el::LayoutKind::Column,
                                          el::Mod()
                                              .growWeight(1.f)
                                              .padding(14.f, 12.f)
                                              .gapSize(4.f)
                                              .cursorShape(el::CursorShape::Hand),
                                          pal.bg_surface, pal.bg_hover, 14.f, pal.border_hairline, 1.f,
                                          [ctrl, p = std::wstring(ctrl->tr(r.prompt_zh, r.prompt_en))](el::Event& ev) {
                                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                              ctrl->createNewSession();
                                              ctrl->setComposerDraft(p);
                                              ctrl->setActivePage(MainPage::Chat);
                                              ev.stop();
                                              return true;
                                            }
                                            return false;
                                          },
                                          [&]() {
                                            renderScheduleText(ctrl->tr(r.title_zh, r.title_en),
                                                               13.5f, 500, el::Tk::kColorTextPrimary);
                                            renderScheduleText(ctrl->tr(r.prompt_zh, r.prompt_en),
                                                               12.f, 400, el::Tk::kColorTextSecondary,
                                                               el::Mod().fillMaxWidth(), false);
                                          });
                                    }
                                  });
                                }
                              });
                            }
                            return;
                          }

                          for (const auto* t : visible) {
                            const bool is_sel = (selected_task && selected_task->id == t->id);
                            const bool dimmed = (t->paused || t->finished);
                            el::ui::Key(std::hash<std::string>{}("sch:" + t->id), [&]() {
                              renderHoverSurface(
                                  el::LayoutKind::Row,
                                  el::Mod()
                                      .fillMaxWidth()
                                      .padding(12.f, 10.f)
                                      .gapSize(12.f)
                                      .alignItems(el::Align::Center)
                                      .cursorShape(el::CursorShape::Hand),
                                  is_sel ? pal.bg_active : el::Color(0u),
                                  is_sel ? pal.bg_active : pal.bg_hover,
                                  12.f, el::Color(0u), 0.f,
                                  [selected_id, id = t->id](el::Event& ev) mutable {
                                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                      selected_id.set(selected_id.peek() == id ? "" : id);
                                      ev.stop();
                                      return true;
                                    }
                                    return false;
                                  },
                                  [&]() {
                                    renderDshIcon(DshIcon::CalendarClock, 17.f,
                                                  dimmed ? pal.text_muted : pal.accent);
                                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f).clipContent(), [&]() {
                                      renderScheduleText(
                                          t->title.empty() ? t->prompt : t->title, 14.f, 500,
                                          dimmed ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPrimary);
                                      renderScheduleText(formatScheduleSummary(ctrl, *t), 12.f, 400,
                                                         el::Tk::kColorTextPlaceholder);
                                    });
                                    if (!t->finished) {
                                      el::ui::Box(
                                          el::Mod(),
                                          [](el::Event& ev) { return ev.type == el::EventType::PointerDown && ev.button == 0; },
                                          [&]() {
                                            el::ui::Row(el::Mod().gapSize(6.f), [&]() {
                                              el::ui::ButtonProps pause_btn;
                                              pause_btn.label = t->paused ? ctrl->tr(L"恢复", L"Resume")
                                                                          : ctrl->tr(L"暂停", L"Pause");
                                              pause_btn.size = el::ControlSize::Sm;
                                              pause_btn.onClick = [ctrl, id = t->id]() {
                                                ctrl->togglePauseScheduledTask(id);
                                              };
                                              el::ui::Button(pause_btn);

                                              el::ui::ButtonProps del_btn;
                                              del_btn.label = ctrl->tr(L"删除", L"Delete");
                                              del_btn.type = el::ui::ButtonType::Danger;
                                              del_btn.size = el::ControlSize::Sm;
                                              del_btn.onClick = [confirm_delete_id, id = t->id]() mutable {
                                                confirm_delete_id.set(id);
                                              };
                                              el::ui::Button(del_btn);
                                            });
                                          });
                                    }
                                  });
                            });
                          }
                        });
                      });

                      // 右侧详情抽屉
                      if (selected_task != nullptr) {
                        el::ui::Key(0x53434844u, [&]() {
                          renderScheduleDetailPane(ctrl, pal, *selected_task, selected_id,
                                                   detail_tab, confirm_delete_id);
                        });
                      }
                    });
              });
        });
      });

  // 删除任务二次确认弹窗（防止误触破坏性删除，对齐 TaskDetail.tsx:422-439）
  el::ui::Key(0x53434445u, [&]() {
    el::ui::DialogProps dp;
    dp.title = ctrl->tr(L"删除自动化任务", L"Delete automation task");
    dp.width = 420.f;
    dp.onClose = [confirm_delete_id]() mutable { confirm_delete_id.set(""); };
    el::ui::Dialog(
        dp,
        [&]() {
          if (!delete_target) return;
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
            renderScheduleText(
                ctrl->tr(L"确认删除此自动化任务及其执行记录？此操作不可撤销。",
                         L"Delete this automation task and its delivery records? This cannot be undone."),
                13.f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false);
            el::ui::Box(
                el::Mod()
                    .fillMaxWidth()
                    .background(pal.bg_subtle)
                    .border(pal.border_hairline, 1.f)
                    .radius(10.f)
                    .padding(12.f, 10.f),
                [&]() {
                  renderScheduleText(delete_target->prompt, 12.5f, 400,
                                     el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false);
                });
          });
        },
        delete_target != nullptr,
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            el::ui::ButtonProps cancel;
            cancel.label = ctrl->tr(L"取消", L"Cancel");
            cancel.onClick = [confirm_delete_id]() mutable { confirm_delete_id.set(""); };
            el::ui::Button(cancel);

            el::ui::ButtonProps ok;
            ok.label = ctrl->tr(L"确认删除", L"Delete");
            ok.type = el::ui::ButtonType::Danger;
            ok.onClick = [ctrl, confirm_delete_id, selected_id]() mutable {
              const std::string id = confirm_delete_id.peek();
              confirm_delete_id.set("");
              if (selected_id.peek() == id) selected_id.set("");
              if (!id.empty()) ctrl->cancelScheduledTask(id);
            };
            el::ui::Button(ok);
          });
        });
  });
}

}  // namespace dsh::ui
