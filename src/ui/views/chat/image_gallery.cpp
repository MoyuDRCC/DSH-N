#include "ui/views/chat/image_gallery.h"

#include "base/utf.h"

#include <string>

namespace dsh::ui {

void renderReadImageGallery(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            const std::vector<ToolImageRef>& images,
                            const std::vector<std::wstring>& urls,
                            const std::vector<std::wstring>& preview_urls) {
  if (images.empty() || urls.size() != images.size()) return;
  const bool english = ctrl->isEnglish();
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
    el::ui::ImageProps ip;
    ip.fit = el::ui::ImageFit::Contain;
    ip.previewList = &preview_urls;
    ip.hideOnClickModal = true;
    for (size_t i = 0; i < urls.size(); ++i) {
      ip.src = urls[i];
      ip.initialIndex = static_cast<int>(i);
      el::ui::Image(ip, el::Mod().maxSize(480.f, 280.f).radius(12.f).border(pal.border_l1, 1.f)
                            .cursorShape(el::CursorShape::Hand));
    }
    el::FontSpec mono = el::Tok::font(el::Tk::kFontMono);
    mono.size = 11.f;
    el::ui::TextProps path_props{utf::utf8ToWide(images.front().path), el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
    path_props.fontSpec = &mono;
    path_props.wrap = true;
    el::ui::Text(path_props);
    for (const auto& ref : images) {
      const std::wstring dimensions = std::to_wstring(ref.width) + L"x" + std::to_wstring(ref.height) + L"px";
      const std::wstring bytes = std::to_wstring(ref.bytes);
      std::wstring line = dimensions + (english ? L", " + bytes + L" bytes" : L"，" + bytes + L" 字节");
      if (ref.original_width > 0 && ref.original_height > 0) {
        const std::wstring original = std::to_wstring(ref.original_width) + L"x" + std::to_wstring(ref.original_height) + L"px";
        line = dimensions + (english ? L" (downscaled from " : L"（由 ") + original +
               (english ? L")" : L" 缩小）") + (english ? L", " : L"，") + bytes + (english ? L" bytes" : L" 字节");
      }
      el::ui::TextProps size_props{line, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
      size_props.fontSpec = &mono;
      el::ui::Text(size_props);
    }
    if (!images.front().extra_text.empty()) {
      el::ui::TextProps extra_props{images.front().extra_text, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
      extra_props.wrap = true;
      el::ui::Text(extra_props);
    }
  });
}

}  // namespace dsh::ui
