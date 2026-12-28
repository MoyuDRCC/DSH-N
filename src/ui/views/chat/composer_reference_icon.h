#pragma once

#include <cstdint>
#include <string_view>

namespace dsh::ui {

// 草稿引用默认图形类型（对齐上游 ReferenceInsert.appearance；Slot 自定义图标暂未接入原生座位）。
enum class ComposerReferenceAppearance : uint8_t { None, Session, File, Folder, BrowserTab };

inline ComposerReferenceAppearance composerReferenceAppearanceForItem(std::wstring_view key,
                                                                       std::wstring_view icon) noexcept {
  if (icon == L"browser-tab" || key.starts_with(L"tab:")) return ComposerReferenceAppearance::BrowserTab;
  if (icon == L"session" || key.starts_with(L"sess:")) return ComposerReferenceAppearance::Session;
  if (icon == L"file" || key.starts_with(L"file:")) return ComposerReferenceAppearance::File;
  if (icon == L"folder" || key.starts_with(L"dir:")) return ComposerReferenceAppearance::Folder;
  return ComposerReferenceAppearance::None;
}

// 无 appearance 的引用（上游 ReferenceChip）回退为触发标记 @；指令/技能候选不会走该回退。
inline wchar_t composerReferenceFallbackGlyph() noexcept { return L'@'; }

}  // namespace dsh::ui
