#include "compat/session_search_text.h"

#include <libunicode.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace dsh::compat {

namespace {

#include "compat/session_search_casefold.inc"
#include "compat/session_search_unicode_ranges.inc"

void *reallocForUnicode(void *, void *ptr, size_t size) { return std::realloc(ptr, size); }

bool normalizeCodePoints(const std::vector<uint32_t>& src, UnicodeNormalizationEnum type,
                         std::vector<uint32_t>& out) {
  if (src.empty()) { out.clear(); return true; }
  uint32_t* dst = nullptr;
  const int got = unicode_normalize(&dst, src.data(), static_cast<int>(src.size()), type, nullptr,
                                    reallocForUnicode);
  if (got < 0) { out.clear(); return false; }
  out.assign(dst, dst + got);
  std::free(dst);
  return true;
}

bool inRanges(uint32_t cp, const uint32_t* ranges, size_t count) {
  size_t lo = 0;
  size_t hi = count / 2;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (cp < ranges[mid * 2]) hi = mid;
    else if (cp >= ranges[mid * 2 + 1]) lo = mid + 1;
    else return true;
  }
  return false;
}

void appendUtf16(std::u16string& out, uint32_t cp) {
  if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char16_t>(cp));
  } else {
    const uint32_t v = cp - 0x10000u;
    out.push_back(static_cast<char16_t>(0xD800u + (v >> 10)));
    out.push_back(static_cast<char16_t>(0xDC00u + (v & 0x3FFu)));
  }
}

size_t decodeUtf16CodePoint(std::u16string_view text, size_t at, uint32_t& cp) {
  const uint16_t first = static_cast<uint16_t>(text[at]);
  if (first >= 0xD800u && first <= 0xDBFFu && at + 1 < text.size()) {
    const uint16_t second = static_cast<uint16_t>(text[at + 1]);
    if (second >= 0xDC00u && second <= 0xDFFFu) {
      cp = 0x10000u + ((static_cast<uint32_t>(first) - 0xD800u) << 10) + (second - 0xDC00u);
      return 2;
    }
  }
  cp = first;
  return 1;
}

// 严格 UTF-8 解码；非法序列按替换字符推进一字节，避免破坏 JSON 读取后的异常载荷。
std::vector<uint32_t> decodeUtf8(std::string_view utf8) {
  std::vector<uint32_t> out;
  out.reserve(utf8.size());
  for (size_t i = 0; i < utf8.size();) {
    const unsigned char b0 = static_cast<unsigned char>(utf8[i]);
    if (b0 < 0x80u) { out.push_back(b0); ++i; continue; }
    size_t len = 0;
    uint32_t cp = 0;
    if ((b0 & 0xE0u) == 0xC0u) { len = 2; cp = b0 & 0x1Fu; }
    else if ((b0 & 0xF0u) == 0xE0u) { len = 3; cp = b0 & 0x0Fu; }
    else if ((b0 & 0xF8u) == 0xF0u) { len = 4; cp = b0 & 0x07u; }
    if (len == 0 || i + len > utf8.size()) { out.push_back(0xFFFDu); ++i; continue; }
    bool ok = true;
    for (size_t k = 1; k < len; ++k) {
      const unsigned char bk = static_cast<unsigned char>(utf8[i + k]);
      if ((bk & 0xC0u) != 0x80u) { ok = false; break; }
      cp = (cp << 6) | (bk & 0x3Fu);
    }
    const bool overlong = (len == 2 && cp < 0x80u) || (len == 3 && cp < 0x800u) || (len == 4 && cp < 0x10000u);
    if (!ok || overlong || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
      out.push_back(0xFFFDu);
      ++i;
      continue;
    }
    out.push_back(cp);
    i += len;
  }
  return out;
}

std::u16string codePointsToUtf16(const std::vector<uint32_t>& cps) {
  std::u16string out;
  out.reserve(cps.size());
  for (const uint32_t cp : cps) appendUtf16(out, cp);
  return out;
}

const uint32_t* lookupCaseFold(uint32_t cp, size_t& length) {
  const size_t count = sizeof(kCaseFoldKeys) / sizeof(kCaseFoldKeys[0]);
  const uint32_t* end = kCaseFoldKeys + count;
  const uint32_t* it = std::lower_bound(kCaseFoldKeys, end, cp);
  if (it == end || *it != cp) return nullptr;
  const size_t index = static_cast<size_t>(it - kCaseFoldKeys);
  length = kCaseFoldLengths[index];
  return kCaseFoldData + kCaseFoldOffsets[index];
}

// 单码点 NFKC 后逐码点应用上游完整 case folding；结果按折叠码点输出 UTF-16。
std::u16string foldCodePointRaw(uint32_t cp) {
  std::u16string out;
  if (cp >= 0xD800u && cp <= 0xDFFFu) { out.push_back(static_cast<char16_t>(cp)); return out; }
  if (cp < 0x80u) {
    out.push_back(static_cast<char16_t>(cp >= 'A' && cp <= 'Z' ? cp + 32 : cp));
    return out;
  }
  std::vector<uint32_t> normalized;
  const std::vector<uint32_t> one{cp};
  if (!normalizeCodePoints(one, UNICODE_NFKC, normalized) || normalized.empty()) {
    appendUtf16(out, cp);
    return out;
  }
  for (const uint32_t ncp : normalized) {
    size_t len = 0;
    const uint32_t* mapped = lookupCaseFold(ncp, len);
    if (mapped) {
      for (size_t i = 0; i < len; ++i) appendUtf16(out, mapped[i]);
    } else if (ncp >= 'A' && ncp <= 'Z') {
      out.push_back(static_cast<char16_t>(ncp + 32));
    } else {
      appendUtf16(out, ncp);
    }
  }
  return out;
}

const std::u16string& foldCodePointCached(uint32_t cp) {
  thread_local std::unordered_map<uint32_t, std::u16string> cache;
  if (const auto it = cache.find(cp); it != cache.end()) return it->second;
  auto inserted = cache.emplace(cp, foldCodePointRaw(cp));
  return inserted.first->second;
}

}  // namespace

std::u16string sessionSearchUtf8ToUtf16(std::string_view utf8) {
  return codePointsToUtf16(decodeUtf8(utf8));
}

std::string sessionSearchUtf16ToUtf8(std::u16string_view utf16) {
  std::string out;
  out.reserve(utf16.size());
  for (size_t i = 0; i < utf16.size();) {
    uint32_t cp = 0;
    const size_t units = decodeUtf16CodePoint(utf16, i, cp);
    i += units;
    // 孤立代理项不属于合法 Unicode 标量，按替换字符编码。
    if (units == 1 && cp >= 0xD800u && cp <= 0xDFFFu) cp = 0xFFFDu;
    if (cp < 0x80u) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800u) {
      out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
      out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else {
      out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
  }
  return out;
}

bool sessionSearchIsWhitespace(uint32_t cp) {
  return cp == 0x0009u || cp == 0x000Au || cp == 0x000Bu || cp == 0x000Cu || cp == 0x000Du ||
         cp == 0x0020u || cp == 0x00A0u || cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200Au) ||
         cp == 0x2028u || cp == 0x2029u || cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u || cp == 0xFEFFu;
}

std::u16string cleanSessionSearchText(std::string_view utf8) {
  std::vector<uint32_t> normalized;
  normalizeCodePoints(decodeUtf8(utf8), UNICODE_NFC, normalized);
  std::u16string out;
  bool pending_space = false;
  for (const uint32_t cp : normalized) {
    if (cp == 0 || sessionSearchIsWhitespace(cp)) {
      if (!out.empty()) pending_space = true;
      continue;
    }
    if (pending_space) { out.push_back(u' '); pending_space = false; }
    appendUtf16(out, cp);
  }
  return out;
}

std::u16string foldSessionSearchText(std::u16string_view text) {
  bool ascii = true;
  for (const char16_t ch : text) if (ch >= 0x80u) { ascii = false; break; }
  std::u16string out;
  out.reserve(text.size());
  if (ascii) {
    for (const char16_t ch : text) {
      out.push_back(ch >= u'A' && ch <= u'Z' ? static_cast<char16_t>(ch + 32) : ch);
    }
    return out;
  }
  for (size_t i = 0; i < text.size();) {
    uint32_t cp = 0;
    const size_t units = decodeUtf16CodePoint(text, i, cp);
    i += units;
    if (units == 2) out += foldCodePointCached(cp);
    else if (cp < 0x80u) out.push_back(static_cast<char16_t>(cp >= 'A' && cp <= 'Z' ? cp + 32 : cp));
    else out += foldCodePointCached(cp);
  }
  return out;
}

std::u16string stripSessionSearchMetadataText(std::u16string_view text) {
  bool printable_ascii = true;
  for (const char16_t ch : text) {
    if (ch < 0x20u || ch > 0x7Eu) { printable_ascii = false; break; }
  }
  if (printable_ascii) return std::u16string(text);

  std::vector<uint32_t> input;
  input.reserve(text.size());
  for (size_t i = 0; i < text.size();) {
    uint32_t cp = 0;
    const size_t units = decodeUtf16CodePoint(text, i, cp);
    input.push_back(units == 1 && cp >= 0xD800u && cp <= 0xDFFFu ? 0xFFFDu : cp);
    i += units;
  }
  std::vector<uint32_t> decomposed;
  if (!normalizeCodePoints(input, UNICODE_NFKD, decomposed)) return std::u16string(text);
  std::vector<uint32_t> stripped;
  stripped.reserve(decomposed.size());
  for (const uint32_t cp : decomposed) {
    if (cp >= 0x300u && cp <= 0x36Fu) continue;
    stripped.push_back(cp);
  }
  std::vector<uint32_t> normalized;
  if (!normalizeCodePoints(stripped, UNICODE_NFKC, normalized)) normalized = std::move(stripped);
  std::u16string out;
  out.reserve(normalized.size());
  for (const uint32_t cp : normalized) {
    uint32_t mapped = cp;
    switch (cp) {
      case 0x00F8u: mapped = u'o'; break;  case 0x00D8u: mapped = u'O'; break;
      case 0x0142u: mapped = u'l'; break;  case 0x0141u: mapped = u'L'; break;
      case 0x0111u: mapped = u'd'; break;  case 0x0110u: mapped = u'D'; break;
      case 0x00F0u: mapped = u'd'; break;  case 0x00D0u: mapped = u'D'; break;
      case 0x0131u: mapped = u'i'; break;
      case 0x0127u: mapped = u'h'; break;  case 0x0126u: mapped = u'H'; break;
      case 0x0167u: mapped = u't'; break;  case 0x0166u: mapped = u'T'; break;
      default: break;
    }
    appendUtf16(out, mapped);
  }
  return out;
}

std::u16string foldSessionSearchMetadataText(std::u16string_view text) {
  const std::u16string stripped = stripSessionSearchMetadataText(text);
  std::u16string out;
  out.reserve(stripped.size());
  for (size_t i = 0; i < stripped.size();) {
    uint32_t cp = 0;
    const size_t units = decodeUtf16CodePoint(stripped, i, cp);
    i += units;
    if (cp >= u'A' && cp <= u'Z') {
      out.push_back(static_cast<char16_t>(cp + 32));
      continue;
    }
    if (cp < 0x80u) { out.push_back(static_cast<char16_t>(cp)); continue; }
    size_t len = 0;
    const uint32_t* mapped = lookupCaseFold(cp, len);
    // 上游 JS toLowerCase 不做多码点展开：ß 保持 ß 而非 ss。
    appendUtf16(out, (mapped && len == 1) ? mapped[0] : cp);
  }
  return out;
}

bool sessionSearchIsMetadataWordChar(char16_t ch) {
  return inRanges(static_cast<uint32_t>(ch), kWordCharRanges,
                  sizeof(kWordCharRanges) / sizeof(kWordCharRanges[0]));
}
SessionSearchFoldedText foldSessionSearchTextWithOffsets(std::u16string_view text) {
  SessionSearchFoldedText out;
  out.folded.reserve(text.size());
  out.starts.reserve(text.size() + 1);
  out.ends.reserve(text.size() + 1);
  size_t offset = 0;
  for (size_t i = 0; i < text.size();) {
    uint32_t cp = 0;
    const size_t units = decodeUtf16CodePoint(text, i, cp);
    const size_t end = offset + units;
    std::u16string piece;
    if (units == 1 && cp >= 0xD800u && cp <= 0xDFFFu) piece.push_back(static_cast<char16_t>(cp));
    else piece = foldCodePointCached(cp);
    out.folded += piece;
    for (size_t k = 0; k < piece.size(); ++k) {
      out.starts.push_back(offset);
      out.ends.push_back(end);
    }
    offset = end;
    i += units;
  }
  out.starts.push_back(offset);
  out.ends.push_back(offset);
  return out;
}

size_t sessionSearchCodePointLength(std::u16string_view text) {
  size_t count = 0;
  for (size_t i = 0; i < text.size();) {
    uint32_t cp = 0;
    i += decodeUtf16CodePoint(text, i, cp);
    ++count;
  }
  return count;
}

bool sessionSearchIsCjk(std::u16string_view text) {
  if (text.empty()) return false;
  const size_t count = sizeof(kCjkRanges) / sizeof(kCjkRanges[0]);
  for (size_t i = 0; i < text.size();) {
    uint32_t cp = 0;
    i += decodeUtf16CodePoint(text, i, cp);
    if (!inRanges(cp, kCjkRanges, count)) return false;
  }
  return true;
}

std::u16string sessionSearchCjkGrams(std::u16string_view folded) {
  const size_t range_count = sizeof(kCjkRanges) / sizeof(kCjkRanges[0]);
  std::u16string grams;
  std::vector<uint32_t> run;
  auto emitRun = [&]() {
    for (size_t i = 0; i + 1 < run.size(); ++i) {
      if (!grams.empty()) grams.push_back(u' ');
      appendUtf16(grams, run[i]);
      appendUtf16(grams, run[i + 1]);
    }
    if (!run.empty()) {
      if (!grams.empty()) grams.push_back(u' ');
      appendUtf16(grams, run.back());
    }
    run.clear();
  };
  for (size_t i = 0; i < folded.size();) {
    uint32_t cp = 0;
    i += decodeUtf16CodePoint(folded, i, cp);
    if (inRanges(cp, kCjkRanges, range_count)) {
      run.push_back(cp);
    } else {
      emitRun();
    }
  }
  emitRun();
  return grams;
}

std::u16string trimSessionSearchText(std::u16string_view text) {
  size_t begin = 0;
  size_t end = text.size();
  auto trimBack = [&]() {
    while (end > begin) {
      uint32_t cp = 0;
      const uint16_t unit = static_cast<uint16_t>(text[end - 1]);
      size_t units = 1;
      if (unit >= 0xDC00u && unit <= 0xDFFFu && end >= begin + 2) {
        const uint16_t prev = static_cast<uint16_t>(text[end - 2]);
        if (prev >= 0xD800u && prev <= 0xDBFFu) {
          cp = 0x10000u + ((static_cast<uint32_t>(prev) - 0xD800u) << 10) + (unit - 0xDC00u);
          units = 2;
        } else cp = unit;
      } else cp = unit;
      if (!sessionSearchIsWhitespace(cp)) break;
      end -= units;
    }
  };
  while (begin < end) {
    uint32_t cp = 0;
    const size_t units = decodeUtf16CodePoint(text, begin, cp);
    if (!sessionSearchIsWhitespace(cp)) break;
    begin += units;
  }
  trimBack();
  if (begin >= end) return {};
  return std::u16string(text.substr(begin, end - begin));
}

std::string trimSessionSearchUtf8(std::string_view utf8) {
  return sessionSearchUtf16ToUtf8(trimSessionSearchText(sessionSearchUtf8ToUtf16(utf8)));
}

std::string truncateSessionSearchUtf8(std::string_view utf8, size_t max_bytes) {
  if (max_bytes == 0) return std::string(utf8);
  size_t used = 0;
  size_t end = 0;
  for (size_t i = 0; i < utf8.size();) {
    const unsigned char b0 = static_cast<unsigned char>(utf8[i]);
    size_t len = 1;
    if ((b0 & 0xE0u) == 0xC0u) len = 2;
    else if ((b0 & 0xF0u) == 0xE0u) len = 3;
    else if ((b0 & 0xF8u) == 0xF0u) len = 4;
    if (i + len > utf8.size()) len = 1;
    else {
      bool ok = true;
      for (size_t k = 1; k < len; ++k) {
        if ((static_cast<unsigned char>(utf8[i + k]) & 0xC0u) != 0x80u) { ok = false; break; }
      }
      if (!ok) len = 1;
    }
    if (used + len > max_bytes) break;
    used += len;
    i += len;
    end = i;
  }
  return std::string(utf8.substr(0, end));
}

const char* sessionSearchTextFoldVersion() {
  static const std::string version = std::string("nfkc-quickjs-fold-") + kCaseFoldVersion;
  return version.c_str();
}

}  // namespace dsh::compat
