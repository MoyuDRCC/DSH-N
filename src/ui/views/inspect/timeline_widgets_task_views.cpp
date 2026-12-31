#include "ui/views/inspect/timeline_widgets_internal.h"

namespace dsh::ui {

void renderTimelineTaskDock(IUiHostBridge& bridge,
                            const std::shared_ptr<plugin::TimelineService>& svc,
                            const DshPalette& pal,
                            float composer_card_w) {
  const std::string& sid = bridge.activeSessionId();
  if (!svc || sid.empty()) return;
  const auto snap = svc->snapshot();
  auto it = snap->by_session.find(sid);
  if (it == snap->by_session.end() || it->second.trees.empty()) return;

  const auto& view = it->second;
  const plugin::TimelineTreeView* tree = nullptr;
  for (const auto& tr : view.trees) {
    if (tr.id == view.active_tree_id) { tree = &tr; break; }
  }
  if (!tree) tree = &view.trees.back();
  const TimelineNodeMeasure overall = timelineTreeMeasure(*tree);

  const bool en = bridge.isEnglish();
  const bool dark = bridge.isDarkTheme();
  const auto& ui_st = timelineSessionUiState(sid);
  const bool showing_this_tree =
      bridge.isDockTabVisible(L"timeline") && ui_st.active_tab == 0 && ui_st.detail_stack_tasks.empty() &&
      (ui_st.selected_tree_id.empty() || ui_st.selected_tree_id == tree->id);
  const bool is_draft = !view.has_turn && bridge.isSessionIdleForDraft();

  el::ui::Key(tlHash("timeline_task_dock:" + sid + ":" + tree->id), [&]() {
    auto remove_hot = el::ui::UseState(false);
    auto remove_failed = el::ui::UseState(false);

    auto vis = std::make_shared<DockBarSurfaceVisual>();
    const el::TokenId surface_tok = el::Theme::current().find("menu.surface.fill");
    const el::TokenId blur_tok = el::Theme::current().find("menu.backdrop.blur");
    vis->bg = (surface_tok != el::kInvalidToken) ? el::Tok::color(surface_tok) : pal.bg_elevated;
    vis->blur_sigma = (blur_tok != el::kInvalidToken) ? el::Tok::number(blur_tok) : 16.f;
    vis->hover_bg = pal.bg_hover;
    vis->active_bg = pal.bg_active;
    vis->border = pal.border_l1;
    vis->shadow = dark ? el::Color(0x45000000u) : el::Color(0x160F1115u);
    vis->suppress_highlight = remove_hot.get();

    el::EmitSpec spec;
    spec.kind = el::ComponentKind::Box;
    spec.layout = el::LayoutKind::Row;
    spec.visual = vis;
    spec.draw = drawDockBarSurface;
    spec.interactionPaint = el::InteractionPaintPolicy::Animated;
    spec.hitTestable = true;
    spec.onEvent = el::ui::makeClickHandler([&bridge, sid, tid = tree->id]() {
      openTimelineTreeOrTask(bridge, sid, tid, {}, true);
    });

    // 左右微缩进 12px 的 36px 单行胶囊条（标题 + 分段进度条 + 百分比 + 打开任务树圆形按钮）
    el::ui::Box(el::Mod().fillMaxWidth().padding(12.f, 0.f), [&]() {
      el::Emit(
          spec,
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(36.f)
              .padding(12.f, 4.f, 5.f, 4.f)
              .gapSize(10.f)
              .alignItems(el::Align::Center)
              .cursorShape(el::CursorShape::Hand),
          [&]() {
            const std::wstring title_w = utf::utf8ToWide(tree->title);
            // 上游 .timeline-dock-title 的最大宽为 min(30%, 18ch)：30% 按 dock 条实际可用宽计算，
            // 18ch 用标题字体（13px/500）的 "0" 字宽近似。
            const float bar_w = std::max(0.f, composer_card_w - 24.f);
            el::FontSpec ch_font = el::Tok::font(el::Tk::kFontBase);
            ch_font.size = 13.f;
            ch_font.weight = 500;
            const float ch18 = el::shaper().measure(std::wstring(18u, L'0'), ch_font, el::kInfinity, false).width;
            const float title_max_w = std::max(24.f, std::min(bar_w * 0.30f, ch18));
            renderDshTooltip(title_w, el::Placement::AboveStart, [&]() {
              emitSmallTxt(title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 500, false, 1,
                           el::Mod().maxSize(title_max_w, 20.f));
            }, {}, 500);

            renderTimelineProgressBar(overall, 8.f, snap->progress_decimals, snap->segmented_progress,
                                      true, en, dark, pal,
                                      el::Mod().growWeight(1.f).minSize(24.f, 8.f));

            emitSmallTxt(formatTimelineProgressPct(overall.progress, snap->progress_decimals) + L"%",
                         el::Tk::kFontBase, el::Tk::kColorTextSecondary, 13.f, 400, true);

            renderDshTooltip(
                showing_this_tree ? (en ? L"Hide task tree" : L"收起任务树")
                                  : (en ? L"Open task tree" : L"打开任务树"),
                el::Placement::AboveEnd,
                [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                      el::Color(0u), el::Color(0u), 999.f, el::Color(0u), 0.f,
                      el::ui::makeActivatableHandler([&bridge, sid, tid = tree->id]() {
                        openTimelineTreeOrTask(bridge, sid, tid, {}, true);
                      }),
                      [&]() {
                        // 右上箭头线性图标（16px），任务树展开时旋转 180° 变为收起方向
                        auto arrow_vis = std::make_shared<RotatingArrowVisual>();
                        arrow_vis->angle_deg = 0.f;
                        arrow_vis->color = pal.text_secondary;
                        el::EmitSpec as;
                        as.kind = el::ComponentKind::Box;
                        as.hitTestable = false;
                        as.transition.mask = el::kTransTransform;
                        as.transition.durationMs = 180;
                        as.transition.curve = el::Easing::EaseOut;
                        as.visual = arrow_vis;
                        as.draw = drawRotatingOpenArrow;
                        el::Emit(as,
                                 el::Mod()
                                     .fixedWidth(16.f)
                                     .fixedHeight(16.f)
                                     .rotate(showing_this_tree ? 180.f : 0.f)
                                     .transformOrigin(0.5f, 0.5f),
                                 [&]() {});
                      },
                      el::Color(0u), true, false);
                }, {}, 500);

            if (is_draft) {
              const std::wstring rm_tip = remove_failed.get()
                  ? (en ? L"Could not remove the task tree. Try again." : L"未能移除任务树，请重试")
                  : (en ? L"Remove imported task tree" : L"移除导入的任务树");
              renderDshTooltip(rm_tip, el::Placement::AboveEnd, [&]() {
                el::EventFn rm_ev = [&bridge, svc, sid, tid = tree->id, en, remove_hot, remove_failed](
                                        el::Event& ev) mutable -> bool {
                  if (ev.type == el::EventType::PointerEnter) {
                    remove_hot.set(true);
                    return false;
                  }
                  if (ev.type == el::EventType::PointerLeave) {
                    remove_hot.set(false);
                    return false;
                  }
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    ev.stop();
                    return true;
                  }
                  if (ev.type == el::EventType::PointerUp && ev.button == 0) {
                    ev.stop();
                    const auto res = svc->removeTree(sid, tid, true);
                    if (!res.removed || !res.error.empty()) {
                      remove_failed.set(true);
                      bridge.showToast(en ? L"Could not remove the task tree. Try again." : L"未能移除任务树，请重试", true);
                    } else {
                      remove_failed.set(false);
                      cleanupTimelineStateForRemovedTree(timelineSessionUiState(sid), tid);
                    }
                    bridge.requestRecompose();
                    return true;
                  }
                  return false;
                };
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 999.f, el::Color(0u), 0.f,
                    std::move(rm_ev),
                    [&]() { renderVecIcon(L"close", 16.f, pal.text_secondary); });
              }, {}, 300);
            }
          });
    });
  });
}

TimelineTaskReceiptSummary extractTimelineTaskReceiptSummary(const ChatDisplayItem& item, int decimals) {
  TimelineTaskReceiptSummary out;
  if (!item.hasToolMeta()) return out;
  const nlohmann::json m = item.parseToolMeta();
  if (!m.is_object() || !m.contains("timeline") || !m["timeline"].is_object()) return out;
  const auto& rc = m["timeline"];
  out.valid = true;
  out.tree_id = rc.value("tree", std::string{});
  out.title = utf::utf8ToWide(rc.value("title", std::string{"Task Plan"}));
  const std::wstring before_s = formatTimelineProgressPct(std::clamp(rc.value("before", 0.0), 0.0, 1.0), decimals) + L"%";
  const std::wstring after_s = formatTimelineProgressPct(std::clamp(rc.value("after", 0.0), 0.0, 1.0), decimals) + L"%";
  out.change_text = (before_s == after_s) ? after_s : (before_s + L" → " + after_s);
  return out;
}

bool renderTimelineTaskCard(IUiHostBridge& bridge,
                            const std::shared_ptr<plugin::TimelineService>& svc,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            const nlohmann::json* pre_parsed_meta) {
  nlohmann::json parsed_storage;
  const nlohmann::json* meta_ptr = pre_parsed_meta;
  if (!meta_ptr || !meta_ptr->is_object()) {
    if (!item.hasToolMeta()) return false;
    parsed_storage = item.parseToolMeta();
    meta_ptr = &parsed_storage;
  }
  const nlohmann::json& m = *meta_ptr;
  if (!m.is_object() || m.empty()) return false;
  const std::string ctype = item.tool_card_type.empty() ? m.value("cardType", std::string{}) : item.tool_card_type;
  const bool has_receipt = m.contains("timeline") && m["timeline"].is_object();
  if (ctype != "timeline" && ctype != "timeline_report" && !has_receipt) return false;

  const bool en = bridge.isEnglish();
  const std::string& sid = bridge.activeSessionId();
  const int decimals = svc ? svc->snapshot()->progress_decimals : 2;

  if (!has_receipt) {
    // 兼容旧版未含 timeline receipt 的阶段报告或老记录
    const size_t cnt = (m.contains("tasks") && m["tasks"].is_array()) ? m["tasks"].size() : 0;
    const std::wstring hdr = (ctype == "timeline_report")
        ? (en ? L"Milestone Report" : L"阶段里程碑报告")
        : (en ? (L"Timeline updated (" + std::to_wstring(cnt) + L" tasks)")
              : (L"时间线更新 (" + std::to_wstring(cnt) + L" 项任务)"));
    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_sidebar).border(pal.border_card, 0.5f)
            .radius(12.f).padding(14.f, 10.f).gapSize(4.f),
        [&]() {
          emitSmallTxt(hdr, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 500);
          if (const std::string s = m.value("summary", std::string{}); !s.empty()) {
            emitSmallTxt(utf::utf8ToWide(s), el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.f);
          }
        });
    return true;
  }

  const auto& rc = m["timeline"];
  const std::string tree_id = rc.value("tree", std::string{});
  const std::wstring title_w = utf::utf8ToWide(rc.value("title", std::string{"Task Plan"}));
  const std::wstring branch_w =
      (rc.contains("branch") && rc["branch"].is_string()) ? utf::utf8ToWide(rc["branch"].get<std::string>()) : std::wstring{};
  const int64_t at_ms = rc.value("at", int64_t{0});
  const int64_t prev_ms = (rc.contains("previousAt") && rc["previousAt"].is_number_integer()) ? rc["previousAt"].get<int64_t>() : 0;
  const double before = std::clamp(rc.value("before", 0.0), 0.0, 1.0);
  const double after = std::clamp(rc.value("after", 0.0), 0.0, 1.0);
  const size_t total = static_cast<size_t>(std::max(0, rc.value("total", 0)));
  const std::wstring before_s = formatTimelineProgressPct(before, decimals);
  const std::wstring after_s = formatTimelineProgressPct(after, decimals);
  const bool pct_changed = (before_s != after_s);
  const bool increased = (after > before + 1e-6);

  // 任务卡：bg-sidebar 底、0.5px 边框、26px 前后大号进度对比、可点击直达单任务详情
  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_sidebar)
          .border(pal.border_card, 0.5f)
          .radius(12.f)
          .padding(0.f, 12.f, 0.f, 0.f)
          .clipContent(),
      [&]() {
        // 顶栏：Timeline 专属图标 + 任务树标题 + 26px 数字 / 13px % 前后对比 + 右上角跳转按钮
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(14.f, 0.f).gapSize(10.f).alignItems(el::Align::Center),
            [&]() {
              el::ui::Row(el::Mod().growWeight(1.f).gapSize(6.f).alignItems(el::Align::Center).clipContent(), [&]() {
                renderDshIcon(DshIcon::Timeline, 14.f, pal.text_secondary);
                renderDshTooltip(title_w, el::Placement::AboveStart, [&]() {
                  emitSmallTxt(title_w, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.f, 500, false, 1,
                               el::Mod().growWeight(1.f));
                }, {}, 500);
              });

              el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::End), [&]() {
                if (pct_changed) {
                  el::ui::Row(el::Mod().alignItems(el::Align::End).gapSize(1.f), [&]() {
                    emitSmallTxt(before_s, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 26.f, 500, true);
                    el::ui::Box(el::Mod().padding(0.f, 0.f, 0.f, 3.f), [&]() {
                      emitSmallTxt(L"%", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 13.f, 400);
                    });
                  });
                  el::ui::Box(el::Mod().padding(0.f, 0.f, 0.f, 7.f), [&]() {
                    renderVecIcon(L"chevron-right", 12.f, pal.text_tertiary);
                  });
                }
                el::ui::Row(el::Mod().alignItems(el::Align::End).gapSize(1.f), [&]() {
                  emitSmallTxt(after_s, el::Tk::kFontBase,
                               increased ? el::Tk::kColorSuccess : el::Tk::kColorTextPrimary, 26.f, 500, true);
                  el::ui::Box(el::Mod().padding(0.f, 0.f, 0.f, 3.f), [&]() {
                    emitSmallTxt(L"%", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 13.f, 400);
                  });
                });
              });

              renderDshTooltip(en ? L"Open task tree" : L"打开任务树", el::Placement::AboveEnd, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedWidth(24.f).fixedHeight(24.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                    el::ui::makeClickHandler([&bridge, sid, tree_id]() {
                      openTimelineTreeOrTask(bridge, sid, tree_id);
                    }),
                    [&]() {
                      auto av = std::make_shared<RotatingArrowVisual>();
                      av->angle_deg = 0.f;
                      av->color = pal.text_tertiary;
                      el::EmitSpec as; as.kind = el::ComponentKind::Box; as.visual = av; as.draw = drawRotatingOpenArrow;
                      el::Emit(as, el::Mod().fixedWidth(14.f).fixedHeight(14.f), [&]() {});
                    });
              }, {}, 400);
            });

        // 元信息行：分支名 + 精确分钟级间隔文案
        std::wstring time_meta = formatClockHHMM(at_ms);
        if (prev_ms > 0 && at_ms >= prev_ms) {
          const int64_t mins = (at_ms - prev_ms) / 60000;
          const int64_t hrs = mins / 60;
          const int64_t rem_m = mins % 60;
          std::wstring dur;
          if (mins < 1) {
            dur = en ? L"< 1 min" : L"< 1 分钟";
          } else {
            if (hrs > 0) dur += std::to_wstring(hrs) + (en ? L" hour" : L" 小时");
            if (rem_m > 0) {
              if (!dur.empty()) dur += L" ";
              dur += std::to_wstring(rem_m) + (en ? L" min" : L" 分钟");
            }
          }
          time_meta += en ? (L" · " + dur + L" since the last task tree update")
                          : (L" · 距离上次更新任务树 " + dur);
        }
        if (!branch_w.empty() || !time_meta.empty()) {
          el::ui::Row(
              el::Mod().fillMaxWidth().padding(14.f, 2.f, 14.f, 10.f).gapSize(8.f).alignItems(el::Align::Center),
              [&]() {
                emitSmallTxt(branch_w, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, false, 1,
                             el::Mod().growWeight(1.f));
                if (!time_meta.empty()) {
                  emitSmallTxt(time_meta, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, true);
                }
              });
        } else {
          el::ui::Box(el::Mod().fixedHeight(8.f));
        }

        // 任务变更明细行（32px 最小行高 + 0.5px 分隔线 + 点击直达右侧面板对应任务详情）
        if (rc.contains("tasks") && rc["tasks"].is_array() && !rc["tasks"].empty()) {
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
          el::ui::Column(el::Mod().fillMaxWidth().padding(8.f, 4.f, 8.f, 6.f), [&]() {
            const auto& arr = rc["tasks"];
            for (size_t i = 0; i < arr.size(); ++i) {
              const auto& tk = arr[i];
              if (!tk.is_object()) continue;
              if (i > 0) el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
              const std::string tk_id = tk.value("id", std::string{});
              const std::string tk_st = normSt(tk.value("status", std::string{"pending"}));
              const std::wstring tk_title = utf::utf8ToWide(tk.value("title", tk_id));
              const std::wstring tk_note = utf::utf8ToWide(tk.value("note", std::string{}));
              const std::wstring tb = formatTimelineProgressPct(tk.value("before", 0.0), decimals);
              const std::wstring ta = formatTimelineProgressPct(tk.value("after", 0.0), decimals);

              el::ui::Key(static_cast<uint64_t>(i + 1), [&]() {
                const std::wstring row_tip = tk_title + L"\n" + localizeTimelineStatus(tk_st, en) +
                                             (tk_note.empty() ? std::wstring{} : (L" · " + tk_note));
                renderDshTooltip(row_tip, el::Placement::AboveCenter, [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fillMaxWidth().minSize(0.f, 32.f).padding(6.f, 5.f).gapSize(8.f)
                          .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                      el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                      el::ui::makeClickHandler([&bridge, sid, tree_id, tk_id]() {
                        openTimelineTreeOrTask(bridge, sid, tree_id, tk_id);
                      }),
                      [&]() {
                        el::ui::Box(
                            el::Mod().fixedWidth(14.f).fixedHeight(14.f)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                            [&]() {
                              if (tk_st == "done") {
                                renderDshIcon(DshIcon::CheckMark, 13.f, pal.success.mix(pal.text_primary, 0.30f));
                              } else if (tk_st == "active") {
                                renderVecIcon(L"clock", 13.f, pal.accent);
                              } else {
                                el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f)
                                                .border(timelineStatusColor(tk_st, pal), 1.f));
                              }
                            });

                        el::ui::Row(el::Mod().growWeight(1.f).gapSize(8.f).alignItems(el::Align::Center).clipContent(), [&]() {
                          emitSmallTxt(tk_title, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 12.f, 400, false, 1,
                                       tk_note.empty() ? el::Mod().growWeight(1.f) : el::Mod().maxSize(240.f, 18.f));
                          if (!tk_note.empty()) {
                            emitSmallTxt(tk_note, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, false, 1,
                                         el::Mod().growWeight(1.f));
                          }
                        });

                        if (tk_st == "blocked" || tk_st == "paused" || tk_st == "retired") {
                          el::ui::Box(
                              el::Mod().padding(4.f, 1.f).radius(4.f)
                                  .background(tk_st == "blocked" ? pal.warning.withAlpha(0.16f) : el::Color(0u)),
                              [&]() {
                                emitSmallTxt(localizeTimelineStatus(tk_st, en), el::Tk::kFontBase,
                                             tk_st == "blocked" ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary, 10.f);
                              });
                        }

                        el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                          if (tb != ta) {
                            emitSmallTxt(tb + L"%", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, true);
                            renderVecIcon(L"chevron-right", 10.f, pal.text_tertiary);
                          }
                          emitSmallTxt(ta + L"%", el::Tk::kFontBase, el::Tk::kColorTextPrimary, 11.f, 400, true);
                        });
                      });
                }, {}, 500);
              });
            }
          });
        }

        if (rc.contains("tasks") && rc["tasks"].is_array() && total > rc["tasks"].size()) {
          const size_t more = total - rc["tasks"].size();
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fillMaxWidth().fixedHeight(32.f).gapSize(6.f)
                  .alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 0.f, el::Color(0u), 0.f,
              el::ui::makeClickHandler([&bridge, sid, tree_id]() {
                openTimelineTreeOrTask(bridge, sid, tree_id);
              }),
              [&]() {
                const std::wstring mlbl = en ? (L"Open task tree · " + std::to_wstring(more) + L" more changes")
                                             : (L"打开任务树 · 另有 " + std::to_wstring(more) + L" 项更新");
                emitSmallTxt(mlbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f);
                auto av = std::make_shared<RotatingArrowVisual>();
                av->angle_deg = 0.f;
                av->color = pal.text_secondary;
                el::EmitSpec as;
                as.kind = el::ComponentKind::Box;
                as.visual = av;
                as.draw = drawRotatingOpenArrow;
                el::Emit(as, el::Mod().fixedWidth(14.f).fixedHeight(14.f), [&]() {});
              });
        }
      });
  return true;
}

}  // namespace dsh::ui
