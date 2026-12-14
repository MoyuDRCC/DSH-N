#include "ui/views/inspect/timeline_views.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace dsh::ui {
namespace {

constexpr int64_t kMinuteMs = 60000;

uint64_t tpHash(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
  return h;
}

void emitTlTxt(std::wstring_view txt,
               el::TokenId font,
               el::TokenId col,
               float sz,
               int weight = 400,
               bool tabular = false,
               int max_lines = 0,
               el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  fs.size = sz;
  fs.weight = weight;
  fs.lineHeight = 0.f;
  fs.tabularNums = tabular;
  el::ui::TextProps tp{txt, font, col};
  tp.fontSpec = &fs;
  if (max_lines > 0) {
    tp.maxLines = max_lines;
    tp.ellipsis = true;
    if (max_lines == 1) tp.wrap = false;
  }
  el::ui::Text(tp, std::move(mod));
}

// 分钟级耗时格式（对齐原版 TaskTree.tsx formatMinutes：<1m / Xm / Xh Ym）
std::wstring formatWholeMinutes(int64_t minutes, bool en) {
  if (minutes < 1) return en ? L"<1m" : L"<1分钟";
  if (minutes < 60) return std::to_wstring(minutes) + (en ? L"m" : L"分钟");
  const int64_t hrs = minutes / 60;
  const int64_t rem = minutes % 60;
  if (rem == 0) return std::to_wstring(hrs) + (en ? L"h" : L"小时");
  return std::to_wstring(hrs) + (en ? L"h " : L"小时 ") + std::to_wstring(rem) + (en ? L"m" : L"分");
}

// 160ms 平滑旋转的树节点折叠箭头（0° 折叠 → 90° 展开，对齐原版 .timeline-caret）
struct CaretVisual : el::VisualBase {
  el::Color color;
};

void drawTreeCaret(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const CaretVisual*>(vp);
  const float cx = v.bounds.x + v.bounds.w * 0.5f;
  const float cy = v.bounds.y + v.bounds.h * 0.5f;
  cv.drawLine({cx - 2.f, cy - 4.f}, {cx + 2.5f, cy}, v.color, 1.4f);
  cv.drawLine({cx + 2.5f, cy}, {cx - 2.f, cy + 4.f}, v.color, 1.4f);
}

// 1.5px 树形分支 L 型连接线（保留末子节点截断竖线增强，y_mid = 26px 精确对齐 52px 任务行中心）
struct TreeBranchVisual : el::VisualBase {
  el::Color line_col;
  bool is_last = false;
};

void drawTreeBranch(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const TreeBranchVisual*>(vp);
  const float x = std::floor(v.bounds.x + 11.f) + 0.5f;
  const float y_mid = v.bounds.y + 26.f;
  const float y_end = v.is_last ? y_mid : v.bounds.bottom();
  cv.drawLine({x, v.bounds.y}, {x, y_end}, v.line_col, 1.5f);
  cv.drawLine({x, y_mid}, {x + 12.f, y_mid}, v.line_col, 1.5f);
}

// 虚线空态框（对齐原版 .timeline-empty 1.5px dashed）
struct DashedEmptyVisual : el::VisualBase {
  el::Color stroke;
};

void drawDashedBox(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const DashedEmptyVisual*>(vp);
  cv.strokeRoundRectDashed(v.bounds, el::Corners(12.f), v.stroke.withAlpha(0.6f), 1.5f, 5.f, 4.f);
}

void renderTaskTreeTab(IUiHostBridge& bridge,
                       const std::shared_ptr<plugin::TimelineService>& svc,
                       const plugin::SessionTimelineView& view,
                       const plugin::TimelineSnapshot& snap,
                       TimelineSessionUiState& ui,
                       const std::shared_ptr<TimelineTransferDialogState>& transfer_st,
                       const std::function<void(const std::string& tree_id, const std::string& task_id)>& on_open_task,
                       const DshPalette& pal) {
  const bool en = bridge.isEnglish();
  const bool dark = bridge.isDarkTheme();
  const bool running = bridge.isSessionRunning();
  const std::string& sid = bridge.activeSessionId();
  const float fs = bridge.contentFontSizePx();

  auto menu_open = el::ui::UseState(false);
  auto menu_hide = el::ui::UseState(std::make_shared<std::function<void()>>());
  auto picker_open = el::ui::UseState(false);
  auto picker_hide = el::ui::UseState(std::make_shared<std::function<void()>>());

  auto closeMenu = [menu_hide]() {
    if (menu_hide.peek() && *menu_hide.peek()) (*menu_hide.peek())();
  };
  auto closePicker = [picker_hide]() {
    if (picker_hide.peek() && *picker_hide.peek()) (*picker_hide.peek())();
  };

  // 定位当前选中的任务树，并显式区分「selected_tree_id 失效（missing）」与「会话无树」
  const std::string want_tid = !ui.selected_tree_id.empty() ? ui.selected_tree_id : view.active_tree_id;
  const plugin::TimelineTreeView* tree = nullptr;
  int tree_idx = -1;
  for (int i = 0; i < static_cast<int>(view.trees.size()); ++i) {
    if (view.trees[static_cast<size_t>(i)].id == want_tid) {
      tree = &view.trees[static_cast<size_t>(i)];
      tree_idx = i;
      break;
    }
  }
  const bool missing = (!ui.selected_tree_id.empty() && tree == nullptr);
  if (!tree && !missing && !view.trees.empty()) {
    tree_idx = static_cast<int>(view.trees.size()) - 1;
    tree = &view.trees.back();
  }
  const bool single_tree = (view.trees.size() == 1 && tree != nullptr);

  // 从单一事实源快照 O(1) 读取树度量和父子索引
  const TimelineNodeMeasure overall = tree ? timelineTreeMeasure(*tree) : TimelineNodeMeasure{};
  std::unordered_map<std::string, std::vector<size_t>> kids_map;
  std::vector<size_t> root_indices;
  const int leaf_total = tree ? tree->leaf_total : 0;
  const int leaf_done = tree ? tree->leaf_done : 0;
  bool has_any_parent = false;

  if (tree) {
    std::unordered_set<std::string> live_ids;
    for (const auto& t : tree->tasks) {
      if (t.status != "retired") live_ids.insert(t.id);
    }
    for (size_t i = 0; i < tree->tasks.size(); ++i) {
      const auto& t = tree->tasks[i];
      if (t.status == "retired") continue;
      if (t.parent.empty() || !live_ids.contains(t.parent) || t.parent == t.id) {
        root_indices.push_back(i);
      } else {
        kids_map[t.parent].push_back(i);
      }
    }
    has_any_parent = !kids_map.empty();
  }

  auto openImportModal = [transfer_st, &bridge]() {
    *transfer_st = TimelineTransferDialogState{};
    transfer_st->mode = TimelineTransferMode::Import;
    bridge.requestRecompose();
  };
  auto openRemoveModal = [transfer_st, &bridge](const std::string& tid) {
    *transfer_st = TimelineTransferDialogState{};
    transfer_st->mode = TimelineTransferMode::Remove;
    transfer_st->delete_tree_id = tid;
    bridge.requestRecompose();
  };

  renderTimelineEnterFade(tpHash("tl_tasks_fade:" + sid), 150, [&]() {
    // 1) 多任务树导航栏 + 浮层切换器 + ⋯ 浮层操作菜单（对齐原版 .timeline-tree-navigation 30px 槽位、8px 间距与 16px 底距）
    el::ui::Row(
        el::Mod().fillMaxWidth().minSize(0.f, 44.f).gapSize(8.f).margin(el::Edges{0.f, 0.f, 0.f, 4.f})
            .alignItems(el::Align::Center),
        [&]() {
          // 左侧占位与最右 30×30 ⋯ 按钮保持视觉对称，使任务树标题和翻页器真正居中
          if (tree) {
            el::ui::Box(el::Mod().fixedWidth(30.f).fixedHeight(30.f));
          }
          if (tree && !single_tree) {
            const bool has_prev = (tree_idx > 0);
            renderDshTooltip(en ? L"Previous task tree" : L"上一棵任务树", el::Placement::AboveStart, [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedWidth(30.f).fixedHeight(30.f).alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center)
                      .cursorShape(has_prev ? el::CursorShape::Hand : el::CursorShape::Arrow),
                  el::Color(0u), has_prev ? pal.bg_hover : el::Color(0u), 12.f, el::Color(0u), 0.f,
                  has_prev ? el::ui::makeClickHandler([&ui, &bridge, id = view.trees[static_cast<size_t>(tree_idx - 1)].id]() {
                    ui.selected_tree_id = id;
                    ui.notice_msg.clear();
                    bridge.requestRecompose();
                  }) : el::EventFn{},
                  [&]() { renderDshIcon(DshIcon::ChevronLeft, 18.f, has_prev ? pal.text_secondary : pal.text_muted); },
                  el::Color(0u), false, !has_prev);
            }, {}, 400, !has_prev);
          }

          if (tree) {
            // 使用 Stretch + clipContent 向子容器下发有限 maxW，防止长标题越界遮挡左右翻页与 ⋯ 按钮
            el::ui::Column(
                el::Mod().growWeight(1.f).minSize(0.f, 0.f).alignItems(el::Align::Stretch).gapSize(1.f).clipContent(),
                [&]() {
                  if (view.trees.size() > 1) {
                    const bool pop_val = picker_open.get();
                    el::ui::PopoverProps pp;
                    pp.placement = el::Placement::BelowCenter;
                    pp.trigger = el::ui::PopoverTrigger::Click;
                    pp.onOpenChange = [picker_open](bool v) mutable { picker_open.set(v); };
                    pp.onReady = [picker_hide](std::function<void()> fn) {
                      if (picker_hide.peek()) *picker_hide.peek() = std::move(fn);
                    };
                    pp.showArrow = false;
                    pp.autoClose = true;
                    pp.menuSurface = true;
                    pp.width = 250.f;
                    pp.anchorMargin = 4.f;
                    pp.paddingX = 4.f;
                    pp.paddingY = 4.f;
                    pp.radius = 10.f;

                    el::ui::Box(
                        el::Mod().fillMaxWidth().alignItems(el::Align::Center).clipContent(),
                        [&]() {
                          el::ui::Popover(
                              pp,
                              [&]() {
                                renderHoverSurface(
                                    el::LayoutKind::Row,
                                    el::Mod().padding(8.f, 4.f).gapSize(4.f).alignItems(el::Align::Center)
                                        .clipContent().cursorShape(el::CursorShape::Hand),
                                    pop_val ? pal.bg_hover : el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
                                    {},
                                    [&]() {
                                      emitTlTxt(utf::utf8ToWide(tree->title), el::Tk::kFontBase,
                                                el::Tk::kColorTextPrimary, fs, 500, false, 1);
                                      // 固定 12×12 容器避免超长标题触发主轴收缩时把下拉箭头一并压扁
                                      el::ui::Box(
                                          el::Mod().fixedWidth(12.f).fixedHeight(12.f)
                                              .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                          [&]() { renderAnimatedChevron(pop_val, 12.f, pal.text_tertiary); });
                                    });
                              },
                              [&]() {
                                renderBoundedScrollContainer(
                                    260.f, false, el::Color(0u), 0.f, 0.f, 2.f,
                                    [&]() {
                                      for (const auto& tr : view.trees) {
                                        const bool active = (tr.id == tree->id);
                                        renderHoverSurface(
                                            el::LayoutKind::Row,
                                            el::Mod().fillMaxWidth().padding(8.f, 6.f).gapSize(8.f)
                                                .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                                            active ? pal.accent_soft : el::Color(0u), pal.bg_hover, 6.f,
                                            el::Color(0u), 0.f,
                                            el::ui::makeClickHandler([&ui, &bridge, closePicker, tid = tr.id]() {
                                              ui.selected_tree_id = tid;
                                              ui.notice_msg.clear();
                                              closePicker();
                                              bridge.requestRecompose();
                                            }),
                                            [&]() {
                                              emitTlTxt(utf::utf8ToWide(tr.title), el::Tk::kFontBase,
                                                        active ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary,
                                                        12.5f, active ? 600 : 400, false, 1, el::Mod().growWeight(1.f));
                                              emitTlTxt(formatTimelineProgressPct(tr.overall_progress, snap.progress_decimals) + L"%",
                                                        el::Tk::kFontBase, el::Tk::kColorTextSecondary, 11.f, 400, true, 1);
                                              if (active) {
                                                renderDshIcon(DshIcon::CheckMark, 13.f, pal.accent);
                                              }
                                            });
                                      }
                                    });
                              });
                        });
                  } else {
                    el::ui::Box(
                        el::Mod().fillMaxWidth().padding(8.f, 4.f).alignItems(el::Align::Center).clipContent(),
                        [&]() {
                          emitTlTxt(utf::utf8ToWide(tree->title), el::Tk::kFontBase, el::Tk::kColorTextPrimary,
                                    fs, 500, false, 1);
                        });
                  }
                  if (!single_tree) {
                    el::ui::Box(
                        el::Mod().fillMaxWidth().alignItems(el::Align::Center),
                        [&]() {
                          emitTlTxt(std::to_wstring(tree_idx + 1) + L" / " + std::to_wstring(view.trees.size()),
                                    el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.75f, 400, true, 1);
                        });
                  }
                });
          } else {
            el::ui::Box(el::Mod().growWeight(1.f));
          }

          if (tree && !single_tree) {
            const bool has_next = (tree_idx + 1 < static_cast<int>(view.trees.size()));
            renderDshTooltip(en ? L"Next task tree" : L"下一棵任务树", el::Placement::AboveEnd, [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedWidth(30.f).fixedHeight(30.f).alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center)
                      .cursorShape(has_next ? el::CursorShape::Hand : el::CursorShape::Arrow),
                  el::Color(0u), has_next ? pal.bg_hover : el::Color(0u), 12.f, el::Color(0u), 0.f,
                  has_next ? el::ui::makeClickHandler([&ui, &bridge, id = view.trees[static_cast<size_t>(tree_idx + 1)].id]() {
                    ui.selected_tree_id = id;
                    ui.notice_msg.clear();
                    bridge.requestRecompose();
                  }) : el::EventFn{},
                  [&]() { renderDshIcon(DshIcon::ChevronRight, 18.f, has_next ? pal.text_secondary : pal.text_muted); },
                  el::Color(0u), false, !has_next);
            }, {}, 400, !has_next);
          }

          // 右侧 ⋯ 任务树浮层操作菜单（非受控 Click Popover，避免 PointerDown/Up 双重切换）
          const bool menu_val = menu_open.get();
          el::ui::PopoverProps mp;
          mp.placement = el::Placement::BelowEnd;
          mp.trigger = el::ui::PopoverTrigger::Click;
          mp.onOpenChange = [menu_open](bool v) mutable { menu_open.set(v); };
          mp.onReady = [menu_hide](std::function<void()> fn) {
            if (menu_hide.peek()) *menu_hide.peek() = std::move(fn);
          };
          mp.showArrow = false;
          mp.autoClose = true;
          mp.menuSurface = true;
          mp.width = 188.f;
          mp.anchorMargin = 4.f;
          mp.paddingX = 4.f;
          mp.paddingY = 4.f;
          mp.radius = 10.f;

          el::ui::Popover(
              mp,
              [&]() {
                renderDshTooltip(en ? L"Task tree actions" : L"任务树操作", el::Placement::AboveEnd, [&]() {
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod().fixedWidth(30.f).fixedHeight(30.f).alignItems(el::Align::Center)
                          .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                      menu_val ? pal.bg_hover : el::Color(0u), pal.bg_hover, 12.f, el::Color(0u), 0.f,
                      {},
                      [&]() { renderDshIcon(DshIcon::MoreHorizontal, 18.f, pal.text_secondary); });
                }, {}, 400);
              },
              [&]() {
                el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                  auto emitMenuRow = [&](DshIcon icon, std::wstring_view lbl, el::TokenId col,
                                         el::Color icon_col, bool disabled, std::function<void()> cb) {
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fillMaxWidth().padding(8.f, 6.f).gapSize(8.f).alignItems(el::Align::Center)
                            .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
                        el::Color(0u), disabled ? el::Color(0u) : pal.bg_hover, 6.f, el::Color(0u), 0.f,
                        disabled ? el::EventFn{} : el::ui::makeClickHandler(std::move(cb)),
                        [&]() {
                          renderDshIcon(icon, 14.f, disabled ? pal.text_muted : icon_col);
                          emitTlTxt(lbl, el::Tk::kFontBase, disabled ? el::Tk::kColorTextDisabled : col, 12.5f);
                        },
                        el::Color(0u), false, disabled);
                  };
                  if (tree && has_any_parent) {
                    emitMenuRow(DshIcon::ChevronDown, en ? L"Expand all" : L"全部展开",
                                el::Tk::kColorTextPrimary, pal.text_secondary, false,
                                [&ui, &bridge, closeMenu, tid = tree->id]() {
                                  ui.collapsed_by_tree[tid].clear();
                                  closeMenu();
                                  bridge.requestRecompose();
                                });
                    emitMenuRow(DshIcon::ChevronRight, en ? L"Collapse all" : L"全部折叠",
                                el::Tk::kColorTextPrimary, pal.text_secondary, false,
                                [&ui, &bridge, closeMenu, tid = tree->id, kids_map]() {
                                  auto& cset = ui.collapsed_by_tree[tid];
                                  cset.clear();
                                  for (const auto& [pid, _] : kids_map) cset.insert(pid);
                                  closeMenu();
                                  bridge.requestRecompose();
                                });
                    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));
                  }
                  emitMenuRow(DshIcon::PlusThin, en ? L"Import task tree" : L"导入任务树",
                              el::Tk::kColorTextPrimary, pal.text_secondary, running,
                              [closeMenu, openImportModal]() {
                                closeMenu();
                                openImportModal();
                              });
                  if (tree) {
                    emitMenuRow(DshIcon::DownloadTray, en ? L"Export task tree" : L"导出任务树",
                                el::Tk::kColorTextPrimary, pal.text_secondary, false,
                                [&bridge, svc, &ui, sid, tr = *tree, closeMenu]() {
                                  closeMenu();
                                  ui.notice_msg.clear();
                                  exportTimelineTreeToFile(bridge, svc, sid, tr, &ui.notice_msg);
                                  bridge.requestRecompose();
                                });
                    emitMenuRow(DshIcon::Trash, en ? L"Delete task tree" : L"删除任务树",
                                el::Tk::kColorDanger, pal.danger, running,
                                [closeMenu, openRemoveModal, tid = tree->id]() {
                                  closeMenu();
                                  openRemoveModal(tid);
                                });
                  }
                });
              });
        });

    if (!ui.notice_msg.empty()) {
      el::ui::Box(
          el::Mod().fillMaxWidth().background(pal.danger.withAlpha(0.05f))
              .border(pal.danger.withAlpha(0.25f), 1.f).radius(12.f).padding(12.f, 10.f),
          [&]() { emitTlTxt(ui.notice_msg, el::Tk::kFontBase, el::Tk::kColorDanger, fs * 0.9f); });
    }

    // 2) 缺树态（missing）或空状态（虚线框，对齐原版 .timeline-empty）
    if (!tree) {
      renderTimelineDashedEmptyBox(
          pal,
          el::Mod().fillMaxWidth().padding(16.f, 24.f).gapSize(8.f).alignItems(el::Align::Center),
          [&]() {
            if (missing) {
              emitTlTxt(en ? L"This task tree is unavailable." : L"此任务树已不可用",
                        el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs, 400);
              if (!view.active_tree_id.empty()) {
                el::ui::ButtonProps ob{en ? L"Open active task tree" : L"打开当前任务树"};
                ob.size = el::ControlSize::Sm;
                ob.onClick = [&ui, &bridge]() {
                  ui.selected_tree_id.clear();
                  ui.notice_msg.clear();
                  bridge.requestRecompose();
                };
                el::ui::Button(ob);
              }
            } else {
              emitTlTxt(en ? L"The agent has not created a task tree." : L"还没有任务树",
                        el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs, 400);
              emitTlTxt(en ? L"Multi-step work gets a plan here automatically. Simple replies do not need one."
                           : L"把需要多步完成的任务交给智能体，它会在这里列出任务和进度；简单回复不会建任务树",
                        el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f);
              renderDshTooltip(en ? L"Wait for the current turn to finish, or stop it first."
                                  : L"请等这一轮结束，或先停止生成",
                               el::Placement::AboveCenter,
                               [&]() {
                                 el::ui::ButtonProps imp_b{en ? L"Import task tree" : L"导入任务树"};
                                 imp_b.size = el::ControlSize::Sm;
                                 imp_b.disabled = running;
                                 imp_b.onClick = openImportModal;
                                 el::ui::Button(imp_b);
                               }, {}, 300, !running);
            }
          });
      return;
    }

    // 3) 总览进度卡片（状态 Tag + 共享 30×30 TaskActions 控制钮 + 8px 分段条 + 28px/16px 百分比 + 分钟级耗时/ETA + ? 帮助）
    if (!ui.plan_control_error.empty() &&
        (ui.plan_control_error_tree != tree->id ||
         ui.plan_control_error_status != overall.status ||
         ui.plan_control_error_stamp != tree->updated_ms)) {
      ui.plan_control_error.clear();
    }
    const el::Color ov_tint = timelineStatusColor(overall.status, pal).withAlpha(dark ? 0.07f : 0.04f);
    el::ui::Column(
        el::Mod()
            .fillMaxWidth()
            .background(ov_tint)
            .border(pal.border_l1, 0.5f)
            .radius(12.f)
            .padding(16.f, 14.f)
            .gapSize(12.f),
        [&]() {
          el::ui::Row(
              el::Mod().fillMaxWidth().margin(el::Edges{0.f, 0.f, 0.f, 4.f})
                  .alignItems(el::Align::Center).justifyContent(el::Justify::SpaceBetween),
              [&]() {
                emitTlTxt(en ? L"Progress" : L"进度", el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs * 0.95f, 500);
                emitTimelineStatusTag(overall.status, en);
              });

          el::ui::Row(el::Mod().fillMaxWidth().gapSize(14.f).alignItems(el::Align::Center), [&]() {
            renderTimelinePlanControlButton(
                bridge, svc, view, *tree, overall.status, pal,
                [sid, tid = tree->id, st = overall.status, stamp = tree->updated_ms](std::wstring err) {
                  auto& sess_ui = timelineSessionUiState(sid);
                  sess_ui.plan_control_error = std::move(err);
                  sess_ui.plan_control_error_tree = tid;
                  sess_ui.plan_control_error_status = st;
                  sess_ui.plan_control_error_stamp = stamp;
                });

            renderTimelineProgressBar(overall, 8.f, snap.progress_decimals, snap.segmented_progress,
                                      true, en, dark, pal, el::Mod().growWeight(1.f).minSize(24.f, 8.f));

            el::ui::Row(el::Mod().alignItems(el::Align::End).gapSize(1.f), [&]() {
              emitTlTxt(formatTimelineProgressPct(overall.progress, snap.progress_decimals),
                        el::Tk::kFontBase, el::Tk::kColorTextPrimary, 28.f, 500, true);
              el::ui::Box(el::Mod().padding(0.f, 0.f, 0.f, 4.f), [&]() {
                emitTlTxt(L"%", el::Tk::kFontBase, el::Tk::kColorTextSecondary, 16.f, 400);
              });
            });
          });

          if (!ui.plan_control_error.empty()) {
            el::ui::Box(
                el::Mod().fillMaxWidth().background(pal.danger.withAlpha(0.05f))
                    .border(pal.danger.withAlpha(0.25f), 1.f).radius(12.f).padding(12.f, 10.f),
                [&]() { emitTlTxt(ui.plan_control_error, el::Tk::kFontBase, el::Tk::kColorDanger, fs * 0.82f); });
          }

          // 统计脚标：叶任务数 + 分钟级已用时间 + 运行态剩余时间估算 & 24×24 ? 公式提示
          const bool working = (overall.status == "active" && running);
          int64_t obs_ms = working ? ((nowEpochMs() / kMinuteMs) * kMinuteMs) : std::max(tree->created_ms, tree->updated_ms);
          if (!working) {
            for (const auto& t : tree->tasks) {
              if (t.updated_ms > obs_ms) obs_ms = t.updated_ms;
            }
          }
          const int64_t elapsed_ms = (tree->created_ms > 0 && obs_ms > tree->created_ms) ? (obs_ms - tree->created_ms) : 0;
          const std::wstring elapsed_str = formatWholeMinutes(elapsed_ms / kMinuteMs, en);
          std::wstring rem_str;
          if (working) {
            if (overall.progress <= 0.0) {
              rem_str = en ? L"Unknown" : L"未知";
            } else {
              const double rem_ms = static_cast<double>(elapsed_ms) * (1.0 - overall.progress) / overall.progress;
              const int64_t rem_min = std::max<int64_t>(1, static_cast<int64_t>(std::llround(rem_ms / static_cast<double>(kMinuteMs))));
              rem_str = L"≈" + formatWholeMinutes(rem_min, en);
            }
          }

          // 统计脚标支持两端对齐与语义短语折行（对齐原版 .timeline-task-stats 0.78em justify-content: space-between）
          el::ui::Row(
              el::Mod().fillMaxWidth().wrapItems(true).gapSize(12.f)
                  .justifyContent(el::Justify::SpaceBetween).alignItems(el::Align::Center),
              [&]() {
                emitTlTxt(std::to_wstring(leaf_done) + L"/" + std::to_wstring(leaf_total) +
                              (en ? L" tasks done" : L" 项任务已完成"),
                          el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.78f, 400, true, 1);
                el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                  std::wstring timing = (en ? L"Elapsed: " : L"已用时间: ") + elapsed_str;
                  if (working) timing += (en ? L" · Remaining: " : L" · 剩余时间: ") + rem_str;
                  emitTlTxt(timing, el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.78f, 400, true, 1);
                  if (working) {
                    const std::wstring est_tip =
                        (en ? L"Calculated estimate: " : L"公式估算: ") + rem_str + L"\n\n" +
                        (en ? L"A rough estimate at the current pace: elapsed × (1 − progress) ÷ progress. Shown only while the agent is working on this tree."
                            : L"按目前的速度粗略推算：已用时间 ×（1 − 进度）÷ 进度。只在智能体正在处理这棵任务树时显示，仅供参考");
                    renderTimelineHelpIcon(est_tip, pal, 24.f, el::Placement::AboveEnd);
                  }
                });
              });
        });

    // 4) 层级任务树：合并为单个 minHeight 52px 整行 Hover 容器，左侧折叠箭头拦截 PointerDown+PointerUp 防误触
    auto& collapsed_set = ui.collapsed_by_tree[tree->id];
    const el::Color line_col = pal.text_secondary.withAlpha(dark ? 0.36f : 0.28f);

    std::function<void(const std::vector<size_t>&, int)> renderNodes = [&](const std::vector<size_t>& idxs, int depth) {
      for (size_t pos = 0; pos < idxs.size(); ++pos) {
        const size_t idx = idxs[pos];
        const auto& t = tree->tasks[idx];
        const bool is_last = (pos + 1 == idxs.size());
        auto kit = kids_map.find(t.id);
        const bool nested = (kit != kids_map.end() && !kit->second.empty());
        const bool expanded = !collapsed_set.contains(t.id);
        const TimelineNodeMeasure node_m = timelineTaskMeasure(t);
        const std::string& eff_prio = t.effective_priority;

        el::ui::Key(tpHash("tl_tree_node:" + tree->id + ":" + t.id), [&]() {
          auto emitRowAndKids = [&]() {
            el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fillMaxWidth().minSize(0.f, 52.f).padding(4.f, 4.f).gapSize(6.f)
                      .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 12.f, el::Color(0u), 0.f,
                  el::ui::makeClickHandler([on_open_task, tid = tree->id, nid = t.id]() {
                    on_open_task(tid, nid);
                  }),
                  [&]() {
                    // 左侧 20×28 折叠箭头（同时拦截 PointerDown 与 PointerUp 阻止冒泡进入详情）或叶子状态图标
                    if (nested) {
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fixedWidth(20.f).fixedHeight(28.f).alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                          el::Color(0u), pal.bg_subtle, 6.f, el::Color(0u), 0.f,
                          [&ui, &bridge, tid = tree->id, nid = t.id](el::Event& ev) -> bool {
                            if (ev.button == 0 && ev.type == el::EventType::PointerDown) {
                              ev.stop();
                              return true;
                            }
                            if (ev.button == 0 && ev.type == el::EventType::PointerUp) {
                              auto& cs = ui.collapsed_by_tree[tid];
                              if (!cs.erase(nid)) cs.insert(nid);
                              bridge.requestRecompose();
                              ev.stop();
                              return true;
                            }
                            return false;
                          },
                          [&]() {
                            auto cv = std::make_shared<CaretVisual>();
                            cv->color = pal.text_secondary;
                            el::EmitSpec cs;
                            cs.kind = el::ComponentKind::Box;
                            cs.hitTestable = false;
                            cs.transition.mask = el::kTransTransform;
                            cs.transition.durationMs = 160;
                            cs.transition.curve = el::Easing::EaseOut;
                            cs.visual = cv;
                            cs.draw = drawTreeCaret;
                            el::Emit(cs,
                                     el::Mod()
                                         .fixedWidth(14.f)
                                         .fixedHeight(14.f)
                                         .rotate(expanded ? 90.f : 0.f)
                                         .transformOrigin(0.5f, 0.5f),
                                     [&]() {});
                          });
                    } else {
                      el::ui::Box(
                          el::Mod().fixedWidth(20.f).fixedHeight(28.f)
                              .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                          [&]() {
                            const el::Color sc = timelineStatusColor(node_m.status, pal);
                            if (node_m.status == "done") {
                              renderDshIcon(DshIcon::CheckMark, 13.f, pal.success);
                            } else if (node_m.status == "active") {
                              el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f).background(sc));
                            } else {
                              el::ui::Box(el::Mod().fixedWidth(6.f).fixedHeight(6.f).radius(3.f).border(sc, 1.f));
                            }
                          });
                    }

                    // 标题 + 状态标签 + 优先级徽章 + 备注
                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f).clipContent(), [&]() {
                      emitTlTxt(utf::utf8ToWide(t.title), el::Tk::kFontBase, el::Tk::kColorTextPrimary,
                                fs, 400, false, 1, el::Mod().fillMaxWidth());
                      el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center).clipContent(), [&]() {
                        emitTimelineStatusTag(node_m.status, en);

                        if (!eff_prio.empty()) {
                          const el::Color pc = timelinePriorityColor(eff_prio, pal);
                          el::ui::Box(
                              el::Mod().padding(5.f, 1.f).radius(4.f).background(pc.withAlpha(0.12f)),
                              [&]() {
                                const std::wstring prio_w = utf::utf8ToWide(eff_prio);
                                el::FontSpec pf = el::Tok::font(el::Tk::kFontMono);
                                pf.size = 11.f;
                                pf.weight = 500;
                                el::ui::TextProps pp{prio_w, el::Tk::kFontMono,
                                                     eff_prio == "P0" ? el::Tk::kColorDanger
                                                                      : (eff_prio == "P1" ? el::Tk::kColorWarning
                                                                                          : (eff_prio == "P2" ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary))};
                                pp.fontSpec = &pf;
                                el::ui::Text(pp);
                              });
                        }
                        if (!t.note.empty()) {
                          emitTlTxt(utf::utf8ToWide(t.note), el::Tk::kFontBase, el::Tk::kColorTextSecondary,
                                    fs * 0.78f, 400, false, 1, el::Mod().growWeight(1.f));
                        }
                      });
                    });

                    // 行尾 40px 迷你进度条 + minWidth 56px 右对齐百分比（仅概览与 Dock 条流光，任务行保持静谧，且拦截进度条点击防误进详情）
                    renderTimelineProgressBar(node_m, 4.f, snap.progress_decimals, snap.segmented_progress,
                                              false, en, dark, pal, el::Mod().fixedWidth(40.f), true);
                    el::ui::Row(el::Mod().minSize(std::max(56.f, fs * 4.4f), 16.f).justifyContent(el::Justify::End).alignItems(el::Align::Center), [&]() {
                      emitTlTxt(formatTimelineProgressPct(node_m.progress, snap.progress_decimals) + L"%",
                                el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.78f, 400, true, 1);
                    });
                  });

              if (nested) {
                renderAnimatedDisclosure(expanded, [&]() {
                  renderNodes(kit->second, depth + 1);
                });
              }
            });
          };

          if (depth == 0) {
            emitRowAndKids();
          } else {
            auto bv = std::make_shared<TreeBranchVisual>();
            bv->line_col = line_col;
            bv->is_last = is_last;
            el::EmitSpec bs;
            bs.kind = el::ComponentKind::Box;
            bs.layout = el::LayoutKind::Column;
            bs.visual = bv;
            bs.draw = drawTreeBranch;
            el::Emit(bs, el::Mod().fillMaxWidth().padding(23.f, 0.f, 0.f, 0.f), emitRowAndKids);
          }
        });
      }
    };

    renderNodes(root_indices, 0);
  }, el::Mod().fillMaxWidth().gapSize(12.f));
}

}  // namespace

void renderTimelineDashedEmptyBox(const DshPalette& pal, el::Modifier mod, el::Slot content) {
  auto dv = std::make_shared<DashedEmptyVisual>();
  dv->stroke = pal.border_card;
  el::EmitSpec es;
  es.kind = el::ComponentKind::Box;
  es.layout = el::LayoutKind::Column;
  es.visual = dv;
  es.draw = drawDashedBox;
  el::Emit(es, std::move(mod), std::move(content));
}

void renderTimelineDockPanel(IUiHostBridge& bridge,
                             const std::shared_ptr<plugin::TimelineService>& svc,
                             const DshPalette& pal) {
  if (!svc) return;
  const std::string& sid = bridge.activeSessionId();
  const bool en = bridge.isEnglish();
  const float fs = bridge.contentFontSizePx();
  const auto snap = svc->snapshot();
  auto& ui = timelineSessionUiState(sid);

  static const plugin::SessionTimelineView kEmptyView;
  const auto it = snap->by_session.find(sid);
  const plugin::SessionTimelineView& view = (it != snap->by_session.end()) ? it->second : kEmptyView;

  size_t active_report_cnt = 0;
  for (const auto& r : view.reports) {
    if (r.source != "no-activity") ++active_report_cnt;
  }

  auto transfer_st = el::ui::UseState(std::make_shared<TimelineTransferDialogState>()).peek();
  auto main_scroll_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});

  auto& cur_stack = (ui.active_tab == 0) ? ui.detail_stack_tasks : ui.detail_stack_reports;
  const bool in_detail = !cur_stack.empty();

  // 面板统一底色为 pal.bg_canvas（消除与详情粘性底栏的色差）
  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    // 顶部标题与副标题（对齐原版 .timeline-panel-header: 1em 标题 + 0.85em 副文 + 16px 底距）
    el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 16.f, 16.f, 16.f).gapSize(2.f), [&]() {
      emitTlTxt(en ? L"Timeline" : L"时间线", el::Tk::kFontBase, el::Tk::kColorTextPrimary, fs, 600);
      emitTlTxt(en ? L"Task trees and timed reports" : L"任务树与定时报告",
                el::Tk::kFontBase, el::Tk::kColorTextSecondary, fs * 0.85f);
    });

    // 弹簧滑动下划线标签栏 + 原版 5px 圆角灰底计数徽章（含 0 态）
    const std::wstring rep_badge = std::to_wstring(active_report_cnt);
    const std::vector<SlidingTabItem> tabs = {
        {0, en ? L"Task Tree" : L"任务树", {}, false},
        {1, en ? L"Reports" : L"报告", rep_badge, true},
    };
    el::ui::Row(el::Mod().fillMaxWidth().padding(16.f, 0.f).alignItems(el::Align::Center), [&]() {
      renderSlidingUnderlineTabs(tabs, ui.active_tab, pal.accent, 38.f, 20.f, fs,
                                 [&ui, &bridge](int next_tab) {
                                   ui.active_tab = next_tab;
                                   bridge.requestRecompose();
                                 });
    });
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));

    // 二级详情页或主视图内容区
    if (in_detail) {
      const TimelineDetailTarget target = cur_stack.back().target;
      el::ui::Box(el::Mod().fillMaxWidth().growWeight(1.f).clipContent(), [&]() {
        renderTimelineDetailPage(
            bridge, svc, view, *snap, ui, target,
            [&ui, &bridge]() {
              auto& st = (ui.active_tab == 0) ? ui.detail_stack_tasks : ui.detail_stack_reports;
              if (!st.empty()) {
                ui.pending_restore_scroll = st.back().saved_scroll;
                st.pop_back();
              }
              bridge.requestRecompose();
            },
            [&ui, &bridge](const TimelineDetailTarget& next, float saved_scroll) {
              auto& st = (ui.active_tab == 0) ? ui.detail_stack_tasks : ui.detail_stack_reports;
              st.push_back({next, saved_scroll});
              bridge.requestRecompose();
            },
            pal);
      });
    } else {
      el::NodeRef sref = el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().growWeight(1.f), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 20.f, 16.f, 16.f).gapSize(12.f), [&]() {
          if (ui.active_tab == 0) {
            el::ui::Key(tpHash("timeline_tab:tasks"), [&]() {
              renderTaskTreeTab(
                  bridge, svc, view, *snap, ui, transfer_st,
                  [&ui, &bridge, main_scroll_ref](const std::string& tid, const std::string& nid) {
                    const float sc = main_scroll_ref.peek().valid() ? el::nodeScrollOffset(main_scroll_ref.peek()) : 0.f;
                    ui.detail_stack_tasks.push_back({{TimelineDetailTarget::Kind::Task, tid, nid}, sc});
                    bridge.requestRecompose();
                  },
                  pal);
            });
          } else {
            el::ui::Key(tpHash("timeline_tab:schedule"), [&]() {
              renderTimelineScheduleTab(
                  bridge, view, *snap, ui,
                  [&ui, &bridge, main_scroll_ref](const std::string& rid) {
                    const float sc = main_scroll_ref.peek().valid() ? el::nodeScrollOffset(main_scroll_ref.peek()) : 0.f;
                    ui.detail_stack_reports.push_back({{TimelineDetailTarget::Kind::Report, {}, rid}, sc});
                    bridge.requestRecompose();
                  },
                  pal);
            });
          }
          renderTimelineDiscussionHistory(bridge, view, ui, en, pal);
        });
      });
      main_scroll_ref.mutate() = sref;
      if (ui.pending_restore_scroll >= 0.f && sref.valid()) {
        el::setScrollOffset(sref, ui.pending_restore_scroll);
        ui.pending_restore_scroll = -1.f;
      }
    }

    // 导入 / 删除检查点模态框（独立挂载于面板顶层，不阻塞主内容布局）
    renderTimelineTransferDialog(bridge, svc, view, *snap, ui, transfer_st, pal);
  });
}

}  // namespace dsh::ui
