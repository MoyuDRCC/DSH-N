#include "ui/views/chat/composer_prompts_view.h"

#include "base/utf.h"
#include "ui/state/session_log_ops.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/chat_views.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

namespace dsh::ui {

namespace {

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

}  // namespace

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
    auto& review_ui = ctrl->planReviewUiState(sid, req_seq);
    if (!plan_markdown.empty() && review_ui.auto_opened_seq != req_seq) {
      review_ui.auto_opened_seq = req_seq;
      el::postDelayed(0.0, [ctrl, sid, req_seq, t = plan_title, md = plan_markdown]() {
        const auto& cur_pq = ctrl->pendingUserQuestion();
        if (ctrl->activeSessionId() != sid || ctrl->activePage() != MainPage::Chat ||
            !cur_pq.has_value() || cur_pq->req_seq != req_seq) {
          return;
        }
        ctrl->openPlanInDock(t, md);
      });
    }
    const bool is_revising = review_ui.revising;
    const std::wstring cur_fb = review_ui.feedback;

    renderComposerSeatCardShell(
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
          el::ui::Row(
              el::Mod().fillMaxWidth().background(pal.warning.withAlpha(dark ? 0.14f : 0.10f))
                  .padding(16.f, 10.f).gapSize(8.f).alignItems(el::Align::Center),
              [&]() {
                renderStatusPulseDot(7.f, pal.warning, true);
                renderComposerSeatLabel(ctrl->tr(L"计划待审", L"Plan review"), 12.f, el::Tk::kColorWarning, 600);
                renderComposerSeatLabel(L"·", 12.f, el::Tk::kColorTextDisabled);
                renderComposerSeatLabel(plan_title, 12.5f, el::Tk::kColorTextPrimary, 600, el::Tk::kFontBase, true,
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
            renderComposerSeatLabel(summary.empty()
                                        ? ctrl->tr(L"方案已生成，批准后将自动退出 Plan 模式并开始实施。",
                                                   L"Plan ready. Approving exits Plan mode and starts execution.")
                                        : std::wstring_view(summary),
                                    12.5f, el::Tk::kColorTextSecondary, 400, el::Tk::kFontBase, false,
                                    el::Mod().fillMaxWidth());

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
              renderComposerSeatLabel(ctrl->tr(L"选择一个工作区开始", L"Choose a workspace to start"),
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
                            renderComposerSeatLabel(lbl, 13.f, el::Tk::kColorTextPrimary, 400, el::Tk::kFontBase,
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
                  renderComposerSeatLabel(ctrl->tr(L"添加本地工作区…", L"Add local folder…"),
                                          13.f, el::Tk::kColorTextPrimary);
                });
            menuRow(
                [ctrl, hide_fn]() {
                  if (hide_fn.peek() && *hide_fn.peek()) (*hide_fn.peek())();
                  ctrl->openSshWorkspaceModal();
                },
                [&]() {
                  renderDshIcon(DshIcon::TerminalPrompt, 14.f, pal.text_secondary);
                  renderComposerSeatLabel(ctrl->tr(L"连接 SSH 远程工作区…", L"Connect SSH workspace…"),
                                          13.f, el::Tk::kColorTextPrimary);
                });
          });
        });
  });
}

}  // namespace dsh::ui
