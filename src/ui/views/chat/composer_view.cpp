#include "ui/views/chat/chat_views.h"

#include "base/utf.h"
#include "plugin/services/voice_input_service.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/composer_inline_refs.h"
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
#include <cstdio>
#include <cwctype>
#include <filesystem>
#include <string>
#include <unordered_set>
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

// 附件卡片右上角 200ms 节点级零重组悬停平滑显现删除钮（图片与文件卡共用）
void renderAttachmentRemoveBtn(const std::shared_ptr<AppController>& ctrl, size_t idx, bool visible,
                               float pad, el::Color bg_rest, el::Color bg_hover, el::Color border_col,
                               float border_w, el::Color icon_col) {
  el::EmitSpec wrap;
  wrap.kind = el::ComponentKind::Box;
  wrap.layout = el::LayoutKind::Stack;
  wrap.hitTestable = false;
  wrap.inert = !visible;
  wrap.transition.mask = el::kTransOpacity;
  wrap.transition.durationMs = 200;
  wrap.transition.curve = el::Easing::EaseInOut;
  el::Emit(
      wrap,
      el::Mod()
          .fillMaxSize()
          .opacity(visible ? 1.f : 0.f)
          .padding(pad)
          .alignItems(el::Align::Start)
          .justifyContent(el::Justify::End),
      [&]() {
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fixedWidth(18.f).fixedHeight(18.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
            bg_rest, bg_hover, 999.f, border_col, border_w,
            [ctrl, idx](el::Event& ev) {
              if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                ctrl->removePendingAttachment(idx);
                ev.stop();
                return true;
              }
              return false;
            },
            [&]() { renderVecIcon(L"close", 9.5f, icon_col); });
      });
}

// 格式化附件文件大小（B / KB / MB）
std::wstring formatAttachmentSize(const std::filesystem::path& p) {
  std::error_code ec;
  const auto sz = std::filesystem::file_size(p, ec);
  if (ec) return {};
  wchar_t buf[32]{};
  if (sz < 1024ull) {
    std::swprintf(buf, 32, L"%llu B", static_cast<unsigned long long>(sz));
  } else if (sz < 1024ull * 1024ull) {
    std::swprintf(buf, 32, L"%.1f KB", static_cast<double>(sz) / 1024.0);
  } else {
    std::swprintf(buf, 32, L"%.1f MB", static_cast<double>(sz) / (1024.0 * 1024.0));
  }
  return buf;
}

// 缓存行内引用扫描结果：草稿、强调色、工作区与语种均未变化时 O(1) 复用，避免高频重绘反复构建词表
struct InlineRefCache {
  std::wstring draft;
  el::Color accent{0u};
  std::wstring workspace;
  std::string lang;
  std::vector<el::ui::InputChipSpan> spans;
};

}  // namespace

void renderComposerCard(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        float max_w,
                        bool is_hero) {
  auto lightbox_path = el::ui::UseState(std::wstring{});
  auto focus_composer_seq = el::ui::UseState<uint64_t>(0u);
  auto seen_ext_focus = el::ui::UseState<uint64_t>(0u);
  auto edit_cmd_req = el::ui::UseState<el::ui::InputCommandRequest>({});
  auto edit_state = el::ui::UseState<el::ui::InputEditState>({});
  auto add_menu_open = el::ui::UseState<bool>(false);
  auto add_menu_active = el::ui::UseState<int>(0);
  auto add_menu_scroll = el::ui::UseState<float>(0.f);
  auto hist_idx = el::ui::UseState<int>(-1);
  auto hist_seen_switch = el::ui::UseState<uint64_t>(0);
  auto saved_draft_before_hist = el::ui::UseState(std::wstring{});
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
  if (ctrl->composerCommandPopup() != ComposerCommandPopup::None && add_menu_open.peek()) {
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

    auto& card_node_ref = el::ui::UseMemo<el::NodeRef>(0xD52Cu, [] { return el::NodeRef{}; });
    // 构建 "+" 全宽指令菜单候选（仅指令分组，复用同一数据源与执行链路）
    auto buildAddMenuItems = [&]() -> std::vector<el::ui::MentionItem> {
      const bool leading = ctrl->composerDraft().find_first_not_of(L" \t\r\n") == std::wstring::npos;
      auto eqCi = [](std::wstring_view a, std::wstring_view b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
          if (std::towlower(a[i]) != std::towlower(b[i])) return false;
        }
        return true;
      };
      std::vector<el::ui::MentionItem> out;
      for (const auto& sc : ctrl->listComposerSlashCommands()) {
        if (sc.leading_only && !leading) continue;
        el::ui::MentionItem it;
        it.key = L"cmd:" + sc.name;
        it.value = sc.name;
        it.label = sc.label.empty() ? sc.name : sc.label;
        if (!eqCi(it.label, sc.name)) it.alias = sc.name;
        it.description = sc.description;
        it.section = sc.section;
        it.icon = sc.icon;
        out.push_back(std::move(it));
      }
      return out;
    };
    std::vector<el::ui::MentionItem> add_menu_items;
    if (add_menu_open.get()) {
      add_menu_items = buildAddMenuItems();
    }
    auto executeAddMenuCommand = [ctrl, focus_composer_seq](const el::ui::MentionItem& item) mutable {
      const std::wstring_view name = item.value;
      if (name == L"file") {
        ctrl->pickAndAddAttachments();
        return;
      }
      if (name == L"goal") {
        const std::wstring cur = ctrl->composerDraft();
        ctrl->setComposerDraft(cur.empty() ? L"/goal " : (L"/goal " + cur));
        focus_composer_seq.set(focus_composer_seq.peek() + 1u);
        return;
      }
      if (!ctrl->pendingAttachments().empty()) {
        ctrl->showSidebarToast(
            std::wstring(ctrl->tr(L"带附件时无法执行斜杠指令，请先移除附件",
                                  L"Remove attachments before running a slash command")),
            ToastTone::Warning);
        return;
      }
      if (name == L"model" || name == L"permission") {
        ctrl->openComposerCommandPopup(
            name == L"model" ? ComposerCommandPopup::Model : ComposerCommandPopup::Permission);
        return;
      }
      if (ctrl->tryExecuteBareSlashCommand(name)) return;
      const std::wstring prefix = L"/" + std::wstring(name) + L" ";
      const std::wstring cur = ctrl->composerDraft();
      ctrl->setComposerDraft(cur.empty() ? prefix : (prefix + cur));
      focus_composer_seq.set(focus_composer_seq.peek() + 1u);
    };

    el::ui::Stack(el::Mod().fillMaxWidth(), [&]() {
    card_node_ref = el::Emit(
        card_spec,
        el::Mod().fillMaxWidth().padding(10.f, 8.f, 10.f, 8.f).gapSize(10.f),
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

          // 待发送附件横向滚动轨：新增附件自动滚至末尾，支持滚轮横向平移与键控左右翻页箭头
          if (!ctrl->pendingAttachments().empty()) {
            el::ui::Key(0xD529u, [&]() {
              auto rail_off = el::ui::UseState<float>(0.f);
              auto prev_att_cnt = el::ui::UseState<size_t>(0u);
              const auto& atts = ctrl->pendingAttachments();
              float est_total_w = 0.f;
              for (const auto& p : atts) est_total_w += (AppController::isSupportedVisionImagePath(p) ? 72.f : 248.f);
              // 按当前可用视口与 max_w 较小值估算溢出，确保窄窗口同样显示横向翻页箭头
              const float avail_rail_w = std::min(max_w, std::max(240.f, resolveCenterPaneWidth(ctrl) - 32.f)) - 48.f;
              const float max_rail_off = std::max(0.f, est_total_w - std::max(180.f, avail_rail_w));
              if (atts.size() > prev_att_cnt.peek()) {
                rail_off.mutate() = max_rail_off;
              } else if (rail_off.peek() > max_rail_off) {
                rail_off.mutate() = max_rail_off;
              }
              prev_att_cnt.mutate() = atts.size();
              const bool has_overflow = (max_rail_off > 4.f);

              el::ui::Row(
                  el::Mod().fillMaxWidth().fixedHeight(70.f).gapSize(4.f).alignItems(el::Align::Center),
                  [rail_off, max_rail_off](el::Event& ev) mutable {
                    if (ev.type == el::EventType::Wheel && max_rail_off > 4.f) {
                      const float d = (std::abs(ev.wheelX) > 0.01f) ? (ev.wheelX * 48.f) : (-ev.wheel * 48.f);
                      rail_off.set(std::clamp(rail_off.peek() + d, 0.f, max_rail_off));
                      ev.stop();
                      return true;
                    }
                    return false;
                  },
                  [&]() {
                    el::ui::Key(0xD5291u, [&]() {
                      if (has_overflow && rail_off.get() > 1.f) {
                        renderSmallIconBtn(
                            24.f, [&]() { renderDshIcon(DshIcon::ChevronLeft, 13.f, pal.text_secondary); },
                            [rail_off]() mutable { rail_off.set(std::max(0.f, rail_off.peek() - 180.f)); });
                      }
                    });
                    el::ui::ScrollProps asp;
                    asp.axis = el::Orientation::Horizontal;
                    asp.showBar = false;
                    asp.offset = rail_off.get();
                    asp.onScroll = [rail_off, max_rail_off](float v) mutable {
                      rail_off.set(std::clamp(v, 0.f, max_rail_off));
                    };
                    el::ui::Scroll(asp, el::Mod().growWeight(1.f).fixedHeight(70.f).padding(4.f, 2.f, 4.f, 0.f), [&]() {
                      el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                        for (size_t i = 0; i < atts.size(); ++i) {
                          el::ui::Key(std::hash<std::wstring>{}(atts[i]) ^ 0xD540u, [&]() {
                            auto item_hover = el::ui::UseState(false);
                            const std::wstring& full_p = atts[i];
                            std::filesystem::path p(full_p);
                            const std::wstring fname = p.filename().wstring();
                            if (AppController::isSupportedVisionImagePath(full_p)) {
                              el::ui::Stack(
                                  el::Mod().fixedWidth(64.f).fixedHeight(64.f).radius(20.f).border(pal.border_hairline, 1.f)
                                      .background(pal.bg_subtle).clipContent().cursorShape(el::CursorShape::Hand),
                                  [item_hover, lightbox_path, full_p](el::Event& ev) mutable {
                                    if (ev.type == el::EventType::PointerEnter) { item_hover.set(true); return false; }
                                    if (ev.type == el::EventType::PointerLeave) { item_hover.set(false); return false; }
                                    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                      lightbox_path.set(full_p);
                                      ev.stop();
                                      return true;
                                    }
                                    return false;
                                  },
                                  [&]() {
                                    el::ui::ImageProps ip; ip.src = full_p; ip.fit = el::ui::ImageFit::Cover;
                                    el::ui::Image(ip, el::Mod().fillMaxSize());
                                    renderAttachmentRemoveBtn(ctrl, i, item_hover.get(), 4.f, el::Color(0xB8000000u),
                                                              el::Color(0xE8000000u), el::Color(0u), 0.f, el::Color(0xFFFFFFFFu));
                                  });
                            } else {
                              std::wstring ext = p.extension().wstring();
                              if (!ext.empty() && ext.front() == L'.') ext.erase(ext.begin());
                              for (wchar_t& ch : ext) ch = static_cast<wchar_t>(std::towupper(ch));
                              const std::wstring fsz = formatAttachmentSize(p);
                              std::wstring sub = ext;
                              if (!fsz.empty()) sub += (sub.empty() ? L"" : L" · ") + fsz;

                              el::ui::Stack(
                                  el::Mod().fixedWidth(240.f).fixedHeight(64.f).radius(16.f).border(pal.border_hairline, 1.f).background(pal.bg_subtle),
                                  [item_hover](el::Event& ev) mutable {
                                    if (ev.type == el::EventType::PointerEnter) { item_hover.set(true); return false; }
                                    if (ev.type == el::EventType::PointerLeave) { item_hover.set(false); return false; }
                                    return false;
                                  },
                                  [&]() {
                                    el::ui::Row(el::Mod().fillMaxSize().padding(12.f, 0.f).gapSize(10.f).alignItems(el::Align::Center), [&]() {
                                      renderFileTypeBadge(fname, 28.f);
                                      el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                                        emitCompText(fname, 13.f, el::Tk::kColorTextPrimary, 500, true, el::Mod().fillMaxWidth());
                                        if (!sub.empty()) emitCompText(sub, 11.5f, el::Tk::kColorTextPlaceholder, 400, true, el::Mod().fillMaxWidth());
                                      });
                                    });
                                    renderAttachmentRemoveBtn(ctrl, i, item_hover.get(), 6.f, pal.bg_elevated, pal.bg_hover,
                                                              pal.border_hairline, 1.f, pal.text_secondary);
                                  });
                            }
                          });
                        }
                      });
                    });
                    el::ui::Key(0xD5292u, [&]() {
                      if (has_overflow && rail_off.get() < max_rail_off - 1.f) {
                        renderSmallIconBtn(
                            24.f, [&]() { renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_secondary); },
                            [rail_off, max_rail_off]() mutable {
                              rail_off.set(std::min(max_rail_off, rail_off.peek() + 180.f));
                            });
                      }
                    });
                  });
            });
          }

          // 多行富文本编辑区（通过 MentionProps 本地样式字段替代全局 Theme 覆写，零深拷贝且不污染明暗切换）
          auto trimWide = [](std::wstring_view s) {
            while (!s.empty() && std::iswspace(s.front())) s.remove_prefix(1);
            while (!s.empty() && std::iswspace(s.back())) s.remove_suffix(1);
            return std::wstring(s);
          };
          const std::wstring trimmed_draft = trimWide(ctrl->composerDraft());
          el::ui::Key(0xD52Au, [&]() {
            auto caret_at_end = el::ui::UseState<bool>(true);
            auto caret_end_seq = el::ui::UseState<uint64_t>(0u);
            const bool empty_with_queue =
                ctrl->isAgentRunning() && trimmed_draft.empty() &&
                ctrl->pendingAttachments().empty() && ctrl->hasNextTurnQueue();
            el::ui::MentionProps mp;
            mp.value = ctrl->composerDraft();
            mp.noMatchText = L"";
            mp.placeholder =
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
            mp.multiline = true;
            mp.readonly = (ctrl->activeSubagentLineage().is_subagent && !ctrl->activeSubagentLineage().continuable);
            mp.minLines = is_hero ? 2 : 1;
            mp.maxLines = 14;
            mp.prefixes = L"@/";
            mp.whole = false;
            mp.placeholderColor = dark ? el::Color(0xFF81858Cu) : el::Color(0xFFADB2B8u);
            const float body_fs = static_cast<float>(ctrl->textFontSizePx());
            mp.padX = 10.f;
            mp.minHeight = is_hero ? 52.f : 36.f;
            mp.fontSize = body_fs;
            mp.lineHeight = 24.f + (body_fs - 14.f);
            mp.moveCaretToEndSeq = caret_end_seq.get();
            mp.setCaretSeq = ctrl->composerCaretRequestSeq();
            mp.setCaretPos = ctrl->composerCaretRequestPos();
            mp.focusRequestSeq = focus_composer_seq.get();
            mp.onCaretChange = [ctrl, caret_at_end](int caret, int len) mutable {
              caret_at_end.mutate() = (caret >= len);
              ctrl->setComposerCaretPos(caret);
            };
            mp.onEditStateChange = [edit_state](const el::ui::InputEditState& next) mutable {
              const auto cur = edit_state.peek();
              if (cur.hasSelection != next.hasSelection || cur.canUndo != next.canUndo ||
                  cur.canRedo != next.canRedo) {
                edit_state.set(next);
              }
            };
            mp.querySuggestions = [ctrl](std::wstring_view q, wchar_t prefix, bool leading) {
              return ctrl->queryComposerSuggestions(q, prefix, leading);
            };
            mp.labelSlot = [pal](const el::ui::MentionItem& item, bool active) {
              renderComposerTriggerRow(item, active, pal);
            };
            // @ 目录按 Tab 就地钻取进入子目录（由 Mention 精确替换触发区间、保持光标紧随其后并即时刷新候选）
            mp.onTabDrillDown = [](const el::ui::MentionItem& item, wchar_t prefix,
                                   size_t /*trigPos*/, size_t /*queryEnd*/) -> std::optional<std::wstring> {
              const bool is_dir = (item.icon == L"folder") || item.key.starts_with(L"dir:");
              if (prefix != L'@' || !is_dir) return std::nullopt;
              std::wstring dir = item.label.empty() ? item.value : item.label;
              if (dir.size() >= 2 && dir.front() == L'"' && dir.back() == L'"') {
                dir = dir.substr(1, dir.size() - 2);
              }
              if (dir.empty()) return std::nullopt;
              if (dir.back() != L'/') dir.push_back(L'/');
              return dir;
            };
            // @ 子目录面包屑导航头：由 Mention headerSlot 提供真实活跃查询与精准区间替换回调
            mp.headerSlot = [ctrl, pal](wchar_t prefix, std::wstring_view query,
                                        const std::function<void(std::wstring_view)>& replaceQuery) {
              if (prefix != L'@') return;
              const size_t slash = query.rfind(L'/');
              if (slash == std::wstring_view::npos) return;
              const std::wstring dir_prefix(query.substr(0, slash + 1));
              el::ui::Row(
                  el::Mod()
                      .fillMaxWidth()
                      .padding(8.f, 4.f)
                      .gapSize(4.f)
                      .alignItems(el::Align::Center)
                      .wrapItems(true),
                  [&]() {
                    auto renderCrumb = [&](std::wstring lbl, std::wstring target_prefix) {
                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fixedHeight(20.f).padding(5.f, 0.f).alignItems(el::Align::Center)
                              .cursorShape(el::CursorShape::Hand),
                          el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                          el::ui::makeClickHandler([replaceQuery, target_prefix]() {
                            if (replaceQuery) replaceQuery(target_prefix);
                          }),
                          [&]() {
                            el::FontSpec cf = el::Tok::font(el::Tk::kFontBase);
                            cf.size = 11.5f;
                            cf.weight = 500;
                            el::ui::TextProps cp{lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                            cp.fontSpec = &cf;
                            el::ui::Text(cp);
                          });
                    };
                    renderCrumb(std::wstring(ctrl->tr(L"根目录", L"Root")), L"");
                    std::wstring acc;
                    size_t start = 0;
                    while (start < dir_prefix.size()) {
                      const size_t next_s = dir_prefix.find(L'/', start);
                      if (next_s == std::wstring::npos) break;
                      const std::wstring seg = dir_prefix.substr(start, next_s - start);
                      acc += seg + L"/";
                      el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                      sf.size = 11.f;
                      el::ui::TextProps sp{L"/", el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                      sp.fontSpec = &sf;
                      el::ui::Text(sp);
                      renderCrumb(seg, acc);
                      start = next_s + 1;
                    }
                  });
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
            };
            mp.onPickOverride = [ctrl](const el::ui::MentionItem& item, wchar_t prefix,
                                       size_t trigPos, size_t queryEnd) -> bool {
              if (prefix != L'/' || !item.key.starts_with(L"cmd:")) return false;
              const std::wstring_view name = item.value;
              // /file 属于客户端动作，支持带附件时追加文件，消费触发片段即可
              if (name == L"file") {
                (void)ctrl->consumeComposerRange(trigPos, queryEnd);
                ctrl->pickAndAddAttachments();
                return true;
              }
              // /goal 为带参行首命令，保留在输入框等待用户输入目标内容
              if (name == L"goal") return false;
              if (!ctrl->pendingAttachments().empty()) {
                ctrl->showSidebarToast(
                    std::wstring(ctrl->tr(L"带附件时无法执行斜杠指令，请先移除附件",
                                          L"Remove attachments before running a slash command")),
                    ToastTone::Warning);
                return true;
              }
              // /model 与 /permission 在输入框上方就地弹出二级选择器，确认时再消费触发片段
              if (name == L"model" || name == L"permission") {
                ctrl->openComposerCommandPopup(
                    name == L"model" ? ComposerCommandPopup::Model : ComposerCommandPopup::Permission,
                    trigPos, queryEnd);
                return true;
              }
              // 其余无参内置指令（/compact、/plan、/export、/feedback、/timeline 与启用时的 /side）立即消费触发片段并执行
              if (name == L"compact" || name == L"plan" || name == L"export" || name == L"feedback" ||
                  name == L"timeline" || (name == L"side" && ctrl->isSidechatEnabled())) {
                (void)ctrl->consumeComposerRange(trigPos, queryEnd);
                (void)ctrl->tryExecuteBareSlashCommand(name);
                return true;
              }
              return false;
            };
            mp.onChange = [ctrl, hist_idx, add_menu_open](std::wstring v) mutable {
              if (hist_idx.peek() >= 0) hist_idx.set(-1);
              if (add_menu_open.peek()) add_menu_open.set(false);
              ctrl->yieldComposerPresetNotice();
              ctrl->setComposerDraft(std::move(v));
            };
            // 弹层菜单整宽锚定在输入框卡片正上方 4px、16px 圆角、最高 400px 且止步于顶栏下方 84px
            mp.anchorAtCaret = false;
            mp.anchorRef = card_node_ref;
            mp.matchAnchorWidth = true;
            mp.placement = el::Placement::AboveStart;
            mp.dropdownMargin = 4.f;
            mp.dropdownRadius = 16.f;
            mp.dropdownMaxHeight = 400.f;
            mp.dropdownTopMargin = 84.f;
            mp.rowHeight = 34.f;
            mp.keepPrimaryOnActive = true;
            mp.borderless = true;
            mp.transparent = true;
            mp.focusRing = false;
            mp.autosize = true;
            mp.undoLimit = 100;
            // 仅对真实词表 /指令|/技能 与合法 @path/@session:<id> 做无边框蓝字高亮（带草稿缓存 O(1) 复用）
            auto& ref_cache = el::ui::UseMemo<InlineRefCache>(0xD52Eu, [] { return InlineRefCache{}; });
            const std::wstring& draft_ref = ctrl->composerDraft();
            const std::wstring& cur_ws = ctrl->activeWorkspacePath();
            const std::string& cur_lang = ctrl->config().language;
            if (ref_cache.draft != draft_ref || ref_cache.accent != pal.accent ||
                ref_cache.workspace != cur_ws || ref_cache.lang != cur_lang) {
              ref_cache.draft = draft_ref;
              ref_cache.accent = pal.accent;
              ref_cache.workspace = cur_ws;
              ref_cache.lang = cur_lang;
              ref_cache.spans.clear();
              if (draft_ref.find(L'/') != std::wstring::npos || draft_ref.find(L'@') != std::wstring::npos) {
                std::unordered_set<std::wstring> slash_lexicon;
                if (draft_ref.find(L'/') != std::wstring::npos) {
                  for (const auto& sc : ctrl->listComposerSlashCommands()) {
                    if (!sc.name.empty()) slash_lexicon.insert(toLowerWideRef(sc.name));
                    if (!sc.label.empty()) slash_lexicon.insert(toLowerWideRef(sc.label));
                  }
                  for (const auto& sk : ctrl->listComposerSkills()) {
                    if (!sk.name.empty()) slash_lexicon.insert(toLowerWideRef(sk.name));
                  }
                }
                ref_cache.spans = scanComposerInlineRefs(draft_ref, slash_lexicon, pal.accent);
              }
            }
            mp.chips = ref_cache.spans.empty() ? nullptr : &ref_cache.spans;
            mp.onChipClick = [ctrl](int, std::wstring_view chip) {
              if (chip.starts_with(L"@session:")) {
                ctrl->selectSession(utf::wideToUtf8(chip.substr(9)));
              } else if (!chip.empty() && chip.front() == L'@') {
                std::wstring p(chip.substr(1));
                if (p.size() >= 2 && p.front() == L'"' && p.back() == L'"') p = p.substr(1, p.size() - 2);
                ctrl->openWorkspaceFileInDock(p);
              } else if (chip.size() > 1 && chip.front() == L'/') {
                ctrl->openSkillInDock(chip.substr(1));
              }
            };
            mp.onPasteImage = [ctrl](const el::ClipboardImage& img) {
              return ctrl->addPendingClipboardImage(img);
            };
            mp.onPasteFiles = [ctrl](const std::vector<std::wstring>& files) {
              return ctrl->handleComposerPasteFiles(files);
            };
            mp.commandRequest = edit_cmd_req.get();
            mp.onDropFiles = [ctrl](const std::vector<std::wstring>& files) {
              ctrl->addDroppedFiles(files);
            };
            mp.onKeyDown = [ctrl, hist_idx, saved_draft_before_hist, caret_at_end, caret_end_seq,
                            add_menu_open, add_menu_active, add_menu_scroll, add_menu_items,
                            executeAddMenuCommand, trimWide](el::Event& e) mutable -> bool {
              if (e.type != el::EventType::KeyDown) return false;
              // "+" 全宽指令菜单打开时优先由组合框键盘处理 Esc / ↑ / ↓ / Enter / Tab
              if (add_menu_open.peek()) {
                if (e.vk == el::Key::kEscape) {
                  add_menu_open.set(false);
                  e.stop();
                  return true;
                }
                const int cnt = static_cast<int>(add_menu_items.size());
                if ((e.vk == el::Key::kUp || e.vk == el::Key::kDown) && cnt > 0) {
                  const int dir = (e.vk == el::Key::kDown) ? 1 : -1;
                  const int cur = std::clamp(add_menu_active.peek(), 0, cnt - 1);
                  const int next = (cur + dir + cnt) % cnt;
                  add_menu_active.set(next);
                  // 按分组头与行高同步滚动目标行进入视口
                  float top = 0.f;
                  for (int i = 0; i < next; ++i) {
                    const bool ns = !add_menu_items[static_cast<size_t>(i)].section.empty() &&
                                    (i == 0 || add_menu_items[static_cast<size_t>(i)].section !=
                                                   add_menu_items[static_cast<size_t>(i - 1)].section);
                    if (ns) top += 23.f + (i > 0 ? 3.f : 0.f);
                    top += 34.f;
                  }
                  const bool ns_next = !add_menu_items[static_cast<size_t>(next)].section.empty() &&
                                       (next == 0 || add_menu_items[static_cast<size_t>(next)].section !=
                                                         add_menu_items[static_cast<size_t>(next - 1)].section);
                  if (ns_next) top += 23.f + (next > 0 ? 3.f : 0.f);
                  float off = add_menu_scroll.peek();
                  if (top < off) off = top;
                  else if (top + 34.f > off + 392.f) off = top + 34.f - 392.f;
                  add_menu_scroll.set(std::max(0.f, off));
                  e.stop();
                  return true;
                }
                if ((e.vk == el::Key::kEnter || e.vk == el::Key::kTab) && cnt > 0) {
                  const int idx = std::clamp(add_menu_active.peek(), 0, cnt - 1);
                  add_menu_open.set(false);
                  executeAddMenuCommand(add_menu_items[static_cast<size_t>(idx)]);
                  e.stop();
                  return true;
                }
              }
              // 正在语音录音时按 Esc 优先取消录音
              if (e.vk == el::Key::kEscape && !e.ctrl && !e.alt && !e.shift) {
                if (auto vsvc = ctrl->pluginManager().services().get<plugin::VoiceInputService>();
                    vsvc && vsvc->isRecording()) {
                  vsvc->cancelRecording();
                  e.stop();
                  return true;
                }
              }
              if (e.vk == el::Key::kEnter && !e.shift && !e.alt) {
                if (e.repeat) {
                  e.stop();
                  return true;
                }
                const std::wstring cur_trimmed = trimWide(ctrl->composerDraft());
                if (ctrl->isAgentRunning()) {
                  if (e.ctrl && cur_trimmed.empty() && ctrl->pendingAttachments().empty() &&
                      ctrl->hasNextTurnQueue()) {
                    ctrl->steerAllQueuedPrompts();
                    e.stop();
                    return true;
                  }
                  ctrl->sendPrompt(e.ctrl);
                  hist_idx.set(-1);
                  e.stop();
                  return true;
                }
                // 空闲态 Enter 与 Ctrl+Enter 均发送
                ctrl->sendPrompt(false);
                hist_idx.set(-1);
                e.stop();
                return true;
              }
              // 会话级提示词历史回溯（仅草稿为空，或历史态且光标在末尾时响应 ↑/↓，不劫持多行内光标移动）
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
            // 右键编辑菜单（复用 Input 内部编辑与三级剪贴板管线，按实时选区/撤销栈精准同步可用态）
            const bool has_draft = !ctrl->composerDraft().empty();
            const el::ui::InputEditState es = edit_state.get();
            std::vector<el::ui::ContextMenuItem> composer_ctx_items = {
                {L"undo", std::wstring(ctrl->tr(L"撤销", L"Undo")), {}, L"Ctrl+Z", !es.canUndo || mp.readonly},
                {L"redo", std::wstring(ctrl->tr(L"重做", L"Redo")), {}, L"Ctrl+Y", !es.canRedo || mp.readonly},
                {L"cut", std::wstring(ctrl->tr(L"剪切", L"Cut")), {}, L"Ctrl+X", !es.hasSelection || mp.readonly, true},
                {L"copy", std::wstring(ctrl->tr(L"复制", L"Copy")), {}, L"Ctrl+C", !es.hasSelection},
                {L"paste", std::wstring(ctrl->tr(L"粘贴", L"Paste")), {}, L"Ctrl+V", mp.readonly},
                {L"select_all", std::wstring(ctrl->tr(L"全选", L"Select All")), {}, L"Ctrl+A", !has_draft, true},
            };
            el::ui::ContextMenuProps cm;
            cm.items = &composer_ctx_items;
            cm.minWidth = 176.f;
            cm.onCommand = [edit_cmd_req](const std::wstring& key) mutable {
              el::ui::InputEditCommand cmd = el::ui::InputEditCommand::None;
              if (key == L"undo") cmd = el::ui::InputEditCommand::Undo;
              else if (key == L"redo") cmd = el::ui::InputEditCommand::Redo;
              else if (key == L"cut") cmd = el::ui::InputEditCommand::Cut;
              else if (key == L"copy") cmd = el::ui::InputEditCommand::Copy;
              else if (key == L"paste") cmd = el::ui::InputEditCommand::Paste;
              else if (key == L"select_all") cmd = el::ui::InputEditCommand::SelectAll;
              if (cmd != el::ui::InputEditCommand::None) {
                el::ui::InputCommandRequest next = edit_cmd_req.peek();
                next.seq += 1u;
                next.cmd = cmd;
                edit_cmd_req.set(next);
              }
            };
            el::ui::ContextMenu(
                cm,
                [&]() { el::ui::Mention(mp, el::Mod().fillMaxWidth().padding(4.f, 0.f, 4.f, 0.f)); },
                el::Mod().fillMaxWidth());
          });

          // 底部工具栏（常规宽度下由弹性占位严格左右对齐，极窄视口自动换行防裁切）
          el::Modifier bar_mod = el::Mod().fillMaxWidth().padding(4.f, 0.f, 4.f, 0.f).gapSize(10.f).alignItems(el::Align::Center);
          if (max_w < 460.f) bar_mod.wrapItems(true);
          el::ui::Row(std::move(bar_mod), [&]() {
                el::ui::Row(el::Mod().gapSize(12.f).alignItems(el::Align::Center), [&]() {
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
                  renderPermissionPicker(ctrl, pal);
                  renderComposerPresetSeat(ctrl, pal, max_w, [focus_composer_seq]() mutable {
                    focus_composer_seq.set(focus_composer_seq.peek() + 1u);
                  });

                  // Plan 模式激活胶囊（显式 Key、悬停微底色并切换关闭图标）
                  if (ctrl->isPlanMode()) {
                    el::ui::Key(0xD530u, [&]() {
                      auto plan_hover = el::ui::UseState(false);
                      renderDshTooltip(
                          ctrl->tr(L"点击退出 Plan 模式", L"Click to exit Plan mode"),
                          el::Placement::AboveCenter,
                          [&]() {
                            const el::Color pill_bg =
                                plan_hover.get() ? pal.bg_preview_badge.mix(pal.accent, 0.10f) : pal.bg_preview_badge;
                            el::ui::Row(
                                el::Mod().fixedHeight(28.f).background(pill_bg).radius(8.f).padding(8.f, 0.f).gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                                [ctrl, plan_hover](el::Event& ev) mutable {
                                  if (ev.type == el::EventType::PointerEnter) { plan_hover.set(true); return false; }
                                  if (ev.type == el::EventType::PointerLeave) { plan_hover.set(false); return false; }
                                  if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                    ctrl->togglePlanMode();
                                    ev.stop();
                                    return true;
                                  }
                                  return false;
                                },
                                [&]() {
                                  renderDshIcon(plan_hover.get() ? DshIcon::CloseCircle : DshIcon::PlanOutline,
                                                14.f, pal.text_preview_badge);
                                  emitCompText(ctrl->tr(L"Plan", L"Plan"), 13.f, el::Tk::kColorPrimary, 500);
                                });
                          },
                          {}, 450);
                    });
                  }

                  ctrl->uiPluginHost().renderComposerLeftSlot(pal);
                });

                el::ui::Box(el::Mod().growWeight(1.f));

                el::ui::Row(el::Mod().gapSize(12.f).alignItems(el::Align::Center), [&]() {
                  ctrl->uiPluginHost().renderComposerRightSlot(pal);
                  renderModelEffortPicker(ctrl, pal);

                  const bool running = ctrl->isAgentRunning();
                  const bool awaiting_input =
                      ctrl->pendingApproval().has_value() || ctrl->pendingUserQuestion().has_value();
                  const bool can_send = !trimmed_draft.empty() || !ctrl->pendingAttachments().empty();
                  const bool busy_send = running && can_send;
                  const bool can_retry = !running && !can_send && ctrl->canRetryLastTurn();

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
                    const bool is_slash_cmd = trimWide(ctrl->composerDraft()).starts_with(L"/");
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
              });
        });
      const bool can_drop_session =
          !(ctrl->activeSubagentLineage().is_subagent && !ctrl->activeSubagentLineage().continuable);
      renderComposerSessionDropOverlay(ctrl, pal, can_drop_session);
    });

    renderComposerAddMenuOverlay(ctrl, pal, card_node_ref, add_menu_open, add_menu_active, add_menu_scroll,
                                 add_menu_items, executeAddMenuCommand);
    renderComposerCommandPopup(ctrl, pal, card_node_ref, [focus_composer_seq]() mutable {
      focus_composer_seq.set(focus_composer_seq.peek() + 1u);
    });
    renderAttachmentLightbox(ctrl, pal, lightbox_path);
  });
}

}  // namespace dsh::ui
