#pragma once

#include "ui/views/chat/composer_prompts_view.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/surface/slot_surface.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {
namespace {

void renderDockLabel(std::wstring_view text, float size, el::TokenId color,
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

}  // namespace
}  // namespace dsh::ui
