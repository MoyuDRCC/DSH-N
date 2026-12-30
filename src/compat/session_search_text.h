#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

// 半开 UTF-16 码元高亮区间 [start, end)。
struct SessionSearchHighlightSpan {
  size_t start = 0;
  size_t end = 0;
};

// 折叠文本及每个折叠码元对应的存储文本 UTF-16 区间。
struct SessionSearchFoldedText {
  std::u16string folded;
  std::vector<size_t> starts;
  std::vector<size_t> ends;
};

inline constexpr size_t kSessionSearchSnippetChars = 160;

std::u16string sessionSearchUtf8ToUtf16(std::string_view utf8);
std::string sessionSearchUtf16ToUtf8(std::u16string_view utf16);
// 上游 cleanText：NFC、NUL 转空格、空白折叠为单空格并去首尾空白，返回 UTF-16 存储文本。
std::u16string cleanSessionSearchText(std::string_view utf8);
std::u16string foldSessionSearchText(std::u16string_view text);
// 上游 text-search strip：NFKD 去 U+0300..036F 组合音符后 NFKC，并映射 stroke 字母；保留大小写。
std::u16string stripSessionSearchMetadataText(std::u16string_view text);
// 上游 foldText：strip 后做单码点小写映射（不做 ss 类扩展），与 stripped 长度对齐。
std::u16string foldSessionSearchMetadataText(std::u16string_view text);
// 上游侧栏层级 WORD_CHAR：Unicode L/N/M 或下划线（单 UTF-16 码元判定）。
bool sessionSearchIsMetadataWordChar(char16_t ch);
SessionSearchFoldedText foldSessionSearchTextWithOffsets(std::u16string_view text);
size_t sessionSearchCodePointLength(std::u16string_view text);
bool sessionSearchIsCjk(std::u16string_view text);
std::u16string sessionSearchCjkGrams(std::u16string_view folded);
std::u16string trimSessionSearchText(std::u16string_view text);
std::string trimSessionSearchUtf8(std::string_view utf8);
std::string truncateSessionSearchUtf8(std::string_view utf8, size_t max_bytes);
bool sessionSearchIsWhitespace(uint32_t cp);
const char* sessionSearchTextFoldVersion();

}  // namespace dsh::compat
