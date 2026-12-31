#include "ui/views/chat/composer_prompts_view.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/chat/composer_reference_icon.h"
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

#include "ui/views/chat/composer_dock_view_internal.h"
namespace dsh::ui {

namespace {


// 目标栏：只展示未完成目标，单行菜单面胶囊（目标图标 + 阶段词 + 目标内容 + 编辑/清除/暂停恢复）
void renderComposerGoalBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  const auto& goal_opt = ctrl->activeGoal();
  if (!goal_opt.has_value() || goal_opt->objective.empty() ||
      goal_opt->status == "cancelled" || goal_opt->status == "completed" || goal_opt->status == "complete") {
    return;
  }
  const auto& goal = *goal_opt;

  // 按 session_id + goal.id 隔离 Hook 状态，切会话或换目标时自动复位编辑态
  const uint64_t goal_key = std::hash<std::string>{}("goal:" + ctrl->activeSessionId() + ":" + goal.id);
  el::ui::Key(goal_key, [&]() {
    auto editing_st = el::ui::UseState(false);
    auto draft_st = el::ui::UseState(std::wstring{});
    const bool paused = (goal.status == "paused");
    const bool blocked = (goal.status == "blocked");
    const bool show_resume = paused || blocked;
    // 控制器在轮次耗尽时拒绝恢复：按钮禁用并说明原因，避免无反馈点击
    const bool resume_disabled = show_resume && goal.max_rounds > 0 && goal.rounds_used >= goal.max_rounds;

    auto isTrimmedEmpty = [](const std::wstring& s) {
      for (wchar_t ch : s) if (!std::iswspace(ch)) return false;
      return true;
    };

    auto panel_vis = makeMenuPopoverSurfaceVisual(pal, ctrl->isDarkTheme());
    panel_vis->radius = 9.f;
    el::EmitSpec panel_spec;
    panel_spec.kind = el::ComponentKind::Box;
    panel_spec.layout = el::LayoutKind::Row;
    panel_spec.visual = panel_vis;
    panel_spec.draw = drawMenuPopoverSurface;

    // 圆形透明动作按钮工厂：禁用时置灰且不响应，可用时带 60fps 悬停淡底
    auto circleBtn = [&pal](bool disabled, std::function<void()> on_click, el::Slot icon_slot) {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fixedWidth(28.f).fixedHeight(28.f).alignItems(el::Align::Center)
              .justifyContent(el::Justify::Center)
              .cursorShape(disabled ? el::CursorShape::Arrow : el::CursorShape::Hand),
          el::Color(0u), disabled ? el::Color(0u) : pal.bg_hover, 999.f, el::Color(0u), 0.f,
          disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click)),
          std::move(icon_slot), disabled ? el::Color(0u) : pal.bg_active, !disabled, disabled);
    };
    auto actionBtn = [&](std::wstring_view tip, el::Slot icon_slot, std::function<void()> on_click,
                         bool disabled = false) {
      renderDshTooltip(tip, el::Placement::AboveCenter,
                       [&]() { circleBtn(disabled, on_click, icon_slot); }, {}, 500, disabled);
    };
    auto saveDraft = [ctrl, editing_st, draft_st, isTrimmedEmpty]() {
      if (isTrimmedEmpty(draft_st.peek())) return;
      ctrl->editActiveGoal(utf::wideToUtf8(draft_st.peek()));
      editing_st.set(false);
    };

    el::Modifier bar_mod = el::Mod().fillMaxWidth().padding(12.f, 4.f, 5.f, 4.f).gapSize(10.f)
                                     .alignItems(editing_st.get() ? el::Align::End : el::Align::Center);
    if (editing_st.get()) bar_mod.minSize(0.f, 36.f);
    else bar_mod.fixedHeight(36.f);

    el::ui::Box(el::Mod().fillMaxWidth().padding(12.f, 0.f), [&]() {
      el::Emit(panel_spec, bar_mod, [&]() {
        if (editing_st.get()) {
          el::ui::Key(0x60A1u, [&]() {
            const bool empty_draft = isTrimmedEmpty(draft_st.get());
            el::ui::InputProps ip;
            ip.value = draft_st.get();
            ip.size = el::ControlSize::Sm;
            ip.borderless = true;
            ip.transparent = true;
            ip.focusRing = false;
            ip.autoFocus = true;
            ip.fontSize = 13.f;
            ip.lineHeight = 20.f;
            ip.minHeight = 28.f;
            ip.multiline = true;
            ip.minLines = 1;
            ip.maxLines = 6;
            ip.autosize = true;
            ip.placeholder = ctrl->tr(L"输入新的目标描述…", L"Edit goal objective…");
            ip.onChange = [draft_st](std::wstring v) mutable { draft_st.set(std::move(v)); };
            ip.onKeyDown = [save_draft = saveDraft, editing_st](el::Event& ev) mutable {
              if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEnter && !ev.shift) {
                save_draft();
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

            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              renderDshTooltip(
                  ctrl->tr(L"保存目标", L"Save goal"), el::Placement::AboveCenter,
                  [&]() {
                    el::ui::Box(el::Mod().opacity(empty_draft ? 0.4f : 1.f), [&]() {
                      circleBtn(empty_draft, [saveDraft]() { saveDraft(); },
                                [&]() { renderVecIcon(L"check", 14.f, pal.text_tertiary); });
                    });
                  },
                  {}, 500);
              renderDshTooltip(
                  ctrl->tr(L"取消编辑", L"Cancel edit"), el::Placement::AboveCenter,
                  [&]() {
                    circleBtn(false, [editing_st]() { editing_st.set(false); },
                              [&]() { renderVecIcon(L"close", 14.f, pal.text_tertiary); });
                  },
                  {}, 500);
            });
          });
          return;
        }

        el::ui::Key(0x60A2u, [&]() {
          el::ui::Box(
              el::Mod().fixedWidth(14.f).fixedHeight(14.f).alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center),
              [&]() { renderDshIcon(DshIcon::GoalTarget, 14.f, pal.text_tertiary); });
          const std::wstring_view phase_lbl =
              blocked ? ctrl->tr(L"受阻的目标", L"Blocked Goal")
                      : (paused ? ctrl->tr(L"已暂停的目标", L"Paused Goal")
                                : ctrl->tr(L"进行中的目标", L"Ongoing Goal"));
          renderDockLabel(phase_lbl, 13.f, el::Tk::kColorTextPrimary, 500);
          renderDockLabel(utf::utf8ToWide(goal.objective), 13.f, el::Tk::kColorTextSecondary, 400,
                          el::Tk::kFontBase, true, el::Mod().growWeight(1.f));

          el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            actionBtn(ctrl->tr(L"编辑目标", L"Edit goal"),
                      [&]() { renderDshIcon(DshIcon::EditPen, 14.f, pal.text_tertiary); },
                      [editing_st, draft_st, obj = utf::utf8ToWide(goal.objective)]() mutable {
                        draft_st.set(obj);
                        editing_st.set(true);
                      });
            actionBtn(ctrl->tr(L"清除目标", L"Clear goal"),
                      [&]() { renderDshIcon(DshIcon::Trash, 14.f, pal.text_tertiary); },
                      [ctrl]() { ctrl->clearActiveGoal(); });
            const std::wstring_view toggle_tip =
                show_resume
                    ? (resume_disabled
                           ? ctrl->tr(L"已达到最大轮次，无法恢复", L"Maximum rounds reached; cannot resume")
                           : ctrl->tr(L"恢复目标", L"Resume goal"))
                    : ctrl->tr(L"暂停目标", L"Pause goal");
            actionBtn(toggle_tip,
                      [&]() {
                        renderDshIcon(show_resume ? DshIcon::PlayTriangle : DshIcon::PauseBars, 14.f,
                                      pal.text_tertiary);
                      },
                      [ctrl, show_resume, resume_disabled]() {
                        if (!resume_disabled) ctrl->setActiveGoalPaused(!show_resume);
                      },
                      resume_disabled);
          });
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

// 折叠多行与连续空白为单空格并去除首尾空白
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

// QueueDock 28×28 圆形图标按钮（支持禁用置灰与悬停提示）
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

// 输入框上方附着式排队托盘（上圆下平毛玻璃抽屉、整行折叠头栏、透明分割线行、左附件含大小、28px 圆形 [编辑][删除][插话] 中性灰按钮、空闲禁用插话、多行行内编辑）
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
                std::wstring count_lbl(ctrl->tr(L"{n} 条排队消息", L"{n} queued messages"));
                if (const size_t pos = count_lbl.find(L"{n}"); pos != std::wstring::npos) {
                  count_lbl.replace(pos, 3, std::to_wstring(items.size()));
                }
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
                                  // 图片缩略图与文件胶囊统一置于文本左侧，限制总宽避免挤压预览与右侧操作按钮（max-width: 55%）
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

void renderComposerTodoBar(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, float card_w) {
  renderComposerGoalBar(ctrl, pal);
  ctrl->uiPluginHost().renderComposerTopDockSlot(pal, card_w);
  // React 座位 conversation.composer.dock：composer 上方 dock 的插件组件（无条目时不占位）
  ctrl->uiPluginHost().renderSeat(pal, "conversation.composer.dock", 48.f);
  // React 座位 conversation.input.dock：输入条 dock 的插件组件（todo/queue 等），无条目时不占位
  ctrl->uiPluginHost().renderSeat(pal, "conversation.input.dock", 44.f);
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

    // 进度摘要：省略 0 项，段间以宽空格 + 中点分隔（与上游一致）
    auto fillCount = [](std::wstring_view tmpl, std::wstring_view key, int n) {
      std::wstring out(tmpl);
      const auto pos = out.find(key);
      if (pos != std::wstring::npos) out.replace(pos, key.size(), std::to_wstring(n));
      return out;
    };
    std::wstring progress;
    auto appendPart = [&](std::wstring_view tmpl, std::wstring_view key, int n) {
      if (n <= 0) return;
      if (!progress.empty()) progress += L"\u2002·\u2002";
      progress += fillCount(tmpl, key, n);
    };
    appendPart(ctrl->tr(L"{done} 已完成", L"{done} completed"), L"{done}", done_cnt);
    appendPart(ctrl->tr(L"{active} 进行中", L"{active} in progress"), L"{active}", prog_cnt);
    appendPart(ctrl->tr(L"{pending} 待处理", L"{pending} pending"), L"{pending}", pend_cnt);

    auto panel_vis = makeMenuPopoverSurfaceVisual(pal, ctrl->isDarkTheme());
    panel_vis->radius = 12.f;
    el::EmitSpec panel_spec;
    panel_spec.kind = el::ComponentKind::Box;
    panel_spec.layout = el::LayoutKind::Column;
    panel_spec.visual = panel_vis;
    panel_spec.draw = drawMenuPopoverSurface;

    el::ui::Box(el::Mod().fillMaxWidth().padding(12.f, 0.f), [&]() {
      el::Emit(panel_spec, el::Mod().fillMaxWidth(), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().padding(12.f, 6.f).gapSize(8.f), [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fillMaxWidth().fixedHeight(24.f).gapSize(10.f).alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
              [expanded_st](el::Event& ev) mutable {
                if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
                expanded_st.set(!expanded_st.peek());
                ev.stop();
                return true;
              },
              [&]() {
                el::ui::Box(
                    el::Mod().fixedWidth(16.f).fixedHeight(16.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center),
                    [&]() { renderDshIcon(DshIcon::Checklist, 16.f, pal.text_tertiary); });
                renderDockLabel(ctrl->tr(L"任务", L"To-dos"), 13.f, el::Tk::kColorTextPrimary, 500);
                renderDockLabel(progress, 13.f, el::Tk::kColorTextPlaceholder, 400, el::Tk::kFontBase, true,
                                el::Mod().growWeight(1.f));
                // 折叠态朝上，展开态朝下
                renderSpringChevron(!expanded_st.get(), 16.f, pal.text_tertiary, false);
              });

          renderAnimatedDisclosure(
              expanded_st.get(),
              [&]() {
                el::ui::Scroll(
                    el::ui::ScrollProps{},
                    el::Mod().fillMaxWidth().maxSize(10000.f, 180.f),
                    [&]() {
                      el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
                        for (const auto& td : todos) {
                          const bool done = (td.status == L"completed");
                          const bool in_prog = (td.status == L"in_progress");
                          el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
                            el::ui::Box(
                                el::Mod().fixedWidth(16.f).fixedHeight(16.f).alignItems(el::Align::Center)
                                    .justifyContent(el::Justify::Center),
                                [&]() {
                                  if (done) {
                                    renderStateDot(SessionDotState::Done, pal.success, 10.f);
                                  } else if (in_prog) {
                                    renderStateDot(SessionDotState::Ongoing, pal.text_tertiary, 14.f);
                                  } else {
                                    renderStateDot(SessionDotState::Idle, pal.text_tertiary, 10.f);
                                  }
                                });
                            renderDockLabel(td.content, 13.f, el::Tk::kColorTextSecondary, 400,
                                            el::Tk::kFontBase, true, el::Mod().growWeight(1.f));
                          });
                        }
                      });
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
  // 1) 左侧 14px 图标：引用项使用默认 appearance 图形，未知引用以 @ 兜底；技能项无图标。
  const ComposerReferenceAppearance appearance =
      composerReferenceAppearanceForItem(item.key, item.icon);
  auto emitAppearanceIcon = [&]() {
    if (appearance == ComposerReferenceAppearance::Folder) {
      emitIconBox([&]() { renderDshIcon(DshIcon::FolderClosed, 14.f, icon_col); });
    } else if (appearance == ComposerReferenceAppearance::File) {
      emitIconBox([&]() { renderFileTreeIcon(item.label, 14.f); });
    } else if (appearance == ComposerReferenceAppearance::Session) {
      emitIconBox([&]() { renderDshIcon(DshIcon::QueueChat, 14.f, icon_col); });
    } else if (appearance == ComposerReferenceAppearance::BrowserTab) {
      emitIconBox([&]() { renderDshIcon(DshIcon::GlobeBrowser, 14.f, icon_col); });
    }
  };
  const bool is_slash_candidate = item.key.starts_with(L"cmd:") || item.key.starts_with(L"skill:");
  if (!item.icon.empty()) {
    if (appearance != ComposerReferenceAppearance::None) {
      emitAppearanceIcon();
    } else {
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
    }
  } else if (appearance != ComposerReferenceAppearance::None) {
    emitAppearanceIcon();
  } else if (!is_slash_candidate) {
    emitIconBox([&]() {
      el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
      f.size = 12.f;
      f.weight = 500;
      f.lineHeight = 14.f;
      const wchar_t glyph = composerReferenceFallbackGlyph();
      el::ui::TextProps tp{std::wstring_view(&glyph, 1), el::Tk::kFontBase,
                            el::Tk::kColorTextPlaceholder};
      tp.fontSpec = &f;
      el::ui::Text(tp);
    });
  }

  // 2) 主标题（13px/20px 主色，高亮态保持主色不变蓝；锁定宽度防被右侧描述挤压）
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

}  // namespace dsh::ui
