#include "ui/views/schedules/schedule_detail_view.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/schedules/schedule_delivery_history.h"
#include "ui/views/schedules/schedule_editor_fields.h"
#include "ui/views/schedules/schedule_format.h"
#include "ui/views/schedules/schedule_pickers.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>

namespace dsh::ui {

namespace {

const SessionListRow* findSessionRowDetail(const std::shared_ptr<AppController>& ctrl,
                                           std::string_view sid) {
  if (sid.empty()) return nullptr;
  for (const auto& s : ctrl->sessions()) {
    if (s.id == sid) return &s;
  }
  return nullptr;
}

}  // namespace

void renderScheduleDetailView(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              const ScheduleDetailViewOpts& opts) {
  const bool en = ctrl->isEnglish();
  const int64_t now_ms = opts.now_ms > 0 ? opts.now_ms : nowEpochMs();
  const ScheduledItemView* task =
      opts.create_mode ? nullptr : ctrl->findScheduledItem(opts.task_id);

  const std::string draft_key = opts.create_mode ? "new" : opts.task_id;
  auto confirm_delete_open = el::ui::UseState(false);
  auto more_open = el::ui::UseState(false);
  auto more_hide = el::ui::UseState(std::make_shared<std::function<void()>>());
  auto action_hold = el::ui::UseState(false);
  auto retention_info_open = el::ui::UseState(false);

  // 任务已删除或不存在时的兜底占位页（独立 Key 隔离，避免条件提前返回错位）
  if (!opts.create_mode && !task) {
    el::ui::Key(0x4445544Du, [&]() {
      el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
        if (!opts.compact_dock_header) {
          el::ui::Row(
              el::Mod().fillMaxWidth().fixedHeight(44.f).padding(16.f, 0.f, 12.f, 0.f)
                  .alignItems(el::Align::Center),
              [&]() {
                el::ui::Box(el::Mod().growWeight(1.f));
                if (opts.on_close) {
                  renderSmallIconBtn(
                      28.f,
                      [&]() { renderDshIcon(DshIcon::WinClose, 12.f, pal.text_secondary); },
                      opts.on_close);
                }
              });
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
        }
        el::ui::Column(
            el::Mod().fillMaxWidth().growWeight(1.f).padding(24.f).gapSize(10.f)
                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
            [&]() {
              renderDshIcon(DshIcon::CalendarClock, 28.f, pal.text_muted);
              renderScheduleText(ctrl->tr(L"该自动化任务不存在或已被删除",
                                          L"This automation no longer exists"),
                                 13.5f, 500, el::Tk::kColorTextSecondary);
            });
      });
    });
    return;
  }

  // 初始化或外部更新同步草稿状态（以 base_draft 基线判脏，区分本地编辑与外部更新）
  auto& entry = ctrl->scheduleDraftStore().entry(draft_key);
  if (!entry.initialized) {
    entry.initialized = true;
    entry.error.clear();
    entry.conflict = false;
    if (opts.create_mode) {
      const auto& workspaces = ctrl->knownWorkspaces();
      entry.draft = makeNewScheduleDraft(workspaces.empty() ? std::string{} : workspaces.front().id);
      entry.initial_new_draft = entry.draft;
    } else if (task) {
      entry.draft = makeDraftFromTask(*task);
      entry.base_draft = entry.draft;
      entry.base_updated_at = task->updated_at_iso;
    }
  } else if (!opts.create_mode && task && entry.base_updated_at != task->updated_at_iso) {
    if (!isDraftDirtyVsBase(entry.draft, entry.base_draft) && !entry.conflict) {
      entry.draft = makeDraftFromTask(*task);
      entry.base_draft = entry.draft;
      entry.base_updated_at = task->updated_at_iso;
    }
  }

  const bool dirty = opts.create_mode
                         ? isDraftDirtyVsNew(entry.draft, entry.initial_new_draft)
                         : isDraftDirtyVsBase(entry.draft, entry.base_draft);
  const bool read_only = (!opts.create_mode && task && task->finished);
  const float header_h = opts.compact_dock_header ? 37.f : 44.f;

  // 检查目标会话归档/缺失状态（供上下文提示与「立即执行」准入保护共用）
  bool target_archived = false;
  bool target_missing = false;
  if (task && task->target_kind == "session" && !task->session_id.empty()) {
    const auto* srow = findSessionRowDetail(ctrl, task->session_id);
    if (!srow) target_missing = true;
    else if (srow->archived) target_archived = true;
  }
  const bool target_workspace_missing = task && scheduleTargetWorkspaceMissing(ctrl, *task);

  // 按值捕获 task_id 并在回调内重新解析最新快照，杜绝跨重绘悬空指针
  const std::string task_id_val = opts.task_id;
  auto handleSave = [ctrl, opts, draft_key, task_id_val]() {
    auto& e = ctrl->scheduleDraftStore().entry(draft_key);
    const bool en_now = ctrl->isEnglish();
    if (opts.create_mode) {
      const std::wstring err = validateScheduleDraft(e.draft, true, en_now);
      if (!err.empty()) {
        e.error = (err == L"incomplete")
                      ? std::wstring(ctrl->tr(L"请填写名称、内容与有效时间",
                                              L"Please complete name, instruction, and timing"))
                      : err;
        ctrl->requestRecompose();
        return;
      }
      agent::ScheduleTargetSpec tgt = scheduleTargetFromDraft(e.draft, nullptr);
      if (tgt.kind != "session" && !ctrl->activeSessionPreset().empty()) {
        tgt.create_preset = ctrl->activeSessionPreset();
      }
      const nlohmann::json timing = buildTimingSpecFromDraft(e.draft, true);
      auto res = ctrl->createScheduleDirect(utf::wideToUtf8(e.draft.title),
                                            utf::wideToUtf8(e.draft.prompt),
                                            timing, tgt);
      if (!res) {
        e.error = utf::utf8ToWide(res.error().message.empty() ? res.error().code : res.error().message);
        ctrl->requestRecompose();
        return;
      }
      if (opts.on_created) opts.on_created(res.value().id);
      return;
    }

    const ScheduledItemView* cur_task = ctrl->findScheduledItem(task_id_val);
    if (!cur_task) return;
    const auto patch = buildEditPatchFromDraft(e.draft, *cur_task, true);
    const bool timing_changed = patch.timing_spec.has_value();
    const std::wstring err = validateScheduleDraft(e.draft, timing_changed, en_now);
    if (!err.empty()) {
      e.error = (err == L"incomplete")
                    ? std::wstring(ctrl->tr(L"请完善必填字段", L"Please fill in required fields"))
                    : err;
      ctrl->requestRecompose();
      return;
    }
    const std::optional<std::string> expected =
        e.base_updated_at.empty() ? std::nullopt : std::optional<std::string>(e.base_updated_at);
    auto res = ctrl->editScheduledTask(cur_task->id, patch, expected);
    if (!res) {
      if (res.error().code == "schedule_conflict") {
        e.conflict = true;
        e.conflict_local_changes = patch;
        e.error.clear();
      } else {
        e.error = utf::utf8ToWide(res.error().message.empty() ? res.error().code : res.error().message);
      }
      ctrl->requestRecompose();
      return;
    }
    e.conflict = false;
    e.error.clear();
    e.base_updated_at = res.value().updated_at_iso;
    if (const auto* updated = ctrl->findScheduledItem(task_id_val)) {
      e.draft = makeDraftFromTask(*updated);
      e.base_draft = e.draft;
    }
    ctrl->showSidebarToast(std::wstring(ctrl->tr(L"已保存自动化任务修改", L"Automation saved")),
                           ToastTone::Success);
    ctrl->requestRecompose();
  };

  el::ui::Key(0x44455446u, [&]() {
    el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
      // 顶部栏：创建标题 或 双下划线标签页 + 操作按钮
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(header_h)
              .padding(16.f, 0.f, 10.f, 0.f)
              .gapSize(4.f)
              .alignItems(el::Align::Center),
          [&]() {
            if (opts.create_mode) {
              // 新建页标题统一采用 18px 视觉层级，与详情页标题保持一致
              renderScheduleText(ctrl->tr(L"新建自动化任务", L"New automation"), 18.f, 500,
                                 el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
            } else {
              auto renderTabBtn = [&](std::wstring key_val, std::wstring_view lbl) {
                const bool active = (entry.active_tab == key_val);
                el::ui::Box(
                    el::Mod()
                        .fixedHeight(header_h)
                        .padding(8.f, 0.f)
                        .cursorShape(el::CursorShape::Hand),
                    el::ui::makeClickHandler([ctrl, draft_key, key_val]() {
                      ctrl->scheduleDraftStore().entry(draft_key).active_tab = key_val;
                      ctrl->requestRecompose();
                    }),
                    [&]() {
                      el::ui::Column(el::Mod().fillMaxHeight().alignItems(el::Align::Center), [&]() {
                        el::ui::Box(el::Mod().growWeight(1.f).alignItems(el::Align::Center)
                                        .justifyContent(el::Justify::Center),
                                    [&]() {
                                      renderScheduleText(lbl, 13.f, active ? 500 : 400,
                                                         active ? el::Tk::kColorTextPrimary
                                                                : el::Tk::kColorTextSecondary);
                                    });
                        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(2.f)
                                        .background(active ? pal.text_primary : el::Color(0u)));
                      });
                    });
              };

              el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                renderTabBtn(L"rules", ctrl->tr(L"规则", L"Rules"));
                renderTabBtn(L"history", ctrl->tr(L"任务运行记录", L"Records"));
              });
              el::ui::Box(el::Mod().growWeight(1.f));

              // 暂停 / 恢复 28×28 图标按钮（未保存修改或运行中禁用）
              if (task && !task->finished) {
                el::ui::Key(0x44455053u, [&]() {
                  const bool paused = task->paused;
                  const bool btn_disabled = action_hold.get() || dirty || task->execution_active;
                  renderDshTooltip(
                      paused ? ctrl->tr(L"恢复任务", L"Resume task") : ctrl->tr(L"暂停任务", L"Pause task"),
                      el::Placement::BelowEnd,
                      [&]() {
                        el::ui::Box(el::Mod().opacity(btn_disabled ? 0.4f : 1.f), [&]() {
                          renderSmallIconBtn(
                              28.f,
                              [&]() {
                                renderDshIcon(paused ? DshIcon::PlayTriangle : DshIcon::PauseBars,
                                              14.f, pal.text_secondary);
                              },
                              [ctrl, tid = task->id, btn_disabled, action_hold]() mutable {
                                if (btn_disabled || action_hold.peek()) return;
                                action_hold.set(true);
                                ctrl->togglePauseScheduledTask(tid);
                                el::postDelayed(0.18, [action_hold]() mutable {
                                  if (action_hold.valid()) action_hold.set(false);
                                });
                              });
                        });
                      },
                      {}, 500);
                });
              }

              // 「···」更多操作菜单（立即执行 / 删除任务）
              if (task) {
                el::ui::Key(0x44454D52u, [&]() {
                  const bool run_blocked =
                      dirty || target_archived || target_missing || target_workspace_missing ||
                      task->execution_active ||
                      task->delivery_floor_ends_at_ms > now_ms;
                  const bool del_blocked = dirty || task->execution_active;

                  el::ui::PopoverProps mpp;
                  mpp.trigger = el::ui::PopoverTrigger::Click;
                  mpp.placement = el::Placement::BelowEnd;
                  mpp.showArrow = false;
                  mpp.menuSurface = true;
                  mpp.paddingX = 4.f;
                  mpp.paddingY = 4.f;
                  mpp.anchorMargin = 4.f;
                  mpp.autoClose = true;
                  mpp.width = 224.f;
                  mpp.onReady = [more_hide](std::function<void()> h) {
                    if (more_hide.peek()) *more_hide.peek() = std::move(h);
                  };
                  mpp.onOpenChange = [more_open](bool v) mutable { more_open.set(v); };

                  el::ui::Popover(
                      mpp,
                      [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Stack,
                            el::Mod().fixedWidth(28.f).fixedHeight(28.f)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                                .cursorShape(el::CursorShape::Hand),
                            more_open.get() ? pal.bg_hover : el::Color(0u),
                            pal.bg_hover, 8.f, el::Color(0u), 0.f, {},
                            [&]() { renderDshIcon(DshIcon::MoreHorizontal, 15.f, pal.text_secondary); });
                      },
                      [&]() {
                        el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                          if (!task->finished) {
                            std::wstring reason;
                            if (dirty) {
                              reason = std::wstring(ctrl->tr(L"请先保存或放弃当前修改", L"Save or discard edits first"));
                            } else if (target_archived || target_missing) {
                              reason = std::wstring(ctrl->tr(L"目标会话不可用", L"Target session unavailable"));
                            } else if (target_workspace_missing) {
                              reason = std::wstring(ctrl->tr(L"目标工作区已删除", L"Target workspace deleted"));
                            } else if (task->execution_active) {
                              reason = std::wstring(ctrl->tr(L"当前正在运行", L"Currently running"));
                            } else if (task->delivery_floor_ends_at_ms > now_ms) {
                              const std::wstring at_s = formatAvailableAtTime(task->delivery_floor_ends_at_ms, now_ms, en);
                              reason = en ? (L"Available at " + at_s) : (at_s + L" 后可立即执行");
                            }
                            renderHoverSurface(
                                el::LayoutKind::Column,
                                el::Mod()
                                    .fillMaxWidth()
                                    .padding(10.f, 7.f)
                                    .gapSize(2.f)
                                    .cursorShape(run_blocked ? el::CursorShape::Arrow : el::CursorShape::Hand)
                                    .opacity(run_blocked ? 0.5f : 1.f),
                                el::Color(0u), run_blocked ? el::Color(0u) : pal.bg_hover,
                                7.f, el::Color(0u), 0.f,
                                run_blocked
                                    ? el::EventFn{}
                                    : el::ui::makeClickHandler([ctrl, tid = task->id, more_hide]() {
                                        if (more_hide.peek() && *more_hide.peek()) (*more_hide.peek())();
                                        ctrl->runScheduledTaskNow(tid);
                                      }),
                                [&]() {
                                  el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                                    renderDshIcon(DshIcon::PlayTriangle, 13.f, pal.text_secondary);
                                    renderScheduleText(ctrl->tr(L"立即执行", L"Run now"), 13.f, 400,
                                                       el::Tk::kColorTextPrimary);
                                  });
                                  if (!reason.empty()) {
                                    renderScheduleText(reason, 11.f, 400, el::Tk::kColorTextPlaceholder,
                                                       el::Mod().padding(21.f, 0.f, 0.f, 0.f));
                                  }
                                });
                          }
                          renderHoverSurface(
                              el::LayoutKind::Row,
                              el::Mod().fillMaxWidth().fixedHeight(32.f).padding(10.f, 0.f).gapSize(8.f)
                                  .alignItems(el::Align::Center)
                                  .cursorShape(del_blocked ? el::CursorShape::Arrow : el::CursorShape::Hand)
                                  .opacity(del_blocked ? 0.45f : 1.f),
                              el::Color(0u), del_blocked ? el::Color(0u) : pal.hover_danger,
                              7.f, el::Color(0u), 0.f,
                              del_blocked
                                  ? el::EventFn{}
                                  : el::ui::makeClickHandler([confirm_delete_open, more_hide]() mutable {
                                      if (more_hide.peek() && *more_hide.peek()) (*more_hide.peek())();
                                      confirm_delete_open.set(true);
                                    }),
                              [&]() {
                                renderDshIcon(DshIcon::Trash, 13.5f, pal.danger);
                                renderScheduleText(ctrl->tr(L"删除任务", L"Delete task"),
                                                   13.f, 400, el::Tk::kColorDanger);
                              });
                        });
                      });
                });
              }
            }

            if (!opts.compact_dock_header && opts.on_close) {
              renderSmallIconBtn(
                  28.f,
                  [&]() { renderDshIcon(DshIcon::WinClose, 12.f, pal.text_secondary); },
                  opts.on_close);
            }
          });

      if (!opts.create_mode) {
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
      }

      // 主体滚动区
      el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
        if (!opts.create_mode && task && entry.active_tab == L"history") {
          renderScheduleDeliveryHistory(ctrl, pal, *task, entry, retention_info_open);
          return;
        }

        el::ui::Column(el::Mod().fillMaxWidth().padding(20.f, 16.f, 20.f, 24.f).gapSize(16.f), [&]() {
          // 顶部摘要：标题 + 下次运行时间（含相对倒计时，无重复括号）
          if (!opts.create_mode && task) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
              el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
              tf.size = 18.f;
              tf.lineHeight = 25.f;
              tf.weight = 500;
              el::ui::TextProps tp{!task->title.empty() ? task->title : task->prompt,
                                   el::Tk::kFontBase, el::Tk::kColorTextPrimary};
              tp.fontSpec = &tf;
              tp.wrap = true;
              tp.maxLines = 2;
              tp.ellipsis = true;
              el::ui::Text(tp, el::Mod().fillMaxWidth());

              const int64_t next_ms = taskEffectiveNextRunMs(*task);
              if (!task->finished && !task->paused && next_ms > 0) {
                const bool overdue = (next_ms <= now_ms);
                const auto parts = formatNextRunParts(next_ms, now_ms, en);
                const std::wstring line =
                    std::wstring(ctrl->tr(L"下次运行：", L"Next run: ")) + parts.absolute +
                    (parts.relative.empty() ? L"" : (L" " + parts.relative));
                renderScheduleText(line, 12.5f, 400,
                                   overdue ? warnLabelToken() : el::Tk::kColorTextSecondary);
              } else if (task->paused) {
                renderScheduleText(ctrl->tr(L"已暂停", L"Paused"), 12.5f, 400,
                                   el::Tk::kColorTextPlaceholder);
              } else if (task->finished) {
                renderScheduleText(ctrl->tr(L"已结束（只读）", L"Ended (read-only)"), 12.5f, 400,
                                   el::Tk::kColorTextPlaceholder);
              }
              const std::wstring run_location = formatScheduleTargetLabel(ctrl, *task);
              if (!run_location.empty()) {
                const std::wstring line =
                    std::wstring(ctrl->tr(L"运行位置：", L"Run location: ")) + run_location;
                renderScheduleText(line, 12.5f, 400, el::Tk::kColorTextSecondary);
              }
            });

            if (target_missing) {
              renderScheduleNoticeBanner(
                  pal, pal.warning,
                  ctrl->tr(L"目标会话已不存在，请重新选择目标会话，或切换为新建并复用 / 每次新建会话。",
                           L"Target session is unavailable. Select another target session or switch session mode."));
            } else if (target_archived) {
              renderScheduleNoticeBanner(
                  pal, pal.warning,
                  ctrl->tr(L"目标会话已归档，请取消归档或更换目标会话后再启用。",
                           L"Target session is archived. Unarchive or change target to continue."));
            }
            if (target_workspace_missing) {
              renderScheduleNoticeBanner(
                  pal, pal.warning,
                  ctrl->tr(L"目标工作区已删除，请重新选择工作区；在目标恢复前投递会失败。",
                           L"The target workspace was deleted. Select another workspace; runs fail until the target returns."));
            }
            if (task->execution_active) {
              renderScheduleNoticeBanner(
                  pal, pal.accent,
                  ctrl->tr(L"当前正在执行中，本次运行完成后将按规则继续调度。",
                           L"This automation is currently running."));
            }
            if (entry.conflict) {
              renderScheduleNoticeBanner(
                  pal, pal.warning,
                  ctrl->tr(L"该任务已在其他位置更新，请合并最新规则后再次保存。",
                           L"This task was updated elsewhere. Review latest changes before saving."),
                  ctrl->tr(L"保留修改并复核", L"Keep edits & review"),
                  [ctrl, draft_key, tid = task->id]() {
                    auto& e = ctrl->scheduleDraftStore().entry(draft_key);
                    if (const auto* latest = ctrl->findScheduledItem(tid)) {
                      e.draft = reapplyScheduleDraftOnConflict(e.draft, *latest, e.conflict_local_changes);
                      e.base_draft = makeDraftFromTask(*latest);
                      e.base_updated_at = latest->updated_at_iso;
                    }
                    e.conflict = false;
                    e.error.clear();
                    ctrl->requestRecompose();
                  });
            }
          }

          renderScheduleEditorFields(ctrl, pal, task, draft_key, entry.draft, read_only);
        });
      });

      // 保存/操作错误横幅置于滚动区之外，确保用户在「记录」页签点击保存失败时同样可见
      if (!entry.error.empty()) {
        el::ui::Box(el::Mod().fillMaxWidth().padding(16.f, 8.f, 16.f, 4.f), [&]() {
          renderScheduleNoticeBanner(pal, pal.danger, entry.error);
        });
      }

      // 底部吸底保存栏 + 内联实时校验提示（存在未保存修改时切换记录页签也持续可见）
      const bool show_footer = !read_only && (opts.create_mode || dirty);
      if (show_footer) {
        const bool timing_dirty =
            opts.create_mode ||
            (buildTimingSpecFromDraft(entry.draft, false) != buildTimingSpecFromDraft(entry.base_draft, false));
        const std::wstring val_err = validateScheduleDraft(entry.draft, timing_dirty, en);
        const bool can_submit = val_err.empty();

        if (dirty && entry.error.empty() && !val_err.empty() && val_err != L"incomplete") {
          el::ui::Box(el::Mod().fillMaxWidth().padding(16.f, 0.f, 16.f, 8.f), [&]() {
            renderScheduleNoticeBanner(pal, pal.danger, val_err);
          });
        }

        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .padding(16.f, 10.f)
                .gapSize(8.f)
                .background(pal.bg_canvas)
                .alignItems(el::Align::Center),
            [&]() {
              if (!opts.create_mode) {
                renderScheduleText(ctrl->tr(L"有未保存的修改", L"Unsaved changes"),
                                   12.5f, 400, el::Tk::kColorTextSecondary,
                                   el::Mod().growWeight(1.f));
              } else {
                el::ui::Box(el::Mod().growWeight(1.f));
              }
              renderSecondaryOutlineBtn(
                  pal,
                  opts.create_mode ? ctrl->tr(L"取消", L"Cancel") : ctrl->tr(L"放弃", L"Discard"),
                  true, false,
                  [ctrl, opts, draft_key, task_id_val]() {
                    if (opts.create_mode) {
                      ctrl->scheduleDraftStore().erase(draft_key);
                      if (opts.on_close) opts.on_close();
                    } else if (const auto* cur = ctrl->findScheduledItem(task_id_val)) {
                      auto& e = ctrl->scheduleDraftStore().entry(draft_key);
                      e.draft = makeDraftFromTask(*cur);
                      e.base_draft = e.draft;
                      e.base_updated_at = cur->updated_at_iso;
                      e.conflict = false;
                      e.error.clear();
                      ctrl->requestRecompose();
                    }
                  });
              renderPrimaryActionBtn(
                  pal,
                  opts.create_mode ? ctrl->tr(L"创建", L"Create") : ctrl->tr(L"保存修改", L"Save changes"),
                  !can_submit,
                  handleSave);
            });
      }
    });

    // 删除任务二次确认弹窗（含 3 行截断指令预览，独立 Key 隔离）
    if (task) {
      el::ui::Key(0x4445444Cu, [&]() {
        el::ui::DialogProps dp;
        dp.title = ctrl->tr(L"删除自动化任务", L"Delete automation");
        dp.width = 400.f;
        dp.titleWeight = 500;
        dp.onClose = [confirm_delete_open]() mutable { confirm_delete_open.set(false); };
        el::ui::Dialog(
            dp,
            [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
                const std::wstring msg =
                    en ? (L"Delete \"" + (!task->title.empty() ? task->title : task->prompt) +
                          L"\"? Scheduled runs will stop immediately.")
                       : (L"确定要删除「" + (!task->title.empty() ? task->title : task->prompt) +
                          L"」吗？删除后该任务将不再按计划运行。");
                renderScheduleText(msg, 13.f, 400, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false);
                if (!task->prompt.empty()) {
                  el::ui::Box(
                      el::Mod()
                          .fillMaxWidth()
                          .padding(10.f, 8.f)
                          .background(pal.bg_module_platform)
                          .radius(8.f),
                      [&]() {
                        el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                        pf.size = 12.f;
                        pf.lineHeight = 17.5f;
                        el::ui::TextProps pp{task->prompt, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                        pp.fontSpec = &pf;
                        pp.wrap = true;
                        pp.maxLines = 3;
                        pp.ellipsis = true;
                        el::ui::Text(pp, el::Mod().fillMaxWidth());
                      });
                }
              });
            },
            confirm_delete_open.get(),
            [&]() {
              el::ui::Row(el::Mod().gapSize(8.f), [&]() {
                el::ui::ButtonProps cancel;
                cancel.label = ctrl->tr(L"取消", L"Cancel");
                cancel.onClick = [confirm_delete_open]() mutable { confirm_delete_open.set(false); };
                el::ui::Button(cancel);

                el::ui::ButtonProps del;
                del.label = ctrl->tr(L"删除", L"Delete");
                del.type = el::ui::ButtonType::Danger;
                del.onClick = [ctrl, tid = task->id, confirm_delete_open, on_del = opts.on_deleted]() mutable {
                  confirm_delete_open.set(false);
                  if (ctrl->deleteScheduledTask(tid) && on_del) on_del(tid);
                };
                el::ui::Button(del);
              });
            });
      });
    }
  });
}

void renderScheduleDockTab(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           const el::dock::DockTab& tab) {
  const std::string tid = utf::wideToUtf8(tab.contentId);
  el::ui::Key(std::hash<std::string>{}("dock_sched:" + tid), [&]() {
    auto clock_tick = el::ui::UseState<uint64_t>(0u);
    auto timer_armed = el::ui::UseState(false);
    const int64_t now_ms = nowEpochMs();
    const auto* task = ctrl->findScheduledItem(tid);

    // 激活任务或冷却倒计时中按需刷新（<=65s 或冷却期 1s 刷新，其余 15s 刷新；非激活零定时器）
    const bool in_floor = (task && !task->finished && task->delivery_floor_ends_at_ms > now_ms);
    const bool active_run = (task && !task->finished && !task->paused);
    if ((active_run || in_floor) && !timer_armed.peek()) {
      timer_armed.mutate() = true;
      const int64_t next_ms = taskEffectiveNextRunMs(*task);
      const bool fast = in_floor || (next_ms > 0 && next_ms - now_ms <= 65000LL);
      el::postDelayed(fast ? 1.0 : 15.0, [clock_tick, timer_armed]() mutable {
        if (!timer_armed.valid() || !clock_tick.valid()) return;
        timer_armed.mutate() = false;
        clock_tick.set(clock_tick.peek() + 1u);
      });
    }
    (void)clock_tick.get();

    ScheduleDetailViewOpts opts;
    opts.task_id = tid;
    opts.create_mode = false;
    opts.compact_dock_header = true;
    opts.now_ms = now_ms;
    renderScheduleDetailView(ctrl, pal, opts);
  });
}

}  // namespace dsh::ui
