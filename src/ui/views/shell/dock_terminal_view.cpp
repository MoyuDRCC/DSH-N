#include "el/dock/model.h"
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

// 终端页（保留简洁 Clear/Kill/Restart 操作，对齐原版顶部退出状态横幅与跨重启失联空态卡）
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
                          std::function<void()> on_click, bool danger = false) {
    el::ui::ButtonProps bp;
    bp.label = label;
    bp.type = danger ? el::ui::ButtonType::Danger : el::ui::ButtonType::Text;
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

  const std::wstring term_font = ctrl->resolvedTerminalFontFamilyW();
  const std::wstring shell_badge =
      !term->ssh_host_id.empty()
          ? (L"SSH · " + utf::utf8ToWide(term->ssh_host_id))
          : (term->shell_kind.empty() ? ctrl->preferredShell() : term->shell_kind);

  el::ui::TerminalTheme tt = el::ui::defaultTerminalTheme(ctrl->isDarkTheme());
  tt.background = pal.bg_canvas;
  tt.foreground = pal.text_primary;
  tt.cursor = pal.accent;
  tt.cursorText = pal.bg_canvas;
  tt.selection = pal.accent.withAlpha(0.28f);

  el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_canvas), [&]() {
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
          renderMiniBtn(
              ctrl->tr(L"终止", L"Kill"), term->exited,
              [ctrl, cid = tab.contentId]() {
                ctrl->dockState().killTerminal(cid);
                el::requestCompose();
              },
              true);
          renderMiniBtn(ctrl->tr(L"重启", L"Restart"), false, [ctrl, cid = tab.contentId]() {
            ctrl->restartTerminal(cid);
          });
        });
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
            renderMiniBtn(ctrl->tr(L"重新启动", L"Restart"), false,
                          [ctrl, cid = tab.contentId]() { ctrl->restartTerminal(cid); });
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
