#include "ui/views/chat/session_panel_view.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "el/widgets/interaction.h"
#include "plugin/services/forge_service.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/form_controls.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

namespace dsh::ui {
namespace detail {
namespace {

uint64_t hash64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) { h ^= static_cast<uint64_t>(c); h *= 1099511628211ULL; }
  return h;
}

std::wstring trText(const std::shared_ptr<AppController>& ctrl, const wchar_t* zh, const wchar_t* en) {
  return std::wstring(ctrl->tr(zh, en));
}

std::wstring trToken(const std::shared_ptr<AppController>& ctrl, const wchar_t* zh, const wchar_t* en,
                     std::wstring_view token, std::wstring_view value) {
  std::wstring out = std::wstring(ctrl->tr(zh, en));
  size_t pos = 0;
  while ((pos = out.find(token, pos)) != std::wstring::npos) {
    out.replace(pos, token.size(), value);
    pos += value.size();
  }
  return out;
}

void replaceAll(std::wstring& text, std::wstring_view token, std::wstring_view value) {
  size_t pos = 0;
  while ((pos = text.find(token, pos)) != std::wstring::npos) {
    text.replace(pos, token.size(), value);
    pos += value.size();
  }
}

std::wstring numberText(int n) { return L"#" + std::to_wstring(n); }

std::wstring fallbackTitle(const SessionChangeRequestCard& card) {
  if (!card.title.empty()) return utf::utf8ToWide(card.title);
  std::string url = card.url;
  const size_t scheme = url.find("://");
  if (scheme != std::string::npos) url.erase(0, scheme + 3);
  return utf::utf8ToWide(url);
}

std::wstring forgeName(const SessionChangeRequestCard& card) {
  if (card.forge_kind == "gitlab") return L"GitLab";
  if (card.forge_kind == "github") return L"GitHub";
  return {};
}

bool cardBlocked(const SessionChangeRequestCard& card) {
  if (card.state != "OPEN" || card.draft) return false;
  return card.checks_rollup == "failure" || card.review_decision == "CHANGES_REQUESTED" ||
         card.merge_state == "DIRTY" || card.merge_state == "CONFLICTING";
}

DshIcon cardGlyph(const SessionChangeRequestCard& card, el::Color& col, const DshPalette& pal) {
  if (cardBlocked(card)) { col = pal.warning; return DshIcon::WarningTriangle; }
  if (card.state == "MERGED") { col = pal.success; return DshIcon::CheckCircle; }
  if (card.state == "CLOSED") { col = pal.danger; return DshIcon::CloseCircle; }
  if (card.draft) { col = pal.text_tertiary; return DshIcon::CircleOutline; }
  if (card.state == "OPEN") { col = pal.text_secondary; return DshIcon::GitFork; }
  col = pal.text_tertiary; return DshIcon::HelpCircle;
}

std::wstring checksSummary(const std::shared_ptr<AppController>& ctrl, const SessionChangeRequestCard& card) {
  if (card.checks.empty() && card.checks_rollup.empty()) return trText(ctrl, L"没有检查", L"No checks");
  int failed = 0, running = 0, cancelled = 0, passed = 0, other = 0;
  for (const auto& check : card.checks) {
    if (check.state == "failure" || check.state == "error") ++failed;
    else if (check.state == "pending" || check.state == "in_progress") ++running;
    else if (check.state == "cancelled") ++cancelled;
    else if (check.state == "success") ++passed;
    else ++other;
  }
  if (failed > 0) {
    return trToken(ctrl, L"{count} 项检查失败", L"{count} checks failed", L"{count}", std::to_wstring(failed));
  }
  if (running > 0) return trText(ctrl, L"检查中", L"Checks running");
  if (cancelled > 0) {
    return trToken(ctrl, L"已取消 {count} 项检查", L"{count} checks cancelled", L"{count}", std::to_wstring(cancelled));
  }
  if (passed > 0 && other == 0) {
    return trToken(ctrl, L"{count} 项检查全部通过", L"All {count} checks passed", L"{count}", std::to_wstring(passed));
  }
  if (card.checks_rollup == "success") {
    return trToken(ctrl, L"{count} 项检查全部通过", L"All {count} checks passed", L"{count}",
                   std::to_wstring(std::max(1, passed)));
  }
  if (card.checks_rollup == "pending") return trText(ctrl, L"检查中", L"Checks running");
  if (card.checks_rollup == "none") return trText(ctrl, L"没有检查", L"No checks");
  return trText(ctrl, L"检查失败", L"Checks failed");
}

std::wstring checkStateText(const std::shared_ptr<AppController>& ctrl, std::string_view state) {
  if (state == "failure" || state == "error") return trText(ctrl, L"失败", L"Failed");
  if (state == "pending" || state == "in_progress") return trText(ctrl, L"进行中", L"Running");
  if (state == "cancelled") return trText(ctrl, L"已取消", L"Cancelled");
  if (state == "success") return trText(ctrl, L"通过", L"Passed");
  if (state == "neutral" || state == "skipped") return trText(ctrl, L"跳过", L"Skipped");
  return utf::utf8ToWide(state);
}

std::wstring reviewText(const std::shared_ptr<AppController>& ctrl, const SessionChangeRequestCard& card) {
  if (card.review_decision == "APPROVED") return trText(ctrl, L"已批准", L"Approved");
  if (card.review_decision == "CHANGES_REQUESTED") return trText(ctrl, L"要求修改", L"Changes requested");
  if (card.review_decision == "REVIEW_REQUIRED") return trText(ctrl, L"等待评审", L"Review required");
  return trText(ctrl, L"尚未请求评审", L"No review requested");
}

std::wstring mergeText(const std::shared_ptr<AppController>& ctrl, const SessionChangeRequestCard& card) {
  const std::wstring base = utf::utf8ToWide(card.base_branch.empty() ? "main" : card.base_branch);
  if (card.merge_state == "CLEAN") return trText(ctrl, L"无冲突", L"No conflicts");
  if (card.merge_state == "DIRTY" || card.merge_state == "CONFLICTING") {
    return trToken(ctrl, L"与 {base} 有冲突", L"Conflicts with {base}", L"{base}", base);
  }
  if (card.merge_state == "BEHIND") return trToken(ctrl, L"落后于 {base}", L"Behind {base}", L"{base}", base);
  if (card.merge_state == "BLOCKED") return trText(ctrl, L"受阻", L"Blocked");
  if (card.merge_state == "UNSTABLE") return trText(ctrl, L"检查未通过", L"Checks failing");
  return trText(ctrl, L"正在检查冲突", L"Checking for conflicts");
}

void showToast(const std::shared_ptr<AppController>& ctrl, const std::wstring& text, ToastTone tone) {
  if (!text.empty()) ctrl->showSidebarToast(text, tone);
}

void reportActionError(const std::shared_ptr<AppController>& ctrl, const std::string& err, const wchar_t* zh_prefix,
                       const wchar_t* en_prefix) {
  std::wstring msg = trText(ctrl, zh_prefix, en_prefix);
  if (!err.empty()) msg += L": " + utf::utf8ToWide(err);
  showToast(ctrl, msg, ToastTone::Warning);
}

void renderIconButton(const DshPalette& pal, DshIcon icon, float icon_size, el::Color color, std::function<void()> on_click) {
  // 在 PointerUp 激活：展开/折叠会触发重排，若在 PointerDown 改状态，后续 PointerUp 会落到卡片头误开评审。
  auto activate = el::ui::makeActivatableHandler(std::move(on_click));
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().fixedWidth(24.f).fixedHeight(24.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center)
          .cursorShape(el::CursorShape::Hand),
      el::Color(0u), pal.bg_hover, 5.f, el::Color(0u), 0.f,
      [activate = std::move(activate)](el::Event& ev) mutable { return activate(ev); },
      [&]() { renderDshIcon(icon, icon_size, color); }, el::Color(0u), true);
}

el::Slot dropdownTriggerText(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, const std::wstring& label,
                             bool primary) {
  return [ctrl, &pal, label, primary]() {
    renderHoverSurface(
        el::LayoutKind::Row,
        el::Mod().fixedHeight(28.f).padding(10.f, 0.f).gapSize(5.f).alignItems(el::Align::Center)
            .radius(6.f).cursorShape(el::CursorShape::Hand),
        primary ? pal.accent : el::Color(0u), primary ? pal.accent : pal.bg_hover, 6.f,
        primary ? el::Color(0u) : pal.border_card, primary ? 0.f : 1.f,
        [](el::Event& ev) {
          // 下拉组件自己处理点击，这里仅阻止冒泡到卡片行。
          if (ev.type == el::EventType::PointerDown) ev.stop();
          return false;
        },
        [&]() {
          el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
          f.size = 12.f;
          f.weight = 500;
          f.lineHeight = 18.f;
          el::ui::TextProps tp{label, el::Tk::kFontBase, primary ? el::Tk::kColorTextOnPrimary : el::Tk::kColorTextPrimary};
          tp.fontSpec = &f;
          el::ui::Text(tp);
          renderDshIcon(DshIcon::ChevronDown, 11.f, primary ? el::Color(0xffffffffu) : pal.text_tertiary);
        }, el::Color(0u), true);
  };
}

struct CardActionContext {
  std::shared_ptr<AppController> ctrl;
  std::shared_ptr<plugin::ForgeService> forge;
};

bool runForgeAction(const CardActionContext& ctx, const SessionChangeRequestCard& card, std::string action,
                    std::string param, std::string* err) {
  if (!ctx.forge) return false;
  if (action == "ready") return ctx.forge->markPullRequestReady(card.key, err);
  if (action == "merge") return ctx.forge->mergePullRequest(card.key, param, err);
  if (action == "auto_on") return ctx.forge->setAutoMergeWithMethod(card.key, true, param.empty() ? "merge" : param, err);
  if (action == "auto_off") return ctx.forge->setAutoMerge(card.key, false, err);
  if (action == "rerun") return ctx.forge->rerunChecks(card.key, err);
  return false;
}

void renderRetryNotice(const std::shared_ptr<AppController>& ctrl, const std::shared_ptr<plugin::ForgeService>& forge,
                       const DshPalette& pal, const SessionChangeRequestCard& card) {
  const bool loading = card.loading;
  std::wstring msg;
  if (loading) {
    msg = trText(ctrl, L"正在读取变更…", L"Reading changes…");
  } else if (!card.load_error.empty()) {
    msg = utf::utf8ToWide(card.load_error);
  } else {
    msg = trText(ctrl, L"无法读取变更请求状态", L"The change request status could not be read");
  }
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = 12.f; f.lineHeight = 18.f;
  el::ui::TextProps tp{msg, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder}; tp.fontSpec = &f;
  el::ui::Text(tp, el::Mod().padding(28.f, 2.f, 6.f, 4.f));
  if (!loading && forge) {
    renderSecondaryOutlineBtn(pal, trText(ctrl, L"重试", L"Retry"), true, false,
        [ctrl, forge, key = card.key, url = card.url]() {
          if (!url.empty() && key.rfind("url:", 0) == 0) forge->requestInspectUrl(ctrl->activeSessionId(), url);
          else forge->requestRefresh(ctrl->activeSessionId(), key);
          ctrl->requestRecompose();
        });
  }
}

void renderConfirmRow(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal, const std::wstring& prompt,
                      const std::wstring& stale, bool stale_changed, bool disabled, std::function<void()> on_confirm,
                      std::function<void()> on_cancel) {
  el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
  f.size = 12.f; f.lineHeight = 18.f;
  el::ui::Row(el::Mod().fillMaxWidth().padding(28.f, 4.f, 0.f, 2.f).gapSize(8.f).alignItems(el::Align::Center).wrapItems(true), [&]() {
    el::ui::TextProps tp{stale_changed ? stale : prompt, el::Tk::kFontBase,
                         stale_changed ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary};
    tp.fontSpec = &f;
    el::ui::Text(tp, el::Mod().growWeight(1.f));
    renderPrimaryActionBtn(pal, trText(ctrl, L"确认", L"Confirm"), disabled || stale_changed, std::move(on_confirm));
    renderSecondaryOutlineBtn(pal, trText(ctrl, L"取消", L"Cancel"), true, false, std::move(on_cancel));
  });
}

void renderChangeRequestCard(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                             const SessionChangeRequestCard& card, bool expanded, std::function<void()> on_toggle,
                             float panel_w) {
  (void)panel_w;
  const auto forge = ctrl->pluginManager().services().get<plugin::ForgeService>();
  const CardActionContext action_ctx{ctrl, forge};
  const std::string state_key = card.url.empty() ? card.key : card.url;
  el::ui::Key(0x5EC90000ULL ^ hash64("forge-card:" + ctrl->activeSessionId() + ":" + state_key), [&]() {
    auto card_hover = el::ui::UseState(false);
    auto card_focus = el::ui::UseState(false);
    auto pending_merge = el::ui::UseState(std::string{});
    auto pending_merge_head = el::ui::UseState(std::string{});
    auto pending_auto = el::ui::UseState(std::string{});
    auto pending_auto_head = el::ui::UseState(std::string{});
    const std::wstring title = fallbackTitle(card);
    const std::wstring num = card.number > 0 ? numberText(card.number) : L"";
    el::Color glyph_col = pal.text_tertiary;
    const DshIcon glyph = cardGlyph(card, glyph_col, pal);
    auto open_changes = [ctrl, card]() {
      if (card.has_snapshot && !card.url.empty()) {
        ctrl->openForgeChangeRequestReview(card.url, fallbackTitle(card));
        ctrl->setSessionPanelOverlayOpen(false);
        restoreSessionPanelToggleFocus(false);
      } else if (!card.url.empty()) {
        ctrl->openExternalPath(utf::utf8ToWide(card.url));
      }
    };
    auto head_activate = el::ui::makeActivatableHandler(open_changes);
    auto head_events = [card_hover, card_focus, head_activate = std::move(head_activate)](el::Event& ev) mutable {
      if (ev.type == el::EventType::PointerEnter) { card_hover.set(true); return false; }
      if (ev.type == el::EventType::PointerLeave) { card_hover.set(false); return false; }
      if (ev.type == el::EventType::FocusIn) { card_focus.set(true); return false; }
      if (ev.type == el::EventType::FocusOut) { card_focus.set(false); return false; }
      return head_activate(ev);
    };
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(2.f), [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fillMaxWidth().minSize(0.f, 36.f).padding(6.f, 4.f).gapSize(8.f)
              .alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f, head_events,
          [&]() {
            el::ui::Box(el::Mod().fixedWidth(16.f).fixedHeight(20.f).alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center),
                        [&]() { renderDshIcon(glyph, 16.f, glyph_col); });
            el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
            tf.size = 13.f; tf.lineHeight = 20.f;
            el::ui::TextProps ttp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
            ttp.fontSpec = &tf; ttp.maxLines = 1; ttp.ellipsis = true;
            el::ui::Text(ttp, el::Mod().growWeight(1.f));
            if (!num.empty()) {
              el::FontSpec nf = el::Tok::font(el::Tk::kFontBase);
              nf.size = 12.f; nf.lineHeight = 18.f; nf.tabularNums = true;
              el::ui::TextProps ntp{num, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              ntp.fontSpec = &nf;
              el::ui::Text(ntp);
            }
            if (card.has_snapshot && card.state == "OPEN" &&
                (!card.checks_rollup.empty() || !card.checks.empty())) {
              const bool ok = card.checks_rollup == "success";
              const bool fail = card.checks_rollup == "failure";
              el::Color cc = fail ? pal.danger : (ok ? pal.success : pal.text_tertiary);
              el::ui::Box(el::Mod().fixedWidth(16.f).fixedHeight(20.f).alignItems(el::Align::Center)
                              .justifyContent(el::Justify::Center),
                          [&]() { renderDshIcon(fail ? DshIcon::CloseCircle : (ok ? DshIcon::CheckCircle : DshIcon::CircleOutline), 14.f, cc); });
            }
            if (!card.url.empty() && (card_hover.get() || card_focus.get())) {
              std::vector<el::ui::DropdownItem> items;
              if (card.has_snapshot) items.push_back({L"view", trText(ctrl, L"查看变更", L"View changes"), L"files"});
              const std::wstring fname = forgeName(card);
              items.push_back({L"open", fname.empty() ? trText(ctrl, L"在浏览器中打开", L"Open in browser")
                                                      : trToken(ctrl, L"在 {forge} 中打开", L"Open on {forge}", L"{forge}", fname),
                           L"external-link"});
              items.push_back({L"copy", trText(ctrl, L"复制变更请求链接", L"Copy change request link"), L"copy"});
              if (card.has_snapshot && card.state == "OPEN" && card.draft) {
                items.push_back({L"ready", trText(ctrl, L"标记为可评审", L"Ready for review"), L"check", card.action_busy});
              }
              el::ui::DropdownProps dp;
              dp.items = &items;
              dp.placement = el::Placement::BelowEnd;
              dp.minWidth = 190.f;
              dp.dense = true;
              dp.onCommand = [ctx = action_ctx, card](std::wstring cmd) {
                if (cmd == L"view") {
                  ctx.ctrl->openForgeChangeRequestReview(card.url, fallbackTitle(card));
                  ctx.ctrl->setSessionPanelOverlayOpen(false);
                } else if (cmd == L"open") {
                  ctx.ctrl->openExternalPath(utf::utf8ToWide(card.url));
                } else if (cmd == L"copy") {
                  ctx.ctrl->copyTextWithToast(utf::utf8ToWide(card.url), trText(ctx.ctrl, L"已复制链接", L"Copied link"));
                } else if (cmd == L"ready") {
                  std::string err;
                  if (!runForgeAction(ctx, card, "ready", {}, &err)) reportActionError(ctx.ctrl, err, L"标记失败", L"Could not mark it ready");
                  else showToast(ctx.ctrl, trText(ctx.ctrl, L"已标记为可评审", L"Marked ready for review"), ToastTone::Success);
                  ctx.ctrl->requestRecompose();
                }
              };
              el::ui::Dropdown(dp, [&]() {
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedWidth(24.f).fixedHeight(24.f).alignItems(el::Align::Center)
                        .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                    el::Color(0u), pal.bg_hover, 5.f, el::Color(0u), 0.f,
                    [](el::Event& ev) {
                      if (ev.type == el::EventType::PointerDown && ev.button == 0) { ev.stop(); return true; }
                      return false;
                    },
                    [&]() { renderDshIcon(DshIcon::MoreHorizontal, 15.f, pal.text_tertiary); }, el::Color(0u), true);
              });
            }
            renderIconButton(pal, expanded ? DshIcon::ChevronUp : DshIcon::ChevronDown, 14.f, pal.text_tertiary, on_toggle);
          }, el::Color(0u), true);

      if (!card.has_snapshot) {
        renderRetryNotice(ctrl, forge, pal, card);
        return;
      }
      if (!expanded) return;

      const int unresolved = card.unresolved_threads;
      const bool is_open = card.state == "OPEN";
      el::ui::Column(el::Mod().fillMaxWidth().padding(0.f, 0.f, 0.f, 4.f).gapSize(1.f), [&]() {
        auto fact_row = [&](DshIcon icon, const std::wstring& label, const std::wstring& value,
                            el::Slot trailing = {}, bool attention = false) {
          el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
          lf.size = 12.f; lf.lineHeight = 20.f;
          el::ui::Row(el::Mod().fillMaxWidth().padding(28.f, 2.f, 6.f, 2.f).gapSize(8.f)
                          .alignItems(el::Align::Center),
                      [&]() {
                        renderDshIcon(icon, 14.f, attention ? pal.warning : pal.text_tertiary);
                        el::ui::TextProps lp{label, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                        lp.fontSpec = &lf;
                        el::ui::Text(lp);
                        el::ui::TextProps vp{value, el::Tk::kFontBase, attention ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary};
                        vp.fontSpec = &lf; vp.maxLines = 1; vp.ellipsis = true;
                        el::ui::Text(vp, el::Mod().growWeight(1.f));
                        if (trailing) trailing();
                      });
        };

        if (!is_open) {
          const std::wstring finished = card.state == "MERGED"
              ? trToken(ctrl, L"已合并到 {base}", L"Merged into {base}", L"{base}", utf::utf8ToWide(card.base_branch.empty() ? "main" : card.base_branch))
              : trText(ctrl, L"已关闭", L"Closed");
          fact_row(card.state == "MERGED" ? DshIcon::CheckCircle : DshIcon::CloseCircle,
                   trText(ctrl, L"状态", L"Status"), finished);
        } else {
          std::vector<el::ui::DropdownItem> check_items;
          std::vector<std::string> check_urls;
          for (size_t i = 0; i < card.checks.size(); ++i) {
            const auto& c = card.checks[i];
            std::wstring lbl = utf::utf8ToWide(c.name.empty() ? c.workflow : c.name) + L" · " + checkStateText(ctrl, c.state);
            check_items.push_back({L"c" + std::to_wstring(i), lbl, {}, false, false});
            check_urls.push_back(c.url);
          }
          if (card.checks_rollup == "failure" && !check_items.empty()) {
            check_items.push_back({L"rerun", trText(ctrl, L"重跑失败项", L"Rerun failed"), L"refresh", card.action_busy, true});
          }
          auto check_trailing = [&]() {
            if (check_items.empty()) return;
            el::ui::DropdownProps dp;
            dp.items = &check_items;
            dp.placement = el::Placement::BelowEnd;
            dp.minWidth = 210.f;
            dp.dense = true;
            dp.onCommand = [ctx = action_ctx, card, urls = check_urls](std::wstring cmd) {
              if (cmd == L"rerun") {
                std::string err;
                if (!runForgeAction(ctx, card, "rerun", {}, &err)) reportActionError(ctx.ctrl, err, L"重跑失败", L"Could not rerun checks");
                else showToast(ctx.ctrl, trText(ctx.ctrl, L"已请求重跑失败项", L"Rerun requested"), ToastTone::Success);
                ctx.ctrl->requestRecompose();
              } else if (cmd.size() > 1 && cmd[0] == L'c') {
                try {
                  const size_t idx = static_cast<size_t>(std::stoul(utf::wideToUtf8(cmd.substr(1))));
                  if (idx < urls.size() && !urls[idx].empty()) ctx.ctrl->openExternalPath(utf::utf8ToWide(urls[idx]));
                } catch (...) {}
              }
            };
            el::ui::Dropdown(dp, [&]() {
              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedWidth(22.f).fixedHeight(20.f).alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center).cursorShape(el::CursorShape::Hand),
                  el::Color(0u), pal.bg_hover, 4.f, el::Color(0u), 0.f,
                  [](el::Event& ev) { if (ev.type == el::EventType::PointerDown && ev.button == 0) { ev.stop(); return true; } return false; },
                  [&]() { renderDshIcon(DshIcon::MoreHorizontal, 13.f, pal.text_tertiary); }, el::Color(0u), true);
            });
          };
          fact_row(DshIcon::Checklist, trText(ctrl, L"检查", L"Checks"), checksSummary(ctrl, card), check_trailing,
                   card.checks_rollup == "failure");
          fact_row(DshIcon::PermAutoReview, trText(ctrl, L"评审", L"Review"), reviewText(ctrl, card));
          fact_row(DshIcon::GitFork, trText(ctrl, L"合并", L"Merge"), mergeText(ctrl, card));
        }

        // 变更行：整行可点击打开评审页；未解决讨论数随行展示。
        auto changes_activate = el::ui::makeActivatableHandler([card, ctrl]() {
          if (card.has_snapshot && !card.url.empty()) {
            ctrl->openForgeChangeRequestReview(card.url, fallbackTitle(card));
            ctrl->setSessionPanelOverlayOpen(false);
            restoreSessionPanelToggleFocus(false);
          }
        });
        renderHoverSurface(
            el::LayoutKind::Row,
            el::Mod().fillMaxWidth().padding(28.f, 2.f, 6.f, 2.f).gapSize(8.f).alignItems(el::Align::Center)
                .cursorShape(el::CursorShape::Hand),
            el::Color(0u), pal.bg_hover, 4.f, el::Color(0u), 0.f,
            [changes_activate = std::move(changes_activate)](el::Event& ev) mutable { return changes_activate(ev); },
            [&]() {
              renderDshIcon(DshIcon::FolderOpen, 14.f, pal.text_tertiary);
              el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
              lf.size = 12.f; lf.lineHeight = 20.f;
              el::ui::TextProps lp{trText(ctrl, L"变更", L"Changes"), el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
              lp.fontSpec = &lf;
              el::ui::Text(lp);
              const std::wstring add = L"+" + std::to_wstring(card.additions);
              const std::wstring del = L"−" + std::to_wstring(card.deletions);
              el::ui::TextProps ap{add, el::Tk::kFontBase, el::Tk::kColorPrimary}; ap.fontSpec = &lf;
              el::ui::Text(ap);
              el::ui::TextProps dp{del, el::Tk::kFontBase, el::Tk::kColorDanger}; dp.fontSpec = &lf;
              el::ui::Text(dp);
              if (unresolved > 0) {
                el::ui::TextProps tp{trToken(ctrl, L"{count} 条未解决讨论", L"{count} unresolved threads", L"{count}", std::to_wstring(unresolved)),
                                     el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                tp.fontSpec = &lf;
                el::ui::Text(tp, el::Mod().growWeight(1.f));
              } else {
                el::ui::Box(el::Mod().growWeight(1.f));
              }
              renderDshIcon(DshIcon::ChevronRight, 13.f, pal.text_tertiary);
            }, el::Color(0u), true);

        // 主操作：可合并时提供 Merge 方法菜单；否则在开放非草稿时提供自动合并。
        if (is_open && !card.draft) {
          auto method_items = [&]() {
            std::vector<el::ui::DropdownItem> methods;
            methods.push_back({L"merge", trText(ctrl, L"创建合并提交", L"Create a merge commit"), {}, false, false});
            methods.push_back({L"squash", trText(ctrl, L"压缩合并", L"Squash and merge"), {}, false, false});
            methods.push_back({L"rebase", trText(ctrl, L"变基合并", L"Rebase and merge"), {}, false, false});
            return methods;
          };
          if (card.merge_state == "CLEAN") {
            auto methods = method_items();
            el::ui::DropdownProps dp;
            dp.items = &methods;
            dp.placement = el::Placement::AboveEnd;
            dp.minWidth = 200.f;
            dp.disabled = card.action_busy;
            dp.onCommand = [pending_merge, pending_merge_head, head = card.head_sha](std::wstring cmd) mutable {
              pending_merge.set(utf::wideToUtf8(cmd));
              pending_merge_head.set(head);
            };
            el::ui::Row(el::Mod().fillMaxWidth().padding(28.f, 4.f, 6.f, 2.f).justifyContent(el::Justify::End), [&]() {
              el::ui::Dropdown(dp, [&]() { auto trigger = dropdownTriggerText(ctrl, pal, trText(ctrl, L"合并", L"Merge"), true); trigger(); });
            });
            if (!pending_merge.peek().empty()) {
              const bool stale = !card.head_sha.empty() && !pending_merge_head.peek().empty() &&
                                 card.head_sha != pending_merge_head.peek();
              renderConfirmRow(ctrl, pal, trText(ctrl, L"确认合并", L"Confirm merge"),
                               trText(ctrl, L"提交已更新，请重新检查后再打开合并菜单",
                                      L"New commits arrived. Review them before reopening the merge menu."),
                               stale, card.action_busy,
                               [ctx = action_ctx, card, pending_merge, pending_merge_head]() mutable {
                                 const std::string method = pending_merge.peek();
                                 pending_merge.set({}); pending_merge_head.set({});
                                 std::string err;
                                 if (!runForgeAction(ctx, card, "merge", method, &err)) {
                                   reportActionError(ctx.ctrl, err, L"合并失败", L"Could not merge");
                                 } else {
                                   showToast(ctx.ctrl, trText(ctx.ctrl, L"已请求合并", L"Merge requested"), ToastTone::Success);
                                 }
                                 ctx.ctrl->requestRecompose();
                               },
                               [pending_merge, pending_merge_head]() mutable { pending_merge.set({}); pending_merge_head.set({}); });
            }
          } else if (card.auto_merge_enabled) {
            std::vector<el::ui::DropdownItem> items;
            items.push_back({L"cancel", trText(ctrl, L"取消自动合并", L"Cancel auto-merge"), {}, card.action_busy, false});
            el::ui::DropdownProps dp;
            dp.items = &items;
            dp.placement = el::Placement::AboveEnd;
            dp.minWidth = 190.f;
            dp.disabled = card.action_busy;
            dp.onCommand = [ctx = action_ctx, card](std::wstring cmd) {
              if (cmd != L"cancel") return;
              std::string err;
              if (!runForgeAction(ctx, card, "auto_off", {}, &err)) {
                reportActionError(ctx.ctrl, err, L"自动合并没有更改", L"Auto-merge was not changed");
              } else {
                showToast(ctx.ctrl, trText(ctx.ctrl, L"已取消自动合并", L"Auto-merge cancelled"), ToastTone::Success);
              }
              ctx.ctrl->requestRecompose();
            };
            el::ui::Row(el::Mod().fillMaxWidth().padding(28.f, 4.f, 6.f, 2.f).justifyContent(el::Justify::End), [&]() {
              el::ui::Dropdown(dp, [&]() { auto trigger = dropdownTriggerText(ctrl, pal, trText(ctrl, L"已启用自动合并", L"Auto-merge enabled"), false); trigger(); });
            });
          } else {
            auto methods = method_items();
            el::ui::DropdownProps dp;
            dp.items = &methods;
            dp.placement = el::Placement::AboveEnd;
            dp.minWidth = 200.f;
            dp.disabled = card.action_busy;
            dp.onCommand = [pending_auto, pending_auto_head, head = card.head_sha](std::wstring cmd) mutable {
              pending_auto.set(utf::wideToUtf8(cmd));
              pending_auto_head.set(head);
            };
            el::ui::Row(el::Mod().fillMaxWidth().padding(28.f, 4.f, 6.f, 2.f).justifyContent(el::Justify::End), [&]() {
              el::ui::Dropdown(dp, [&]() { auto trigger = dropdownTriggerText(ctrl, pal, trText(ctrl, L"自动合并", L"Auto-merge"), false); trigger(); });
            });
            if (!pending_auto.peek().empty()) {
              const bool stale = !card.head_sha.empty() && !pending_auto_head.peek().empty() &&
                                 card.head_sha != pending_auto_head.peek();
              renderConfirmRow(ctrl, pal, trText(ctrl, L"启用自动合并", L"Enable auto-merge"),
                               trText(ctrl, L"提交已更新，请重新检查后再打开合并菜单",
                                      L"New commits arrived. Review them before reopening the merge menu."),
                               stale, card.action_busy,
                               [ctx = action_ctx, card, pending_auto, pending_auto_head]() mutable {
                                 const std::string method = pending_auto.peek();
                                 pending_auto.set({}); pending_auto_head.set({});
                                 std::string err;
                                 if (!runForgeAction(ctx, card, "auto_on", method, &err)) {
                                   reportActionError(ctx.ctrl, err, L"自动合并没有更改", L"Auto-merge was not changed");
                                 } else {
                                   showToast(ctx.ctrl, trText(ctx.ctrl, L"已启用自动合并", L"Auto-merge enabled"), ToastTone::Success);
                                 }
                                 ctx.ctrl->requestRecompose();
                               },
                               [pending_auto, pending_auto_head]() mutable { pending_auto.set({}); pending_auto_head.set({}); });
            }
          }
        }
        if (!card.last_action_error.empty()) {
          el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
          ef.size = 11.5f; ef.lineHeight = 17.f;
          el::ui::TextProps ep{utf::utf8ToWide(card.last_action_error), el::Tk::kFontBase, el::Tk::kColorDanger};
          ep.fontSpec = &ef; ep.selectable = true;
          el::ui::Text(ep, el::Mod().padding(28.f, 2.f, 6.f, 2.f));
        }
      });
    });
  });
}

void renderForgeSignInRow(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                          const SessionForgeSignIn& signin) {
  const std::wstring host = utf::utf8ToWide(signin.host);
  const std::wstring title = signin.tool_missing
      ? trToken(ctrl, L"无法读取 {host} 的变更请求", L"Can't read change requests on {host}", L"{host}", host)
      : trToken(ctrl, L"需要登录 {host}", L"Sign in to {host}", L"{host}", host);
  std::wstring command = utf::utf8ToWide(signin.command);
  std::wstring reason = utf::utf8ToWide(signin.message);
  if (signin.tool_missing) {
    const std::wstring tool = signin.forge == "gitlab" ? L"GitLab CLI" : L"GitHub CLI";
    const std::wstring cmd_name = signin.forge == "gitlab" ? L"glab" : L"gh";
    reason = trText(ctrl, L"未找到 {command} 命令。请先安装 {tool} 并登录。",
                          L"The {command} command was not found. Install {tool} and sign in first.");
    replaceAll(reason, L"{command}", cmd_name);
    replaceAll(reason, L"{tool}", tool);
  }
  el::ui::Row(el::Mod().fillMaxWidth().padding(6.f, 6.f).gapSize(8.f).alignItems(el::Align::Start), [&]() {
    el::ui::Box(el::Mod().fixedWidth(16.f).fixedHeight(20.f).alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center),
                [&]() { renderDshIcon(DshIcon::WarningTriangle, 15.f, pal.warning); });
    el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
      tf.size = 12.f; tf.lineHeight = 18.f; tf.weight = 500;
      el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
      tp.fontSpec = &tf; tp.maxLines = 1; tp.ellipsis = true;
      el::ui::Text(tp);
      if (!command.empty()) {
        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
          el::FontSpec cf = el::Tok::font(el::Tk::kFontMono);
          cf.size = 11.5f; cf.lineHeight = 16.f;
          el::ui::TextProps cp{command, el::Tk::kFontMono, el::Tk::kColorPrimary};
          cp.fontSpec = &cf; cp.maxLines = 1; cp.ellipsis = true; cp.selectable = true;
          el::ui::Text(cp, el::Mod().growWeight(1.f));
          renderCopyFeedbackIconBtn(ctrl, command, trText(ctrl, L"复制登录命令", L"Copy sign-in command"),
                                    trText(ctrl, L"已复制", L"Copied"), 22.f, 14.f, pal.text_tertiary,
                                    pal.text_primary, pal.success);
        });
      } else if (!reason.empty()) {
        el::FontSpec rf = el::Tok::font(el::Tk::kFontBase);
        rf.size = 11.5f; rf.lineHeight = 17.f;
        el::ui::TextProps rp{reason, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
        rp.fontSpec = &rf; rp.maxLines = 3; rp.ellipsis = true; rp.selectable = true;
        el::ui::Text(rp);
      }
    });
  });
}

}  // namespace

void renderSessionPanelChangeRequests(const std::shared_ptr<AppController>& ctrl, const DshPalette& pal,
                                      const SessionPanelSection& sec, float panel_w) {
  (void)panel_w;
  if (sec.has_forge_signin) renderForgeSignInRow(ctrl, pal, sec.forge_signin);
  const auto& cards = sec.change_requests;
  if (cards.empty()) return;
  const std::string session_id = ctrl->activeSessionId();
  const bool unfolded = ctrl->forgeCardsUnfolded(session_id);
  const bool foldable = cards.size() > 3;
  const size_t shown = (foldable && !unfolded) ? 3u : cards.size();
  const bool default_expanded = (cards.size() == 1);
  for (size_t i = 0; i < shown; ++i) {
    const auto& card = cards[i];
    const std::string state_key = card.url.empty() ? card.key : card.url;
    const bool is_expanded = ctrl->forgeCardExpanded(session_id, state_key, default_expanded);
    renderChangeRequestCard(ctrl, pal, card, is_expanded,
        [ctrl, session_id, state_key, is_expanded]() mutable {
          ctrl->setForgeCardExpanded(session_id, state_key, !is_expanded);
        }, panel_w);
  }
  if (foldable) {
    const size_t rest = cards.size() - 3u;
    const std::wstring label = unfolded
        ? trText(ctrl, L"收起", L"Show less")
        : trToken(ctrl, L"显示其余 {count} 个", L"Show {count} more", L"{count}", std::to_wstring(rest));
    el::ui::Key(0x5ECB0001ULL, [&]() {
      renderHoverSurface(
          el::LayoutKind::Row,
          el::Mod().fillMaxWidth().fixedHeight(28.f).padding(6.f, 0.f).gapSize(8.f).alignItems(el::Align::Center)
              .cursorShape(el::CursorShape::Hand),
          el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
          [ctrl, session_id, unfolded](el::Event& ev) {
            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
              ctrl->setForgeCardsUnfolded(session_id, !unfolded);
              ev.stop();
              return true;
            }
            return false;
          },
          [&]() {
            el::ui::Box(el::Mod().fixedWidth(16.f).fixedHeight(16.f).alignItems(el::Align::Center)
                            .justifyContent(el::Justify::Center),
                        [&]() { renderDshIcon(unfolded ? DshIcon::ChevronUp : DshIcon::ChevronDown, 14.f, pal.text_tertiary); });
            el::FontSpec f = el::Tok::font(el::Tk::kFontBase);
            f.size = 12.f; f.lineHeight = 18.f;
            el::ui::TextProps tp{label, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
            tp.fontSpec = &f;
            el::ui::Text(tp);
          }, el::Color(0u), true);
    });
  }
}

}  // namespace detail
}  // namespace dsh::ui
