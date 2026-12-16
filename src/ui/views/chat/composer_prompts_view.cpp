#include "ui/views/chat/composer_prompts_view.h"

#include "ui/theme/motion_primitives.h"

#include "base/utf.h"
#include "ui/state/session_log_ops.h"
#include "ui/views/chat/chat_views.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

// 解析选项文案中的「(Recommended) / （推荐）」尾缀，拆出纯净文案与推荐标记
struct ParsedOptionLabel {
  std::wstring clean_label;
  bool recommended = false;
};

ParsedOptionLabel parseRecommendedOption(const std::string& raw_u8) {
  std::wstring s = utf::utf8ToWide(raw_u8);
  static const wchar_t* kTags[] = {
      L" (Recommended)", L"(Recommended)", L" (recommended)", L"(recommended)",
      L"（推荐）", L" （推荐）", L" (推荐)", L"(推荐)",
  };
  for (const wchar_t* tag : kTags) {
    const std::wstring_view tv(tag);
    if (s.size() >= tv.size() && std::wstring_view(s).ends_with(tv)) {
      s.resize(s.size() - tv.size());
      while (!s.empty() && s.back() == L' ') s.pop_back();
      return {std::move(s), true};
    }
  }
  return {std::move(s), false};
}

// 提取 Markdown 方案首段非标题摘要（供 PlanReview 席位快速预览）
std::wstring extractPlanFirstParagraph(const std::wstring& md) {
  std::wstring out;
  size_t pos = 0;
  while (pos < md.size()) {
    size_t nl = md.find(L'\n', pos);
    std::wstring line = (nl == std::wstring::npos) ? md.substr(pos) : md.substr(pos, nl - pos);
    pos = (nl == std::wstring::npos) ? md.size() : nl + 1;
    while (!line.empty() && (line.front() == L' ' || line.front() == L'\t' || line.front() == L'\r')) line.erase(line.begin());
    while (!line.empty() && (line.back() == L' ' || line.back() == L'\t' || line.back() == L'\r')) line.pop_back();
    if (line.empty()) {
      if (!out.empty()) break;
      continue;
    }
    if (line.front() == L'#' || line.starts_with(L"```")) {
      if (!out.empty()) break;
      continue;
    }
    if (!out.empty()) out.push_back(L' ');
    out += line;
    if (out.size() >= 180) {
      out.resize(180);
      out += L"…";
      break;
    }
  }
  return out;
}

// 统一原位席位卡片外壳（focusable=true + 挂载自动 requestFocus，确保 Enter/Esc/1-9 立即可用；20px 圆角，宽度对齐 content_w）
void renderSeatCardShell(const DshPalette& pal,
                         bool dark,
                         uint64_t focus_key,
                         bool warm_warning,
                         float card_w,
                         el::EventFn on_event,
                         el::Slot content,
                         bool full_bleed = false) {
  const el::Color stroke = warm_warning
                               ? pal.warning.withAlpha(dark ? 0.50f : 0.60f)
                               : (dark ? el::Color(0x24FFFFFFu) : el::Color(0x1C000000u));
  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Column;
  spec.hitTestable = true;
  spec.focusable = true;
  spec.customFocusRing = true;  // 交互卡外壳自带语义边框，挂载落焦用于快捷键捕获而不叠加外焦环
  spec.onEvent = std::move(on_event);
  auto ref_box = el::ui::UseMemo<std::shared_ptr<el::NodeRef>>(1u, []() { return std::make_shared<el::NodeRef>(); });
  el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::Center), [&]() {
    el::Modifier m = el::Mod()
                         .fixedWidth(std::max(320.f, card_w))
                         .background(pal.bg_elevated)
                         .border(stroke, 1.f)
                         .radius(20.f)
                         .clipContent();
    if (!full_bleed) m.padding(16.f, 14.f).gapSize(12.f);
    *ref_box = el::Emit(spec, std::move(m), std::move(content));
  });
  // 延迟至 reconcileTree 节点落位后再请求焦点，确保首次挂载即激活 Enter/Esc/1-9 快捷键
  el::ui::UseEffect(focus_key, [ref_box]() {
    el::postDelayed(0.0, [ref_box]() {
      if (ref_box && ref_box->valid()) {
        el::requestFocus(*ref_box, false);
      }
    });
  });
}

// 轻量文本渲染辅助（收拢重复的 FontSpec + TextProps 模板代码）
void renderLabel(std::wstring_view text, float size, el::TokenId color,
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

// 原位工具权限审批席位（暖琥珀警示边框与头栏、自动聚焦支持 Enter/Esc、右对齐拒绝/始终允许/允许一次）
// 提取审批参数中的高频字段（description/command/file_path/url）做可读预览，非 JSON 时原样回退
std::wstring formatApprovalPreview(const std::wstring& raw) {
  try {
    const auto j = nlohmann::json::parse(utf::wideToUtf8(raw));
    if (!j.is_object()) return raw;
    std::wstring out;
    auto pushLine = [&](std::wstring line) {
      if (!out.empty()) out.push_back(L'\n');
      out += std::move(line);
    };
    auto strVal = [&](const char* k) -> std::string {
      return (j.contains(k) && j[k].is_string()) ? j[k].get<std::string>() : std::string{};
    };
    if (auto s = strVal("description"); !s.empty()) pushLine(utf::utf8ToWide(s));
    if (auto s = strVal("command"); !s.empty()) pushLine(L"$ " + utf::utf8ToWide(s));
    else if (auto s2 = strVal("cmd"); !s2.empty()) pushLine(L"$ " + utf::utf8ToWide(s2));
    if (auto s = strVal("file_path"); !s.empty()) pushLine(L"file: " + utf::utf8ToWide(s));
    else if (auto s2 = strVal("path"); !s2.empty()) pushLine(L"path: " + utf::utf8ToWide(s2));
    if (auto s = strVal("url"); !s.empty()) pushLine(L"url: " + utf::utf8ToWide(s));
    return out.empty() ? raw : out;
  } catch (...) {
    return raw;
  }
}

void renderApprovalSeat(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, float seat_w) {
  const auto& approval = ctrl->pendingApproval();
  if (!approval.has_value()) return;
  const bool dark = ctrl->isDarkTheme();
  const uint64_t ap_key = std::hash<std::string>{}("ap:" + approval->call_id);

  el::ui::Key(ap_key, [&]() {
    auto risk_open = el::ui::UseState(false);
    auto risk_hide = el::ui::UseState(std::make_shared<std::function<void()>>());
    renderSeatCardShell(
        pal, dark, ap_key, true, seat_w,
        [ctrl, risk_open, risk_hide](el::Event& ev) mutable {
          if (ev.type == el::EventType::KeyDown && !ev.repeat) {
            if (ev.vk == el::Key::kEscape) {
              if (risk_open.peek()) {
                if (risk_hide.peek() && *risk_hide.peek()) (*risk_hide.peek())();
                risk_open.set(false);
              } else {
                ctrl->resolveApproval(false, "User denied in composer seat");
              }
              ev.stop();
              return true;
            }
            if (ev.vk == el::Key::kEnter && !ev.shift && !ev.ctrl && !ev.alt && !risk_open.peek()) {
              ctrl->resolveApproval(true);
              ev.stop();
              return true;
            }
          }
          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
            ev.stop();
            return true;
          }
          return false;
        },
        [&]() {
          // 通栏暖琥珀状态眉栏（风险说明改用可点击滚动 420px 浮层，Esc 优先关浮层不误拒审批）
          const std::wstring block_reason = ctrl->uiPluginHost().approvalReasonForCall(approval->call_id);
          el::ui::Row(
              el::Mod().fillMaxWidth().background(pal.warning.withAlpha(dark ? 0.14f : 0.10f))
                  .padding(16.f, 10.f).gapSize(8.f).alignItems(el::Align::Center),
              [&]() {
                renderStateDot(SessionDotState::Warning, pal.warning, 14.f);
                renderLabel(ctrl->tr(L"等待审批", L"Waiting for approval"), 12.5f, el::Tk::kColorWarning, 600);
                renderLabel(L"·", 12.f, el::Tk::kColorTextDisabled);
                renderLabel(approval->tool_name, 12.5f, el::Tk::kColorTextPrimary, 600, el::Tk::kFontMono, true,
                            el::Mod().growWeight(1.f));
                el::ui::Key(0x617072736EULL, [&]() {
                  if (!block_reason.empty()) {
                    el::ui::PopoverProps rpp;
                    rpp.trigger = el::ui::PopoverTrigger::Click;
                    rpp.placement = el::Placement::AboveEnd;
                    rpp.showArrow = false;
                    rpp.menuSurface = true;
                    rpp.paddingX = 12.f;
                    rpp.paddingY = 10.f;
                    rpp.anchorMargin = 6.f;
                    rpp.autoClose = true;
                    rpp.width = 420.f;
                    rpp.onReady = [risk_hide](std::function<void()> h) {
                      if (risk_hide.peek()) *risk_hide.peek() = std::move(h);
                    };
                    rpp.onOpenChange = [risk_open](bool v) mutable { risk_open.set(v); };
                    el::ui::Popover(
                        rpp,
                        [&]() {
                          el::ui::Row(
                              el::Mod().fixedHeight(20.f).padding(7.f, 0.f).gapSize(4.f).radius(999.f)
                                  .background(pal.warning.withAlpha(0.18f)).alignItems(el::Align::Center)
                                  .cursorShape(el::CursorShape::Hand),
                              [&]() {
                                renderDshIcon(DshIcon::InfoCircle, 12.f, pal.warning);
                                renderLabel(ctrl->tr(L"风险说明", L"Risk note"), 11.f, el::Tk::kColorWarning, 500);
                              });
                        },
                        [&]() {
                          (void)renderBoundedScrollContainer(
                              240.f, false, el::Color(0u), 0.f, 0.f, 0.f,
                              [&]() {
                                renderLabel(block_reason, 12.5f, el::Tk::kColorTextSecondary, 400,
                                            el::Tk::kFontBase, false, el::Mod().fillMaxWidth());
                              });
                        });
                  }
                });
              });

          el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 14.f).gapSize(12.f), [&]() {
            // 参数预览块（对齐原版 336px 滚动上限，提取命令/路径等高频字段友好展示）
            if (!approval->arguments.empty()) {
              const std::wstring formatted_preview = formatApprovalPreview(approval->arguments);
              el::ui::Scroll(
                  el::ui::ScrollProps{},
                  el::Mod().fillMaxWidth().maxSize(10000.f, 336.f).background(pal.bg_subtle)
                      .border(pal.border_hairline, 0.5f).radius(12.f).padding(10.f, 8.f),
                  [&]() {
                    renderLabel(formatted_preview, static_cast<float>(ctrl->codeFontSizePx()),
                                el::Tk::kColorTextRegular, 400, el::Tk::kFontMono, false, el::Mod().fillMaxWidth());
                  });
            }

            // 对齐原版 ApprovalCard 按钮层级：拒绝为轮廓悬停红底；若支持「始终允许」则其升为主按钮、「允许一次」退为轮廓按钮
            const bool can_always =
                InteractionGate::canAlwaysAllowTool(utf::wideToUtf8(approval->tool_name), approval->is_mutating);
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              el::ui::Box(el::Mod().growWeight(1.f));

              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(28.f).padding(10.f, 0.f).alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.hover_danger, 8.f, pal.border_card, 0.5f,
                  el::ui::makeActivatableHandler([ctrl]() { ctrl->resolveApproval(false, "User denied in composer seat"); }),
                  [&]() { renderLabel(ctrl->tr(L"拒绝", L"Deny"), 12.5f, el::Tk::kColorDanger, 500); },
                  pal.danger.withAlpha(0.18f), true);

              el::ui::ButtonProps allow;
              allow.label = ctrl->tr(L"允许一次", L"Allow once");
              allow.type = can_always ? el::ui::ButtonType::Default : el::ui::ButtonType::Primary;
              allow.size = el::ControlSize::Sm;
              allow.onClick = [ctrl]() { ctrl->resolveApproval(true); };
              el::ui::Button(allow);

              if (can_always) {
                el::ui::ButtonProps always;
                always.label = ctrl->tr(L"始终允许", L"Always allow");
                always.type = el::ui::ButtonType::Primary;
                always.size = el::ControlSize::Sm;
                always.onClick = [ctrl]() { ctrl->resolveApproval(true, {}, true); };
                el::ui::Button(always);
              }
            });
          });
        },
        true);
  });
}

// 原位澄清提问向导席位（对齐原版 AskQuestionPanel：仅预选推荐项、限高滚动、多行自定义回答、末题保留单题跳过、非空校验）
void renderQuestionSeat(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, float seat_w) {
  const auto& uq = ctrl->pendingUserQuestion();
  if (!uq.has_value() || uq->questions.empty()) return;
  const bool dark = ctrl->isDarkTheme();
  const uint64_t q_key = std::hash<std::string>{}("uq:" + uq->call_id);

  el::ui::Key(q_key, [&]() {
    auto uq_call_id = el::ui::UseState(std::string{});
    auto page_st = el::ui::UseState<size_t>(0);
    auto minimized_st = el::ui::UseState(false);
    auto choices_st = el::ui::UseState(std::vector<std::vector<std::string>>{});
    auto custom_st = el::ui::UseState(std::vector<std::wstring>{});
    auto skipped_st = el::ui::UseState(std::vector<bool>{});
    auto touched_st = el::ui::UseState(std::vector<bool>{});
    auto custom_focused = el::ui::UseState(false);

    // 从 AppController 持久化向导草稿恢复已选答案与页码（切换会话不丢进度）；仅首次预选 Recommended 选项
    const std::string req_id = uq->call_id;
    if (uq_call_id.peek() != req_id) {
      uq_call_id.mutate() = req_id;
      minimized_st.mutate() = false;
      auto& draft = ctrl->questionWizardDraft(req_id);
      if (draft.answers.size() == uq->questions.size() && draft.custom_inputs.size() == uq->questions.size()) {
        page_st.mutate() = std::min(draft.cur_idx, uq->questions.size() - 1);
        std::vector<std::vector<std::string>> restored(uq->questions.size());
        for (size_t qi = 0; qi < uq->questions.size(); ++qi) {
          for (const auto& w : draft.answers[qi]) restored[qi].push_back(utf::wideToUtf8(w));
        }
        choices_st.mutate() = std::move(restored);
        custom_st.mutate() = draft.custom_inputs;
        touched_st.mutate() = (draft.touched.size() == uq->questions.size())
                                  ? draft.touched
                                  : std::vector<bool>(uq->questions.size(), false);
      } else {
        page_st.mutate() = 0;
        std::vector<std::vector<std::string>> init_c(uq->questions.size());
        for (size_t qi = 0; qi < uq->questions.size(); ++qi) {
          const auto& q = uq->questions[qi];
          for (const auto& opt : q.options) {
            if (parseRecommendedOption(opt.label).recommended) {
              init_c[qi].push_back(opt.label);
              if (!q.multi_select) break;
            }
          }
        }
        choices_st.mutate() = std::move(init_c);
        custom_st.mutate() = std::vector<std::wstring>(uq->questions.size());
        touched_st.mutate() = std::vector<bool>(uq->questions.size(), false);
      }
      skipped_st.mutate() = std::vector<bool>(uq->questions.size(), false);
      custom_focused.mutate() = false;
    }

    auto syncDraftToCtrl = [ctrl, req_id, page_st, choices_st, custom_st, touched_st]() {
      auto& d = ctrl->questionWizardDraft(req_id);
      d.cur_idx = page_st.peek();
      const auto& ch = choices_st.peek();
      d.answers.assign(ch.size(), {});
      for (size_t qi = 0; qi < ch.size(); ++qi) {
        for (const auto& s : ch[qi]) d.answers[qi].push_back(utf::utf8ToWide(s));
      }
      d.custom_inputs = custom_st.peek();
      d.touched = touched_st.peek();
    };

    const size_t total_q = uq->questions.size();
    const size_t cur_idx = std::min(page_st.get(), total_q - 1);
    const auto& cur_q = uq->questions[cur_idx];
    const auto cur_choices = choices_st.get();
    const auto cur_custom = custom_st.get();

    auto hasAnswerAt = [&](size_t idx) -> bool {
      if (idx < cur_choices.size() && !cur_choices[idx].empty()) return true;
      if (idx < cur_custom.size()) {
        for (wchar_t ch : cur_custom[idx]) {
          if (!std::iswspace(ch)) return true;
        }
      }
      return false;
    };
    const bool cur_has_answer = hasAnswerAt(cur_idx);

    auto findFirstUnanswered = [choices_st, custom_st, skipped_st, total_q](size_t ignore_idx) -> std::optional<size_t> {
      const auto chs = choices_st.peek();
      const auto cus = custom_st.peek();
      const auto skp = skipped_st.peek();
      for (size_t i = 0; i < total_q; ++i) {
        if (i == ignore_idx) continue;
        if (i < skp.size() && skp[i]) continue;
        if (i < chs.size() && !chs[i].empty()) continue;
        bool has_cu = false;
        if (i < cus.size()) {
          for (wchar_t ch : cus[i]) {
            if (!std::iswspace(ch)) { has_cu = true; break; }
          }
        }
        if (!has_cu) return i;
      }
      return std::nullopt;
    };

    auto trimWide = [](std::wstring s) -> std::wstring {
      size_t b = 0;
      while (b < s.size() && std::iswspace(s[b])) ++b;
      size_t e = s.size();
      while (e > b && std::iswspace(s[e - 1])) --e;
      return s.substr(b, e - b);
    };

    auto feedback_st = el::ui::UseState<std::wstring>(std::wstring{});
    auto goToPage = [page_st, custom_focused, feedback_st, syncDraftToCtrl](size_t target, std::wstring msg = {}) mutable {
      page_st.set(target);
      custom_focused.set(false);
      feedback_st.set(std::move(msg));
      syncDraftToCtrl();
    };
    auto missingQuestionMsg = [ctrl](size_t idx) {
      return ctrl->isEnglish()
                 ? (L"Please answer or skip question " + std::to_wstring(idx + 1) + L" first")
                 : (L"请先完成或跳过第 " + std::to_wstring(idx + 1) + L" 题");
    };
    // 提交时剥离选项中的「(Recommended) / （推荐）」展示尾缀并清空向导草稿
    auto cleanSubmittedAnswers = [trimWide](std::vector<std::vector<std::string>> answers,
                                            const std::vector<std::wstring>& customs) {
      for (size_t i = 0; i < answers.size(); ++i) {
        for (auto& a : answers[i]) {
          a = utf::wideToUtf8(parseRecommendedOption(a).clean_label);
        }
        if (i < customs.size()) {
          const std::wstring trimmed = trimWide(customs[i]);
          if (!trimmed.empty()) answers[i].push_back(utf::wideToUtf8(trimmed));
        }
      }
      return answers;
    };
    auto submitAll = [ctrl, req_id, choices_st, custom_st, goToPage, missingQuestionMsg, feedback_st,
                      findFirstUnanswered, cleanSubmittedAnswers]() mutable {
      if (auto missing = findFirstUnanswered(SIZE_MAX); missing.has_value()) {
        goToPage(*missing, missingQuestionMsg(*missing));
        return;
      }
      feedback_st.set({});
      auto answers = cleanSubmittedAnswers(choices_st.peek(), custom_st.peek());
      ctrl->clearQuestionWizardDraft(req_id);
      ctrl->resolveUserQuestion(false, std::move(answers));
    };

    // 最小化折叠条与展开卡片使用独立 Key，确保两者 Hook 槽位互不冲突
    if (minimized_st.get()) {
      el::ui::Key(0x90A1u, [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().justifyContent(el::Justify::Center), [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fixedWidth(std::max(320.f, seat_w)).fixedHeight(44.f).padding(16.f, 0.f).gapSize(10.f)
                  .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
              pal.bg_elevated, pal.bg_hover, 20.f, pal.border_card, 1.f,
              [minimized_st](el::Event& ev) mutable {
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  minimized_st.set(false);
                  ev.stop();
                  return true;
                }
                return false;
              },
              [&]() {
                renderDshIcon(DshIcon::Sparkle, 15.f, pal.accent);
                const std::wstring q_text = utf::utf8ToWide(cur_q.question);
                const std::wstring banner =
                    (!q_text.empty() ? q_text : std::wstring(ctrl->tr(L"待确认澄清问题", L"Clarification needed"))) +
                    (total_q > 1 ? (L" (" + std::to_wstring(cur_idx + 1) + L"/" + std::to_wstring(total_q) + L")")
                                 : std::wstring{});
                renderLabel(banner, 13.f, el::Tk::kColorTextPrimary, 500, el::Tk::kFontBase, true, el::Mod().growWeight(1.f));
                renderLabel(ctrl->tr(L"点击展开", L"Expand"), 12.f, el::Tk::kColorPrimary);
                renderDshIcon(DshIcon::ChevronUp, 13.f, pal.accent);
              });
        });
      });
      return;
    }

    el::ui::Key(0x90A2u, [&]() {
    renderSeatCardShell(
        pal, dark, q_key, false, seat_w,
        [ctrl, req_id, choices_st, custom_st, skipped_st, touched_st, custom_focused, goToPage, syncDraftToCtrl,
         cur_idx, total_q, cur_q, cur_has_answer, submitAll](el::Event& ev) mutable {
          if (ev.type == el::EventType::KeyDown && !ev.repeat) {
            if (ev.vk == el::Key::kEscape) {
              ctrl->clearQuestionWizardDraft(req_id);
              ctrl->resolveUserQuestion(true);
              ev.stop();
              return true;
            }
            if (ev.vk == el::Key::kEnter && !ev.shift && !ev.ctrl && !ev.alt) {
              if (!cur_has_answer) return false;
              if (cur_idx + 1 < total_q) goToPage(cur_idx + 1);
              else submitAll();
              ev.stop();
              return true;
            }
            // 自定义输入框聚焦或带有修饰键时不劫持数字键，避免输入数字误切换选项
            if (!custom_focused.peek() && !ev.ctrl && !ev.alt &&
                ev.vk >= '1' && ev.vk <= '9') {
              const size_t oi = static_cast<size_t>(ev.vk - '1');
              if (oi < cur_q.options.size()) {
                auto next = choices_st.peek();
                if (cur_idx < next.size()) {
                  const std::string& lbl = cur_q.options[oi].label;
                  if (cur_q.multi_select) {
                    auto& vec = next[cur_idx];
                    auto it = std::find(vec.begin(), vec.end(), lbl);
                    if (it != vec.end()) vec.erase(it);
                    else vec.push_back(lbl);
                  } else {
                    next[cur_idx] = {lbl};
                    auto cu = custom_st.peek();
                    if (cur_idx < cu.size() && !cu[cur_idx].empty()) {
                      cu[cur_idx].clear();
                      custom_st.set(std::move(cu));
                    }
                  }
                  auto sk = skipped_st.peek();
                  if (cur_idx < sk.size() && sk[cur_idx]) {
                    sk[cur_idx] = false;
                    skipped_st.set(std::move(sk));
                  }
                  choices_st.set(std::move(next));
                  if (auto t = touched_st.peek(); cur_idx < t.size() && !t[cur_idx]) {
                    t[cur_idx] = true;
                    touched_st.set(std::move(t));
                  }
                  syncDraftToCtrl();
                  // 单选题按数字键与点击行为一致：有下一题时自动翻页
                  if (!cur_q.multi_select && cur_idx + 1 < total_q) {
                    goToPage(cur_idx + 1);
                  }
                }
                ev.stop();
                return true;
              }
            }
          }
          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
            ev.stop();
            return true;
          }
          return false;
        },
        [&]() {
          // 眉栏：分类标签 + 最小化 + 右上角关闭取消全部
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            renderLabel(cur_q.header.empty() ? ctrl->tr(L"需要确认", L"Needs input") : std::wstring_view(utf::utf8ToWide(cur_q.header)),
                        11.5f, el::Tk::kColorPrimary, 600);
            el::ui::Box(el::Mod().growWeight(1.f));
            renderDshTooltip(
                ctrl->tr(L"最小化提问面板", L"Minimize prompt"),
                el::Placement::AboveCenter,
                [&]() {
                  renderSmallIconBtn(
                      24.f, [&]() { renderDshIcon(DshIcon::ChevronDown, 13.f, pal.text_secondary); },
                      [minimized_st]() mutable { minimized_st.set(true); }, false, 6.f);
                });
            renderDshTooltip(
                ctrl->tr(L"取消全部提问 (Esc)", L"Cancel all (Esc)"),
                el::Placement::AboveCenter,
                [&]() {
                  renderSmallIconBtn(
                      24.f, [&]() { renderVecIcon(L"close", 12.f, pal.text_secondary); },
                      [ctrl, req_id]() {
                        ctrl->clearQuestionWizardDraft(req_id);
                        ctrl->resolveUserQuestion(true);
                      }, false, 6.f);
                });
          });

          renderLabel(utf::utf8ToWide(cur_q.question), 14.f, el::Tk::kColorTextPrimary, 600,
                      el::Tk::kFontBase, false, el::Mod().fillMaxWidth());

          // 260px 限高滚动选项列表（按题号 Key 隔离，翻页时自动复位滚动条至顶部）
          if (!cur_q.options.empty()) {
            el::ui::Key(static_cast<uint64_t>(0x90B0u + cur_idx), [&]() {
              (void)renderBoundedScrollContainer(
                  260.f, false, pal.bg_elevated, 0.f, 0.f, 0.f,
                  [&]() {
                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                      for (size_t oi = 0; oi < cur_q.options.size(); ++oi) {
                        const auto& opt = cur_q.options[oi];
                        const bool selected = (cur_idx < cur_choices.size()) &&
                                              (std::find(cur_choices[cur_idx].begin(), cur_choices[cur_idx].end(), opt.label) !=
                                               cur_choices[cur_idx].end());
                        const auto parsed = parseRecommendedOption(opt.label);
                        const el::Color row_bg = selected ? pal.accent.withAlpha(0.10f) : pal.bg_subtle;
                        const el::Color row_hover = selected ? pal.accent.withAlpha(0.14f) : pal.bg_hover;
                        const el::Color row_border = selected ? pal.accent.withAlpha(0.55f) : pal.border_hairline;

                        el::ui::Key(0xD5600000ULL ^ (static_cast<uint64_t>(cur_idx) << 8) ^ static_cast<uint64_t>(oi), [&]() {
                          renderHoverSurface(
                              el::LayoutKind::Row,
                              el::Mod().fillMaxWidth().padding(10.f, 8.f).gapSize(10.f)
                                  .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                              row_bg, row_hover, 12.f, row_border, 1.f,
                              [choices_st, custom_st, skipped_st, touched_st, goToPage, syncDraftToCtrl, cur_idx, total_q, multi = cur_q.multi_select,
                               lbl = opt.label, selected](el::Event& ev) mutable {
                                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                                  auto next = choices_st.peek();
                                  if (cur_idx < next.size()) {
                                    if (!multi) {
                                      next[cur_idx].clear();
                                      next[cur_idx].push_back(lbl);
                                      auto cu = custom_st.peek();
                                      if (cur_idx < cu.size() && !cu[cur_idx].empty()) {
                                        cu[cur_idx].clear();
                                        custom_st.set(std::move(cu));
                                      }
                                      choices_st.set(std::move(next));
                                      auto sk = skipped_st.peek();
                                      if (cur_idx < sk.size() && sk[cur_idx]) {
                                        sk[cur_idx] = false;
                                        skipped_st.set(std::move(sk));
                                      }
                                      if (auto t = touched_st.peek(); cur_idx < t.size() && !t[cur_idx]) {
                                        t[cur_idx] = true;
                                        touched_st.set(std::move(t));
                                      }
                                      syncDraftToCtrl();
                                      if (cur_idx + 1 < total_q) goToPage(cur_idx + 1);
                                    } else {
                                      auto& vec = next[cur_idx];
                                      vec.erase(std::remove(vec.begin(), vec.end(), lbl), vec.end());
                                      if (!selected) vec.push_back(lbl);
                                      choices_st.set(std::move(next));
                                      auto sk = skipped_st.peek();
                                      if (cur_idx < sk.size() && sk[cur_idx]) {
                                        sk[cur_idx] = false;
                                        skipped_st.set(std::move(sk));
                                      }
                                      if (auto t = touched_st.peek(); cur_idx < t.size() && !t[cur_idx]) {
                                        t[cur_idx] = true;
                                        touched_st.set(std::move(t));
                                      }
                                      syncDraftToCtrl();
                                    }
                                  }
                                  ev.stop();
                                  return true;
                                }
                                return false;
                              },
                              [&]() {
                                el::ui::Box(
                                    el::Mod().fixedWidth(20.f).fixedHeight(20.f).radius(cur_q.multi_select ? 5.f : 999.f)
                                        .background(selected ? pal.accent : pal.bg_elevated)
                                        .border(selected ? pal.accent : pal.border_card, 1.f)
                                        .alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                                    [&]() {
                                      if (selected) {
                                        renderVecIcon(L"check", 11.f, el::Color(0xFFFFFFFFu));
                                      } else {
                                        renderLabel(std::to_wstring(oi + 1), 11.f, el::Tk::kColorTextSecondary, 400, el::Tk::kFontMono);
                                      }
                                    });

                                el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                                    renderLabel(parsed.clean_label, 13.f, el::Tk::kColorTextPrimary, selected ? 600 : 500);
                                    if (parsed.recommended) {
                                      el::ui::Row(
                                          el::Mod().background(pal.bg_preview_badge).radius(5.f).padding(6.f, 1.f),
                                          [&]() { renderLabel(ctrl->tr(L"推荐", L"Recommended"), 10.5f, el::Tk::kColorPrimary, 600); });
                                    }
                                  });
                                  if (!opt.description.empty()) {
                                    renderLabel(utf::utf8ToWide(opt.description), 12.f, el::Tk::kColorTextSecondary);
                                  }
                                });
                              });
                        });
                      }
                    });
                  });
            });
          }

          // 多行自定义回答输入框（按题号独立 Key 隔离撤销栈与焦点态；无预设选项时自动聚焦）
          el::ui::Key(0x90C0u + static_cast<uint64_t>(cur_idx), [&]() {
            el::ui::InputProps cin;
            cin.value = (cur_idx < cur_custom.size()) ? cur_custom[cur_idx] : std::wstring{};
            cin.placeholder = ctrl->tr(L"其他补充说明（Enter 提交，Shift+Enter 换行）…",
                                       L"Other / custom answer (Enter to submit, Shift+Enter for newline)…");
            cin.multiline = true;
            cin.autosize = true;
            cin.autoFocus = cur_q.options.empty();
            cin.minLines = 1;
            cin.maxLines = 4;
            cin.size = el::ControlSize::Sm;
            cin.onFocus = [custom_focused]() mutable { custom_focused.set(true); };
            cin.onBlur = [custom_focused]() mutable { custom_focused.set(false); };
            cin.onChange = [custom_st, choices_st, skipped_st, touched_st, feedback_st, syncDraftToCtrl, cur_idx,
                            multi = cur_q.multi_select](std::wstring val) mutable {
              feedback_st.set({});
              if (!multi && !val.empty()) {
                auto c = choices_st.peek();
                if (cur_idx < c.size() && !c[cur_idx].empty()) {
                  c[cur_idx].clear();
                  choices_st.set(std::move(c));
                }
              }
              auto next = custom_st.peek();
              if (cur_idx < next.size()) next[cur_idx] = std::move(val);
              custom_st.set(std::move(next));
              auto sk = skipped_st.peek();
              if (cur_idx < sk.size() && sk[cur_idx]) {
                sk[cur_idx] = false;
                skipped_st.set(std::move(sk));
              }
              if (auto t = touched_st.peek(); cur_idx < t.size() && !t[cur_idx]) {
                t[cur_idx] = true;
                touched_st.set(std::move(t));
              }
              syncDraftToCtrl();
            };
            cin.onKeyDown = [goToPage, cur_idx, total_q, cur_has_answer, submitAll](el::Event& e) mutable {
              if (e.type == el::EventType::KeyDown && e.vk == el::Key::kEnter && !e.shift && !e.alt && !e.ctrl) {
                if (!cur_has_answer) { e.stop(); return true; }
                if (cur_idx + 1 < total_q) goToPage(cur_idx + 1);
                else submitAll();
                e.stop();
                return true;
              }
              return false;
            };
            el::ui::Input(cin, el::Mod().fillMaxWidth());
          });

          if (const auto& fb = feedback_st.get(); !fb.empty()) {
            renderLabel(fb, 11.5f, el::Tk::kColorWarning, 500, el::Tk::kFontBase, false, el::Mod().fillMaxWidth());
          }

          // 底部栏：分页器 + 单题跳过（末题跳过仅清空本题并提交前序回答）+ 下一步/提交
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            if (total_q > 1) {
              el::ui::Row(el::Mod().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                renderSmallIconBtn(
                    24.f, [&]() { renderDshIcon(DshIcon::ChevronLeft, 13.f, cur_idx > 0 ? pal.text_secondary : pal.text_muted); },
                    [goToPage, cur_idx]() mutable { if (cur_idx > 0) goToPage(cur_idx - 1); },
                    false, 6.f);
                const std::wstring pg = std::to_wstring(cur_idx + 1) + L" / " + std::to_wstring(total_q);
                renderLabel(pg, 11.5f, el::Tk::kColorTextSecondary, 400, el::Tk::kFontMono);
                renderSmallIconBtn(
                    24.f, [&]() { renderDshIcon(DshIcon::ChevronRight, 13.f, cur_idx + 1 < total_q ? pal.text_secondary : pal.text_muted); },
                    [goToPage, cur_idx, total_q]() mutable { if (cur_idx + 1 < total_q) goToPage(cur_idx + 1); },
                    false, 6.f);
              });
            }

            el::ui::Box(el::Mod().growWeight(1.f));

            el::ui::ButtonProps skip;
            skip.label = ctrl->tr(L"跳过", L"Skip");
            skip.size = el::ControlSize::Sm;
            skip.onClick = [ctrl, req_id, choices_st, custom_st, skipped_st, goToPage, missingQuestionMsg, feedback_st,
                            cur_idx, total_q, findFirstUnanswered, cleanSubmittedAnswers]() mutable {
              auto c = choices_st.peek();
              if (cur_idx < c.size()) c[cur_idx].clear();
              auto cu = custom_st.peek();
              if (cur_idx < cu.size()) cu[cur_idx].clear();
              auto sk = skipped_st.peek();
              if (cur_idx < sk.size()) sk[cur_idx] = true;
              choices_st.set(c);
              custom_st.set(cu);
              skipped_st.set(sk);
              if (cur_idx + 1 < total_q) {
                goToPage(cur_idx + 1);
              } else {
                if (auto missing = findFirstUnanswered(cur_idx); missing.has_value()) {
                  goToPage(*missing, missingQuestionMsg(*missing));
                  return;
                }
                feedback_st.set({});
                auto cleaned = cleanSubmittedAnswers(std::move(c), cu);
                ctrl->clearQuestionWizardDraft(req_id);
                ctrl->resolveUserQuestion(false, std::move(cleaned));
              }
            };
            el::ui::Button(skip);

            if (cur_idx + 1 < total_q) {
              el::ui::ButtonProps next_btn;
              next_btn.label = ctrl->tr(L"下一题", L"Next");
              next_btn.type = el::ui::ButtonType::Primary;
              next_btn.size = el::ControlSize::Sm;
              next_btn.disabled = !cur_has_answer;
              next_btn.onClick = [goToPage, cur_idx]() mutable { goToPage(cur_idx + 1); };
              el::ui::Button(next_btn);
            } else {
              el::ui::ButtonProps submit;
              submit.label = ctrl->tr(L"提交回答", L"Submit");
              submit.type = el::ui::ButtonType::Primary;
              submit.size = el::ControlSize::Sm;
              submit.disabled = !cur_has_answer;
              submit.onClick = submitAll;
              el::ui::Button(submit);
            }
          });
        });
    });
  });
}

// 原位实施方案审阅席位（接入 InteractionGate 同步阻塞审批：首次到达自动在右侧栏打开完整方案，Enter 批准 / Esc 关闭）
void renderPlanReviewSeat(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, float seat_w) {
  const auto& pq = ctrl->pendingUserQuestion();
  if (!pq.has_value() || !pq->isPlanReview() || pq->questions.empty()) return;
  const auto& q = pq->questions[0];
  const std::wstring plan_title =
      q.header.empty() ? std::wstring(ctrl->tr(L"实施方案", L"Implementation Plan")) : utf::utf8ToWide(q.header);
  const std::wstring plan_markdown = utf::utf8ToWide(q.detail);
  const bool dark = ctrl->isDarkTheme();
  const std::string sid = ctrl->activeSessionId();
  const uint64_t req_seq = pq->req_seq;
  const uint64_t pr_key = 0x504C414Eu ^ req_seq;

  el::ui::Key(pr_key, [&]() {
    // 托管至 AppController：切走再切回不重复强弹右侧 Dock，且保留修订展开态与意见草稿
    auto& review_ui = ctrl->planReviewUiState(sid, req_seq);
    if (!plan_markdown.empty() && review_ui.auto_opened_seq != req_seq) {
      review_ui.auto_opened_seq = req_seq;
      el::postDelayed(0.0, [ctrl, t = plan_title, md = plan_markdown]() {
        ctrl->openPlanInDock(t, md);
      });
    }
    const bool is_revising = review_ui.revising;
    const std::wstring cur_fb = review_ui.feedback;

    renderSeatCardShell(
        pal, dark, pr_key, true, seat_w,
        [ctrl, sid, req_seq](el::Event& ev) {
          if (ev.type == el::EventType::KeyDown && !ev.repeat) {
            auto& st = ctrl->planReviewUiState(sid, req_seq);
            if (ev.vk == el::Key::kEscape) {
              if (st.revising) {
                st.revising = false;
                ctrl->requestRecompose();
              } else {
                ctrl->resolveUserQuestion(/*cancelled=*/true, {});
              }
              ev.stop();
              return true;
            }
            if (ev.vk == el::Key::kEnter && !ev.shift && !ev.ctrl && !ev.alt && !st.revising) {
              ctrl->resolveUserQuestion(/*cancelled=*/false, {{"Approve"}});
              ev.stop();
              return true;
            }
          }
          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
            ev.stop();
            return true;
          }
          return false;
        },
        [&]() {
          // 通栏暖琥珀「计划待审」眉栏（对齐原版 Approval/PlanReview 视觉）
          el::ui::Row(
              el::Mod().fillMaxWidth().background(pal.warning.withAlpha(dark ? 0.14f : 0.10f))
                  .padding(16.f, 10.f).gapSize(8.f).alignItems(el::Align::Center),
              [&]() {
                renderStatusPulseDot(7.f, pal.warning, true);
                renderLabel(ctrl->tr(L"计划待审", L"Plan review"), 12.f, el::Tk::kColorWarning, 600);
                renderLabel(L"·", 12.f, el::Tk::kColorTextDisabled);
                renderLabel(plan_title, 12.5f, el::Tk::kColorTextPrimary, 600, el::Tk::kFontBase, true,
                            el::Mod().growWeight(1.f));
                if (!plan_markdown.empty()) {
                  el::ui::ButtonProps view_btn;
                  view_btn.label = ctrl->tr(L"在侧边栏查看", L"Open in sidebar");
                  view_btn.size = el::ControlSize::Sm;
                  view_btn.onClick = [ctrl, t = plan_title, md = plan_markdown]() {
                    ctrl->openPlanInDock(t, md);
                  };
                  el::ui::Button(view_btn);
                }
              });

          el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 14.f).gapSize(12.f), [&]() {
          const std::wstring summary = extractPlanFirstParagraph(plan_markdown);
          renderLabel(summary.empty()
                          ? ctrl->tr(L"方案已生成，批准后将自动退出 Plan 模式并开始实施。",
                                     L"Plan ready. Approving exits Plan mode and starts execution.")
                          : std::wstring_view(summary),
                      12.5f, el::Tk::kColorTextSecondary, 400, el::Tk::kFontBase, false, el::Mod().fillMaxWidth());

          // 内联修改意见输入框（展开自动聚焦，裁切空白后按 Enter 直接回传修订意见继续同轮修改）
          renderAnimatedDisclosure(
              is_revising,
              [&]() {
                auto trimFeedback = [](std::wstring s) -> std::wstring {
                  size_t b = 0;
                  while (b < s.size() && std::iswspace(s[b])) ++b;
                  size_t e = s.size();
                  while (e > b && std::iswspace(s[e - 1])) --e;
                  return s.substr(b, e - b);
                };
                auto submitRevision = [ctrl, sid, req_seq, trimFeedback]() {
                  auto& st = ctrl->planReviewUiState(sid, req_seq);
                  const std::wstring fb = trimFeedback(st.feedback);
                  if (fb.empty()) return;
                  st.feedback.clear();
                  st.revising = false;
                  ctrl->resolveUserQuestion(/*cancelled=*/false, {{"Keep planning", utf::wideToUtf8(fb)}});
                };
                el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                  el::ui::InputProps ip;
                  ip.value = cur_fb;
                  ip.placeholder = ctrl->tr(L"输入方案修改意见并按 Enter 发送…", L"Describe changes and press Enter…");
                  ip.size = el::ControlSize::Sm;
                  ip.autoFocus = true;
                  ip.onChange = [ctrl, sid, req_seq](std::wstring v) {
                    ctrl->planReviewUiState(sid, req_seq).feedback = std::move(v);
                    ctrl->requestRecompose();
                  };
                  ip.onKeyDown = [submitRevision](el::Event& e) mutable {
                    if (e.type == el::EventType::KeyDown && !e.repeat &&
                        e.vk == el::Key::kEnter && !e.shift && !e.alt && !e.ctrl) {
                      submitRevision();
                      e.stop();
                      return true;
                    }
                    return false;
                  };
                  el::ui::Input(ip, el::Mod().growWeight(1.f));

                  el::ui::ButtonProps send_rev;
                  send_rev.label = ctrl->tr(L"发送意见", L"Send feedback");
                  send_rev.type = el::ui::ButtonType::Primary;
                  send_rev.size = el::ControlSize::Sm;
                  send_rev.disabled = trimFeedback(cur_fb).empty();
                  send_rev.onClick = submitRevision;
                  el::ui::Button(send_rev);
                });
              });

          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            el::ui::ButtonProps reject_btn;
            reject_btn.label = ctrl->tr(L"忽略", L"Dismiss");
            reject_btn.size = el::ControlSize::Sm;
            reject_btn.onClick = [ctrl]() { ctrl->resolveUserQuestion(/*cancelled=*/true, {}); };
            el::ui::Button(reject_btn);

            el::ui::Box(el::Mod().growWeight(1.f));

            el::ui::ButtonProps rev_btn;
            rev_btn.label = is_revising ? ctrl->tr(L"取消修改", L"Cancel")
                                        : ctrl->tr(L"提出修改意见", L"Request changes");
            rev_btn.size = el::ControlSize::Sm;
            rev_btn.onClick = [ctrl, sid, req_seq]() {
              auto& st = ctrl->planReviewUiState(sid, req_seq);
              st.revising = !st.revising;
              ctrl->requestRecompose();
            };
            el::ui::Button(rev_btn);

            el::ui::ButtonProps approve_btn;
            approve_btn.label = ctrl->tr(L"批准并执行", L"Approve & Execute");
            approve_btn.type = el::ui::ButtonType::Primary;
            approve_btn.size = el::ControlSize::Sm;
            approve_btn.onClick = [ctrl]() { ctrl->resolveUserQuestion(/*cancelled=*/false, {{"Approve"}}); };
            el::ui::Button(approve_btn);
          });
          });
        },
        true);
  });
}

// 空工作区引导席位：点击虚线槽上方弹出工作区选择浮层（已有工作区切换 / 添加本地 / 连接 SSH）
void renderNoWorkspaceSeat(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal) {
  el::ui::Key(0xD555u, [&]() {
    auto hide_fn = el::ui::UseState(std::make_shared<std::function<void()>>());
    el::ui::PopoverProps pp;
    pp.placement = el::Placement::AboveCenter;
    pp.trigger = el::ui::PopoverTrigger::Click;
    pp.showArrow = false;
    pp.autoClose = true;
    pp.width = 300.f;
    pp.onReady = [hide_fn](std::function<void()> h) {
      if (hide_fn.peek()) *hide_fn.peek() = std::move(h);
    };

    auto menuRow = [&](std::function<void()> on_click, el::Slot row_content) {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fillMaxWidth().fixedHeight(32.f).padding(8.f, 0.f).gapSize(8.f)
              .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 8.f, el::Color(0u), 0.f,
          [cb = std::move(on_click)](el::Event& ev) {
            if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
            if (cb) cb();
            ev.stop();
            return true;
          },
          std::move(row_content));
    };

    el::ui::Popover(
        pp,
        [&]() {
          renderDashedSlotBox(pal, 24.f, 92.f, []() {}, [&]() {
            el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
              renderDshIcon(DshIcon::FolderPlus, 18.f, pal.text_secondary);
              renderLabel(ctrl->tr(L"选择一个工作区开始", L"Choose a workspace to start"),
                          14.f, el::Tk::kColorTextSecondary, 500);
            });
          }, false);
        },
        [&]() {
          const auto& workspaces = ctrl->knownWorkspaces();
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
            if (!workspaces.empty()) {
              el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().maxSize(300.f, 200.f), [&]() {
                el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
                  for (const auto& ws : workspaces) {
                    const bool is_ssh = ws.path.starts_with("ssh://");
                    const std::wstring lbl = ws.title.empty() ? formatWorkspaceDisplayLabel(ws.path)
                                                              : utf::utf8ToWide(ws.title);
                    el::ui::Key(std::hash<std::string>{}("nwsp:" + ws.path), [&]() {
                      menuRow(
                          [ctrl, hide_fn, path_u8 = ws.path]() {
                            if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                            ctrl->switchActiveWorkspace(path_u8);
                          },
                          [&]() {
                            renderDshIcon(is_ssh ? DshIcon::TerminalPrompt : DshIcon::FolderClosed,
                                          14.5f, pal.text_secondary);
                            renderLabel(lbl, 13.f, el::Tk::kColorTextPrimary, 400, el::Tk::kFontBase,
                                        true, el::Mod().growWeight(1.f));
                          });
                    });
                  }
                });
              });
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
            }
            menuRow(
                [ctrl, hide_fn]() {
                  if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                  ctrl->pickAndAddWorkspaceFolder();
                },
                [&]() {
                  renderVecIcon(L"plus", 14.f, pal.text_secondary);
                  renderLabel(ctrl->tr(L"添加本地工作区…", L"Add local folder…"),
                              13.f, el::Tk::kColorTextPrimary);
                });
            menuRow(
                [ctrl, hide_fn]() {
                  if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                  ctrl->openSshWorkspaceModal();
                },
                [&]() {
                  renderDshIcon(DshIcon::TerminalPrompt, 14.f, pal.text_secondary);
                  renderLabel(ctrl->tr(L"连接 SSH 远程工作区…", L"Connect SSH workspace…"),
                              13.f, el::Tk::kColorTextPrimary);
                });
          });
        });
  });
}

}  // namespace

ComposerSeatKind resolveComposerSeat(const std::shared_ptr<AppController>& ctrl, bool is_hero) {
  if (ctrl->pendingApproval().has_value()) {
    return ComposerSeatKind::ToolApproval;
  }
  if (const auto& pq = ctrl->pendingUserQuestion(); pq.has_value()) {
    return pq->isPlanReview() ? ComposerSeatKind::PlanReview : ComposerSeatKind::UserQuestion;
  }
  const auto& lin = ctrl->activeSubagentLineage();
  if (!is_hero && lin.is_subagent && !lin.continuable) {
    return ComposerSeatKind::SubagentReadOnly;
  }
  if (is_hero && ctrl->activeWorkspacePath().empty()) {
    return ComposerSeatKind::NoWorkspaceTrigger;
  }
  return ComposerSeatKind::NormalComposer;
}

void renderComposerSeat(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        float card_max_w,
                        bool is_hero,
                        el::Slot render_normal_composer) {
  const float seat_w = std::max(320.f, card_max_w - 32.f);
  switch (resolveComposerSeat(ctrl, is_hero)) {
    case ComposerSeatKind::ToolApproval:
      renderApprovalSeat(ctrl, pal, seat_w);
      return;
    case ComposerSeatKind::UserQuestion:
      renderQuestionSeat(ctrl, pal, seat_w);
      return;
    case ComposerSeatKind::PlanReview:
      renderPlanReviewSeat(ctrl, pal, seat_w);
      return;
    case ComposerSeatKind::SubagentReadOnly: {
      el::ui::Key(0xD578u, [&]() {
      const auto& lin = ctrl->activeSubagentLineage();
      el::ui::Row(
          el::Mod().fillMaxWidth().fixedHeight(48.f).background(pal.bg_surface).border(pal.border_card, 1.f)
              .radius(16.f).padding(16.f, 0.f).gapSize(10.f).alignItems(el::Align::Center),
          [&]() {
            renderDshIcon(DshIcon::BotPreset, 16.f, pal.text_tertiary);
            renderLabel(ctrl->tr(L"子代理委派历史为只读会话，请在主会话中继续指令交互。",
                                 L"Subagent transcripts are read-only. Continue in the parent session."),
                        13.f, el::Tk::kColorTextSecondary, 400, el::Tk::kFontBase, false, el::Mod().growWeight(1.f));

            if (!lin.parent_session_id.empty()) {
              el::ui::ButtonProps back_btn;
              back_btn.label = ctrl->tr(L"返回主会话", L"Back to Parent");
              back_btn.size = el::ControlSize::Sm;
              back_btn.onClick = [ctrl, pid = lin.parent_session_id]() { ctrl->selectSession(pid); };
              el::ui::Button(back_btn);
            }
          });
      });
      return;
    }
    case ComposerSeatKind::NoWorkspaceTrigger:
      renderNoWorkspaceSeat(ctrl, pal);
      return;
    case ComposerSeatKind::NormalComposer:
    default:
      if (render_normal_composer) {
        el::ui::Key(0xD579u, [&]() { render_normal_composer(); });
      }
      return;
  }
}

}  // namespace dsh::ui
