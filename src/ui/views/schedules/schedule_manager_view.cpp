#include "ui/views/schedules/schedule_manager_view.h"

#include "agent/multi/tz_zoneinfo.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/schedules/schedule_artwork.h"
#include "ui/views/schedules/schedule_detail_view.h"
#include "ui/views/schedules/schedule_format.h"
#include "ui/views/schedules/schedule_pickers.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

// 构造「在会话中创建」时的默认对话引导词
std::wstring buildCreateInChatPrompt(bool en) {
  return en ? L"Help me create a scheduled automation task: "
            : L"帮我创建一个自动化定时任务：";
}

// 渲染单张官方推荐模板卡片（40×40 品牌淡蓝瓦片悬停切换 + 号，点击带预设提示词开启新会话）
void renderRecommendationCard(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const ScheduleRecommendationItem& rec) {
  const bool en = ctrl->isEnglish();
  auto hovered = el::ui::UseState(false);

  const std::wstring_view title = en ? rec.title_en : rec.title_zh;
  const std::wstring_view desc = en ? rec.desc_en : rec.desc_zh;
  const std::wstring_view sched = en ? rec.sched_en : rec.sched_zh;
  const std::wstring prompt = en ? rec.prompt_en : rec.prompt_zh;

  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .growWeight(1.f)
          .minSize(0.f, 88.f)
          .padding(14.f, 12.f)
          .gapSize(12.f)
          .alignItems(el::Align::Start)
          .cursorShape(el::CursorShape::Hand),
      pal.bg_card_fill, pal.bg_card_fill_hover, 14.f, pal.border_l1, 0.5f,
      makeHoverClickHandler(hovered, true, [ctrl, prompt]() {
        ctrl->startNewSessionWithPrompt(prompt, false);
      }),
      [&]() {
        // 左侧 40×40 品牌淡蓝瓦片：静息显示定制 SVG，悬停平滑切换 + 号
        el::ui::Box(
            el::Mod()
                .fixedWidth(40.f)
                .fixedHeight(40.f)
                .radius(10.f)
                .background(hovered.get() ? pal.accent.withAlpha(0.16f) : pal.accent.withAlpha(0.10f))
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center),
            [&]() {
              if (hovered.get()) {
                renderDshIcon(DshIcon::PlusThin, 17.f, pal.accent);
              } else {
                renderScheduleRecommendationGlyph(rec.id, 20.f, pal.accent);
              }
            });

        el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
          renderScheduleText(title, 13.5f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth());
          el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
          df.size = 12.f;
          df.lineHeight = 17.f;
          el::ui::TextProps dp{desc, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
          dp.fontSpec = &df;
          dp.wrap = true;
          dp.maxLines = 2;
          dp.ellipsis = true;
          el::ui::Text(dp, el::Mod().fillMaxWidth());

          renderScheduleText(sched, 11.5f, 400, el::Tk::kColorTextPlaceholder,
                             el::Mod().fillMaxWidth().padding(0.f, 2.f, 0.f, 0.f));
        });
      },
      pal.bg_active, true);
}

// 渲染顶部「+ 新建 | ▾」拆分按钮（主按钮进入会话创建，下拉支持会话创建/手动创建）
void renderSplitCreateButton(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal) {
  const bool en = ctrl->isEnglish();
  auto menu_open = el::ui::UseState(false);
  auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());

  el::ui::Row(
      el::Mod()
          .fixedHeight(32.f)
          .radius(9.f)
          .background(pal.btn_primary_fill)
          .clipContent()
          .alignItems(el::Align::Center),
      [&]() {
        // 左侧主动作：「+ 新建」-> 在会话中创建
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod()
                .fixedHeight(32.f)
                .padding(12.f, 0.f, 10.f, 0.f)
                .gapSize(5.f)
                .alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            el::Color(0u), pal.btn_primary_hover, 0.f, el::Color(0u), 0.f,
            el::ui::makeClickHandler([ctrl, en]() {
              ctrl->startNewSessionWithPrompt(buildCreateInChatPrompt(en), false);
            }),
            [&]() {
              renderDshIcon(DshIcon::PlusThin, 13.f, pal.btn_primary_fg);
              renderScheduleText(ctrl->tr(L"新建", L"New"), 13.f, 500, el::Tk::kColorBgPage);
            });

        // 中间极细分隔线
        el::ui::Box(el::Mod().fixedWidth(1.f).fixedHeight(16.f)
                        .background(pal.btn_primary_fg.withAlpha(0.22f)));

        // 右侧下拉菜单触发器
        el::ui::PopoverProps pp;
        pp.trigger = el::ui::PopoverTrigger::Click;
        pp.placement = el::Placement::BelowEnd;
        pp.showArrow = false;
        pp.menuSurface = true;
        pp.paddingX = 4.f;
        pp.paddingY = 4.f;
        pp.anchorMargin = 4.f;
        pp.autoClose = true;
        pp.width = 232.f;
        pp.onReady = [hide_fn](std::function<void()> h) {
          if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
        };
        pp.onOpenChange = [menu_open](bool v) mutable { menu_open.set(v); };

        el::ui::Popover(
            pp,
            [&]() {
              renderHoverSurface(
                  el::LayoutKind::Stack,
                  el::Mod()
                      .fixedWidth(28.f)
                      .fixedHeight(32.f)
                      .alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center)
                      .cursorShape(el::CursorShape::Hand),
                  menu_open.get() ? pal.btn_primary_hover : el::Color(0u),
                  pal.btn_primary_hover, 0.f, el::Color(0u), 0.f, {},
                  [&]() { renderAnimatedChevron(menu_open.get(), 11.f, pal.btn_primary_fg); });
            },
            [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                renderHoverSurface(
                    el::LayoutKind::Column,
                    el::Mod().fillMaxWidth().padding(10.f, 8.f).gapSize(2.f)
                        .cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 7.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([ctrl, en, hide_fn]() {
                      if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                      ctrl->startNewSessionWithPrompt(buildCreateInChatPrompt(en), false);
                    }),
                    [&]() {
                      renderScheduleText(ctrl->tr(L"在会话中创建", L"Create in chat"),
                                         13.f, 500, el::Tk::kColorTextPrimary);
                      renderScheduleText(ctrl->tr(L"用自然语言描述需求，由智能体配置规则",
                                                  L"Describe in chat and let the agent configure"),
                                         11.5f, 400, el::Tk::kColorTextPlaceholder, {}, false);
                    });

                renderHoverSurface(
                    el::LayoutKind::Column,
                    el::Mod().fillMaxWidth().padding(10.f, 8.f).gapSize(2.f)
                        .cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 7.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([ctrl, hide_fn]() {
                      if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                      ctrl->openScheduleCreateInline();
                    }),
                    [&]() {
                      renderScheduleText(ctrl->tr(L"手动创建", L"Create manually"),
                                         13.f, 500, el::Tk::kColorTextPrimary);
                      renderScheduleText(ctrl->tr(L"在右侧面板直接填写指令与调度规则",
                                                  L"Configure instruction and timing directly"),
                                         11.5f, 400, el::Tk::kColorTextPlaceholder, {}, false);
                    });
              });
            });
      });
}

// 渲染单条自动化任务列表行（非激活任务静息衰减，悬停/选中恢复）
void renderScheduleListRow(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           const ScheduledItemView& task,
                           bool selected,
                           int64_t now_ms,
                           const std::string& sys_tz) {
  const bool en = ctrl->isEnglish();
  auto hovered = el::ui::UseState(false);

  const bool inactive = (task.paused || task.finished);
  const float row_opacity = (inactive && !selected && !hovered.get()) ? 0.62f : 1.f;
  const std::wstring freq = formatScheduleFrequency(task, en, sys_tz, true);
  const int64_t next_ms = taskEffectiveNextRunMs(task);

  std::wstring sub;
  if (task.finished) {
    sub = std::wstring(ctrl->tr(L"已结束", L"Ended")) + (freq.empty() ? L"" : (L" · " + freq));
  } else if (task.paused) {
    sub = std::wstring(ctrl->tr(L"已暂停", L"Paused")) + (freq.empty() ? L"" : (L" · " + freq));
  } else {
    sub = freq;
    if (next_ms > 0) {
      const auto parts = formatNextRunParts(next_ms, now_ms, en);
      if (!sub.empty()) sub += L" · ";
      sub += (en ? L"Next: " : L"下次 ") + parts.absolute;
      if (!parts.relative.empty()) sub += L" " + parts.relative;
    }
  }
  const std::wstring target_label = formatScheduleTargetLabel(ctrl, task);
  if (!target_label.empty()) {
    if (!sub.empty()) sub += L" · ";
    sub += target_label;
  }

  const bool overdue = (!inactive && next_ms > 0 && next_ms <= now_ms);

  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fillMaxWidth()
          .minSize(0.f, 58.f)
          .padding(14.f, 10.f)
          .gapSize(12.f)
          .alignItems(el::Align::Center)
          .cursorShape(el::CursorShape::Hand)
          .opacity(row_opacity),
      selected ? pal.bg_active : el::Color(0u),
      selected ? pal.bg_active : pal.bg_hover,
      12.f,
      selected ? pal.border_selected : el::Color(0u),
      selected ? 0.5f : 0.f,
      makeHoverClickHandler(hovered, true, [ctrl, tid = task.id]() {
        ctrl->setSelectedScheduleId(tid);
      }),
      [&]() {
        el::ui::Box(
            el::Mod()
                .fixedWidth(32.f)
                .fixedHeight(32.f)
                .radius(8.f)
                .background(selected ? pal.bg_surface : pal.bg_module_platform)
                .alignItems(el::Align::Center)
                .justifyContent(el::Justify::Center),
            [&]() {
              const el::Color ic = overdue ? pal.warning : (inactive ? pal.text_muted : pal.text_secondary);
              renderDshIcon(DshIcon::CalendarClock, 16.f, ic);
            });

        el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            renderScheduleText(!task.title.empty() ? task.title : task.prompt,
                               14.f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
            if (task.execution_active) {
              el::ui::Box(
                  el::Mod()
                      .padding(6.f, 2.f)
                      .radius(999.f)
                      .background(pal.accent.withAlpha(0.14f)),
                  [&]() {
                    renderScheduleText(ctrl->tr(L"运行中", L"Running"), 11.f, 500, el::Tk::kColorPrimary);
                  });
            }
          });
          renderScheduleText(sub, 12.f, 400,
                             overdue ? warnLabelToken() : el::Tk::kColorTextSecondary,
                             el::Mod().fillMaxWidth());
        });

        renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_muted);
      });
}

}  // namespace

void renderScheduleManagerView(const std::shared_ptr<AppController>& ctrl,
                               el::State<double> last_drag_click) {
  (void)last_drag_click;
  const DshPalette pal = dshPalette(ctrl->isDarkTheme());
  const bool en = ctrl->isEnglish();
  const std::wstring& cur_status = ctrl->scheduleFilterStatus();
  const std::wstring& q = ctrl->scheduleSearchQuery();
  const auto& all_tasks = ctrl->scheduledItems();
  const std::string sys_tz = agent::detectSystemIanaTimeZone();

  const std::string selected_id = ctrl->selectedScheduleId();
  const bool manual_create_open = ctrl->isScheduleManualCreateOpen();
  const bool detail_open = manual_create_open || !selected_id.empty();

  auto clear_ended_confirm = el::ui::UseState(false);
  auto overflow_open = el::ui::UseState(false);
  auto overflow_hide = el::ui::UseState(std::make_shared<std::function<void()>>());
  auto clock_tick = el::ui::UseState<uint64_t>(0u);
  auto timer_armed = el::ui::UseState(false);

  const int64_t now_ms = nowEpochMs();

  // 仅存在激活任务时按需刷新相对时间（即将触发 <=65s 时 1 秒刷新，其余 15 秒刷新；无任务时零定时器）
  bool has_active_timer = false;
  bool imminent_run = false;
  int ended_count = 0;
  for (const auto& t : all_tasks) {
    if (t.finished) {
      ++ended_count;
    } else {
      const bool cooling = (t.delivery_floor_ends_at_ms > now_ms);
      if (!t.paused || cooling) {
        has_active_timer = true;
        const int64_t nr = cooling ? t.delivery_floor_ends_at_ms : taskEffectiveNextRunMs(t);
        if (nr > 0 && nr - now_ms <= 65000LL) imminent_run = true;
      }
    }
  }
  if (has_active_timer && !timer_armed.peek()) {
    timer_armed.mutate() = true;
    const double delay_sec = imminent_run ? 1.0 : 15.0;
    el::postDelayed(delay_sec, [clock_tick, timer_armed]() mutable {
      if (!timer_armed.valid() || !clock_tick.valid()) return;
      timer_armed.mutate() = false;
      clock_tick.set(clock_tick.peek() + 1u);
    });
  }
  (void)clock_tick.get();

  // 过滤可见任务（已保持后端排序：active 按触发时间升序，非 active 按最近活动降序）
  std::vector<const ScheduledItemView*> visible;
  visible.reserve(all_tasks.size());
  for (const auto& t : all_tasks) {
    if (cur_status == L"active" && (t.paused || t.finished)) continue;
    if (cur_status == L"paused" && (!t.paused || t.finished)) continue;
    if (cur_status == L"done" && !t.finished) continue;
    if (!q.empty()) {
      const std::wstring freq_w = formatScheduleFrequency(t, en, sys_tz, true);
      if (!containsInsensitiveW(t.title, q) && !containsInsensitiveW(t.prompt, q) &&
          !containsInsensitiveW(freq_w, q) && !containsInsensitiveW(utf::utf8ToWide(t.session_id), q)) {
        continue;
      }
    }
    visible.push_back(&t);
  }

  const float center_w = resolveCenterPaneWidth(ctrl);
  const bool narrow_single_pane = detail_open && center_w < 760.f;
  const float master_w = detail_open ? (center_w * 0.53f) : center_w;
  const bool two_col_recs = (master_w >= 600.f);

  el::ui::Row(
      el::Mod().fillMaxSize().background(pal.bg_canvas).clipContent(),
      [ctrl, detail_open, clear_ended_confirm](el::Event& ev) {
        if (detail_open && !clear_ended_confirm.peek() &&
            ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEscape) {
          ctrl->setSelectedScheduleId({});
          ctrl->setScheduleManualCreateOpen(false);
          ev.stop();
          return true;
        }
        return false;
      },
      [&]() {
        // 左侧主列表与推荐网格（独立 Key 隔离，避免窄屏切单栏时右侧详情槽位错位）
        if (!narrow_single_pane) {
          el::ui::Key(0x534D4C01u, [&]() {
            el::ui::Scroll(
              el::ui::ScrollProps{},
              el::Mod().fillMaxHeight().growWeight(detail_open ? 53.f : 1.f),
              [&]() {
                const float horiz_pad = detail_open ? 24.f : 40.f;
                const float col_max_w = detail_open ? 720.f : 960.f;
                el::ui::Box(
                    el::Mod()
                        .fillMaxWidth()
                        .padding(horiz_pad, 20.f, horiz_pad, 24.f)
                        .alignItems(el::Align::Center),
                    [&]() {
                      el::ui::Column(
                          el::Mod().fillMaxWidth().maxSize(col_max_w, 99999.f).gapSize(14.f),
                          [&]() {
                            // 顶部标题与拆分新建按钮
                            el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center), [&]() {
                              renderScheduleText(ctrl->tr(L"自动化任务", L"Automations"),
                                                 20.f, 500, el::Tk::kColorTextPrimary,
                                                 el::Mod().growWeight(1.f));
                              renderSplitCreateButton(ctrl, pal);
                            });

                            // 状态筛选胶囊条（已开启 / 已暂停 / 已结束 / 全部）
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
                                el::ui::Key(std::hash<std::wstring_view>{}(c.key), [&]() {
                                  renderHoverSurface(
                                      el::LayoutKind::Row,
                                      el::Mod()
                                          .fixedHeight(30.f)
                                          .padding(12.f, 0.f)
                                          .alignItems(el::Align::Center)
                                          .cursorShape(el::CursorShape::Hand),
                                      active ? pal.bg_active : el::Color(0u),
                                      active ? pal.bg_active : pal.bg_hover,
                                      8.f, el::Color(0u), 0.f,
                                      el::ui::makeClickHandler([ctrl, k = std::wstring(c.key)]() {
                                        ctrl->setScheduleFilterStatus(k);
                                      }),
                                      [&]() {
                                        renderScheduleText(ctrl->tr(c.zh, c.en), 13.f,
                                                           active ? 500 : 400,
                                                           active ? el::Tk::kColorTextPrimary
                                                                  : el::Tk::kColorTextSecondary);
                                      });
                                });
                              }
                            });

                            // 搜索框 + 条件显隐的「··· 清除全部已结束任务」按钮
                            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                              el::ui::InputProps si;
                              si.value = q;
                              si.clearable = true;
                              si.prefixIcon = L"search";
                              si.minHeight = 36.f;
                              si.placeholder = ctrl->tr(L"搜索自动化任务…", L"Search automations…");
                              si.onChange = [ctrl](std::wstring v) { ctrl->setScheduleSearchQuery(std::move(v)); };
                              el::ui::Input(si, el::Mod().growWeight(1.f));

                              if (cur_status != L"active" && ended_count > 0) {
                                el::ui::Key(0x534D4F56u, [&]() {
                                  el::ui::PopoverProps opp;
                                  opp.trigger = el::ui::PopoverTrigger::Click;
                                  opp.placement = el::Placement::BelowEnd;
                                  opp.showArrow = false;
                                  opp.menuSurface = true;
                                  opp.paddingX = 4.f;
                                  opp.paddingY = 4.f;
                                  opp.anchorMargin = 4.f;
                                  opp.autoClose = true;
                                  opp.width = 204.f;
                                  opp.onReady = [overflow_hide](std::function<void()> h) {
                                    if (overflow_hide.peek()) *overflow_hide.peek() = std::move(h);
                                  };
                                  opp.onOpenChange = [overflow_open](bool v) mutable { overflow_open.set(v); };

                                  el::ui::Popover(
                                      opp,
                                      [&]() {
                                        renderHoverSurface(
                                            el::LayoutKind::Stack,
                                            el::Mod()
                                                .fixedWidth(34.f)
                                                .fixedHeight(34.f)
                                                .alignItems(el::Align::Center)
                                                .justifyContent(el::Justify::Center)
                                                .cursorShape(el::CursorShape::Hand),
                                            overflow_open.get() ? pal.bg_hover : el::Color(0u),
                                            pal.bg_hover, 8.f, pal.border_hairline, 0.5f, {},
                                            [&]() { renderDshIcon(DshIcon::MoreHorizontal, 15.f, pal.text_secondary); });
                                      },
                                      [&]() {
                                        renderHoverSurface(
                                            el::LayoutKind::Row,
                                            el::Mod().fillMaxWidth().fixedHeight(34.f).padding(10.f, 0.f).gapSize(8.f)
                                                .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                                            el::Color(0u), pal.hover_danger, 7.f, el::Color(0u), 0.f,
                                            el::ui::makeClickHandler([clear_ended_confirm, overflow_hide]() mutable {
                                              if (overflow_hide.peek() && *overflow_hide.peek()) (*overflow_hide.peek())();
                                              clear_ended_confirm.set(true);
                                            }),
                                            [&]() {
                                              renderDshIcon(DshIcon::Trash, 13.5f, pal.danger);
                                              renderScheduleText(
                                                  ctrl->tr(L"清除全部已结束任务", L"Clear ended tasks"),
                                                  13.f, 400, el::Tk::kColorDanger);
                                            });
                                      });
                                });
                              }
                            });

                            // 任务列表或空态插画
                            if (!visible.empty()) {
                              el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
                                for (const auto* t : visible) {
                                  el::ui::Key(std::hash<std::string>{}("sch_row:" + t->id), [&]() {
                                    renderScheduleListRow(ctrl, pal, *t, t->id == selected_id, now_ms, sys_tz);
                                  });
                                }
                              });
                            } else if (!q.empty()) {
                              el::ui::Column(
                                  el::Mod().fillMaxWidth().padding(0.f, 36.f).gapSize(8.f)
                                      .alignItems(el::Align::Center),
                                  [&]() {
                                    renderDshIcon(DshIcon::Search, 24.f, pal.text_muted);
                                    renderScheduleText(ctrl->tr(L"没有匹配的自动化任务", L"No matching automations"),
                                                       13.5f, 400, el::Tk::kColorTextPlaceholder);
                                  });
                            } else {
                              std::wstring_view empty_title = ctrl->tr(L"还没有自动化任务", L"No automations yet");
                              if (cur_status == L"paused") {
                                empty_title = ctrl->tr(L"没有已暂停的自动化任务", L"No paused automations");
                              } else if (cur_status == L"done") {
                                empty_title = ctrl->tr(L"没有已结束的自动化任务", L"No ended automations");
                              } else if (!all_tasks.empty() && cur_status == L"active") {
                                empty_title = ctrl->tr(L"当前没有已开启的自动化任务", L"No enabled automations");
                              }
                              el::ui::Column(
                                  el::Mod().fillMaxWidth().padding(0.f, 10.f, 0.f, 6.f).gapSize(7.f)
                                      .alignItems(el::Align::Center),
                                  [&]() {
                                    renderScheduleEmptyIllustration(ctrl->isDarkTheme(), 110.f);
                                    renderScheduleText(empty_title, 15.f, 500, el::Tk::kColorTextPrimary);
                                    renderScheduleText(
                                        ctrl->tr(L"设置按计划自动运行的任务，或从下方推荐模板快速开始",
                                                 L"Schedule recurring tasks or start from a recommendation below"),
                                        12.5f, 400, el::Tk::kColorTextSecondary);
                                    if (cur_status == L"active" || cur_status == L"all") {
                                      el::ui::Box(el::Mod().padding(0.f, 4.f, 0.f, 0.f), [&]() {
                                        renderSecondaryOutlineBtn(
                                            pal, ctrl->tr(L"新建自动化任务", L"New automation"),
                                            false, false, [ctrl]() { ctrl->openScheduleCreateInline(); });
                                      });
                                    }
                                  });
                            }

                            // 8 个官方推荐模板网格（仅在已开启/全部空态且无搜索词时展示）
                            if (visible.empty() && q.empty() &&
                                (cur_status == L"active" || cur_status == L"all")) {
                              const auto& recs = officialScheduleRecommendations();
                              el::ui::Column(
                                  el::Mod().fillMaxWidth().padding(0.f, 4.f, 0.f, 0.f).gapSize(8.f),
                                  [&]() {
                                    renderScheduleText(ctrl->tr(L"推荐任务", L"Recommendations"),
                                                       14.f, 500, el::Tk::kColorTextPrimary);
                                    if (two_col_recs) {
                                      for (size_t i = 0; i < recs.size(); i += 2) {
                                        el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f)
                                                        .alignItems(el::Align::Stretch),
                                                    [&]() {
                                                      el::ui::Key(0x52454300ULL + i, [&]() {
                                                        renderRecommendationCard(ctrl, pal, recs[i]);
                                                      });
                                                      if (i + 1 < recs.size()) {
                                                        el::ui::Key(0x52454300ULL + i + 1, [&]() {
                                                          renderRecommendationCard(ctrl, pal, recs[i + 1]);
                                                        });
                                                      } else {
                                                        el::ui::Box(el::Mod().growWeight(1.f));
                                                      }
                                                    });
                                      }
                                    } else {
                                      for (size_t i = 0; i < recs.size(); ++i) {
                                        el::ui::Key(0x52454300ULL + i, [&]() {
                                          renderRecommendationCard(ctrl, pal, recs[i]);
                                        });
                                      }
                                    }
                                  });
                            }
                          });
                    });
              });
          });
        }

        // 右侧 47% Master-Detail 详情 / 手动创建栏
        if (detail_open) {
          el::ui::Key(0x534D5202u, [&]() {
            if (!narrow_single_pane) {
              el::ui::Box(el::Mod().fixedWidth(1.f).fillMaxHeight().background(pal.border_hairline));
            }
            el::Modifier right_mod = el::Mod().fillMaxHeight().background(pal.bg_canvas);
            if (narrow_single_pane) {
              right_mod.growWeight(1.f);
            } else {
              right_mod.growWeight(47.f).minSize(360.f, 0.f).maxSize(580.f, 99999.f);
            }
            el::ui::Box(std::move(right_mod), [&]() {
              el::ui::Key(std::hash<std::string>{}(manual_create_open ? "det:new" : ("det:" + selected_id)), [&]() {
                ScheduleDetailViewOpts dopts;
                dopts.task_id = selected_id;
                dopts.create_mode = manual_create_open;
                dopts.compact_dock_header = false;
                dopts.now_ms = now_ms;
                dopts.on_close = [ctrl]() {
                  ctrl->setSelectedScheduleId({});
                  ctrl->setScheduleManualCreateOpen(false);
                };
                dopts.on_created = [ctrl](const std::string& created_id) {
                  ctrl->setScheduleSearchQuery(L"");
                  if (ctrl->scheduleFilterStatus() == L"paused" || ctrl->scheduleFilterStatus() == L"done") {
                    ctrl->setScheduleFilterStatus(L"all");
                  }
                  ctrl->setSelectedScheduleId(created_id);
                };
                dopts.on_deleted = [ctrl](const std::string&) {
                  ctrl->setSelectedScheduleId({});
                };
                renderScheduleDetailView(ctrl, pal, dopts);
              });
            });
          });
        }
      });

  // 清除全部已结束任务二次确认弹窗
  el::ui::DialogProps cdp;
  cdp.title = ctrl->tr(L"清除全部已结束任务", L"Clear ended tasks");
  cdp.width = 390.f;
  cdp.titleWeight = 500;
  cdp.onClose = [clear_ended_confirm]() mutable { clear_ended_confirm.set(false); };
  el::ui::Dialog(
      cdp,
      [&]() {
        const std::wstring msg =
            en ? (L"Permanently delete all " + std::to_wstring(ended_count) +
                  L" ended automations and their delivery records?")
               : (L"确定永久清除全部 " + std::to_wstring(ended_count) +
                  L" 个已结束任务及其运行记录吗？此操作无法撤销。");
        renderScheduleText(msg, 13.f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false);
      },
      clear_ended_confirm.get(),
      [&]() {
        el::ui::Row(el::Mod().gapSize(8.f), [&]() {
          el::ui::ButtonProps cancel;
          cancel.label = ctrl->tr(L"取消", L"Cancel");
          cancel.onClick = [clear_ended_confirm]() mutable { clear_ended_confirm.set(false); };
          el::ui::Button(cancel);

          el::ui::ButtonProps ok;
          ok.label = ctrl->tr(L"清除", L"Clear");
          ok.type = el::ui::ButtonType::Danger;
          ok.onClick = [ctrl, clear_ended_confirm]() mutable {
            clear_ended_confirm.set(false);
            (void)ctrl->clearEndedScheduledTasks();
          };
          el::ui::Button(ok);
        });
      });
}

}  // namespace dsh::ui
