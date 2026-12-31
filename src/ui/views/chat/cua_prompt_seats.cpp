#include "ui/views/chat/cua_prompt_seats.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/dsh_tooltip.h"
#include "ui/widgets/view_common.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

void emitSeatText(std::wstring_view text,
                  float size,
                  el::TokenId color,
                  int weight = 400,
                  float line_h = 0.f,
                  bool single_line = false,
                  el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
  fs.size = size;
  fs.weight = weight;
  if (line_h > 0.f) fs.lineHeight = line_h;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color};
  tp.fontSpec = &fs;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 按剩余秒数对齐到下一整秒边界调度轻量刷新（仅在未 hold 且倒计时未归零时激活，1Hz 零空闲空转）
void scheduleCountdownTickIfNeeded(const std::shared_ptr<AppController>& ctrl,
                                   uint64_t req_seq,
                                   bool active,
                                   int64_t deadline_steady_ms,
                                   el::State<uint64_t> tick_st,
                                   el::State<uint64_t> scheduled_seq) {
  if (!active || deadline_steady_ms <= 0) return;
  const int64_t rem_ms = std::max<int64_t>(0, deadline_steady_ms - steadyNowMs());
  if (rem_ms <= 0) return;
  const uint64_t cur_tick = tick_st.get();
  const uint64_t token = (req_seq << 16) ^ (cur_tick + 1u);
  if (scheduled_seq.peek() == token) return;
  scheduled_seq.mutate() = token;
  const int64_t next_edge_ms = (rem_ms % 1000) == 0 ? 1000 : (rem_ms % 1000);
  const double delay_sec = std::clamp(static_cast<double>(next_edge_ms + 25) * 0.001, 0.05, 1.05);
  std::weak_ptr<AppController> weak_ctrl = ctrl;
  el::postDelayed(delay_sec, [weak_ctrl, req_seq, tick_st]() mutable {
    auto c = weak_ctrl.lock();
    if (!c || !tick_st.valid()) return;
    const auto& pq = c->pendingUserQuestion();
    if (!pq.has_value() || pq->req_seq != req_seq || pq->deadline_held || pq->deadline_steady_ms <= 0) return;
    tick_st.set(tick_st.peek() + 1u);
  });
}

int computeRemainingSeconds(int64_t deadline_steady_ms) noexcept {
  if (deadline_steady_ms <= 0) return 1;
  const int64_t rem_ms = std::max<int64_t>(0, deadline_steady_ms - steadyNowMs());
  // 卡片卸载前保持至少显示 1s，避免超时临界点闪现 (0s)
  return std::max(1, static_cast<int>((rem_ms + 999) / 1000));
}

// 按后端提供的语义选项 ID 映射简洁双语标签（不依赖解析中文文案子串）
std::wstring localizeCuaSecondaryOptionLabel(const agent::QuestionOption& opt, bool en, const TrFn& tr) {
  if (opt.id == "allow_always") return trText(tr, en, L"始终允许", L"Always allow");
  if (opt.id == "deny_always") return trText(tr, en, L"始终拒绝", L"Always deny");
  return utf::utf8ToWide(opt.label);
}

std::wstring localizeCuaApprovalQuestion(const agent::UserQuestionItem& q,
                                         bool is_sys_input,
                                         bool en,
                                         const TrFn& tr) {
  if (is_sys_input) {
    return trText(tr, en,
                  L"智能体请求使用系统级鼠标与键盘输入。\n允许后智能体可在当前会话内对目标桌面应用执行物理点击、键入与快捷键操作，点击停止可随时中止。",
                  L"The agent requested system mouse/keyboard input control.\nOnce allowed, the agent can perform physical clicks, typing, and shortcuts on your desktop until stopped or revoked.");
  }
  if (!q.detail.empty() && q.detail.front() == '{') {
    const auto meta = nlohmann::json::parse(q.detail, nullptr, false);
    if (meta.is_object()) {
      const std::string app_name =
          (meta.contains("app_name") && meta["app_name"].is_string()) ? meta["app_name"].get<std::string>() : "";
      const std::string exe_path =
          (meta.contains("exe_path") && meta["exe_path"].is_string()) ? meta["exe_path"].get<std::string>() : "";
      if (!app_name.empty()) {
        std::wstring out = trTextSub(tr, en, L"允许智能体控制应用「{app}」？",
                                     L"Allow the agent to control \"{app}\"?",
                                     L"{app}", utf::utf8ToWide(app_name));
        if (!exe_path.empty()) {
          out += trTextSub(tr, en, L"\n路径：{path}", L"\nPath: {path}",
                           L"{path}", utf::utf8ToWide(exe_path));
        }
        out += trText(tr, en,
                      L"\n（授权后智能体可读取该应用界面结构与截屏；系统鼠键输入需在插件页额外开启。）",
                      L"\n(Allows reading the app's UI tree and screenshots; system mouse/keyboard input requires separate approval.)");
        return out;
      }
    }
  }
  return utf::utf8ToWide(q.question);
}

// 统一 CUA 交互席位外壳：外层 capture 观察器在不拦截子控件点击的前提下捕获任意指针进入/移动/按下，
// 确保鼠标落在滚动条或按钮上同样立即 holdDeadline；挂载时不抢焦点，避免无人值守下自取消 30s 超时
void renderCuaSeatShell(const std::shared_ptr<AppController>& ctrl,
                        const DshPalette& pal,
                        bool dark,
                        bool warm_warning,
                        bool countdown_active,
                        float card_w,
                        el::EventFn on_extra_event,
                        el::Slot content,
                        bool full_bleed = false) {
  const el::Color stroke = warm_warning
                               ? pal.warning.withAlpha(dark ? 0.50f : 0.60f)
                               : (dark ? el::Color(0x28FFFFFFu) : el::Color(0x1E000000u));
  el::EmitSpec cap_spec;
  cap_spec.kind = el::ComponentKind::Box;
  cap_spec.layout = el::LayoutKind::Row;
  cap_spec.hitTestable = false;
  cap_spec.capture = true;
  cap_spec.onEvent = [ctrl, countdown_active](el::Event& ev) mutable -> bool {
    if (countdown_active &&
        (ev.type == el::EventType::PointerEnter ||
         ev.type == el::EventType::PointerMove ||
         ev.type == el::EventType::PointerDown)) {
      countdown_active = false;
      (void)ctrl->holdUserQuestionDeadline();
    }
    return false;
  };

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Box;
  spec.layout = el::LayoutKind::Column;
  spec.hitTestable = true;
  spec.focusable = true;
  spec.onEvent = [ctrl, countdown_active, extra = std::move(on_extra_event)](el::Event& ev) mutable -> bool {
    if (countdown_active &&
        (ev.type == el::EventType::KeyDown || ev.type == el::EventType::FocusIn)) {
      countdown_active = false;
      (void)ctrl->holdUserQuestionDeadline();
    }
    if (extra && extra(ev)) return true;
    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
      ev.stop();
      return true;
    }
    return false;
  };

  el::Emit(cap_spec, el::Mod().fillMaxWidth().justifyContent(el::Justify::Center), [&]() {
    el::Modifier m = el::Mod()
                         .fixedWidth(std::max(220.f, card_w))
                         .background(pal.bg_elevated)
                         .border(stroke, 1.f)
                         .radius(20.f)
                         .clipContent();
    if (!full_bleed) m.padding(18.f, 16.f).gapSize(12.f);
    el::Emit(spec, std::move(m), std::move(content));
  });
}

}  // namespace

void renderCuaFirstUseSeat(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           float seat_w) {
  const auto& pq = ctrl->pendingUserQuestion();
  if (!pq.has_value() || !pq->isCuaFirstUse()) return;

  const bool en = ctrl->isEnglish();
  const TrFn tr = [&ctrl](const wchar_t* zh, const wchar_t* en_s) { return std::wstring(ctrl->tr(zh, en_s)); };
  const bool dark = ctrl->isDarkTheme();
  const uint64_t req_seq = pq->req_seq;
  const uint64_t key_id = 0x43554131ULL ^ req_seq;
  const bool countdown_active = !pq->deadline_held && pq->deadline_steady_ms > 0;

  el::ui::Key(key_id, [&]() {
    auto tick_st = el::ui::UseState<uint64_t>(0u);
    auto scheduled_seq = el::ui::UseState<uint64_t>(0u);
    scheduleCountdownTickIfNeeded(ctrl, req_seq, countdown_active, pq->deadline_steady_ms, tick_st, scheduled_seq);

    const std::wstring ack_label = [&]() -> std::wstring {
      if (!countdown_active) return std::wstring(ctrl->tr(L"知道了", L"Got it"));
      const int sec = computeRemainingSeconds(pq->deadline_steady_ms);
      return trTextSub(tr, en, L"知道了 ({seconds}s)", L"Got it ({seconds}s)",
                       L"{seconds}", std::to_wstring(sec));
    }();

    auto acknowledge = [ctrl]() {
      ctrl->resolveUserQuestion(/*cancelled=*/false, {{std::string(agent::kCuaFirstUseAck)}});
    };

    renderCuaSeatShell(
        ctrl, pal, dark, /*warm_warning=*/false, countdown_active, seat_w,
        [acknowledge](el::Event& ev) {
          // 仅 Enter 确认，不响应 Esc 以防误中断正在进行的 CUA 任务
          if (ev.type == el::EventType::KeyDown && !ev.repeat &&
              ev.vk == el::Key::kEnter && !ev.shift && !ev.ctrl && !ev.alt) {
            acknowledge();
            ev.stop();
            return true;
          }
          return false;
        },
        [&]() {
          const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 900.f;
          const float body_max_h = std::max(140.f, std::min(260.f, win_h * 0.40f));

          // 标题栏：28x28 插件图标 + 可换行标题
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(10.f).alignItems(el::Align::Center), [&]() {
            renderPluginArtworkGlyph("computer-use", 28.f);
            emitSeatText(ctrl->tr(L"新功能：自动电脑操作", L"New feature: computer use"),
                         15.f, el::Tk::kColorTextPrimary, 600, 21.f, false, el::Mod().growWeight(1.f));
          });

          // 引导正文（限高滚动，避免矮窗口下卡片挤占整个对话视口）
          el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().maxSize(9999.f, body_max_h), [&]() {
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
              emitSeatText(ctrl->tr(L"DeepSeek Harness 现在可以协助你操作桌面应用。",
                                    L"DeepSeek Harness can now operate desktop apps for you."),
                           13.5f, el::Tk::kColorTextPrimary, 400, 20.f, false, el::Mod().fillMaxWidth());

              struct BulletPoint {
                std::wstring_view label_zh, body_zh;
                std::wstring_view label_en, body_en;
              };
              static constexpr BulletPoint kPoints[] = {
                  {L"按应用授权", L"智能体访问任何应用前，都会先征得你的同意。",
                   L"Per-app approval", L"You'll be asked to approve any app before the agent accesses it."},
                  {L"优先后台运行", L"操作会尽量在后台完成，除非你允许，否则不会接管你的鼠标和键盘。",
                   L"Background first", L"Actions run in the background whenever possible and won't take over your mouse or keyboard unless you allow it."},
                  {L"随时停止", L"在对话中点击停止即可终止所有操作。",
                   L"Stop anytime", L"Pressing Stop in the conversation stops all operations."},
              };

              el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f).padding(2.f, 0.f), [&]() {
                for (const auto& pt : kPoints) {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Start), [&]() {
                    el::ui::Box(el::Mod().fixedWidth(5.f).fixedHeight(5.f).radius(999.f)
                                    .margin(el::Edges{0.f, 7.f, 0.f, 0.f})
                                    .background(pal.text_tertiary));
                    el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                      emitSeatText(en ? pt.label_en : pt.label_zh,
                                   13.f, el::Tk::kColorTextPrimary, 600, 18.f, false, el::Mod().fillMaxWidth());
                      emitSeatText(en ? pt.body_en : pt.body_zh,
                                   12.5f, el::Tk::kColorTextSecondary, 400, 18.f, false, el::Mod().fillMaxWidth());
                    });
                  });
                }
              });

              emitSeatText(
                  ctrl->tr(L"在「插件 → 自动电脑操作」中，你可以随时开启或关闭此功能，并配置应用权限和偏好设置。",
                           L"In Plugins \u2192 Computer use, you can turn this feature on or off and configure app permissions and preferences."),
                  12.5f, el::Tk::kColorTextSecondary, 400, 18.f, false, el::Mod().fillMaxWidth());
            });
          });

          // 底部操作栏：锁定倒计时按钮最小宽度，防止每秒位数变化触发水平抖动
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center).justifyContent(el::Justify::End),
                      [&]() {
                        el::ui::ButtonProps settings_btn;
                        settings_btn.label = ctrl->tr(L"插件设置", L"Plugin settings");
                        settings_btn.size = el::ControlSize::Sm;
                        settings_btn.onClick = [ctrl]() {
                          (void)ctrl->holdUserQuestionDeadline();
                          ctrl->openPluginsPage("computer-use");
                        };
                        el::ui::Button(settings_btn);

                        el::ui::ButtonProps ack_btn;
                        ack_btn.label = ack_label;
                        ack_btn.type = el::ui::ButtonType::Primary;
                        ack_btn.size = el::ControlSize::Sm;
                        ack_btn.onClick = acknowledge;
                        el::ui::Button(ack_btn, countdown_active ? el::Mod().minSize(108.f, 0.f) : el::Mod());
                      });
        });
  });
}

void renderCuaApprovalSeat(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           float seat_w) {
  const auto& pq = ctrl->pendingUserQuestion();
  if (!pq.has_value() || !pq->isCuaApproval() || pq->questions.empty()) return;

  const auto& q = pq->questions[0];
  const bool en = ctrl->isEnglish();
  const TrFn tr = [&ctrl](const wchar_t* zh, const wchar_t* en_s) { return std::wstring(ctrl->tr(zh, en_s)); };
  const bool dark = ctrl->isDarkTheme();
  const bool is_sys_input = (q.intent_kind == "cua-system-input");
  const uint64_t req_seq = pq->req_seq;
  const uint64_t key_id = 0x43554132ULL ^ req_seq;
  const bool countdown_active = !pq->deadline_held && pq->deadline_steady_ms > 0;

  // 按语义 ID 解析主允许与主拒绝选项（回传 CuaConsentManager 约定的精确选项值）
  std::string allow_opt;
  std::string reject_opt;
  for (const auto& opt : q.options) {
    if (allow_opt.empty() && (opt.id == "allow_once" || opt.id == "allow_session")) allow_opt = opt.label;
    if (reject_opt.empty() && (opt.id == "deny_once" || opt.id == "deny_session")) reject_opt = opt.label;
  }
  if (allow_opt.empty() && !q.options.empty()) allow_opt = q.options[0].label;

  el::ui::Key(key_id, [&]() {
    auto tick_st = el::ui::UseState<uint64_t>(0u);
    auto scheduled_seq = el::ui::UseState<uint64_t>(0u);
    scheduleCountdownTickIfNeeded(ctrl, req_seq, countdown_active, pq->deadline_steady_ms, tick_st, scheduled_seq);

    const std::wstring reject_label = [&]() -> std::wstring {
      if (!countdown_active) return std::wstring(ctrl->tr(L"拒绝", L"Reject"));
      const int sec = computeRemainingSeconds(pq->deadline_steady_ms);
      return trTextSub(tr, en, L"拒绝 ({seconds}s)", L"Reject ({seconds}s)",
                       L"{seconds}", std::to_wstring(sec));
    }();

    auto answerOption = [ctrl](const std::string& label) {
      if (label.empty()) {
        ctrl->resolveUserQuestion(/*cancelled=*/true, {});
      } else {
        ctrl->resolveUserQuestion(/*cancelled=*/false, {{label}});
      }
    };

    renderCuaSeatShell(
        ctrl, pal, dark, /*warm_warning=*/true, countdown_active, seat_w,
        [answerOption, allow_opt, reject_opt](el::Event& ev) {
          if (ev.type == el::EventType::KeyDown && !ev.repeat) {
            if (ev.vk == el::Key::kEscape) {
              answerOption(reject_opt);
              ev.stop();
              return true;
            }
            if (ev.vk == el::Key::kEnter && !ev.shift && !ev.ctrl && !ev.alt && !allow_opt.empty()) {
              answerOption(allow_opt);
              ev.stop();
              return true;
            }
          }
          return false;
        },
        [&]() {
          const float win_h = el::currentWindow() ? el::currentWindow()->size().h : 900.f;
          const float body_max_h = std::max(140.f, std::min(240.f, win_h * 0.36f));

          // 通栏暖琥珀状态眉栏（含应用访问风险提示浮层）
          el::ui::Row(
              el::Mod().fillMaxWidth().background(pal.warning.withAlpha(dark ? 0.14f : 0.10f))
                  .padding(16.f, 10.f).gapSize(8.f).alignItems(el::Align::Center),
              [&]() {
                renderStateDot(SessionDotState::Warning, pal.warning, 14.f);
                emitSeatText(ctrl->tr(L"等待审批", L"Waiting for approval"), 12.5f, el::Tk::kColorWarning, 600);
                emitSeatText(L"·", 12.f, el::Tk::kColorTextPlaceholder);
                emitSeatText(is_sys_input ? ctrl->tr(L"系统鼠标与键盘控制", L"System mouse & keyboard")
                                          : ctrl->tr(L"自动电脑操作 · 应用访问", L"Computer use · App access"),
                             12.5f, el::Tk::kColorTextPrimary, 600, 0.f, true, el::Mod().growWeight(1.f));
                if (!is_sys_input) {
                  DshRichTooltipOpts rtip;
                  rtip.placement = el::Placement::AboveEnd;
                  rtip.delay_ms = 200;
                  rtip.max_width = 300.f;
                  rtip.open_on_click = true;
                  renderDshRichTooltip(
                      ctrl->tr(L"授予访问权限后，智能体可读取该应用的界面内容并执行点击/输入操作。请勿对网银、密码管理器等敏感应用授权。",
                               L"Once approved, the agent can read this app's UI and interact with it. Avoid granting access to banking, password managers, or sensitive apps."),
                      rtip, [&]() {
                        renderHoverSurface(
                            el::LayoutKind::Row,
                            el::Mod().fixedHeight(20.f).padding(6.f, 0.f).gapSize(3.f)
                                .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                            el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, nullptr,
                            [&]() {
                              renderDshIcon(DshIcon::InfoCircle, 12.f, pal.text_secondary);
                              emitSeatText(ctrl->tr(L"风险", L"Risks"), 11.5f, el::Tk::kColorTextSecondary, 500);
                            },
                            pal.bg_active, false);
                      });
                }
              });

          el::ui::Column(el::Mod().fillMaxWidth().padding(16.f, 14.f).gapSize(12.f), [&]() {
            el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxWidth().maxSize(9999.f, body_max_h), [&]() {
              emitSeatText(localizeCuaApprovalQuestion(q, is_sys_input, en, tr),
                           13.5f, el::Tk::kColorTextPrimary, 400, 20.f, false, el::Mod().fillMaxWidth());
            });

            // 次要授权策略快捷项（窄栏自动折行，避免水平裁剪）
            if (!is_sys_input && q.options.size() > 2) {
              std::vector<agent::QuestionOption> sec_opts;
              for (const auto& opt : q.options) {
                if (opt.label != allow_opt && opt.label != reject_opt) sec_opts.push_back(opt);
              }
              auto emitSubBtn = [&](const agent::QuestionOption& opt) {
                el::ui::ButtonProps sub_btn;
                sub_btn.label = localizeCuaSecondaryOptionLabel(opt, en, tr);
                sub_btn.size = el::ControlSize::Sm;
                sub_btn.onClick = [answerOption, raw_lbl = opt.label]() { answerOption(raw_lbl); };
                el::ui::Button(sub_btn);
              };
              const size_t per_row = (seat_w < 410.f) ? 2u : 4u;
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                for (size_t i = 0; i < sec_opts.size(); i += per_row) {
                  el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                    for (size_t j = i; j < std::min(sec_opts.size(), i + per_row); ++j) {
                      emitSubBtn(sec_opts[j]);
                    }
                  });
                }
              });
            }

            // 底部主决策行：窄栏自动堆叠，常规宽度右对齐并锁定拒绝倒计时按钮最小宽度防抖动
            auto renderPrimaryActions = [&]() {
              el::ui::ButtonProps rej_btn;
              rej_btn.label = reject_label;
              rej_btn.size = el::ControlSize::Sm;
              rej_btn.onClick = [answerOption, reject_opt]() { answerOption(reject_opt); };
              el::ui::Button(rej_btn, countdown_active ? el::Mod().minSize(108.f, 0.f) : el::Mod());

              el::ui::ButtonProps allow_btn;
              allow_btn.label = ctrl->tr(L"允许（本次会话）", L"Allow for this session");
              allow_btn.type = el::ui::ButtonType::Primary;
              allow_btn.size = el::ControlSize::Sm;
              allow_btn.onClick = [answerOption, allow_opt]() { answerOption(allow_opt); };
              el::ui::Button(allow_btn);
            };
            if (seat_w < 340.f) {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::End), renderPrimaryActions);
            } else {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center)
                              .justifyContent(el::Justify::End),
                          renderPrimaryActions);
            }
          });
        },
        /*full_bleed=*/true);
  });
}

}  // namespace dsh::ui
