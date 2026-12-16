#include "el/dock/model.h"
#include "exec/runtime/persistent_shell.h"
#include "plugin/services/session_ext_services.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/view_common.h"

#include "base/utf.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace dsh::ui {

// 终端页（支持普通用户终端与 Agent 关联终端的接管/交还状态条、清屏/终止/重启及跨重启空态卡）
void renderDockTerminalTab(const std::shared_ptr<AppController>& ctrl,
                           const DshPalette& pal,
                           const el::dock::DockTab& tab,
                           el::dock::PaneId owner_pane) {
  TerminalTabState* term = ctrl->findTerminal(tab.contentId);
  if (!term || !term->model) return;

  auto renderTermText = [](std::wstring_view text, float size, el::TokenId color_tok,
                           int weight = 400, el::Modifier mod = {}, bool single_line = true) {
    el::FontSpec fs = el::Tok::font(el::Tk::kFontBase);
    fs.size = size;
    fs.weight = weight;
    el::ui::TextProps tp{text, el::Tk::kFontBase, color_tok};
    tp.fontSpec = &fs;
    if (single_line) {
      tp.maxLines = 1;
      tp.ellipsis = true;
      tp.wrap = false;
    }
    el::ui::Text(tp, std::move(mod));
  };

  auto renderMiniBtn = [](std::wstring_view label, bool disabled,
                          std::function<void()> on_click, bool danger = false,
                          el::ui::ButtonType override_type = el::ui::ButtonType::Text) {
    el::ui::ButtonProps bp;
    bp.label = label;
    bp.type = danger ? el::ui::ButtonType::Danger : override_type;
    bp.size = el::ControlSize::Sm;
    bp.disabled = disabled;
    bp.onClick = std::move(on_click);
    el::ui::Button(bp);
  };

  if (term->restored_missing) {
    el::ui::Column(
        el::Mod()
            .fillMaxSize()
            .background(pal.bg_canvas)
            .padding(24.f)
            .gapSize(12.f)
            .alignItems(el::Align::Center)
            .justifyContent(el::Justify::Center),
        [&]() {
          renderDshIcon(DshIcon::TerminalPrompt, 36.f, pal.text_tertiary);
          renderTermText(ctrl->tr(L"原终端进程已结束", L"Previous terminal session is no longer running"),
                         13.5f, el::Tk::kColorTextPrimary, 500, {}, false);
          el::ui::Row(el::Mod().gapSize(8.f).alignItems(el::Align::Center), [&]() {
            el::ui::ButtonProps rb;
            rb.label = ctrl->tr(L"重新启动", L"Restart");
            rb.type = el::ui::ButtonType::Primary;
            rb.size = el::ControlSize::Sm;
            rb.onClick = [ctrl, cid = tab.contentId]() { ctrl->restartTerminal(cid); };
            el::ui::Button(rb);

            el::ui::ButtonProps nb;
            nb.label = ctrl->tr(L"新建终端", L"New terminal");
            nb.type = el::ui::ButtonType::Default;
            nb.size = el::ControlSize::Sm;
            nb.onClick = [ctrl, owner_pane]() { ctrl->openTerminalInDock({}, owner_pane); };
            el::ui::Button(nb);
          });
        });
    return;
  }

  const bool is_agent_bound = !term->agent_term_id.empty() && !term->agent_released;
  const bool is_released_agent = !term->agent_term_id.empty() && term->agent_released;
  auto term_svc = ctrl->pluginManager().services().get<plugin::PersistentTerminalService>();

  const std::wstring term_font = ctrl->resolvedTerminalFontFamilyW();
  const std::wstring shell_badge =
      is_released_agent
          ? (term->agent_display_name.empty() ? ctrl->preferredShell() : term->agent_display_name)
          : (!term->ssh_host_id.empty()
                 ? (L"SSH · " + utf::utf8ToWide(term->ssh_host_id))
                 : (term->shell_kind.empty() ? ctrl->preferredShell() : term->shell_kind));

  el::ui::TerminalTheme tt = el::ui::defaultTerminalTheme(ctrl->isDarkTheme());
  tt.background = pal.bg_canvas;
  tt.foreground = pal.text_primary;
  tt.cursor = pal.accent;
  tt.cursorText = pal.bg_canvas;
  tt.selection = pal.accent.withAlpha(0.28f);

  auto killCurrentTerminal = [ctrl, cid = tab.contentId, agent_tid = term->agent_term_id, term_svc]() {
    if (!agent_tid.empty()) {
      // 插件停用时服务指针为空，直接回退关闭底层 ConPTY 会话避免孤儿进程泄漏
      if (term_svc) term_svc->closeFromUi(agent_tid);
      else (void)exec::PersistentShellManager::shared().closeSession(agent_tid);
      if (auto* st = ctrl->findTerminal(cid)) {
        st->killed = true;
        st->exited = true;
        st->exit_code = -1;
        if (st->model) st->model->write("\r\n[Process terminated]\r\n");
      }
      el::requestCompose();
      return;
    }
    ctrl->dockState().killTerminal(cid);
    el::requestCompose();
  };

  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
    if (is_agent_bound) {
      // Agent 关联终端顶部轻量状态条：展示当前控制归属并支持一键接管 / 交还给 Agent
      const bool user_ctrl = term->agent_user_controlled;
      std::wstring status_label =
          user_ctrl ? std::wstring(ctrl->tr(L"Agent 终端 · 用户已接管", L"Agent terminal · User took over"))
                    : std::wstring(ctrl->tr(L"Agent 终端 · 由 Agent 控制", L"Agent terminal · Controlled by Agent"));
      if (!term->agent_display_name.empty()) {
        status_label += L" (" + term->agent_display_name + L")";
      }
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(34.f)
              .padding(10.f, 0.f, 8.f, 0.f)
              .gapSize(6.f)
              .background(user_ctrl ? pal.warning.withAlpha(0.11f) : pal.accent.withAlpha(0.08f))
              .alignItems(el::Align::Center),
          [&]() {
            renderDshIcon(DshIcon::TerminalPrompt, 13.f, user_ctrl ? pal.warning : pal.accent);
            renderTermText(status_label, 11.5f,
                           user_ctrl ? el::Tk::kColorWarning : el::Tk::kColorTextPrimary, 500,
                           el::Mod().growWeight(1.f));

            if (!term->exited && term_svc) {
              if (user_ctrl) {
                renderMiniBtn(
                    ctrl->tr(L"交还给 Agent", L"Hand back to Agent"), false,
                    [ctrl, cid = tab.contentId, tid = term->agent_term_id, term_svc]() {
                      if (term_svc->setTerminalControl(tid, false)) {
                        if (auto* st = ctrl->findTerminal(cid)) st->agent_user_controlled = false;
                        el::requestCompose();
                      }
                    },
                    false, el::ui::ButtonType::Primary);
              } else {
                renderMiniBtn(
                    ctrl->tr(L"接管输入", L"Take control"), false,
                    [ctrl, cid = tab.contentId, tid = term->agent_term_id, term_svc]() {
                      if (term_svc->setTerminalControl(tid, true)) {
                        if (auto* st = ctrl->findTerminal(cid)) st->agent_user_controlled = true;
                        el::requestCompose();
                      }
                    },
                    false, el::ui::ButtonType::Default);
              }
            }
            renderMiniBtn(ctrl->tr(L"清屏", L"Clear"), false, [ctrl, cid = tab.contentId]() {
              ctrl->dockState().clearTerminal(cid);
              el::requestCompose();
            });
            renderMiniBtn(ctrl->tr(L"终止", L"Kill"), term->exited, killCurrentTerminal, true);
          });
    } else {
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(30.f)
              .padding(10.f, 0.f, 8.f, 0.f)
              .gapSize(4.f)
              .alignItems(el::Align::Center),
          [&]() {
            renderDshIcon(DshIcon::TerminalPrompt, 13.f, pal.accent);
            renderTermText(shell_badge, 11.5f, el::Tk::kColorTextSecondary, 500, el::Mod().growWeight(1.f));

            renderMiniBtn(ctrl->tr(L"清屏", L"Clear"), false, [ctrl, cid = tab.contentId]() {
              ctrl->dockState().clearTerminal(cid);
              el::requestCompose();
            });
            renderMiniBtn(ctrl->tr(L"终止", L"Kill"), term->exited, killCurrentTerminal, true);
            renderMiniBtn(ctrl->tr(L"重启", L"Restart"), false, [ctrl, cid = tab.contentId]() {
              ctrl->restartTerminal(cid);
            });
          });
    }
    el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));

    if (term->exited) {
      const std::wstring exit_msg =
          term->killed
              ? std::wstring(ctrl->tr(L"终端已终止", L"Terminal terminated"))
              : (ctrl->isEnglish()
                     ? (L"Process exited with code " + std::to_wstring(term->exit_code))
                     : (L"终端进程已退出（退出码 " + std::to_wstring(term->exit_code) + L"）"));
      el::ui::Row(
          el::Mod()
              .fillMaxWidth()
              .fixedHeight(34.f)
              .padding(12.f, 0.f, 8.f, 0.f)
              .gapSize(6.f)
              .background(pal.bg_subtle)
              .alignItems(el::Align::Center),
          [&]() {
            renderTermText(exit_msg, 12.f, el::Tk::kColorTextSecondary, 400, el::Mod().growWeight(1.f));
            renderMiniBtn(ctrl->tr(L"新建终端", L"New terminal"), false,
                          [ctrl, owner_pane]() { ctrl->openTerminalInDock({}, owner_pane); });
            if (!is_agent_bound) {
              renderMiniBtn(ctrl->tr(L"重新启动", L"Restart"), false,
                            [ctrl, cid = tab.contentId]() { ctrl->restartTerminal(cid); });
            }
          });
      el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_l1));
    }

    el::ui::TerminalProps tp;
    tp.model = term->model;
    tp.fontFamily = term_font.c_str();
    tp.fontSize = static_cast<float>(ctrl->terminalFontSizePx());
    tp.framed = false;
    tp.padding = 8.f;
    tp.theme = &tt;
    tp.enableSearch = true;
    tp.enableWebLinks = true;
    tp.onLinkClick = [ctrl](std::wstring_view url) { ctrl->openChatLink(url); };
    el::ui::Box(el::Mod().fillMaxWidth().growWeight(1.f),
                [&]() { el::ui::Terminal(tp, el::Mod().fillMaxSize()); });
  });
}

}  // namespace dsh::ui
