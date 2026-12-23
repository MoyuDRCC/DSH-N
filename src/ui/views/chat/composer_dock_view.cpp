#include "ui/views/chat/composer_prompts_view.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/surface/slot_surface.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

void renderDockLabel(std::wstring_view text, float size, el::TokenId color,
                     int weight = 400, el::TokenId font = el::Tk::kFontBase,
                     bool ellipsis = false, el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  fs.size = size;
  fs.weight = weight;
  el::ui::TextProps tp{text, font, color};
  tp.fontSpec = &fs;
  if (ellipsis) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

// 活跃目标进度栏（对齐原版 GoalBar：隐藏已完成目标，支持行内编辑目标、暂停/恢复与清除操作，并可展开验收条件列表）
void renderComposerGoalBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto& goal_opt = ctrl->activeGoal();
  if (!goal_opt.has_value() || goal_opt->objective.empty() ||
      goal_opt->status == "cancelled" || goal_opt->status == "completed" || goal_opt->status == "complete") {
    return;
  }
  const auto& goal = *goal_opt;

  // 按 session_id + goal.id 隔离 Hook 状态，切会话或换目标时自动复位编辑态与展开态
  const uint64_t goal_key = std::hash<std::string>{}("goal:" + ctrl->activeSessionId() + ":" + goal.id);
  el::ui::Key(goal_key, [&]() {
    auto expanded_st = el::ui::UseState(false);
    auto editing_st = el::ui::UseState(false);
    auto draft_st = el::ui::UseState(std::wstring{});
    int met_cnt = 0;
    for (const auto& c : goal.criteria) {
      if (c.met) ++met_cnt;
    }
    const bool paused = (goal.status == "paused");
    const bool blocked = (goal.status == "blocked");
    const el::Color dot_col = (paused || blocked) ? pal.warning : pal.accent;

    auto isTrimmedEmpty = [](const std::wstring& s) {
      for (wchar_t ch : s) if (!std::iswspace(ch)) return false;
      return true;
    };

    el::ui::Box(el::Mod().fillMaxWidth().padding(12.f, 0.f), [&]() {
      el::ui::Column(
          el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 1.f)
              .radius(14.f).padding(10.f, 6.f).gapSize(6.f),
          [&]() {
            if (editing_st.get()) {
              el::ui::Key(0x60A1u, [&]() {
                const bool empty_draft = isTrimmedEmpty(draft_st.get());
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                  el::ui::InputProps ip;
                  ip.value = draft_st.get();
                  ip.size = el::ControlSize::Sm;
                  ip.borderless = true;
                  ip.transparent = true;
                  ip.focusRing = false;
                  ip.autoFocus = true;
                  ip.placeholder = ctrl->tr(L"输入新的目标描述…", L"Edit goal objective…");
                  ip.onChange = [draft_st](std::wstring v) mutable { draft_st.set(std::move(v)); };
                  ip.onKeyDown = [ctrl, editing_st, draft_st, isTrimmedEmpty](el::Event& ev) mutable {
                    if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEnter && !ev.shift) {
                      if (!isTrimmedEmpty(draft_st.peek())) {
                        ctrl->editActiveGoal(utf::wideToUtf8(draft_st.peek()));
                        editing_st.set(false);
                      }
                      ev.stop();
                      return true;
                    }
                    if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEscape) {
                      editing_st.set(false);
                      ev.stop();
                      return true;
                    }
                    return false;
                  };
                  el::ui::Input(ip, el::Mod().growWeight(1.f));

                  renderDshTooltip(
                      ctrl->tr(L"保存目标", L"Save"),
                      el::Placement::AboveCenter,
                      [&]() {
                        el::ui::Box(el::Mod().opacity(empty_draft ? 0.4f : 1.f), [&]() {
                          renderSmallIconBtn(
                              24.f, [&]() { renderVecIcon(L"check", 12.f, pal.accent); },
                              [ctrl, editing_st, draft_st, isTrimmedEmpty]() mutable {
                                if (!isTrimmedEmpty(draft_st.peek())) {
                                  ctrl->editActiveGoal(utf::wideToUtf8(draft_st.peek()));
                                  editing_st.set(false);
                                }
                              },
                              false, 5.f);
                        });
                      },
                      {}, 350);

                  renderDshTooltip(
                      ctrl->tr(L"取消编辑", L"Cancel"),
                      el::Placement::AboveCenter,
                      [&]() {
                        renderSmallIconBtn(
                            24.f, [&]() { renderVecIcon(L"close", 11.f, pal.text_tertiary); },
                            [editing_st]() mutable { editing_st.set(false); }, false, 5.f);
                      },
                      {}, 350);
                });
              });
              return;
            }

            el::ui::Key(0x60A2u, [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(24.f).gapSize(4.f).alignItems(el::Align::Center), [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().growWeight(1.f).fixedHeight(24.f).padding(4.f, 0.f).gapSize(8.f)
                      .alignItems(el::Align::Center)
                      .cursorShape(goal.criteria.empty() ? el::CursorShape::Arrow : el::CursorShape::Hand),
                  el::Color(0u), goal.criteria.empty() ? el::Color(0u) : pal.bg_hover, 6.f, el::Color(0u), 0.f,
                  [expanded_st, has_crit = !goal.criteria.empty()](el::Event& ev) mutable {
                    if (!has_crit || ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                    expanded_st.set(!expanded_st.peek());
                    ev.stop();
                    return true;
                  },
                  [&]() {
                    renderStatusPulseDot(6.f, dot_col, !paused && !blocked && ctrl->isAgentRunning());
                    const std::wstring_view phase_lbl =
                        blocked ? ctrl->tr(L"目标（受阻）", L"Goal (blocked)")
                                : (paused ? ctrl->tr(L"目标（已暂停）", L"Goal (paused)")
                                          : ctrl->tr(L"目标", L"Goal"));
                    renderDockLabel(phase_lbl, 11.5f, (paused || blocked) ? el::Tk::kColorWarning : el::Tk::kColorPrimary, 600);
                    renderDockLabel(utf::utf8ToWide(goal.objective), 12.f, el::Tk::kColorTextPrimary, 500,
                                    el::Tk::kFontBase, true, el::Mod().growWeight(1.f));
                    std::wstring stat;
                    if (!goal.criteria.empty()) {
                      stat = std::to_wstring(met_cnt) + L"/" + std::to_wstring(goal.criteria.size());
                    }
                    if (goal.max_rounds > 0) {
                      if (!stat.empty()) stat += L" · ";
                      stat += std::to_wstring(goal.rounds_used) + L"/" + std::to_wstring(goal.max_rounds);
                    }
                    if (!stat.empty()) {
                      renderDockLabel(stat, 11.f, el::Tk::kColorTextPlaceholder, 400, el::Tk::kFontMono);
                    }
                    if (!goal.criteria.empty()) {
                      renderAnimatedChevron(expanded_st.get(), 11.f, pal.text_muted);
                    }
                  });

              renderDshTooltip(
                  ctrl->tr(L"编辑目标", L"Edit goal"),
                  el::Placement::AboveCenter,
                  [&]() {
                    renderSmallIconBtn(
                        22.f, [&]() { renderDshIcon(DshIcon::EditPen, 12.f, pal.text_tertiary); },
                        [editing_st, draft_st, obj = utf::utf8ToWide(goal.objective)]() mutable {
                          draft_st.set(obj);
                          editing_st.set(true);
                        },
                        false, 5.f);
                  },
                  {}, 350);

              renderDshTooltip(
                  ctrl->tr(L"清除目标", L"Clear goal"),
                  el::Placement::AboveCenter,
                  [&]() {
                    renderSmallIconBtn(
                        22.f, [&]() { renderDshIcon(DshIcon::Trash, 12.f, pal.text_tertiary); },
                        [ctrl]() { ctrl->clearActiveGoal(); }, false, 5.f);
                  },
                  {}, 350);

              renderDshTooltip(
                  paused ? ctrl->tr(L"恢复目标", L"Resume goal") : ctrl->tr(L"暂停目标", L"Pause goal"),
                  el::Placement::AboveCenter,
                  [&]() {
                    renderSmallIconBtn(
                        22.f,
                        [&]() {
                          if (paused) {
                            renderDshIcon(DshIcon::TriangleRight, 11.f, pal.text_tertiary);
                          } else {
                            el::ui::Row(el::Mod().gapSize(2.5f).alignItems(el::Align::Center), [&]() {
                              el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(9.5f).radius(1.f).background(pal.text_tertiary));
                              el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(9.5f).radius(1.f).background(pal.text_tertiary));
                            });
                          }
                        },
                        [ctrl, paused]() { ctrl->setActiveGoalPaused(!paused); }, false, 5.f);
                  },
                  {}, 350);
            });

            if (!goal.criteria.empty()) {
              renderAnimatedDisclosure(expanded_st.get(), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth().padding(4.f, 2.f).gapSize(4.f), [&]() {
                  for (const auto& c : goal.criteria) {
                    el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                      if (c.met) {
                        el::ui::Box(
                            el::Mod().fixedWidth(13.f).fixedHeight(13.f).radius(999.f).background(pal.success)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                            [&]() { renderVecIcon(L"check", 8.5f, el::Color(0xFFFFFFFFu)); });
                      } else {
                        el::ui::Box(el::Mod().fixedWidth(12.f).fixedHeight(12.f).radius(999.f).border(pal.border_card, 1.5f));
                      }
                      renderDockLabel(utf::utf8ToWide(c.description), 12.f,
                                      c.met ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextSecondary,
                                      400, el::Tk::kFontBase, true, el::Mod().growWeight(1.f));
                    });
                  }
                });
              });
            }
            });
          });
    });
  });
}

// 附着式排队托盘外框绘制：上圆下平（16px 顶部圆角、底部直角）、无底边框、毛玻璃菜单底色，并向下微延 3px 贴合输入框卡片
struct QueueDockPanelVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  float radius = 16.f;
  float blur_sigma = 16.f;
  float tuck_px = 3.f;
};

void drawQueueDockPanel(const void* raw, el::Canvas& c) {
  const auto& v = *static_cast<const QueueDockPanelVisual*>(raw);
  const el::Rect ext{v.bounds.x, v.bounds.y, v.bounds.w, v.bounds.h + v.tuck_px};
  const el::Corners radii{v.radius, v.radius, 0.f, 0.f};
  c.pushRoundRectClip(ext, radii);
  if (v.blur_sigma > 0.5f) {
    c.fillBackdropBlur(ext, v.radius, v.blur_sigma, 1.5f, v.bg);
  } else {
    c.fillRoundRect(ext, radii, v.bg);
  }
  c.popClip();

  // 仅绘制左、顶、右三条 0.5px 发丝描边（底边被 ext 裁剪，由下方输入框卡片顶边自然封口）
  c.pushClip(ext);
  c.strokeRoundRect(el::Rect{ext.x, ext.y, ext.w, ext.h + 2.f}, radii, v.border, 0.5f);
  c.popClip();
}

// 折叠多行与连续空白为单空格并去除首尾空白（对齐原版 QueueDock QUEUE_TEXT_FACTS）
std::wstring collapseQueuePreviewText(std::wstring_view raw) {
  std::wstring out;
  out.reserve(raw.size());
  bool prev_ws = true;
  for (wchar_t ch : raw) {
    if (std::iswspace(static_cast<wint_t>(ch)) != 0) {
      if (!prev_ws) {
        out.push_back(L' ');
        prev_ws = true;
      }
    } else {
      out.push_back(ch);
      prev_ws = false;
    }
  }
  while (!out.empty() && out.back() == L' ') out.pop_back();
  return out;
}

std::wstring formatQueueFileSize(int64_t bytes) {
  if (bytes <= 0) return {};
  wchar_t buf[32]{};
  if (bytes < 1024) {
    std::swprintf(buf, 32, L"%lld B", static_cast<long long>(bytes));
  } else if (bytes < 1024 * 1024) {
    std::swprintf(buf, 32, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
  } else {
    std::swprintf(buf, 32, L"%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
  }
  return buf;
}

// QueueDock 28×28 圆形图标按钮（支持禁用置灰与悬停提示，对齐原版 .action）
void renderQueueActionBtn(const DshPalette& pal,
                          std::wstring_view tooltip,
                          bool disabled,
                          el::Slot icon_slot,
                          std::function<void()> on_click) {
  renderDshTooltip(
      tooltip,
      el::Placement::BelowCenter,
      [&]() {
        el::ui::Box(el::Mod().opacity(disabled ? 0.45f : 1.f), [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center)
                  .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
              el::Color(0u), disabled ? el::Color(0u) : pal.bg_hover, 999.f, el::Color(0u), 0.f,
              [disabled, cb = std::move(on_click)](el::Event& ev) {
                if (disabled || ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                if (cb) cb();
                ev.stop();
                return true;
              },
              std::move(icon_slot));
        });
      },
      {}, 500);
}

}  // namespace

// 输入框上方附着式排队托盘（严格对齐原版 QueueDock：上圆下平毛玻璃抽屉、整行折叠头栏、透明分割线行、左附件含大小、28px 圆形 [编辑][删除][插话] 中性灰按钮、空闲禁用插话、多行行内编辑）
void renderComposerQueueDock(const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             std::string_view session_id,
                             float inset_x,
                             bool bottom_tuck,
                             const std::vector<AppController::QueuedPromptItem>* preloaded_items) {
  const std::string sid = session_id.empty() ? ctrl->activeSessionId() : std::string(session_id);
  const bool is_active = (sid == ctrl->activeSessionId());
  std::vector<AppController::QueuedPromptItem> owned_items;
  const std::vector<AppController::QueuedPromptItem>* src_items = preloaded_items;
  if (!src_items) {
    if (is_active) {
      src_items = &ctrl->queuedPrompts();
    } else {
      owned_items = ctrl->queuedPromptsForSession(sid);
      src_items = &owned_items;
    }
  }
  std::vector<const AppController::QueuedPromptItem*> items;
  items.reserve(src_items->size());
  for (const auto& q : *src_items) {
    if (!q.steering) items.push_back(&q);
  }

  const bool running = is_active ? ctrl->isAgentRunning() : ctrl->isSessionActivelyExecuting(sid);
  const bool queue_mutable = !ctrl->isReadOnlySubagentSession(sid);
  const uint64_t qd_key = std::hash<std::string>{}("qdock:" + sid);
  el::ui::Key(qd_key, [&]() {
    auto collapsed_st = el::ui::UseState(true);
    auto editing_id = el::ui::UseState(std::string{});
    auto editing_text = el::ui::UseState(std::wstring{});
    auto editing_orig = el::ui::UseState(std::wstring{});

    // 队列清空时自动复位折叠态，避免下次仅新增多条时沿用旧展开态
    if (items.empty() && !collapsed_st.peek()) {
      collapsed_st.mutate() = true;
    }

    // 若正在行内编辑的排队项在保存前离开队列（被 Agent 认领、插话或删除），将已改动的未保存文本追加到对应会话草稿
    if (!editing_id.peek().empty()) {
      const std::string& eid = editing_id.peek();
      const bool still_present = queue_mutable && std::any_of(
          items.begin(), items.end(), [&](const auto* p) { return p->id == eid; });
      if (!still_present) {
        std::wstring unsaved = editing_text.peek();
        const std::wstring orig = editing_orig.peek();
        editing_id.mutate().clear();
        editing_text.mutate().clear();
        editing_orig.mutate().clear();
        const bool has_non_ws = std::any_of(unsaved.begin(), unsaved.end(),
                                            [](wchar_t ch) { return !std::iswspace(ch); });
        if (queue_mutable && has_non_ws && unsaved != orig) {
          el::postDelayed(0.0, [ctrl, sid, unsaved = std::move(unsaved)]() mutable {
            ctrl->preserveUnsavedQueuedEditToComposer(sid, std::move(unsaved));
          });
        }
      }
    }

    if (items.empty()) return;

    const bool interaction_active = queue_mutable && !editing_id.get().empty();
    const bool expanded = !collapsed_st.get() || interaction_active;
    const bool list_visible = (items.size() == 1) || expanded;

    auto panel_vis = std::make_shared<QueueDockPanelVisual>();
    const el::TokenId surface_tok = el::Theme::current().find("menu.surface.fill");
    const el::TokenId blur_tok = el::Theme::current().find("menu.backdrop.blur");
    panel_vis->bg = (surface_tok != el::kInvalidToken) ? el::Tok::color(surface_tok) : pal.bg_surface;
    panel_vis->border = pal.border_l1;
    panel_vis->radius = 16.f;
    panel_vis->blur_sigma = (blur_tok != el::kInvalidToken) ? el::Tok::number(blur_tok) : 16.f;
    panel_vis->tuck_px = bottom_tuck ? 3.f : 0.f;

    el::EmitSpec panel_spec;
    panel_spec.kind = el::ComponentKind::Box;
    panel_spec.layout = el::LayoutKind::Column;
    panel_spec.visual = panel_vis;
    panel_spec.draw = drawQueueDockPanel;

    el::ui::Box(el::Mod().fillMaxWidth().padding(inset_x, 0.f, inset_x, 0.f), [&]() {
      el::Emit(panel_spec, el::Mod().fillMaxWidth().padding(0.f, 2.f), [&]() {
        if (items.size() > 1) {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fillMaxWidth().fixedHeight(36.f).padding(12.f, 4.f).gapSize(10.f)
                  .alignItems(el::Align::Center)
                  .cursorShape(interaction_active ? el::CursorShape::Arrow : el::CursorShape::Hand),
              el::Color(0u), interaction_active ? el::Color(0u) : pal.bg_hover, 12.f, el::Color(0u), 0.f,
              [collapsed_st, interaction_active](el::Event& ev) mutable {
                if (interaction_active || ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                collapsed_st.set(!collapsed_st.peek());
                ev.stop();
                return true;
              },
              [&]() {
                renderDshIcon(DshIcon::QueueChat, 14.f, pal.text_tertiary);
                const std::wstring count_lbl =
                    ctrl->isEnglish()
                        ? (std::to_wstring(items.size()) + L" queued messages")
                        : (std::to_wstring(items.size()) + L" 条排队消息");
                renderDockLabel(count_lbl, 13.f, el::Tk::kColorTextPrimary, 500,
                                el::Tk::kFontBase, true, el::Mod().growWeight(1.f));
                renderSpringChevron(!expanded, 14.f, pal.text_tertiary, false);
              });
        }

        renderAnimatedDisclosure(list_visible, [&]() {
          el::ui::Scroll(
              el::ui::ScrollProps{},
              el::Mod().fillMaxWidth().maxSize(10000.f, 180.f),
              [&]() {
                el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                  for (size_t idx = 0; idx < items.size(); ++idx) {
                    const auto& q = *items[idx];
                    const bool is_editing = queue_mutable && (editing_id.get() == q.id);
                    const uint64_t row_key = std::hash<std::string>{}("qd:" + q.id);
                    el::ui::Key(row_key, [&]() {
                      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                        if (idx > 0) {
                          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
                        }
                        el::ui::Row(
                            el::Mod().fillMaxWidth().minSize(0.f, 36.f).padding(12.f, 4.f, 5.f, 4.f)
                                .gapSize(10.f).alignItems(el::Align::Center),
                            [&]() {
                              // 仅 1 条时无多条计数头栏，由该行自身承载左侧队列图标
                              if (items.size() == 1) {
                                renderDshIcon(DshIcon::QueueChat, 14.f, pal.text_tertiary);
                              }

                              if (is_editing) {
                                el::ui::Key(0x90E1u, [&]() {
                                  auto isBlankW = [](const std::wstring& s) {
                                    for (wchar_t ch : s) if (!std::iswspace(ch)) return false;
                                    return true;
                                  };
                                  const bool blank = isBlankW(editing_text.get());
                                  auto doSave = [ctrl, sid, id = q.id, editing_id, editing_text, editing_orig,
                                                 isBlankW]() mutable {
                                    if (isBlankW(editing_text.peek())) return;
                                    const std::wstring next_txt = editing_text.peek();
                                    editing_id.set({});
                                    editing_text.set({});
                                    editing_orig.set({});
                                    (void)ctrl->editQueuedPromptForSession(sid, id, next_txt);
                                  };

                                  el::ui::InputProps ip;
                                  ip.value = editing_text.get();
                                  ip.size = el::ControlSize::Sm;
                                  ip.multiline = true;
                                  ip.autosize = true;
                                  ip.minLines = 1;
                                  ip.maxLines = 6;
                                  ip.minHeight = 28.f;
                                  ip.fontSize = 13.f;
                                  ip.lineHeight = 20.f;
                                  ip.autoFocus = true;
                                  ip.onChange = [editing_text](std::wstring v) mutable {
                                    editing_text.set(std::move(v));
                                  };
                                  ip.onKeyDown = [doSave, editing_id, editing_text, editing_orig](el::Event& ev) mutable {
                                    if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEnter &&
                                        !ev.shift && !ev.ctrl && !ev.alt) {
                                      doSave();
                                      ev.stop();
                                      return true;
                                    }
                                    if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEscape) {
                                      editing_id.set({});
                                      editing_text.set({});
                                      editing_orig.set({});
                                      ev.stop();
                                      return true;
                                    }
                                    return false;
                                  };
                                  el::ui::Input(ip, el::Mod().growWeight(1.f));

                                  el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                                    renderQueueActionBtn(
                                        pal,
                                        ctrl->tr(L"保存排队消息", L"Save queued message"),
                                        blank,
                                        [&]() { renderVecIcon(L"check", 14.f, pal.text_tertiary); },
                                        doSave);
                                    renderQueueActionBtn(
                                        pal,
                                        ctrl->tr(L"取消编辑", L"Cancel edit"),
                                        false,
                                        [&]() { renderVecIcon(L"close", 14.f, pal.text_tertiary); },
                                        [editing_id, editing_text, editing_orig]() mutable {
                                          editing_id.set({});
                                          editing_text.set({});
                                          editing_orig.set({});
                                        });
                                  });
                                });
                              } else {
                                el::ui::Key(0x90E2u, [&]() {
                                  // 图片缩略图与文件胶囊统一置于文本左侧，限制总宽避免挤压预览与右侧操作按钮（对齐原版 max-width: 55%）
                                  if (!q.attachment_metas.empty()) {
                                    const float max_att_w = (inset_x < 12.f) ? 180.f : 360.f;
                                    el::ui::Row(
                                        el::Mod().maxSize(max_att_w, 28.f).gapSize(4.f)
                                            .alignItems(el::Align::Center).clipContent(),
                                        [&]() {
                                          int shown = 0;
                                          for (const auto& meta : q.attachment_metas) {
                                            if (meta.is_image) {
                                              if (!meta.local_path.empty()) {
                                                el::ui::ImageProps ip;
                                                ip.src = meta.local_path;
                                                ip.fit = el::ui::ImageFit::Cover;
                                                el::ui::Image(
                                                    ip,
                                                    el::Mod().fixedWidth(24.f).fixedHeight(24.f).radius(4.f)
                                                        .border(pal.border_l1, 0.5f).background(pal.bg_canvas));
                                              } else {
                                                el::ui::Box(
                                                    el::Mod().fixedWidth(24.f).fixedHeight(24.f).radius(4.f)
                                                        .border(pal.border_l1, 0.5f).background(pal.bg_canvas));
                                              }
                                            } else {
                                              const std::wstring fname =
                                                  meta.name.empty() ? std::wstring(ctrl->tr(L"文件", L"File")) : meta.name;
                                              const std::wstring fsize = formatQueueFileSize(meta.bytes);
                                              el::ui::Row(
                                                  el::Mod().fixedHeight(24.f).padding(6.f, 0.f).gapSize(4.f)
                                                      .background(pal.bg_canvas).border(pal.border_l1, 0.5f)
                                                      .radius(8.f).alignItems(el::Align::Center),
                                                  [&]() {
                                                    renderFileTypeBadge(fname, 16.f);
                                                    renderDockLabel(fname, 13.f, el::Tk::kColorTextSecondary, 400,
                                                                    el::Tk::kFontBase, true,
                                                                    el::Mod().maxSize(120.f, 20.f));
                                                    if (!fsize.empty()) {
                                                      renderDockLabel(fsize, 10.f, el::Tk::kColorTextPlaceholder, 400,
                                                                      el::Tk::kFontBase, false);
                                                    }
                                                  });
                                            }
                                            if (++shown >= 4) break;
                                          }
                                        });
                                  }

                                  const std::wstring preview = collapseQueuePreviewText(q.text);
                                  renderDockLabel(preview, 13.f, el::Tk::kColorTextSecondary, 400,
                                                  el::Tk::kFontBase, true, el::Mod().growWeight(1.f));

                                  if (queue_mutable) {
                                    const bool can_edit = !q.has_non_text && q.attachment_metas.empty() && q.attachments.empty();
                                    el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                                      // 1) 编辑排队消息（含附件时保留禁用占位与提示）
                                      renderQueueActionBtn(
                                          pal,
                                          can_edit ? ctrl->tr(L"编辑排队消息", L"Edit queued message")
                                                   : ctrl->tr(L"包含非文本内容，暂不支持编辑",
                                                              L"Cannot edit messages with attachments"),
                                          !can_edit,
                                          [&]() { renderDshIcon(DshIcon::EditPen, 14.f, pal.text_tertiary); },
                                          [id = q.id, txt = q.text, editing_id, editing_text, editing_orig]() mutable {
                                            editing_id.set(id);
                                            editing_text.set(txt);
                                            editing_orig.set(txt);
                                          });

                                      // 2) 删除排队消息
                                      renderQueueActionBtn(
                                          pal,
                                          ctrl->tr(L"删除排队消息", L"Remove queued message"),
                                          false,
                                          [&]() { renderDshIcon(DshIcon::Trash, 14.f, pal.text_tertiary); },
                                          [ctrl, sid, id = q.id]() {
                                            (void)ctrl->removeQueuedPromptForSession(sid, id);
                                          });

                                      // 3) 插话发送（仅运行中可用，空闲态禁用并提示）
                                      renderQueueActionBtn(
                                          pal,
                                          running ? ctrl->tr(L"插话发送", L"Steer")
                                                  : ctrl->tr(L"仅运行中可插话发送", L"Only available while running"),
                                          !running,
                                          [&]() { renderDshIcon(DshIcon::ArrowUp, 14.f, pal.text_tertiary); },
                                          [ctrl, sid, id = q.id]() {
                                            ctrl->steerQueuedPromptForSession(sid, id);
                                          });
                                    });
                                  }
                                });
                              }
                            });
                      });
                    });
                  }
                });
              });
        });
      });
    });
  });
}

void renderComposerTodoBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  renderComposerGoalBar(ctrl, pal);
  ctrl->uiPluginHost().renderComposerTopDockSlot(pal);
  // React 座位 conversation.composer.dock：composer 上方 dock 的插件组件（无条目时不占位）
  if (ctrl->uiPluginHost().seatHasEntries("conversation.composer.dock")) {
    if (auto seat = ctrl->uiPluginHost().seatSurface("conversation.composer.dock")) {
      seat->bindToCurrentWindow();
      el::ui::Key(0x53454344u, [seat]() {
        el::ui::NativeWebViewProps wp;
        wp.controller = seat->controller();
        wp.visible = true;
        wp.showToolbar = false;
        wp.devTools = true;
        wp.airspaceAutoHide = true;
        el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().fixedHeight(48.f));
      });
    }
  }
  // React 座位 conversation.input.dock：输入条 dock 的插件组件（rc.4 的 todo/queue/goal 等），无条目时不占位
  if (ctrl->uiPluginHost().seatHasEntries("conversation.input.dock")) {
    if (auto seat = ctrl->uiPluginHost().seatSurface("conversation.input.dock")) {
      seat->bindToCurrentWindow();
      el::ui::Key(0x53434944u, [seat]() {
        el::ui::NativeWebViewProps wp;
        wp.controller = seat->controller();
        wp.visible = true;
        wp.showToolbar = false;
        wp.devTools = true;
        wp.airspaceAutoHide = true;
        el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().fixedHeight(44.f));
      });
    }
  }
  const auto& todos = ctrl->activeTodos();
  if (todos.empty()) return;

  el::ui::Key(0xD554u, [&]() {
    auto expanded_st = el::ui::UseState(false);

    int done_cnt = 0;
    int prog_cnt = 0;
    int pend_cnt = 0;
    for (const auto& td : todos) {
      if (td.status == L"completed") ++done_cnt;
      else if (td.status == L"in_progress") ++prog_cnt;
      else ++pend_cnt;
    }

    std::wstring summary = ctrl->isEnglish() ? L"Tasks" : L"任务";
    if (done_cnt > 0) summary += L" · " + std::to_wstring(done_cnt) + (ctrl->isEnglish() ? L" done" : L" 已完成");
    if (prog_cnt > 0) summary += L" · " + std::to_wstring(prog_cnt) + (ctrl->isEnglish() ? L" active" : L" 进行中");
    if (pend_cnt > 0) summary += L" · " + std::to_wstring(pend_cnt) + (ctrl->isEnglish() ? L" pending" : L" 待处理");

    el::ui::Box(el::Mod().fillMaxWidth().padding(12.f, 0.f), [&]() {
      el::ui::Column(
          el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 1.f)
              .radius(14.f).padding(10.f, 6.f).gapSize(6.f),
          [&]() {
            renderHoverSurface(
                el::LayoutKind::Row,
                el::Mod().fillMaxWidth().fixedHeight(24.f).padding(4.f, 0.f).gapSize(8.f)
                    .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                [expanded_st](el::Event& ev) mutable {
                  if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                  expanded_st.set(!expanded_st.peek());
                  ev.stop();
                  return true;
                },
                [&]() {
                  renderDshIcon(DshIcon::CheckMark, 13.f, prog_cnt > 0 ? pal.accent : pal.success);
                  renderDockLabel(summary, 12.f, el::Tk::kColorTextSecondary, 500, el::Tk::kFontBase, false, el::Mod().growWeight(1.f));
                  // 对齐原版 TodoPanel：折叠态朝上，展开态朝下
                  renderSpringChevron(!expanded_st.get(), 11.f, pal.text_muted, false);
                });

            renderAnimatedDisclosure(
                expanded_st.get(),
                [&]() {
                  el::ui::Scroll(
                      el::ui::ScrollProps{},
                      el::Mod().fillMaxWidth().maxSize(10000.f, 148.f),
                      [&]() {
                        el::ui::Column(el::Mod().fillMaxWidth().padding(4.f, 2.f).gapSize(5.f), [&]() {
                          for (const auto& td : todos) {
                            const bool done = (td.status == L"completed");
                            const bool in_prog = (td.status == L"in_progress");
                            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                              if (done) {
                                el::ui::Box(
                                    el::Mod().fixedWidth(13.f).fixedHeight(13.f).radius(999.f).background(pal.success)
                                        .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                    [&]() { renderVecIcon(L"check", 8.5f, el::Color(0xFFFFFFFFu)); });
                              } else if (in_prog) {
                                renderStatusPulseDot(7.f, pal.accent, true);
                              } else {
                                el::ui::Box(el::Mod().fixedWidth(12.f).fixedHeight(12.f).radius(999.f).border(pal.border_card, 1.5f));
                              }
                              renderDockLabel(td.content, 12.5f,
                                              done ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary,
                                              in_prog ? 500 : 400, el::Tk::kFontBase, true, el::Mod().growWeight(1.f));
                            });
                          }
                        });
                      });
                });
          });
    });
  });
}

void renderComposerTriggerRow(const el::ui::MentionItem& item,
                              bool active,
                              const DshPalette& pal) {
  (void)active;
  const el::Color icon_col = pal.text_secondary;
  auto emitIconBox = [](el::Slot content) {
    el::ui::Box(el::Mod().fixedWidth(14.f).fixedHeight(14.f)
                    .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                std::move(content));
  };
  // 1) 左侧 14px 图标（仅内置指令与 @ 引用项显示，技能项按原版无图标）
  if (!item.icon.empty()) {
    DshIcon ic = DshIcon::TerminalPrompt;
    if (item.icon == L"paperclip") ic = DshIcon::Paperclip;
    else if (item.icon == L"goal") ic = DshIcon::GoalTarget;
    else if (item.icon == L"plan") ic = DshIcon::PlanOutline;
    else if (item.icon == L"feedback") ic = DshIcon::PaperPlane;
    else if (item.icon == L"compact") ic = DshIcon::CompactCircle;
    else if (item.icon == L"permission") ic = DshIcon::PermFullAccess;
    else if (item.icon == L"model") ic = DshIcon::DatabaseModels;
    else if (item.icon == L"export") ic = DshIcon::DownloadTray;
    else if (item.icon == L"puzzle") ic = DshIcon::Puzzle;
    emitIconBox([&]() { renderDshIcon(ic, 14.f, icon_col); });
  } else if (item.key.starts_with(L"dir:")) {
    emitIconBox([&]() { renderDshIcon(DshIcon::FolderClosed, 14.f, icon_col); });
  } else if (item.key.starts_with(L"file:")) {
    emitIconBox([&]() { renderFileTreeIcon(item.label, 14.f); });
  } else if (item.key.starts_with(L"sess:")) {
    emitIconBox([&]() { renderDshIcon(DshIcon::QueueChat, 14.f, icon_col); });
  }

  // 2) 主标题（13px/20px 主色，高亮态保持主色不变蓝；实测锁定宽度防被右侧描述挤压）
  el::FontSpec name_f = el::Tok::font(el::Tk::kFontBase);
  name_f.size = 13.f;
  name_f.weight = 400;
  name_f.lineHeight = 20.f;
  const float name_w = std::min(240.f, std::ceil(el::shaper().measure(item.label, name_f, el::kInfinity, false).width) + 2.f);
  el::ui::TextProps name_tp{item.label, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
  name_tp.fontSpec = &name_f;
  name_tp.maxLines = 1;
  name_tp.ellipsis = true;
  el::ui::Text(name_tp, el::Mod().fixedWidth(name_w));

  // 3) 英文命令别名（本地化主标题与英文名不同时展示在标题右侧，12px/18px 三级灰）
  if (!item.alias.empty()) {
    el::FontSpec alias_f = el::Tok::font(el::Tk::kFontBase);
    alias_f.size = 12.f;
    alias_f.weight = 400;
    alias_f.lineHeight = 18.f;
    const float alias_w = std::min(120.f, std::ceil(el::shaper().measure(item.alias, alias_f, el::kInfinity, false).width) + 2.f);
    el::ui::TextProps alias_tp{item.alias, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
    alias_tp.fontSpec = &alias_f;
    alias_tp.maxLines = 1;
    alias_tp.ellipsis = true;
    el::ui::Text(alias_tp, el::Mod().fixedWidth(alias_w));
  }

  // 4) 右对齐说明文本（@ 目录项附加 Tab 钻取提示芯片）
  if (item.key.starts_with(L"dir:")) {
    el::ui::Box(el::Mod().growWeight(1.f));
    el::ui::Row(
        el::Mod().fixedHeight(18.f).padding(6.f, 0.f).gapSize(3.f)
            .background(pal.bg_subtle).border(pal.border_hairline, 0.5f).radius(5.f)
            .alignItems(el::Align::Center),
        [&]() {
          el::FontSpec tf = el::Tok::font(el::Tk::kFontMono);
          tf.size = 10.5f;
          el::ui::TextProps tp{L"Tab", el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
          tp.fontSpec = &tf;
          el::ui::Text(tp);
          renderDshIcon(DshIcon::ChevronRight, 10.f, pal.text_muted);
        });
  } else if (!item.description.empty()) {
    el::FontSpec desc_f = el::Tok::font(el::Tk::kFontBase);
    desc_f.size = 12.f;
    desc_f.weight = 400;
    desc_f.lineHeight = 18.f;
    el::ui::TextProps desc_tp{item.description, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
    desc_tp.fontSpec = &desc_f;
    desc_tp.align = el::Align::End;
    desc_tp.maxLines = 1;
    desc_tp.ellipsis = true;
    el::ui::Text(desc_tp, el::Mod().growWeight(1.f));
  }
}

namespace {

int popupFuzzyScore(std::wstring_view hay, std::wstring_view ndl) {
  if (ndl.empty()) return 100;
  auto eq = [](wchar_t a, wchar_t b) { return std::towlower(a) == std::towlower(b); };
  auto it = std::search(hay.begin(), hay.end(), ndl.begin(), ndl.end(), eq);
  if (it != hay.end()) {
    return (it == hay.begin()) ? 900 : 600;
  }
  size_t qi = 0;
  for (size_t hi = 0; hi < hay.size() && qi < ndl.size(); ++hi) {
    if (eq(hay[hi], ndl[qi])) ++qi;
  }
  return (qi == ndl.size()) ? 240 : -1;
}

}  // namespace

void renderComposerCommandPopup(const std::shared_ptr<AppController>& ctrl,
                                const DshPalette& pal,
                                el::NodeRef card_anchor,
                                std::function<void()> on_focus_composer,
                                std::string_view anchor_session_id,
                                bool anchor_is_main) {
  const uint64_t popup_key =
      anchor_is_main ? 0xD590u : (std::hash<std::string>{}(std::string(anchor_session_id)) ^ 0xD591u);
  el::ui::Key(popup_key, [&]() {
  const ComposerCommandPopup kind = ctrl->composerCommandPopup();
  const bool matches_anchor =
      (kind != ComposerCommandPopup::None) &&
      (anchor_is_main
           ? ctrl->isComposerCommandPopupMain()
           : (!ctrl->isComposerCommandPopupMain() && ctrl->composerCommandPopupTargetSid() == anchor_session_id));
  auto seen_kind = el::ui::UseState<int>(0);
  auto seen_switch = el::ui::UseState<uint64_t>(0u);
  auto query_st = el::ui::UseState<std::wstring>(std::wstring{});
  auto active_st = el::ui::UseState<int>(0);
  auto scroll_st = el::ui::UseState<float>(0.f);
  auto confirm_perm = el::ui::UseState<std::string>(std::string{});
  auto confirm_ack = el::ui::UseState<bool>(false);

  // 主区切换会话时自动关闭主区残留浮层（不影响 Dock 浮层）
  if (anchor_is_main && seen_switch.peek() != ctrl->sessionSwitchSeq()) {
    seen_switch.mutate() = ctrl->sessionSwitchSeq();
    if (matches_anchor) {
      ctrl->closeComposerCommandPopup(false);
      return;
    }
  }
  if (!matches_anchor) {
    if (seen_kind.peek() != 0) {
      seen_kind.mutate() = 0;
      query_st.mutate().clear();
      active_st.mutate() = 0;
      scroll_st.mutate() = 0.f;
      confirm_perm.mutate().clear();
      confirm_ack.mutate() = false;
    }
    return;
  }

  // 首次打开或切换浮层类型时先清空旧检索词，避免首帧被上一次筛选词污染
  const bool just_opened = (seen_kind.peek() != static_cast<int>(kind));
  if (just_opened) {
    seen_kind.mutate() = static_cast<int>(kind);
    query_st.mutate().clear();
    scroll_st.mutate() = 0.f;
    confirm_perm.mutate().clear();
    confirm_ack.mutate() = false;
  }

  struct PopupOption {
    std::string id;
    std::string provider_id;
    std::wstring group_label;
    std::wstring label;
    std::wstring badge;
    std::wstring detail;
    bool is_current = false;
    bool risky = false;
    bool needs_ack = false;
  };

  const std::string target_sid = anchor_is_main ? ctrl->activeSessionId() : std::string(anchor_session_id);
  const bool en = ctrl->isEnglish();
  const std::wstring q = query_st.get();
  std::vector<PopupOption> rows;
  if (kind == ComposerCommandPopup::Model) {
    const auto cur_sel = ctrl->modelSelectionForSession(target_sid);
    const std::string& cur_p = cur_sel.provider;
    const std::string& cur_m = cur_sel.model;
    for (const auto& g : ctrl->modelProviderGroups()) {
      // 区分账号登录渠道与官方 API 渠道，避免同显示名混成一组
      const std::wstring grp_lbl =
          (g.provider_id == "deepseek-account")
              ? std::wstring(ctrl->tr(L"DeepSeek 账号", L"DeepSeek Account"))
              : g.provider_name;
      for (const auto& m : g.models) {
        const std::wstring mid_w = utf::utf8ToWide(m.model_id);
        const int sc = std::max({popupFuzzyScore(m.display_name, q),
                                 popupFuzzyScore(mid_w, q),
                                 popupFuzzyScore(grp_lbl, q)});
        if (sc < 0) continue;
        PopupOption o;
        o.id = m.model_id;
        o.provider_id = m.provider_id;
        o.group_label = grp_lbl;
        o.label = m.display_name;
        o.badge = m.badge_text;
        if (mid_w != m.display_name) o.detail = mid_w;
        o.is_current = (m.provider_id == cur_p && m.model_id == cur_m);
        rows.push_back(std::move(o));
      }
    }
  } else if (kind == ComposerCommandPopup::Permission) {
    const bool auto_review_on = ctrl->pluginManager().isActive("auto-review");
    const std::string pmode = ctrl->permissionModeForSession(target_sid);
    struct PermDef {
      const char* id;
      const wchar_t* label_zh;
      const wchar_t* label_en;
      const wchar_t* detail_zh;
      const wchar_t* detail_en;
      const wchar_t* badge;
      bool risky;
      bool needs_ack;
    };
    static constexpr PermDef kPerms[] = {
        {"read-only", L"仅可查看", L"Read Only",
         L"只读访问工作区，禁止修改文件与执行写命令", L"Read-only workspace access; blocks edits and write commands",
         L"", false, false},
        {"workspace-write", L"工作区内修改", L"Workspace Write",
         L"允许在当前工作区内读写文件与运行命令", L"Read, edit files, and run commands inside workspace",
         L"", false, false},
        {"auto", L"自动审查", L"Auto review",
         L"由分类器自动放行安全操作并拦截高风险行为", L"Automatically approves safe actions and flags risky ones",
         L"EXP", false, true},
        {"danger-full-access", L"完全权限", L"Full access",
         L"关闭沙箱与审批门控，允许直接访问本机系统", L"Disables sandbox and approval gates across the system",
         L"", true, true},
    };
    for (const auto& pd : kPerms) {
      if (std::string_view(pd.id) == "auto" && !auto_review_on) continue;
      const std::wstring lbl = en ? pd.label_en : pd.label_zh;
      const std::wstring det = en ? pd.detail_en : pd.detail_zh;
      const std::wstring id_w = utf::utf8ToWide(pd.id);
      const int sc = std::max({popupFuzzyScore(lbl, q), popupFuzzyScore(det, q), popupFuzzyScore(id_w, q)});
      if (sc < 0) continue;
      rows.push_back({pd.id, {}, {}, lbl, pd.badge, det, pmode == pd.id, pd.risky, pd.needs_ack});
    }
  }

  // 计算每行 Y 坐标以支持分组头、首帧定位当前生效项及精准键盘滚动跟踪（对齐 MenuView 34px 行高）
  constexpr float kRowH = 34.f;
  constexpr float kGroupH = 23.f;
  std::vector<float> row_tops(rows.size(), 0.f);
  float list_total_h = 0.f;
  auto isGroupStart = [&](size_t i) -> bool {
    if (rows[i].group_label.empty()) return false;
    if (i == 0) return true;
    return rows[i].provider_id != rows[i - 1].provider_id || rows[i].group_label != rows[i - 1].group_label;
  };
  for (size_t i = 0; i < rows.size(); ++i) {
    if (isGroupStart(i)) list_total_h += kGroupH;
    row_tops[i] = list_total_h;
    list_total_h += kRowH;
  }

  el::Rect anchor_rect{};
  const bool has_anchor = card_anchor.valid() && el::nodeRect(card_anchor, &anchor_rect);
  const float card_w = has_anchor ? std::max(260.f, anchor_rect.w) : 480.f;
  float max_card_h = 320.f;
  if (has_anchor) {
    const float avail = anchor_rect.y - 84.f - 4.f;
    if (avail > 120.f) max_card_h = std::min(max_card_h, avail);
  }
  const float search_h = 32.f;
  const float inner_w = std::max(120.f, card_w - 8.f);
  const float list_max_h = std::max(kRowH, max_card_h - search_h - 12.f);
  const float list_view_h = rows.empty() ? 32.f : std::min(list_max_h, std::max(kRowH, list_total_h));

  // 首次打开时将高亮停在当前生效项并自动滚入视口（对齐原版 PopupSelectController）
  if (just_opened) {
    int cur_idx = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
      if (rows[i].is_current) { cur_idx = static_cast<int>(i); break; }
    }
    active_st.mutate() = cur_idx;
    if (cur_idx >= 0 && cur_idx < static_cast<int>(row_tops.size())) {
      const float top = row_tops[static_cast<size_t>(cur_idx)];
      if (top + kRowH > list_view_h) {
        scroll_st.mutate() = std::clamp(top + kRowH - list_view_h, 0.f, std::max(0.f, list_total_h - list_view_h));
      }
    }
  }

  auto finishAndFocus = [ctrl, on_focus_composer](bool consume) {
    ctrl->closeComposerCommandPopup(consume);
    if (on_focus_composer) on_focus_composer();
  };

  // 危险权限二次确认弹窗（确认后应用并消费命令）
  if (!confirm_perm.get().empty()) {
    const std::string target_perm = confirm_perm.get();
    const bool is_full = (target_perm == "danger-full-access");
    el::ui::DialogProps dp;
    dp.width = 440.f;
    dp.title = is_full ? ctrl->tr(L"切换到完全权限", L"Switch to Full access")
                       : ctrl->tr(L"启用自动审查模式", L"Enable Auto review");
    dp.onClose = [confirm_perm, confirm_ack]() mutable {
      confirm_perm.set({});
      confirm_ack.set(false);
    };
    el::ui::Dialog(
        dp,
        [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
            renderDockLabel(
                is_full
                    ? ctrl->tr(L"完全权限会关闭沙箱隔离与命令审批，Agent 可直接读写工作区外文件并执行任意系统命令。",
                               L"Full access disables sandboxing and command approvals; the agent can access files and run commands across your system.")
                    : ctrl->tr(L"自动审查为实验功能，将在多数操作中跳过手动确认并由审查器自动判定放行。",
                               L"Auto review is experimental and automatically approves most actions without manual confirmation."),
                13.f, el::Tk::kColorTextSecondary, 400, el::Tk::kFontBase, false, el::Mod().fillMaxWidth());
            el::ui::CheckboxProps cbp;
            cbp.checked = confirm_ack.get();
            cbp.label = ctrl->tr(L"我了解上述风险并确认切换", L"I understand the risks and want to proceed");
            cbp.onChange = [confirm_ack](bool v) mutable { confirm_ack.set(v); };
            el::ui::Checkbox(cbp);
          });
        },
        true,
        [&]() {
          el::ui::Row(el::Mod().gapSize(8.f), [&]() {
            el::ui::ButtonProps cancel_btn;
            cancel_btn.label = ctrl->tr(L"取消", L"Cancel");
            cancel_btn.size = el::ControlSize::Sm;
            cancel_btn.onClick = [confirm_perm, confirm_ack]() mutable {
              confirm_perm.set({});
              confirm_ack.set(false);
            };
            el::ui::Button(cancel_btn);
            el::ui::ButtonProps ok_btn;
            ok_btn.label = ctrl->tr(L"确认切换", L"Confirm");
            ok_btn.type = is_full ? el::ui::ButtonType::Danger : el::ui::ButtonType::Primary;
            ok_btn.size = el::ControlSize::Sm;
            ok_btn.disabled = !confirm_ack.get();
            ok_btn.onClick = [ctrl, target_sid, confirm_perm, confirm_ack, target_perm, finishAndFocus]() mutable {
              ctrl->setSandboxModeForSession(target_sid, target_perm, /*record_audit=*/true,
                                             "/permission " + target_perm);
              confirm_perm.set({});
              confirm_ack.set(false);
              finishAndFocus(true);
            };
            el::ui::Button(ok_btn);
          });
        });
    return;
  }

  auto applyIndex = [ctrl, target_sid, kind, rows, confirm_perm, confirm_ack, finishAndFocus](int idx) mutable {
    if (idx < 0 || idx >= static_cast<int>(rows.size())) return;
    const auto& opt = rows[static_cast<size_t>(idx)];
    if (kind == ComposerCommandPopup::Model) {
      ctrl->setModelSelectionForSession(target_sid, opt.provider_id, opt.id, {},
                                        /*preserve_effort_if_compatible=*/true);
      finishAndFocus(true);
    } else if (kind == ComposerCommandPopup::Permission) {
      if (opt.is_current) {
        finishAndFocus(true);
        return;
      }
      if (opt.needs_ack) {
        confirm_ack.set(false);
        confirm_perm.set(opt.id);
        return;
      }
      ctrl->setSandboxModeForSession(target_sid, opt.id, /*record_audit=*/true, "/permission " + opt.id);
      finishAndFocus(true);
    }
  };

  const int cur_active = rows.empty() ? -1 : std::clamp(active_st.get(), 0, static_cast<int>(rows.size()) - 1);
  const float cur_scroll = std::clamp(scroll_st.get(), 0.f, std::max(0.f, list_total_h - list_view_h));

  auto surf = makeMenuPopoverSurfaceVisual(pal, ctrl->isDarkTheme());

  el::EmitSpec panel_spec;
  panel_spec.kind = el::ComponentKind::Popover;
  panel_spec.layout = el::LayoutKind::Column;
  panel_spec.visual = surf;
  panel_spec.draw = drawMenuPopoverSurface;
  panel_spec.hitTestable = true;

  el::OverlaySpec os;
  os.z = static_cast<int32_t>(el::Tok::number(el::Tk::kZDropdown)) + 1;
  os.anchor = has_anchor ? card_anchor.p : nullptr;
  os.placement = el::Placement::AboveStart;
  os.margin = 4.f;
  os.dismissOnOutsideClick = true;
  os.dismissIgnoreAnchor = false;
  os.onDismiss = [ctrl]() { ctrl->closeComposerCommandPopup(false); };

  el::EmitOverlay(os, panel_spec, el::Mod().fixedWidth(card_w).padding(4.f).gapSize(2.f), [&]() {
    // 顶部自动聚焦搜索输入行（对齐原版 PopupSelectView .search）
    el::ui::Key(0xD59001u, [&]() {
      el::ui::InputProps si;
      si.value = q;
      si.placeholder = (kind == ComposerCommandPopup::Model)
                           ? ctrl->tr(L"搜索模型…", L"Search models…")
                           : ctrl->tr(L"搜索权限预设…", L"Search…");
      si.borderless = true;
      si.transparent = true;
      si.focusRing = false;
      si.autoFocus = true;
      si.minHeight = 28.f;
      si.padX = 7.f;
      si.onChange = [query_st, active_st, scroll_st](std::wstring v) mutable {
        query_st.set(std::move(v));
        active_st.set(0);
        scroll_st.set(0.f);
      };
      si.onKeyDown = [finishAndFocus, active_st, scroll_st, applyIndex, row_tops, list_total_h, list_view_h,
                      count = static_cast<int>(rows.size())](el::Event& ev) mutable -> bool {
        if (ev.type != el::EventType::KeyDown) return false;
        if (ev.vk == el::Key::kEscape || (ev.vk == el::Key::kTab && ev.shift)) {
          finishAndFocus(false);
          ev.stop();
          return true;
        }
        if ((ev.vk == el::Key::kDown || ev.vk == el::Key::kUp) && count > 0) {
          const int dir = (ev.vk == el::Key::kDown) ? 1 : -1;
          const int cur = std::clamp(active_st.peek(), 0, count - 1);
          const int next = (cur + dir + count) % count;
          active_st.set(next);
          const float top = row_tops[static_cast<size_t>(next)];
          float off = scroll_st.peek();
          if (top < off) off = top;
          else if (top + kRowH > off + list_view_h) off = top + kRowH - list_view_h;
          scroll_st.set(std::clamp(off, 0.f, std::max(0.f, list_total_h - list_view_h)));
          ev.stop();
          return true;
        }
        if ((ev.vk == el::Key::kEnter || (ev.vk == el::Key::kTab && !ev.shift)) && count > 0) {
          applyIndex(std::clamp(active_st.peek(), 0, count - 1));
          ev.stop();
          return true;
        }
        return false;
      };
      el::ui::Input(si, el::Mod().fillMaxWidth());
    });

    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_l1));

    if (rows.empty()) {
      el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(32.f).padding(8.f, 0.f).alignItems(el::Align::Center), [&]() {
        renderDockLabel(ctrl->tr(L"没有匹配的选项", L"No matching options"),
                        12.f, el::Tk::kColorTextPlaceholder);
      });
      return;
    }

    el::ui::ScrollProps sp;
    sp.axis = el::Orientation::Vertical;
    sp.offset = cur_scroll;
    sp.contentExtent = list_total_h;
    sp.onScroll = [scroll_st](float v) mutable { scroll_st.set(v); };
    el::ui::Scroll(sp, el::Mod().fixedWidth(inner_w).fixedHeight(list_view_h), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        for (size_t i = 0; i < rows.size(); ++i) {
          const auto& opt = rows[i];
          if (isGroupStart(i)) {
            el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(kGroupH).padding(7.f, 4.f, 7.f, 2.f)
                            .alignItems(el::Align::Center),
                        [&]() {
                          renderDockLabel(opt.group_label, 11.f, el::Tk::kColorTextPlaceholder, 500);
                        });
          }
          const bool is_active = (static_cast<int>(i) == cur_active);
          const uint64_t row_key = std::hash<std::string>{}(opt.provider_id + ":" + opt.id) ^ 0xD59100ull;
          el::ui::Key(row_key, [&]() {
            el::ui::Row(
                el::Mod().fillMaxWidth().fixedHeight(kRowH).padding(8.f, 0.f).gapSize(6.f)
                    .radius(12.f).background(is_active ? pal.bg_hover : el::Color(0u))
                    .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                [active_st, applyIndex, idx = static_cast<int>(i)](el::Event& ev) mutable {
                  if (ev.type == el::EventType::PointerMove) {
                    if (active_st.peek() != idx) active_st.set(idx);
                    return false;
                  }
                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                    applyIndex(idx);
                    ev.stop();
                    return true;
                  }
                  return false;
                },
                [&]() {
                  el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                  lf.size = 13.f;
                  lf.weight = 400;
                  lf.lineHeight = 20.f;
                  const float lw = std::min(220.f, std::ceil(el::shaper().measure(opt.label, lf, el::kInfinity, false).width) + 2.f);
                  el::ui::TextProps ltp{opt.label, el::Tk::kFontBase,
                                        opt.risky ? el::Tk::kColorDanger : el::Tk::kColorTextPrimary};
                  ltp.fontSpec = &lf;
                  ltp.maxLines = 1;
                  ltp.ellipsis = true;
                  el::ui::Text(ltp, el::Mod().fixedWidth(lw));

                  if (!opt.badge.empty()) {
                    el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                    bf.size = 8.5f;
                    bf.weight = 500;
                    bf.lineHeight = 10.f;
                    const float bw = std::ceil(el::shaper().measure(opt.badge, bf, el::kInfinity, false).width) + 2.f;
                    el::ui::TextProps btp{opt.badge, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    btp.fontSpec = &bf;
                    el::ui::Text(btp, el::Mod().fixedWidth(bw));
                  }

                  if (!opt.detail.empty()) {
                    el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                    df.size = 12.f;
                    df.weight = 400;
                    df.lineHeight = 18.f;
                    el::ui::TextProps dtp{opt.detail, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                    dtp.fontSpec = &df;
                    dtp.maxLines = 1;
                    dtp.ellipsis = true;
                    el::ui::Text(dtp, el::Mod().growWeight(1.f));
                  } else {
                    el::ui::Box(el::Mod().growWeight(1.f));
                  }

                  if (opt.is_current) {
                    renderDshIcon(DshIcon::CheckMark, 14.f, pal.text_primary);
                  }
                });
          });
        }
      });
    });
  });
  });
}

}  // namespace dsh::ui
