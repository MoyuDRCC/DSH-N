#include "ui/views/plugins/connector_account_view.h"

#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace dsh::ui {

namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

struct AccountDotVisualSpec {
  SessionDotState state = SessionDotState::Idle;
  el::Color color;
};

// 5 阶段账号状态到 StateDot 形态与语义色的统一映射
AccountDotVisualSpec dotSpecForPhase(plugin::ConnectorAccountPhase phase,
                                     const DshPalette& pal) noexcept {
  switch (phase) {
    case plugin::ConnectorAccountPhase::Checking:
    case plugin::ConnectorAccountPhase::Connecting:
      return {SessionDotState::Ongoing, pal.accent};
    case plugin::ConnectorAccountPhase::Connected:
      return {SessionDotState::Done, pal.success};
    case plugin::ConnectorAccountPhase::Disconnected:
      return {SessionDotState::Idle, pal.text_tertiary};
    case plugin::ConnectorAccountPhase::Unavailable:
      return {SessionDotState::Warning, pal.warning};
  }
  return {SessionDotState::Idle, pal.text_tertiary};
}

void renderAccountText(std::wstring_view text,
                       float size,
                       float line_h,
                       int weight,
                       el::TokenId color_tok,
                       el::Modifier mod = {},
                       bool single_line = false) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = size;
  f.lineHeight = line_h;
  f.weight = weight;
  el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
  tp.fontSpec = &f;
  tp.wrap = !single_line;
  if (single_line) {
    tp.maxLines = 1;
    tp.ellipsis = true;
  }
  el::ui::Text(tp, std::move(mod));
}

// 渲染账号区块内联 sm 按钮（高 28px，圆角 8px，支持 Primary / Outline / Ghost 三变体）
void renderAccountInlineButton(const DshPalette& pal,
                               std::wstring_view label,
                               plugin::ConnectorButtonVariant variant,
                               bool disabled,
                               std::function<void()> on_click) {
  el::Color rest_bg(0u);
  el::Color hover_bg = pal.bg_hover;
  el::Color active_bg = pal.bg_active;
  el::Color border_col(0u);
  float border_w = 0.f;
  el::TokenId fg_tok = el::Tk::kColorTextPrimary;
  int weight = 400;

  if (variant == plugin::ConnectorButtonVariant::Primary) {
    rest_bg = pal.btn_primary_fill;
    hover_bg = pal.btn_primary_hover;
    active_bg = pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f);
    fg_tok = el::Tk::kColorBgPage;
    weight = 500;
  } else if (variant == plugin::ConnectorButtonVariant::Outline) {
    border_col = pal.border_card;
    border_w = 0.5f;
  }

  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod()
          .fixedHeight(28.f)
          .padding(10.f, 0.f)
          .opacity(disabled ? 0.4f : 1.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      rest_bg, hover_bg, 8.f, border_col, border_w,
      disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click)),
      [&]() { renderAccountText(label, 12.f, 18.f, weight, fg_tok, {}, true); },
      active_bg, !disabled, disabled);
}

// 执行账号按钮对应的后端命令或弹出危险操作二次确认弹窗
void dispatchAccountButton(const std::shared_ptr<ConnectorsController>& conn,
                           const plugin::ConnectorAccountEntry& entry,
                           const plugin::ConnectorAccountButton& btn) {
  if (!conn) return;
  if (btn.confirm.has_value()) {
    conn->openAccountConfirm(entry.key, btn.op_kind, *btn.confirm);
    return;
  }
  switch (btn.command) {
    case plugin::ConnectorAccountCommandKind::StartOp:
      conn->startAccountOp(entry.key, btn.op_kind);
      break;
    case plugin::ConnectorAccountCommandKind::CancelOp:
      if (!entry.active_op_id.empty()) {
        conn->cancelAccountOp(entry.key, entry.active_op_id);
      }
      break;
    case plugin::ConnectorAccountCommandKind::OpenAuthUrl: {
      const std::string& target_url = !btn.url.empty() ? btn.url : entry.active_auth_url;
      if (!target_url.empty()) conn->openAccountAuthUrl(target_url);
      break;
    }
  }
}

struct ModalButtonVisual : el::VisualBase {
  el::Color rest_bg{0u};
  el::Color hover_bg{0u};
  el::Color active_bg{0u};
  float radius = 12.f;
};

void drawModalButtonSurface(const void* vp, el::Canvas& cv) {
  const auto& v = *static_cast<const ModalButtonVisual*>(vp);
  el::Color fill = v.rest_bg.mix(v.hover_bg, std::clamp(v.hoverT, 0.f, 1.f));
  if (v.activeT > 0.01f && v.active_bg.a() > 0) {
    fill = fill.mix(v.active_bg, std::clamp(v.activeT, 0.f, 1.f));
  }
  if (fill.a() > 0) {
    cv.fillRoundRect(v.bounds, v.radius, fill);
  }
}

// 渲染弹窗底部按钮并返回 NodeRef（支持打开时自动聚焦 data-modal-autofocus）
el::NodeRef renderAccountModalButton(const DshPalette& pal,
                                     std::wstring_view label,
                                     bool is_primary,
                                     bool disabled,
                                     std::function<void()> on_click) {
  auto vis = std::make_shared<ModalButtonVisual>();
  if (is_primary) {
    vis->rest_bg = pal.btn_primary_fill;
    vis->hover_bg = disabled ? pal.btn_primary_fill : pal.btn_primary_hover;
    vis->active_bg = pal.btn_primary_fill.mix(pal.btn_primary_hover, 0.65f);
  } else {
    vis->rest_bg = el::Color(0u);
    vis->hover_bg = disabled ? el::Color(0u) : pal.bg_hover;
    vis->active_bg = pal.bg_active;
  }

  el::EmitSpec spec;
  spec.kind = el::ComponentKind::Button;
  spec.layout = el::LayoutKind::Row;
  spec.visual = std::move(vis);
  spec.draw = &drawModalButtonSurface;
  spec.interactionPaint =
      disabled ? el::InteractionPaintPolicy::None : el::InteractionPaintPolicy::Animated;
  spec.hitTestable = true;
  spec.focusable = !disabled;
  spec.onEvent = disabled ? el::EventFn{} : el::ui::makeActivatableHandler(std::move(on_click));

  return el::Emit(
      spec,
      el::Mod()
          .fixedHeight(36.f)
          .padding(14.f, 0.f)
          .radius(12.f)
          .opacity(disabled ? 0.4f : 1.f)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center)
          .cursorShape(disabled ? el::CursorShape::NotAllowed : el::CursorShape::Hand),
      [&]() {
        renderAccountText(label, 14.f, 22.f, is_primary ? 500 : 400,
                          is_primary ? el::Tk::kColorBgPage : el::Tk::kColorTextPrimary, {}, true);
      });
}

// 弹窗关闭淡出动画期间保留上一帧打开内容快照，避免退场 140ms 过程中内容闪空塌缩
struct AccountModalTextSnapshot {
  bool valid = false;
  std::wstring title;
  std::wstring body;
  std::wstring primary_label;
};

std::wstring formatFailureMessage(const plugin::ConnectorAccountFailure& failure, bool en) {
  std::wstring out = utf::utf8ToWide(failure.message.resolve(en));
  if (failure.details.empty()) return out;
  std::string joined;
  for (size_t i = 0; i < failure.details.size(); ++i) {
    if (i > 0) joined += " · ";
    joined += failure.details[i];
  }
  if (!out.empty()) out.push_back(L' ');
  out += en ? L"Diagnostic: " : L"排障信息：";
  out += utf::utf8ToWide(joined);
  return out;
}

}  // namespace

void renderConnectorAccountBadge(const plugin::ConnectorAccountEntry& entry,
                                 bool en,
                                 const DshPalette& pal) {
  // Checking 阶段不渲染徽章（对齐 §7.7 状态映射规范）
  if (entry.display.phase == plugin::ConnectorAccountPhase::Checking) return;
  if (!entry.display.badge.has_value() || entry.display.badge->empty()) return;

  const std::wstring text = utf::utf8ToWide(entry.display.badge->resolve(en));
  if (text.empty()) return;

  el::Color bg(0u);
  el::Color border(0u);
  float border_w = 0.f;
  el::Color fg = pal.text_tertiary;

  // 严格对齐原版 Tag.module.css 四种状态色值与 10% / 12% 柔和填充
  switch (entry.display.phase) {
    case plugin::ConnectorAccountPhase::Connecting:
      bg = pal.accent.withAlpha(0.10f);
      fg = pal.accent;
      break;
    case plugin::ConnectorAccountPhase::Connected:
      bg = pal.success.withAlpha(0.10f);
      fg = pal.success;
      break;
    case plugin::ConnectorAccountPhase::Disconnected:
      border = pal.border_l4;
      border_w = 0.5f;
      fg = pal.text_tertiary;
      break;
    case plugin::ConnectorAccountPhase::Unavailable:
      bg = pal.warning.withAlpha(0.12f);
      fg = pal.warning;
      break;
    case plugin::ConnectorAccountPhase::Checking:
      return;
  }

  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = 11.f;
  f.lineHeight = 17.f;
  f.weight = 500;

  el::ui::PaintBoxProps pb;
  pb.measure = [text, f](const el::Constraints&) -> el::Size {
    const auto m = el::shaper().measure(text, f, el::kInfinity, false);
    return {std::ceil(m.width) + 16.f, 19.f};
  };
  pb.paint = [text, f, bg, border, border_w, fg](el::Canvas& cv, const el::Rect& r) {
    const float rad = r.h * 0.5f;
    if (bg.a() > 0) cv.fillRoundRect(r, rad, bg);
    if (border_w > 0.f && border.a() > 0) cv.strokeRoundRect(r, rad, border, border_w);
    const el::Rect tr{r.x + 8.f, r.y, std::max(0.f, r.w - 16.f), r.h};
    el::paintText(cv, text, f, tr, fg, el::Align::Center, false, true);
  };
  el::ui::PaintBox(pb);
}

void renderConnectorAccountCompactStatus(const plugin::ConnectorAccountEntry& entry,
                                         bool en,
                                         const DshPalette& pal) {
  const auto dot = dotSpecForPhase(entry.display.phase, pal);
  const std::wstring status_w = utf::utf8ToWide(entry.display.status.resolve(en));
  el::ui::Key(fnv1a64("acct_compact:" + entry.key), [&]() {
    el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
      renderStateDot(dot.state, dot.color);
      if (!status_w.empty()) {
        renderAccountText(status_w, 13.f, 20.f, 400, el::Tk::kColorTextPrimary, {}, true);
      }
    });
  });
}

void renderConnectorAccountSection(const std::shared_ptr<AppController>& ctrl,
                                   const std::shared_ptr<ConnectorsController>& conn,
                                   const plugin::ConnectorAccountEntry& entry,
                                   const DshPalette& pal) {
  const bool en = ctrl->isEnglish();
  const bool busy = conn && conn->isAccountCommandBusy(entry.key);
  const auto dot = dotSpecForPhase(entry.display.phase, pal);

  el::ui::Key(fnv1a64("acct_section:" + entry.key), [&]() {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f), [&]() {
      // 1) 区块标题（14px / weight 500，下间距 4px）
      const std::wstring title_w = utf::utf8ToWide(entry.copy.title.resolve(en));
      if (!title_w.empty()) {
        renderAccountText(title_w, 14.f, 20.f, 500, el::Tk::kColorTextPrimary,
                          el::Mod().padding(0.f, 0.f, 0.f, 4.f));
      }

      // 2) 主状态行：StateDot + 状态文字 + 右对齐主区操作按钮组
      const std::wstring status_w = utf::utf8ToWide(entry.display.status.resolve(en));
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .minSize(0.f, 28.f)
              .gapSize(8.f)
              .alignItems(el::Align::Center),
          [&]() {
            renderStateDot(dot.state, dot.color);
            renderAccountText(status_w, 13.f, 20.f, 400, el::Tk::kColorTextPrimary,
                              el::Mod().growWeight(1.f));
            if (!entry.display.buttons.empty()) {
              el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center),
                          [&]() {
                            for (size_t i = 0; i < entry.display.buttons.size(); ++i) {
                              const auto& btn = entry.display.buttons[i];
                              const std::wstring lbl_w = utf::utf8ToWide(btn.label.resolve(en));
                              el::ui::Key(fnv1a64("acct_btn:" + entry.key + ":" + std::to_string(i)),
                                          [&]() {
                                            renderAccountInlineButton(
                                                pal, lbl_w, btn.variant, busy,
                                                [conn, entry_copy = entry, btn_copy = btn]() {
                                                  dispatchAccountButton(conn, entry_copy, btn_copy);
                                                });
                                          });
                            }
                          });
            }
          });

      // 3) 状态说明文字
      if (entry.display.detail.has_value() && !entry.display.detail->empty()) {
        const std::wstring detail_w = utf::utf8ToWide(entry.display.detail->resolve(en));
        renderAccountText(detail_w, 13.f, 20.f, 400, el::Tk::kColorTextSecondary,
                          el::Mod().fillMaxWidth());
      }

      // 4) 附加信息行（如飞书应用 ID + ghost「更换应用」、企微 botId）
      for (size_t i = 0; i < entry.display.notes.size(); ++i) {
        const auto& note = entry.display.notes[i];
        const std::wstring note_w = utf::utf8ToWide(note.text.resolve(en));
        el::ui::Key(fnv1a64("acct_note:" + entry.key + ":" + std::to_string(i)), [&]() {
          el::ui::Row(
              el::Mod()
                  .fillMaxWidth()
                  .minSize(0.f, 28.f)
                  .gapSize(8.f)
                  .alignItems(el::Align::Center),
              [&]() {
                renderAccountText(note_w, 13.f, 20.f, 400, el::Tk::kColorTextSecondary,
                                  el::Mod().growWeight(1.f));
                if (note.button.has_value()) {
                  const auto& nbtn = *note.button;
                  const std::wstring nlbl_w = utf::utf8ToWide(nbtn.label.resolve(en));
                  renderAccountInlineButton(
                      pal, nlbl_w, nbtn.variant, busy,
                      [conn, entry_copy = entry, btn_copy = nbtn]() {
                        dispatchAccountButton(conn, entry_copy, btn_copy);
                      });
                }
              });
        });
      }

      // 5) 红色错误告警与排障明细
      if (entry.display.failure.has_value()) {
        const std::wstring fail_w = formatFailureMessage(*entry.display.failure, en);
        if (!fail_w.empty()) {
          renderAccountText(fail_w, 13.f, 20.f, 400, el::Tk::kColorDanger,
                            el::Mod().fillMaxWidth());
        }
      }

      // 6) 底部灰字提示（如“授权需要在运行 DSH 的这台电脑上的浏览器中完成。”）
      const std::wstring hint_w = utf::utf8ToWide(entry.copy.hint.resolve(en));
      if (!hint_w.empty()) {
        renderAccountText(hint_w, 13.f, 20.f, 400, el::Tk::kColorTextPlaceholder,
                          el::Mod().fillMaxWidth());
      }
    });
  });
}

void renderConnectorActivationAndConfirmModals(
    const std::shared_ptr<AppController>& ctrl,
    const std::shared_ptr<ConnectorsController>& conn,
    const DshPalette& pal,
    std::function<void(const std::string& plugin_id)> on_open_detail) {
  if (!conn) return;
  const bool en = ctrl->isEnglish();

  // ---- A. 激活引导弹窗（ConnectorActivationModal） ----
  el::ui::Key(fnv1a64("connector_activation_modal"), [&]() {
    auto was_open = el::ui::UseState<bool>(false);
    auto primary_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
    auto cached = el::ui::UseState<AccountModalTextSnapshot>(AccountModalTextSnapshot{});

    const std::string target_id = conn->activationTargetPluginId();
    std::optional<plugin::ConnectorAccountEntry> entry_opt;
    if (!target_id.empty() && !conn->isInstallWizardOpen()) {
      entry_opt = conn->findAccountForPlugin(target_id);
    }

    // Connected / Unavailable 自动卸载激活引导；Checking / Connecting 静默等待
    if (entry_opt.has_value() &&
        (entry_opt->display.phase == plugin::ConnectorAccountPhase::Connected ||
         entry_opt->display.phase == plugin::ConnectorAccountPhase::Unavailable)) {
      std::weak_ptr<ConnectorsController> weak_conn = conn;
      el::postDelayed(0.0, [weak_conn, target_id]() {
        if (auto c = weak_conn.lock(); c && c->activationTargetPluginId() == target_id) {
          c->clearActivationPrompt();
        }
      });
    }

    const bool open =
        entry_opt.has_value() &&
        entry_opt->display.phase == plugin::ConnectorAccountPhase::Disconnected;
    const bool just_opened = open && !was_open.peek();
    if (just_opened) {
      was_open.mutate() = true;
    } else if (!open && was_open.peek()) {
      was_open.mutate() = false;
    }

    if (open) {
      cached.mutate() = AccountModalTextSnapshot{
          true,
          utf::utf8ToWide(entry_opt->copy.activation.title.resolve(en)),
          utf::utf8ToWide(entry_opt->copy.activation.body.resolve(en)),
          utf::utf8ToWide(entry_opt->copy.activation.connect.resolve(en)),
      };
    }

    const AccountModalTextSnapshot& snap = cached.peek();
    const bool has_snap = open || snap.valid;

    el::ui::DialogProps dp;
    dp.title = has_snap ? std::wstring_view(snap.title) : std::wstring_view{};
    dp.width = 380.f;
    dp.titleWeight = 500;
    dp.closeOnEsc = true;
    dp.closeOnClickModal = true;
    dp.showClose = true;
    dp.autoFocus = true;
    dp.onClose = [conn]() { conn->clearActivationPrompt(); };

    el::ui::Dialog(
        dp,
        [&]() {
          if (!has_snap) return;
          renderAccountText(snap.body, 14.f, 22.f, 400, el::Tk::kColorTextPrimary,
                            el::Mod().fillMaxWidth());
        },
        open,
        [&]() {
          if (!has_snap) return;
          const std::optional<plugin::ConnectorAccountEntry> active_entry = open ? entry_opt : std::nullopt;
          const std::string detail_id =
              (active_entry.has_value() && !active_entry->plugin_id.empty()) ? active_entry->plugin_id : target_id;
          el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            (void)renderAccountModalButton(
                pal, ctrl->tr(L"稍后", L"Later"), false, false,
                [conn, open]() {
                  if (!open) return;
                  conn->clearActivationPrompt();
                });

            primary_ref.mutate() = renderAccountModalButton(
                pal, snap.primary_label, true, false,
                [conn, detail_id, active_entry, on_open_detail, open]() {
                  if (!open) return;
                  conn->clearActivationPrompt();
                  if (on_open_detail) on_open_detail(detail_id);
                  if (active_entry.has_value() && !active_entry->display.connect_op.empty()) {
                    conn->startAccountOp(active_entry->key, active_entry->display.connect_op);
                  }
                });
          });
        });

    if (just_opened) {
      el::postDelayed(0.0, [primary_ref]() {
        if (primary_ref.valid() && primary_ref.peek().valid()) {
          el::requestFocus(primary_ref.peek(), false);
        }
      });
    }
  });

  // ---- B. 账号危险操作二次确认弹窗（ghost 取消 + primary 确认，带自动聚焦） ----
  el::ui::Key(fnv1a64("connector_account_confirm_modal"), [&]() {
    auto was_open = el::ui::UseState<bool>(false);
    auto confirm_ref = el::ui::UseState<el::NodeRef>(el::NodeRef{});
    auto cached = el::ui::UseState<AccountModalTextSnapshot>(AccountModalTextSnapshot{});

    const auto pending = conn->pendingAccountConfirm();
    const bool open = pending.has_value();
    const bool just_opened = open && !was_open.peek();
    if (just_opened) {
      was_open.mutate() = true;
    } else if (!open && was_open.peek()) {
      was_open.mutate() = false;
    }

    if (open) {
      cached.mutate() = AccountModalTextSnapshot{
          true,
          utf::utf8ToWide(pending->confirm.title.resolve(en)),
          utf::utf8ToWide(pending->confirm.body.resolve(en)),
          utf::utf8ToWide(pending->confirm.confirm_label.resolve(en)),
      };
    }

    const AccountModalTextSnapshot& snap = cached.peek();
    const bool has_snap = open || snap.valid;
    const bool busy = open && conn->isAccountCommandBusy(pending->account_key);

    el::ui::DialogProps dp;
    dp.title = has_snap ? std::wstring_view(snap.title) : std::wstring_view{};
    dp.width = 380.f;
    dp.titleWeight = 500;
    dp.closeOnEsc = true;
    dp.closeOnClickModal = true;
    dp.showClose = true;
    dp.autoFocus = true;
    dp.onClose = [conn]() { conn->cancelAccountConfirm(); };

    el::ui::Dialog(
        dp,
        [&]() {
          if (!has_snap) return;
          renderAccountText(snap.body, 14.f, 22.f, 400, el::Tk::kColorTextPrimary,
                            el::Mod().fillMaxWidth());
        },
        open,
        [&]() {
          if (!has_snap) return;
          el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            (void)renderAccountModalButton(
                pal, ctrl->tr(L"取消", L"Cancel"), false, false,
                [conn, open]() {
                  if (!open) return;
                  conn->cancelAccountConfirm();
                });

            confirm_ref.mutate() = renderAccountModalButton(
                pal, snap.primary_label, true, busy,
                [conn, open]() {
                  if (!open) return;
                  conn->confirmAccountOp();
                });
          });
        });

    if (just_opened) {
      el::postDelayed(0.0, [confirm_ref]() {
        if (confirm_ref.valid() && confirm_ref.peek().valid()) {
          el::requestFocus(confirm_ref.peek(), false);
        }
      });
    }
  });
}

}  // namespace dsh::ui
