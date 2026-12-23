#include "ui/widgets/view_common.h"

#include "el/widgets/interaction.h"

#include "base/utf.h"
#include "el/core/animation.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/shortcut_catalog.h"
#include "ui/views/shell/update_views.h"
#include "ui/widgets/markdown_image_cache.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <memory>
#include <utility>

#ifdef _WIN32
#  include <windows.h>
#endif

namespace dsh::ui {

void renderShortcutKeycap(std::wstring_view shortcut, bool on_dark_tooltip) {
  if (shortcut.empty()) return;
  const bool dark = el::Theme::current().dark();
  const el::Color bg = on_dark_tooltip
                           ? el::Color(0x2EFFFFFFu)
                           : (dark ? el::Color(0x1EFFFFFFu) : el::Color(0x0F000000u));
  const el::TokenId fg_tok = on_dark_tooltip ? el::Tk::kTooltipText : el::Tk::kColorTextPlaceholder;
  el::ui::Row(
      el::Mod()
          .fixedHeight(on_dark_tooltip ? 16.f : 18.f)
          .padding(on_dark_tooltip ? 4.f : 5.f, 0.f)
          .radius(4.f)
          .background(bg)
          .alignItems(el::Align::Center)
          .justifyContent(el::Justify::Center),
      [&]() {
        el::FontSpec kf = el::Tok::font(el::Tk::kFontBase);
        kf.size = 11.f;
        kf.weight = 400;
        kf.lineHeight = 0.f;
        el::ui::TextProps kp{shortcut, el::Tk::kFontBase, fg_tok};
        kp.fontSpec = &kf;
        kp.wrap = false;
        el::ui::Text(kp);
      });
}

void renderDshTooltip(std::wstring_view label,
                      el::Placement placement,
                      el::Slot child,
                      std::wstring_view shortcut,
                      int delay_ms,
                      bool disabled) {
  el::ui::TooltipProps tip;
  tip.text = label;
  tip.placement = placement;
  tip.showAfter = delay_ms;
  tip.showArrow = false;
  tip.triggerFocus = true;
  tip.effect = el::ui::TooltipEffect::Dark;
  tip.disabled = disabled;

  if (!shortcut.empty()) {
    const std::wstring lbl_copy(label);
    const std::wstring key_copy(shortcut);
    tip.content = [lbl_copy, key_copy]() {
      el::ui::Row(
          el::Mod().gapSize(8.f).alignItems(el::Align::Center),
          [&]() {
            if (!lbl_copy.empty()) {
              el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
              lf.size = 13.f;
              lf.weight = 400;
              lf.lineHeight = 20.f;
              el::ui::TextProps lp{lbl_copy, el::Tk::kFontBase, el::Tk::kTooltipText};
              lp.fontSpec = &lf;
              lp.wrap = false;
              el::ui::Text(lp);
            }
            renderShortcutKeycap(key_copy, true);
          });
    };
  }
  el::ui::Tooltip(tip, std::move(child));
}

void renderCopyFeedbackIconBtn(const std::shared_ptr<AppController>& ctrl,
                               std::wstring text_to_copy,
                               std::wstring_view tip_copy,
                               std::wstring_view tip_copied,
                               float box_sz,
                               float icon_sz,
                               el::Color rest_col,
                               el::Color hover_col,
                               el::Color copied_col,
                               double feedback_sec) {
  auto copied_until = el::ui::UseState<double>(0.0);
  const bool is_copied = copied_until.get() > el::animationNowMs();
  renderDshTooltip(is_copied ? tip_copied : tip_copy, el::Placement::BelowCenter, [&]() {
    renderRowInlineIconBtn(
        box_sz, is_copied ? DshIcon::CheckMark : DshIcon::Copy, icon_sz,
        is_copied ? copied_col : rest_col,
        is_copied ? copied_col : hover_col,
        [ctrl, text = std::move(text_to_copy), copied_until, feedback_sec]() mutable {
          if (ctrl) ctrl->copyToClipboard(text);
          const double until = el::animationNowMs() + feedback_sec * 1000.0;
          copied_until.set(until);
          el::postDelayed(feedback_sec + 0.05, [copied_until, until]() mutable {
            if (copied_until.valid() && copied_until.peek() == until) {
              copied_until.set(0.0);
            }
          });
        });
  });
}

void renderPathContextMenu(uint64_t key, const std::shared_ptr<AppController>& ctrl,
                           std::wstring path_w, bool is_dir, el::Slot child) {
  el::ui::Key(key, [&]() {
    std::vector<el::ui::ContextMenuItem> items;
    if (!is_dir) items.push_back({L"open", std::wstring(ctrl->tr(L"在右侧栏打开", L"Open in sidebar")), L"panel-right"});
    if (!ctrl->isActiveWorkspaceRemote()) items.push_back({L"reveal", std::wstring(ctrl->tr(L"在资源管理器中显示", L"Reveal in Explorer")), L"folder"});
    items.push_back({L"copy", std::wstring(ctrl->tr(L"复制路径", L"Copy path")), L"copy"});
    el::ui::ContextMenuProps cm;
    cm.items = &items;
    cm.minWidth = 172.f;
    cm.onCommand = [ctrl, path_w = std::move(path_w)](const std::wstring& cmd) {
      if (cmd == L"open") ctrl->openWorkspaceFileInDock(path_w);
      else if (cmd == L"reveal") ctrl->revealPathInFileManager(path_w);
      else if (cmd == L"copy") ctrl->copyTextWithToast(path_w, std::wstring(ctrl->tr(L"已复制路径", L"Path copied")));
    };
    el::ui::ContextMenu(cm, std::move(child));
  });
}

void renderUrlContextMenu(uint64_t key, const std::shared_ptr<AppController>& ctrl,
                          std::wstring url_w, el::Slot child) {
  el::ui::Key(key, [&]() {
    std::vector<el::ui::ContextMenuItem> items = {
        {L"open", std::wstring(ctrl->tr(L"在浏览器中打开", L"Open in browser")), L"external-link"},
        {L"copy", std::wstring(ctrl->tr(L"复制链接", L"Copy URL")), L"copy"},
    };
    el::ui::ContextMenuProps cm;
    cm.items = &items;
    cm.minWidth = 156.f;
    cm.onCommand = [ctrl, url_w = std::move(url_w)](const std::wstring& cmd) {
      if (cmd == L"open") ctrl->openChatLink(url_w);
      else if (cmd == L"copy") ctrl->copyTextWithToast(url_w, std::wstring(ctrl->tr(L"已复制链接", L"URL copied")));
    };
    el::ui::ContextMenu(cm, std::move(child));
  });
}

}  // namespace dsh::ui
