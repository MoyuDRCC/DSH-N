#include "ui/views/chat/chat_views.h"
#include "ui/views/chat/composer_view.h"

#include "plugin/services/voice_input_service.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/composer_preset_notice.h"
#include "ui/views/chat/composer_prompts_view.h"
#include "ui/views/chat/composer_session_drop.h"
#include "ui/views/chat/hero_controls_view.h"
#include "ui/views/chat/hero_whale_view.h"
#include "ui/views/settings/settings_views.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

namespace dsh::ui {

namespace {

// 输入框卡片表面绘制：28px 大圆角、柔和阴影、中性 1px 发丝描边（无聚焦蓝框）
struct DshComposerCardVisual : el::VisualBase {
  el::Color bg, stroke, shadow_near, shadow_far;
  float radius = 28.f;
};

void drawDshComposerCard(const void* vp, el::Canvas& c) {
  const auto& v = *static_cast<const DshComposerCardVisual*>(vp);
  const bool opaque = (v.bg.a() == 255);
  c.drawShadow(v.bounds, v.radius, 24.f, 0.f, 0.f, v.shadow_far, opaque);
  c.drawShadow(v.bounds, v.radius, 16.f, 0.f, 4.f, v.shadow_near, opaque);
  c.fillRoundRect(v.bounds, v.radius, v.bg);
  c.strokeRoundRect(v.bounds, v.radius, v.stroke, 0.5f);
}

void emitCompText(std::wstring_view text, float size, el::TokenId col,
                  int weight = 400, bool one_line = false, el::Modifier mod = {}, bool mono = false) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = size;
  f.weight = weight;
  el::ui::TextProps tp{text, ftok, col};
  tp.fontSpec = &f;
  if (one_line) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

std::wstring trimWideComposer(std::wstring_view s) {
  while (!s.empty() && std::iswspace(s.front())) s.remove_prefix(1);
  while (!s.empty() && std::iswspace(s.back())) s.remove_suffix(1);
  return std::wstring(s);
}

}  // namespace

void renderComposerCard(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        float max_w,
                        bool is_hero) {
  auto lightbox_path = el::ui::UseState(std::wstring{});
  auto focus_composer_seq = el::ui::UseState<uint64_t>(0u);
  auto seen_ext_focus = el::ui::UseState<uint64_t>(0u);
  auto add_menu_open = el::ui::UseState<bool>(false);
  auto add_menu_active = el::ui::UseState<int>(0);
  auto add_menu_scroll = el::ui::UseState<float>(0.f);
  auto hist_idx = el::ui::UseState<int>(-1);
  auto hist_seen_switch = el::ui::UseState<uint64_t>(0);
  auto saved_draft_before_hist = el::ui::UseState(std::wstring{});
  auto caret_at_end = el::ui::UseState<bool>(true);
  auto caret_end_seq = el::ui::UseState<uint64_t>(0u);
  if (hist_seen_switch.peek() != ctrl->sessionSwitchSeq()) {
    hist_seen_switch.mutate() = ctrl->sessionSwitchSeq();
    hist_idx.mutate() = -1;
    add_menu_open.mutate() = false;
    // 切换或新建会话时自动聚焦输入框，不抢占任意模态框或设置页焦点
    if (!ctrl->hasAnyBlockingModalOpen()) {
      focus_composer_seq.mutate() += 1u;
    }
  }
  if (seen_ext_focus.peek() != ctrl->composerFocusRequestSeq()) {
    seen_ext_focus.mutate() = ctrl->composerFocusRequestSeq();
    focus_composer_seq.mutate() += 1u;
  }
  if (ctrl->composerCommandPopup() != ComposerCommandPopup::None && ctrl->isComposerCommandPopupMain() &&
      add_menu_open.peek()) {
    add_menu_open.mutate() = false;
  }

  renderComposerSeat(ctrl, pal, max_w, is_hero, [&]() {
    renderComposerTodoBar(ctrl, pal);
    renderComposerQueueDock(ctrl, pal);

    const bool dark = ctrl->isDarkTheme();
    auto card_vis = std::make_shared<DshComposerCardVisual>();
    card_vis->bg = pal.bg_elevated;
    card_vis->stroke = dark ? el::Color(0x1FFFFFFFu) : el::Color(0x1A000000u);
    card_vis->shadow_near = dark ? el::Color(0x18000000u) : el::Color(0x0A000000u);
    card_vis->shadow_far = dark ? el::Color(0x0E000000u) : el::Color(0x08000000u);
    card_vis->radius = 28.f;

    el::EmitSpec card_spec;
    card_spec.kind = el::ComponentKind::RichComposer;
    card_spec.layout = el::LayoutKind::Column;
    card_spec.visual = card_vis;
    card_spec.draw = drawDshComposerCard;
    card_spec.onEvent = [ctrl, focus_composer_seq](el::Event& ev) mutable -> bool {
      if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEscape && !ev.ctrl && !ev.alt && !ev.shift) {
        if (auto vsvc = ctrl->pluginManager().services().get<plugin::VoiceInputService>();
            vsvc && vsvc->isRecording()) {
          vsvc->cancelRecording();
          ev.stop();
          return true;
        }
      }
      if (ev.type == el::EventType::DropFiles && ev.files && ev.fileCount > 0) {
        std::vector<std::wstring> dropped;
        dropped.reserve(static_cast<size_t>(ev.fileCount));
        for (int i = 0; i < ev.fileCount; ++i) {
          if (ev.files[i]) dropped.emplace_back(ev.files[i]);
        }
        ctrl->addDroppedFiles(dropped);
        focus_composer_seq.set(focus_composer_seq.peek() + 1u);
        ev.stop();
        return true;
      }
      // 点击卡片空白区时聚焦输入框并阻断事件冒泡至背景图层
      if (ev.type == el::EventType::PointerDown && ev.button == 0) {
        focus_composer_seq.set(focus_composer_seq.peek() + 1u);
        ev.stop();
        return true;
      }
      return false;
    };

    // 构建主区会话绑定（菜单点选遵循二维附件策略：一律不因有附件拦截，仅回车提交按命令能力校验）
    ComposerBinding binding;
    binding.target_session_id = ctrl->activeSessionId();
    binding.is_main_composer = true;
    binding.is_hero = is_hero;
    binding.readonly = (ctrl->activeSubagentLineage().is_subagent && !ctrl->activeSubagentLineage().continuable);
    binding.get_draft = [ctrl]() { return ctrl->composerDraft(); };
    binding.set_draft = [ctrl](std::wstring v) { ctrl->setComposerDraft(std::move(v)); };
    binding.get_attachments = [ctrl]() { return ctrl->pendingAttachments(); };
    binding.remove_attachment = [ctrl](size_t idx) { ctrl->removePendingAttachment(idx); };
    binding.pick_attachments = [ctrl]() { ctrl->pickAndAddAttachments(); };
    binding.add_dropped_files = [ctrl](const std::vector<std::wstring>& files) { ctrl->addDroppedFiles(files); };
    binding.handle_paste_files = [ctrl](const std::vector<std::wstring>& files) {
      return ctrl->handleComposerPasteFiles(files);
    };
    binding.handle_paste_image = [ctrl](const el::ClipboardImage& img) {
      return ctrl->addPendingClipboardImage(img);
    };
    binding.consume_range = [ctrl](size_t s, size_t e) { return ctrl->consumeComposerRange(s, e); };
    binding.get_caret_pos = [ctrl]() { return ctrl->composerCaretPos(); };
    binding.set_caret_pos = [ctrl](int pos) { ctrl->setComposerCaretPos(pos); };
    binding.on_pick_slash_command = [ctrl, binding, focus_composer_seq](
                                        const el::ui::MentionItem& item, size_t trigPos, size_t queryEnd) mutable -> bool {
      return executeComposerSlashPick(ctrl, binding, item, /*from_add_menu=*/false, trigPos, queryEnd, focus_composer_seq);
    };
    binding.on_submit = [ctrl, hist_idx](bool ctrl_pressed) mutable {
      const std::wstring cur_trimmed = trimWideComposer(ctrl->composerDraft());
      if (ctrl->isAgentRunning()) {
        if (ctrl_pressed && cur_trimmed.empty() && ctrl->pendingAttachments().empty() &&
            ctrl->hasNextTurnQueue()) {
          ctrl->steerAllQueuedPrompts();
          return;
        }
        ctrl->sendPrompt(ctrl_pressed);
        hist_idx.set(-1);
        return;
      }
      ctrl->sendPrompt(false);
      hist_idx.set(-1);
    };

    auto& card_node_ref = el::ui::UseMemo<el::NodeRef>(0xD52Cu, [] { return el::NodeRef{}; });
    // 缓存上一帧非空 "+" 菜单候选，确保面板退场动效期间仍有内容可绘制
    auto& cached_add_items = el::ui::UseMemo<std::vector<el::ui::MentionItem>>(
        0xD52Fu, [] { return std::vector<el::ui::MentionItem>{}; });
    if (add_menu_open.get()) {
      auto fresh = buildComposerAddMenuItems(ctrl, binding);
      if (!fresh.empty()) cached_add_items = std::move(fresh);
    }
    const auto& add_menu_items = cached_add_items;
    auto executeAddMenuCommand = [ctrl, binding, focus_composer_seq](const el::ui::MentionItem& item) mutable {
      (void)executeComposerSlashPick(ctrl, binding, item, /*from_add_menu=*/true, std::wstring::npos, 0, focus_composer_seq);
    };

    const std::wstring trimmed_draft = trimWideComposer(ctrl->composerDraft());
    el::ui::Stack(el::Mod().fillMaxWidth(), [&]() {
    card_node_ref = el::Emit(
        card_spec,
        el::Mod().fillMaxWidth().padding(8.f, 8.f, 8.f, 8.f).gapSize(10.f),
        [&]() {
          // 结构化引用胶囊条（引用消息/代码片段时展示在输入框上方，可一键清除）
          if (const auto& qchip = ctrl->pendingQuoteChip(); qchip.has_value()) {
            el::ui::Key(0xD52Du, [&]() {
              el::ui::Row(
                  el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 0.5f)
                      .radius(12.f).padding(10.f, 6.f).gapSize(8.f).alignItems(el::Align::Center),
                  [&]() {
                    el::ui::Box(el::Mod().fixedWidth(2.5f).fixedHeight(16.f).radius(1.5f).background(pal.accent));
                    renderDshIcon(DshIcon::QueueChat, 13.f, pal.accent);
                    emitCompText(qchip->label, 12.f, el::Tk::kColorTextSecondary, 400, true,
                                 el::Mod().growWeight(1.f));
                    renderSmallIconBtn(
                        20.f, [&]() { renderVecIcon(L"close", 10.f, pal.text_tertiary); },
                        [ctrl]() { ctrl->clearPendingQuoteChip(); });
                  });
            });
          }

          // /goal 参数引导横幅（当草稿以 /goal 或 /目标 开头时提示可用子指令）
          if (const auto& d = ctrl->composerDraft();
              d.starts_with(L"/goal") || d.starts_with(L"/目标")) {
            el::ui::Key(0xD52Bu, [&]() {
              el::ui::Row(
                  el::Mod().fillMaxWidth().background(pal.accent.withAlpha(0.10f))
                      .border(pal.accent.withAlpha(0.28f), 0.5f)
                      .radius(10.f).padding(10.f, 5.f).gapSize(8.f).alignItems(el::Align::Center),
                  [&]() {
                    renderDshIcon(DshIcon::Compass, 13.f, pal.accent);
                    emitCompText(
                        ctrl->tr(L"/goal <目标描述> 设定长期目标 · /goal pause 暂停 · /goal resume 恢复 · /goal clear 清除",
                                 L"/goal <objective> to set · /goal pause · /goal resume · /goal clear"),
                        11.5f, el::Tk::kColorPrimary, 500, true, el::Mod().growWeight(1.f));
                  });
            });
          }

          // 待发送附件横向滚动轨（共享无状态子组件）
          const float avail_rail_w = std::min(max_w, std::max(240.f, resolveCenterPaneWidth(ctrl) - 32.f));
          renderComposerAttachmentRail(pal, binding, avail_rail_w, lightbox_path);

          // 多行富文本编辑区（共享无状态 Mention 子组件）
          const bool empty_with_queue =
              ctrl->isAgentRunning() && trimmed_draft.empty() &&
              ctrl->pendingAttachments().empty() && ctrl->hasNextTurnQueue();
          const std::wstring_view placeholder =
              empty_with_queue
                  ? ctrl->tr(L"按 Ctrl+Enter 将排队消息立即插话发送",
                             L"Press Ctrl+Enter to steer queued messages")
                  : (is_hero
                         ? ctrl->tr(L"描述你想要构建的内容, / 调用指令, @ 文件或对话",
                                    L"Describe what you want to build, / commands, @ files or sessions")
                         : (ctrl->isPlanMode()
                                ? ctrl->tr(L"描述你的任务以生成计划",
                                           L"Describe your task to generate plan")
                                : ctrl->tr(L"发消息或创建任务, / 调用指令, @ 文件或对话",
                                           L"Message or run a task, / commands, @ files or sessions")));
          auto main_extra_keydown = [ctrl, hist_idx, saved_draft_before_hist, caret_at_end,
                                     caret_end_seq](el::Event& e) mutable -> bool {
            // 正在语音录音时按 Esc 优先取消录音
            if (e.vk == el::Key::kEscape && !e.ctrl && !e.alt && !e.shift) {
              if (auto vsvc = ctrl->pluginManager().services().get<plugin::VoiceInputService>();
                  vsvc && vsvc->isRecording()) {
                vsvc->cancelRecording();
                e.stop();
                return true;
              }
            }
            // 会话级提示词历史回溯（仅草稿为空，或历史态且光标在末尾时响应 ↑/↓）
            if (!e.ctrl && !e.alt && !e.shift &&
                (e.vk == el::Key::kUp || e.vk == el::Key::kDown)) {
              const auto hist = ctrl->sessionPromptHistory();
              if (!hist.empty()) {
                const int cur = hist_idx.peek();
                const std::wstring& draft = ctrl->composerDraft();
                if (e.vk == el::Key::kUp && (draft.empty() || (cur >= 0 && caret_at_end.peek()))) {
                  if (cur == 0) return false;
                  if (cur < 0) saved_draft_before_hist.set(draft);
                  const int next = (cur < 0) ? static_cast<int>(hist.size()) - 1 : (cur - 1);
                  hist_idx.set(next);
                  ctrl->setComposerDraft(hist[static_cast<size_t>(next)]);
                  caret_end_seq.set(caret_end_seq.peek() + 1u);
                  e.stop();
                  return true;
                }
                if (e.vk == el::Key::kDown && cur >= 0 && caret_at_end.peek()) {
                  if (cur + 1 < static_cast<int>(hist.size())) {
                    const int next = cur + 1;
                    hist_idx.set(next);
                    ctrl->setComposerDraft(hist[static_cast<size_t>(next)]);
                  } else {
                    hist_idx.set(-1);
                    ctrl->setComposerDraft(saved_draft_before_hist.peek());
                  }
                  caret_end_seq.set(caret_end_seq.peek() + 1u);
                  e.stop();
                  return true;
                }
              }
            }
            return false;
          };
          renderComposerMentionEditor(
              ctrl, pal, binding, card_node_ref, focus_composer_seq,
              add_menu_open, add_menu_active, add_menu_scroll, add_menu_items, executeAddMenuCommand,
              placeholder, is_hero ? 2 : 1, 14, is_hero ? 52.f : 36.f,
              std::move(main_extra_keydown),
              caret_end_seq.get(),
              ctrl->composerCaretRequestSeq(),
              ctrl->composerCaretRequestPos(),
              [caret_at_end](int caret, int len) mutable { caret_at_end.mutate() = (caret >= len); },
              [ctrl, hist_idx]() mutable {
                if (hist_idx.peek() >= 0) hist_idx.set(-1);
                ctrl->yieldComposerPresetNotice();
              });

          // 底部工具栏（对齐原版 InputBar.module.css + control-row-layout.ts）：
          // 1) <=560px 收紧组内间距 12→8px；<=620px 预设芯片仅留图标+箭头；<=460px 权限仅留图标+箭头；
          // 2) 按当前行实际可用宽与控件展开宽实测决定模型选择器是否收拢为图标+箭头；
          // 3) 常规及窄宽均保持单行弹性左右对齐，仅当极窄视口连图标态仍放不下时回退两行且下行仍右对齐。
          const float actual_card_w =
              std::min(max_w, std::max(280.f, resolveCenterPaneWidth(ctrl) - 32.f));
          const float row_inner_w = std::max(0.f, actual_card_w - 16.f);
          const float group_gap = (actual_card_w <= 560.f) ? 8.f : 12.f;
          constexpr float kBarGap = 12.f;
          const bool perm_compact = (actual_card_w <= 460.f);

          const bool running = ctrl->isAgentRunning();
          const bool awaiting_input =
              ctrl->pendingApproval().has_value() || ctrl->pendingUserQuestion().has_value();
          const bool can_send = !trimmed_draft.empty() || !ctrl->pendingAttachments().empty();
          const bool busy_send = running && can_send;
          const bool can_retry = !running && !can_send && ctrl->canRetryLastTurn();

          // 实测左侧控件总宽：+ 按钮 + 权限芯片 + 可选预设芯片 + Plan 胶囊
          float left_w = 32.f + group_gap + measurePermissionPickerWidth(ctrl, perm_compact);
          if (!ctrl->activeSessionId().empty() && ctrl->activeTurnCount() > 0 &&
              ctrl->isActiveSessionPresetSelectable()) {
            if (actual_card_w <= 620.f) {
              left_w += group_gap + 43.f;
            } else {
              el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
              pf.size = 13.f;
              pf.weight = 500;
              const float plw = std::min(
                  148.f,
                  std::ceil(el::shaper().measure(ctrl->presetDisplayLabel(ctrl->activeSessionPreset()),
                                                 pf, el::kInfinity, false).width));
              left_w += group_gap + 16.f + 14.f + 4.f + plw + 4.f + 11.f;
            }
          }
          if (ctrl->isPlanMode()) {
            left_w += group_gap + 66.f;
          }

          // 实测右侧控件展开宽与紧凑宽：可选语音插件 + 模型选择器 + 可选等待脉冲点 + 发送圆钮
          float right_fixed_w = 32.f;
          if (awaiting_input) right_fixed_w += 16.f + group_gap;
          if (ctrl->pluginManager().isActive("voice-input")) {
            if (auto vsvc = ctrl->pluginManager().services().get<plugin::VoiceInputService>()) {
              right_fixed_w += (vsvc->isRecording() || vsvc->isTranscribing() ? 96.f : 28.f) + group_gap;
            }
          }
          const float right_expanded_w =
              right_fixed_w + group_gap + measureModelEffortPickerWidth(ctrl, false);
          const float right_compact_w =
              right_fixed_w + group_gap + measureModelEffortPickerWidth(ctrl, true);

          const bool model_compact = (left_w + kBarGap + right_expanded_w > row_inner_w);
          const bool wrap_two_rows =
              model_compact && (left_w + kBarGap + right_compact_w > row_inner_w);

          auto emitLeftControls = [&](bool allow_wrap) {
            el::Modifier lm = el::Mod().gapSize(group_gap).alignItems(el::Align::Center);
            if (allow_wrap) lm.fillMaxWidth().wrapItems(true);
            el::ui::Row(std::move(lm), [&]() {
              renderComposerAddMenu(
                  ctrl, pal, add_menu_open.get(),
                  [ctrl, add_menu_open, add_menu_active, add_menu_scroll, focus_composer_seq]() mutable {
                    const bool next = !add_menu_open.peek();
                    if (next) {
                      ctrl->closeComposerCommandPopup(false);
                      add_menu_active.set(0);
                      add_menu_scroll.set(0.f);
                      focus_composer_seq.set(focus_composer_seq.peek() + 1u);
                    }
                    add_menu_open.set(next);
                  });
              renderPermissionPicker(ctrl, pal, perm_compact);
              renderComposerPresetSeat(ctrl, pal, actual_card_w, [focus_composer_seq]() mutable {
                focus_composer_seq.set(focus_composer_seq.peek() + 1u);
              });

              // Plan 模式激活胶囊（点击退出 Plan 模式）
              if (ctrl->isPlanMode()) {
                renderPlanModeActivePill(ctrl, pal, [ctrl]() { ctrl->togglePlanMode(); });
              }

              ctrl->uiPluginHost().renderComposerLeftSlot(pal);
            });
          };

          auto emitRightControls = [&]() {
            el::ui::Row(el::Mod().gapSize(group_gap).alignItems(el::Align::Center), [&]() {
              ctrl->uiPluginHost().renderComposerRightSlot(pal);
              renderModelEffortPicker(ctrl, pal, model_compact);

              if (awaiting_input) {
                el::ui::Key(0xD533u, [&]() {
                  renderDshTooltip(
                      ctrl->tr(L"等待你的确认或回复", L"Waiting for your approval or answer"),
                      el::Placement::AboveCenter,
                      [&]() {
                        el::ui::Box(
                            el::Mod().fixedWidth(16.f).fixedHeight(16.f)
                                .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                            [&]() { renderStatusPulseDot(7.f, pal.warning, true); });
                      },
                      {}, 400);
                });
              }

              const bool interactive = running || can_send || can_retry;
              const el::Color btn_rest = interactive ? pal.accent : pal.accent.withAlpha(0.4f);
              const el::Color btn_hover = interactive ? pal.accent_hover : btn_rest;

              std::wstring_view send_label;
              std::wstring_view send_sc;
              DshIcon btn_icon = DshIcon::ArrowUp;
              if (busy_send) {
                const bool is_slash_cmd = trimmed_draft.starts_with(L"/");
                if (is_slash_cmd) {
                  send_label = ctrl->tr(L"发送指令", L"Send");
                } else {
                  const bool steer = (ctrl->config().busy_enter_behavior == "steer");
                  send_label = steer ? ctrl->tr(L"插话发送", L"Steer") : ctrl->tr(L"排队发送", L"Queue");
                }
                send_sc = L"Enter";
              } else if (running) {
                send_label = ctrl->tr(L"停止生成", L"Stop generating");
                send_sc = L"Esc×2";
                btn_icon = DshIcon::StopSquare;
              } else if (can_retry) {
                send_label = ctrl->tr(L"继续生成", L"Continue");
                btn_icon = DshIcon::TriangleRight;
              } else {
                send_label = ctrl->tr(L"发送消息", L"Send message");
                send_sc = L"Enter";
              }

              renderDshTooltip(
                  send_label,
                  el::Placement::AboveCenter,
                  [&]() {
                    renderHoverSurface(
                        el::LayoutKind::Stack,
                        el::Mod().fixedWidth(32.f).fixedHeight(32.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                            .cursorShape(interactive ? el::CursorShape::Hand : el::CursorShape::Arrow),
                        btn_rest, btn_hover, 999.f, el::Color(0u), 0.f,
                        [ctrl, running, can_send, busy_send, can_retry](el::Event& ev) {
                          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                            if (busy_send) ctrl->sendPrompt(false);
                            else if (running) ctrl->stopActiveTurn();
                            else if (can_send) ctrl->sendPrompt(false);
                            else if (can_retry) ctrl->retryLastTurn();
                            ev.stop();
                            return true;
                          }
                          return false;
                        },
                        [&]() {
                          // 仅在刚发送等待首包期间叠加旋转环，流式响应开始后保持静默停止方块
                          const bool waiting_first_token =
                              running && !busy_send && ctrl->streamingText().empty() && ctrl->streamingReasoning().empty();
                          if (waiting_first_token && !el::isReducedMotion()) {
                            el::ui::Key(0x5350494EULL, [&]() {
                              auto spin_tick = usePaintTick();
                              el::ui::PaintBoxProps spb;
                              spb.paint = [spin_tick](el::Canvas& cv, const el::Rect& r) {
                                const float cx = r.x + r.w * 0.5f;
                                const float cy = r.y + r.h * 0.5f;
                                const float rad = std::min(r.w, r.h) * 0.5f - 2.f;
                                const double now_ms = el::animationNowMs();
                                const float a0 = static_cast<float>(std::fmod(now_ms, 800.0) / 800.0) * 6.2831853f;
                                static const el::Path kUnitArc = []() {
                                  el::Path p;
                                  constexpr float kSpan = 1.65f;
                                  for (int k = 0; k <= 12; ++k) {
                                    const float ang = kSpan * (static_cast<float>(k) / 12.f);
                                    const float px = std::cos(ang);
                                    const float py = std::sin(ang);
                                    if (k == 0) p.moveTo(px, py);
                                    else p.lineTo(px, py);
                                  }
                                  return p;
                                }();
                                const float c = std::cos(a0);
                                const float s = std::sin(a0);
                                el::Mat3x2 rot{c * rad, s * rad, -s * rad, c * rad, cx, cy};
                                cv.pushTransform(rot);
                                cv.strokePath(kUnitArc, el::Color(0xA8FFFFFFu), 1.6f / std::max(rad, 1.f));
                                cv.popTransform();
                                schedulePaintTick(spin_tick, r, 1.f, 1.0 / 30.0);
                              };
                              el::ui::PaintBox(spb, el::Mod().fixedWidth(32.f).fixedHeight(32.f));
                            });
                          }
                          renderDshIcon(btn_icon, 15.f, el::Color(0xFFFFFFFFu));
                        });
                  },
                  send_sc, 450, !interactive);
            });
          };

          if (wrap_two_rows) {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
              emitLeftControls(true);
              el::ui::Row(
                  el::Mod().fillMaxWidth().justifyContent(el::Justify::End).alignItems(el::Align::Center),
                  [&]() { emitRightControls(); });
            });
          } else {
            el::ui::Row(
                el::Mod().fillMaxWidth().gapSize(kBarGap).alignItems(el::Align::Center),
                [&]() {
                  emitLeftControls(false);
                  el::ui::Box(el::Mod().growWeight(1.f));
                  emitRightControls();
                });
          }
        });
      const bool can_drop_session =
          !(ctrl->activeSubagentLineage().is_subagent && !ctrl->activeSubagentLineage().continuable);
      renderComposerSessionDropOverlay(ctrl, pal, can_drop_session);
    });

    renderComposerAddMenuOverlay(ctrl, pal, card_node_ref, add_menu_open, add_menu_active, add_menu_scroll,
                                 add_menu_items, executeAddMenuCommand);
    renderComposerCommandPopup(
        ctrl, pal, card_node_ref,
        [focus_composer_seq]() mutable { focus_composer_seq.set(focus_composer_seq.peek() + 1u); },
        ctrl->activeSessionId(), /*anchor_is_main=*/true);
    renderAttachmentLightbox(ctrl, pal, lightbox_path);
  });
}

}  // namespace dsh::ui
