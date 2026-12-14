#include "ui/views/chat/composer_preset_notice.h"

#include "agent/preset_registry.h"
#include "base/utf.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

// 浮动引导气泡自定义绘制：圆角卡片 + 30% 品牌蓝描边 + 底部 16×7 向下指示箭头（对齐 ComposerPresetNotice.module.css）
struct PresetNoticeBubbleVisual : el::VisualBase {
  el::Color bg;
  el::Color border;
  el::Color shadow;
  bool align_start = false;
};

void drawPresetNoticeBubble(const void* vp, el::Canvas& c) {
  const auto& v = *static_cast<const PresetNoticeBubbleVisual*>(vp);
  constexpr float kArrowH = 7.f;
  constexpr float kArrowHalfW = 8.f;
  constexpr float kRadius = 12.f;

  el::Rect card{v.bounds.x, v.bounds.y, v.bounds.w, std::max(0.f, v.bounds.h - kArrowH)};
  c.drawShadow(card, kRadius, 18.f, 0.f, 6.f, v.shadow, v.bg.a() == 255);
  c.fillRoundRect(card, kRadius, v.bg);
  c.strokeRoundRect(card, kRadius, v.border, 1.f);

  const float tip_x = v.align_start ? (card.x + 24.f) : (card.x + card.w * 0.5f);
  const float base_y = card.y + card.h - 0.5f;
  // 对齐原版 16×7 凹弧过渡圆角向下箭头路径
  auto appendArrowOutline = [&](el::Path& p) {
    p.cubicTo(tip_x - kArrowHalfW + 1.8f, base_y, tip_x - 3.6f, base_y + 1.2f, tip_x - 1.6f, base_y + kArrowH - 1.3f);
    p.cubicTo(tip_x - 0.6f, base_y + kArrowH + 0.2f, tip_x + 0.6f, base_y + kArrowH + 0.2f, tip_x + 1.6f, base_y + kArrowH - 1.3f);
    p.cubicTo(tip_x + 3.6f, base_y + 1.2f, tip_x + kArrowHalfW - 1.8f, base_y, tip_x + kArrowHalfW, base_y);
  };
  el::Path tri;
  tri.moveTo(tip_x - kArrowHalfW, base_y - 0.5f);
  tri.lineTo(tip_x - kArrowHalfW, base_y);
  appendArrowOutline(tri);
  tri.lineTo(tip_x + kArrowHalfW, base_y - 0.5f);
  tri.close();
  c.fillPath(tri, v.bg);

  el::Path edges;
  edges.moveTo(tip_x - kArrowHalfW, base_y);
  appendArrowOutline(edges);
  c.strokePath(edges, v.border, 1.f);
}

}  // namespace

void renderComposerPresetSeat(const std::shared_ptr<AppController>& ctrl,
                              const DshPalette& pal,
                              float max_w,
                              std::function<void()> on_focus_composer) {
  // 仅在已有历史消息且尚未锁定预设的会话（如导入自官网或无预设历史会话）中展示输入框内模式选择器
  if (!ctrl || ctrl->activeSessionId().empty() || ctrl->activeTurnCount() <= 0 ||
      !ctrl->isActiveSessionPresetSelectable()) {
    return;
  }

  const bool en = ctrl->isEnglish();
  const bool coding_tools = ctrl->config().show_code_work_view;
  const std::string cur_id = ctrl->activeSessionPreset();
  const std::wstring cur_label = ctrl->presetDisplayLabel(cur_id);
  const bool icon_only = (max_w <= 620.f);
  const bool narrow_notice = (max_w <= 460.f);

  std::vector<agent::AgentPresetDescriptor> selectable;
  bool has_standard = false;
  bool has_chat = false;
  for (auto& d : agent::AgentPresetRegistry::shared().listAll(coding_tools)) {
    if (!d.isBroken()) {
      if (d.id == "standard") has_standard = true;
      if (d.id == "chat") has_chat = true;
      selectable.push_back(std::move(d));
    }
  }
  if (selectable.empty()) return;
  // 对齐原版 AgentPresetComposerSeat：引导文案同时介绍「标准模式」与「聊天模式」，仅当二者皆可用时弹出
  const bool names_offered_presets = has_standard && has_chat;

  el::ui::Key(0xD515u, [&]() {
    auto seat_open = el::ui::UseState(false);
    auto hide_pop = el::ui::UseState(std::make_shared<std::function<void()>>());
    auto notice_open_state = el::ui::UseState(false);

    const bool want_notice = names_offered_presets && ctrl->shouldShowComposerPresetNotice() && !seat_open.get();
    notice_open_state.mutate() = want_notice;

    auto renderChipTrigger = [&]() {
      el::ui::PopoverProps pp;
      pp.placement = el::Placement::AboveStart;
      pp.trigger = el::ui::PopoverTrigger::Click;
      pp.showArrow = false;
      pp.menuSurface = true;
      pp.paddingX = 4.f;
      pp.paddingY = 4.f;
      pp.anchorMargin = 6.f;
      pp.autoClose = true;
      pp.width = 304.f;
      pp.onReady = [hide_pop](std::function<void()> hide) {
        if (hide_pop.peek()) *hide_pop.peek() = std::move(hide);
      };
      pp.onOpenChange = [ctrl, seat_open](bool open) mutable {
        if (open) ctrl->reloadAgentPresets();
        seat_open.set(open);
      };

      el::ui::Popover(
          pp,
          [&]() {
            renderDshTooltip(
                ctrl->tr(L"选择继续对话时使用的模式", L"Choose the mode for continuing this conversation"),
                el::Placement::AboveCenter,
                [&]() {
                  const el::Color rest_bg =
                      seat_open.get() ? pal.bg_hover
                                      : (want_notice ? pal.accent.withAlpha(0.10f) : el::Color(0u));
                  const el::Color border_col =
                      want_notice ? pal.accent.withAlpha(0.32f) : el::Color(0u);
                  renderHoverSurface(
                      el::LayoutKind::Row,
                      el::Mod()
                          .fixedHeight(28.f)
                          .padding(icon_only ? 7.f : 8.f, 0.f)
                          .gapSize(4.f)
                          .alignItems(el::Align::Center)
                          .cursorShape(el::CursorShape::Hand),
                      rest_bg, pal.bg_hover, 8.f, border_col, want_notice ? 1.f : 0.f,
                      [](el::Event& ev) {
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          ev.stop();
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        renderDshIcon(DshIcon::BotPreset, 14.f,
                                      want_notice ? pal.accent : pal.text_primary);
                        if (!icon_only) {
                          el::FontSpec pf = el::Tok::font(el::Tk::kFontBase);
                          pf.size = 13.f;
                          pf.weight = 500;
                          el::ui::TextProps tp{cur_label, el::Tk::kFontBase,
                                               want_notice ? el::Tk::kColorPrimary : el::Tk::kColorTextPrimary};
                          tp.fontSpec = &pf;
                          tp.maxLines = 1;
                          tp.ellipsis = true;
                          el::ui::Text(tp, el::Mod().maxSize(148.f, 20.f));
                        }
                        renderAnimatedChevron(seat_open.get(), 11.f, pal.text_muted);
                      });
                },
                {}, 450, seat_open.get() || want_notice);
          },
          [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
              for (const auto& opt : selectable) {
                const bool is_sel = (opt.id == cur_id);
                const std::wstring oname = utf::utf8ToWide(en ? opt.name_en : opt.name_zh);
                const std::string raw_desc = en ? opt.desc_en : opt.desc_zh;
                const std::wstring odesc =
                    utf::utf8ToWide(raw_desc.empty() ? (en ? "No description." : "暂无描述。") : raw_desc);

                el::ui::Key(std::hash<std::string>{}("composer_preset:" + opt.id), [&]() {
                  auto item_hover = el::ui::UseState(false);
                  el::ui::Row(
                      el::Mod()
                          .fillMaxWidth()
                          .background(item_hover.get() ? pal.bg_hover : el::Color(0u))
                          .radius(12.f)
                          .padding(8.f, 6.f)
                          .gapSize(8.f)
                          .alignItems(el::Align::Start)
                          .cursorShape(el::CursorShape::Hand),
                      [ctrl, id = opt.id, item_hover, hide_pop](el::Event& ev) mutable {
                        if (ev.type == el::EventType::PointerEnter) { item_hover.set(true); return false; }
                        if (ev.type == el::EventType::PointerLeave) { item_hover.set(false); return false; }
                        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                          ctrl->selectActiveSessionPreset(id);
                          if (hide_pop.get() && *hide_pop.get()) (*hide_pop.get())();
                          ev.stop();
                          return true;
                        }
                        return false;
                      },
                      [&]() {
                        el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                          el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
                          nf.size = 13.f;
                          nf.lineHeight = 20.f;
                          nf.weight = 400;
                          el::ui::TextProps np{oname, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                          np.fontSpec = &nf;
                          el::ui::Text(np);

                          el::FontSpec df = el::Tok::font(el::Tk::kFontBase);
                          df.size = 12.f;
                          df.lineHeight = 16.f;
                          el::ui::TextProps dp{odesc, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                          dp.fontSpec = &df;
                          dp.maxLines = 3;
                          dp.ellipsis = true;
                          el::ui::Text(dp, el::Mod().fillMaxWidth());
                        });
                        if (is_sel) renderVecIcon(L"check", 14.f, pal.text_primary);
                      });
                });
              }
            });
          });
    };

    // 浮动引导气泡（284px 宽、30% 品牌描边、16×7 向下箭头、200ms 淡入上滑），点击气泡正文退让并聚焦输入，点关闭/Esc 永久关闭
    el::ui::PopoverProps np;
    np.placement = narrow_notice ? el::Placement::AboveStart : el::Placement::AboveCenter;
    np.trigger = el::ui::PopoverTrigger::Hover;
    np.open = &notice_open_state.get();
    np.disabled = !want_notice;
    np.showArrow = false;
    np.showBorder = false;
    np.autoClose = false;
    np.customBg = el::Color(0u);
    np.paddingX = 0.f;
    np.paddingY = 0.f;
    // 卡片底边距芯片 12px（箭头高 7px + 5px 呼吸间距，精确对齐 ComposerPresetNotice.module.css）
    np.anchorMargin = 5.f;
    np.width = 284.f;
    np.animate = !el::isReducedMotion();
    np.onOpenChange = [ctrl](bool next_open) {
      if (!next_open) ctrl->dismissComposerPresetNotice();
    };

    el::ui::Popover(np, renderChipTrigger, [&]() {
      el::TweenOptions tw;
      tw.durationMs = el::isReducedMotion() ? 0 : 200;
      tw.curve = el::Curve(el::Easing::EaseOut);
      tw.affectsLayout = false;
      const float prog = el::ui::UseTweenFloat(want_notice ? 1.f : 0.f, tw);

      auto vis = std::make_shared<PresetNoticeBubbleVisual>();
      vis->bg = pal.bg_elevated;
      vis->border = pal.accent.withAlpha(0.30f);
      vis->shadow = ctrl->isDarkTheme() ? el::Color(0x52000000u) : el::Color(0x1C000000u);
      vis->align_start = narrow_notice;

      el::EmitSpec spec;
      spec.kind = el::ComponentKind::Box;
      spec.layout = el::LayoutKind::Column;
      spec.visual = vis;
      spec.draw = drawPresetNoticeBubble;
      spec.onEvent = [ctrl, on_focus_composer](el::Event& ev) {
        if (ev.type == el::EventType::KeyDown && ev.vk == el::Key::kEscape) {
          // 拦截 Escape 仅关闭气泡，不触发输入框/停止会话的 Esc 逻辑
          ctrl->dismissComposerPresetNotice();
          ev.stop();
          return true;
        }
        if (ev.type == el::EventType::PointerDown && ev.button == 0) {
          // 点击气泡正文：仅本会话退让引导条并将焦点交给输入框
          ctrl->yieldComposerPresetNotice();
          if (on_focus_composer) on_focus_composer();
          ev.stop();
          return true;
        }
        return false;
      };

      const float slide_y = (1.f - prog) * 4.f;
      el::Emit(
          spec,
          el::Mod()
              .fixedWidth(284.f)
              .padding(16.f, 16.f, 12.f, 23.f)
              .opacity(prog)
              .translate(0.f, slide_y)
              .cursorShape(el::CursorShape::Hand),
          [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Start), [&]() {
              el::ui::Box(el::Mod().padding(0.f, 3.f, 0.f, 0.f), [&]() {
                renderDshIcon(DshIcon::BotPreset, 16.f, pal.accent);
              });
              el::ui::Column(el::Mod().growWeight(1.f).gapSize(6.f), [&]() {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = 14.f;
                tf.weight = 500;
                tf.lineHeight = 22.f;
                el::ui::TextProps tp{
                    ctrl->tr(L"开始对话前可以切换模式",
                             L"You can switch modes before starting the conversation"),
                    el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                tp.fontSpec = &tf;
                tp.wrap = true;
                el::ui::Text(tp, el::Mod().fillMaxWidth());

                el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                bf.size = 12.f;
                bf.weight = 400;
                bf.lineHeight = 18.f;
                el::ui::TextProps bp{
                    ctrl->tr(L"会话模式会影响工具调用、工作方式等，执行任务可选用「标准模式」，聊天和日常搜索可用「聊天模式」。",
                             L"The mode sets the agent's tools and how it works. Use Standard mode to carry out tasks, or Chat mode for conversation and everyday search."),
                    el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                bp.fontSpec = &bf;
                bp.wrap = true;
                el::ui::Text(bp, el::Mod().fillMaxWidth());
              });

              renderSmallIconBtn(
                  24.f, [&]() { renderVecIcon(L"close", 10.f, pal.text_tertiary); },
                  [ctrl]() { ctrl->dismissComposerPresetNotice(); });
            });
          });
    });
  });
}

}  // namespace dsh::ui
