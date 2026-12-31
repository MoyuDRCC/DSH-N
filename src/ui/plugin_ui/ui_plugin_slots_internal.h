#pragma once

#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/views/settings/chat_import_modal.h"

#include "base/utf.h"
#include "el/gfx/svg_doc.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/ui_contribution_store.h"
#include "ui/plugin_ui/plugin_ui_gateway.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/read_aloud_service.h"
#include "plugin/services/session_ext_services.h"
#include "plugin/services/voice_input_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/inspect/timeline_views.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <unordered_set>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept { return fnv1a64Str(s); }

std::wstring_view trW(bool /*en*/, std::wstring_view zh, std::wstring_view en_s) {
  return I18nCatalog::shared().translate(zh.data(), en_s.data());
}

bool isAsciiSpace(char c) noexcept { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

void emitTxt(std::wstring_view text, el::TokenId font = el::Tk::kFontBase, el::TokenId col = el::Tk::kColorTextPrimary,
             float sz = 0.f, int weight = 400, bool selectable = false, int max_lines = 0, el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  if (sz > 0.f) { fs.size = sz; fs.weight = weight; fs.lineHeight = 0.f; }
  el::ui::TextProps tp{text, font, col};
  if (sz > 0.f) tp.fontSpec = &fs;
  tp.selectable = selectable;
  if (max_lines > 0) { tp.maxLines = max_lines; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void emitBtn(std::wstring_view label, std::function<void()> onClick,
             el::ui::ButtonType type = el::ui::ButtonType::Default, bool disabled = false) {
  el::ui::ButtonProps b;
  b.label = label; b.size = el::ControlSize::Sm; b.type = type; b.disabled = disabled; b.onClick = std::move(onClick);
  el::ui::Button(b);
}

template <typename Fn>
auto onTap(Fn&& fn) {
  return [f = std::forward<Fn>(fn)](el::Event& ev) mutable -> bool {
    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
    f();
    return true;
  };
}

}  // namespace
}  // namespace dsh::ui
