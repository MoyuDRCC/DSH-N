#include "base/utf.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace dsh::utf {

namespace {

// 从 [data, data + len) 解码一个 UTF-8 码点，推进 pos；无效序列消费 1 字节返回 0xFFFD
uint32_t decodeOneUtf8(const uint8_t* data, size_t len, size_t& pos) noexcept {
  const uint8_t b0 = data[pos];
  if (b0 < 0x80) {
    pos += 1;
    return b0;
  }
  if ((b0 & 0xE0) == 0xC0) {
    if (pos + 1 < len && (data[pos + 1] & 0xC0) == 0x80) {
      uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(data[pos + 1] & 0x3F);
      if (cp >= 0x80) {
        pos += 2;
        return cp;
      }
    }
    pos += 1;
    return 0xFFFD;
  }
  if ((b0 & 0xF0) == 0xE0) {
    if (pos + 2 < len && (data[pos + 1] & 0xC0) == 0x80 && (data[pos + 2] & 0xC0) == 0x80) {
      uint32_t cp = ((uint32_t)(b0 & 0x0F) << 12) |
                    ((uint32_t)(data[pos + 1] & 0x3F) << 6) |
                    (uint32_t)(data[pos + 2] & 0x3F);
      if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
        pos += 3;
        return cp;
      }
    }
    pos += 1;
    return 0xFFFD;
  }
  if ((b0 & 0xF8) == 0xF0) {
    if (pos + 3 < len &&
        (data[pos + 1] & 0xC0) == 0x80 &&
        (data[pos + 2] & 0xC0) == 0x80 &&
        (data[pos + 3] & 0xC0) == 0x80) {
      uint32_t cp = ((uint32_t)(b0 & 0x07) << 18) |
                    ((uint32_t)(data[pos + 1] & 0x3F) << 12) |
                    ((uint32_t)(data[pos + 2] & 0x3F) << 6) |
                    (uint32_t)(data[pos + 3] & 0x3F);
      if (cp >= 0x10000 && cp <= 0x10FFFF) {
        pos += 4;
        return cp;
      }
    }
    pos += 1;
    return 0xFFFD;
  }
  pos += 1;
  return 0xFFFD;
}

void appendCodepointUtf8(std::string& out, uint32_t cp) {
  if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
    cp = 0xFFFD;
  }
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

void appendCodepointWide(std::wstring& out, uint32_t cp) {
  if constexpr (sizeof(wchar_t) == 2) {
    if (cp <= 0xFFFF) {
      out.push_back(static_cast<wchar_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
    }
  } else {
    out.push_back(static_cast<wchar_t>(cp));
  }
}

size_t expectedUtf8Length(uint8_t lead) noexcept {
  if (lead < 0x80) return 1;
  if ((lead & 0xE0) == 0xC0) return 2;
  if ((lead & 0xF0) == 0xE0) return 3;
  if ((lead & 0xF8) == 0xF0) return 4;
  return 1;  // 无效先导字节，立即作为单字节错误处理
}

}  // namespace

std::u16string utf8ToUtf16(std::string_view utf8) {
  std::u16string out;
  out.reserve(utf8.size());
  const auto* data = reinterpret_cast<const uint8_t*>(utf8.data());
  size_t pos = 0;
  while (pos < utf8.size()) {
    uint32_t cp = decodeOneUtf8(data, utf8.size(), pos);
    if (cp <= 0xFFFF) {
      out.push_back(static_cast<char16_t>(cp));
    } else {
      cp -= 0x10000;
      out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    }
  }
  return out;
}

std::string utf16ToUtf8(std::u16string_view utf16) {
  std::string out;
  out.reserve(utf16.size());
  for (size_t i = 0; i < utf16.size(); ++i) {
    uint32_t u = utf16[i];
    if (u >= 0xD800 && u <= 0xDBFF) {
      if (i + 1 < utf16.size() && utf16[i + 1] >= 0xDC00 && utf16[i + 1] <= 0xDFFF) {
        uint32_t low = utf16[++i];
        uint32_t cp = 0x10000 + (((u - 0xD800) << 10) | (low - 0xDC00));
        appendCodepointUtf8(out, cp);
      } else {
        appendCodepointUtf8(out, 0xFFFD);
      }
    } else if (u >= 0xDC00 && u <= 0xDFFF) {
      appendCodepointUtf8(out, 0xFFFD);
    } else {
      appendCodepointUtf8(out, u);
    }
  }
  return out;
}

std::wstring utf8ToWide(std::string_view utf8) {
  std::wstring out;
  out.reserve(utf8.size());
  const auto* data = reinterpret_cast<const uint8_t*>(utf8.data());
  size_t pos = 0;
  while (pos < utf8.size()) {
    appendCodepointWide(out, decodeOneUtf8(data, utf8.size(), pos));
  }
  return out;
}

std::string wideToUtf8(std::wstring_view wide) {
  std::string out;
  out.reserve(wide.size());
  if constexpr (sizeof(wchar_t) == 2) {
    for (size_t i = 0; i < wide.size(); ++i) {
      uint32_t u = static_cast<uint16_t>(wide[i]);
      if (u >= 0xD800 && u <= 0xDBFF) {
        if (i + 1 < wide.size()) {
          uint32_t low = static_cast<uint16_t>(wide[i + 1]);
          if (low >= 0xDC00 && low <= 0xDFFF) {
            ++i;
            appendCodepointUtf8(out, 0x10000 + (((u - 0xD800) << 10) | (low - 0xDC00)));
            continue;
          }
        }
        appendCodepointUtf8(out, 0xFFFD);
      } else if (u >= 0xDC00 && u <= 0xDFFF) {
        appendCodepointUtf8(out, 0xFFFD);
      } else {
        appendCodepointUtf8(out, u);
      }
    }
  } else {
    for (wchar_t ch : wide) {
      appendCodepointUtf8(out, static_cast<uint32_t>(ch));
    }
  }
  return out;
}

bool isValidUtf8(std::string_view src) noexcept {
  const auto* data = reinterpret_cast<const uint8_t*>(src.data());
  const size_t len = src.size();
  size_t i = 0;
  while (i < len) {
    const uint8_t b0 = data[i];
    if (b0 < 0x80) {
      ++i;
      continue;
    }
    if ((b0 & 0xE0) == 0xC0) {
      if (i + 1 >= len || (data[i + 1] & 0xC0) != 0x80) return false;
      const uint32_t cp = ((uint32_t)(b0 & 0x1F) << 6) | (uint32_t)(data[i + 1] & 0x3F);
      if (cp < 0x80) return false;
      i += 2;
      continue;
    }
    if ((b0 & 0xF0) == 0xE0) {
      if (i + 2 >= len || (data[i + 1] & 0xC0) != 0x80 || (data[i + 2] & 0xC0) != 0x80) return false;
      const uint32_t cp = ((uint32_t)(b0 & 0x0F) << 12) |
                          ((uint32_t)(data[i + 1] & 0x3F) << 6) |
                          (uint32_t)(data[i + 2] & 0x3F);
      if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
      i += 3;
      continue;
    }
    if ((b0 & 0xF8) == 0xF0) {
      if (i + 3 >= len || (data[i + 1] & 0xC0) != 0x80 ||
          (data[i + 2] & 0xC0) != 0x80 || (data[i + 3] & 0xC0) != 0x80) {
        return false;
      }
      const uint32_t cp = ((uint32_t)(b0 & 0x07) << 18) |
                          ((uint32_t)(data[i + 1] & 0x3F) << 12) |
                          ((uint32_t)(data[i + 2] & 0x3F) << 6) |
                          (uint32_t)(data[i + 3] & 0x3F);
      if (cp < 0x10000 || cp > 0x10FFFF) return false;
      i += 4;
      continue;
    }
    return false;
  }
  return true;
}

std::string normalizePipeBytesToUtf8(std::string_view raw) {
  if (raw.empty() || isValidUtf8(raw)) return std::string(raw);
#if defined(_WIN32)
  if (raw.size() <= static_cast<size_t>(INT_MAX)) {
    const int wlen = MultiByteToWideChar(
        CP_ACP, MB_ERR_INVALID_CHARS, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (wlen > 0) {
      std::wstring wbuf(static_cast<size_t>(wlen), L'\0');
      MultiByteToWideChar(
          CP_ACP, MB_ERR_INVALID_CHARS, raw.data(), static_cast<int>(raw.size()), wbuf.data(), wlen);
      return wideToUtf8(wbuf);
    }
  }
#endif
  // 混合编码或非 ACP 损坏字节：逐码点安全替换为 U+FFFD，确保永不产出非法 UTF-8
  std::string safe;
  safe.reserve(raw.size());
  const auto* data = reinterpret_cast<const uint8_t*>(raw.data());
  size_t pos = 0;
  while (pos < raw.size()) {
    appendCodepointUtf8(safe, decodeOneUtf8(data, raw.size(), pos));
  }
  return safe;
}

std::string capUtf8Prefix(std::string_view src, size_t max_bytes) {
  if (src.size() <= max_bytes) return std::string(src);
  const auto* bytes = reinterpret_cast<const uint8_t*>(src.data());
  size_t pos = 0;
  while (pos < max_bytes) {
    const size_t prev = pos;
    (void)decodeOneUtf8(bytes, src.size(), pos);
    if (pos > max_bytes) {
      pos = prev;
      break;
    }
  }
  return std::string(src.substr(0, pos));
}

size_t countCodePoints(std::string_view src) noexcept {
  const auto* bytes = reinterpret_cast<const uint8_t*>(src.data());
  size_t pos = 0;
  size_t count = 0;
  while (pos < src.size()) {
    (void)decodeOneUtf8(bytes, src.size(), pos);
    ++count;
  }
  return count;
}

std::string capUtf8CodePoints(std::string_view src, size_t max_codepoints) {
  if (max_codepoints == 0 || src.empty()) return {};
  const auto* bytes = reinterpret_cast<const uint8_t*>(src.data());
  size_t pos = 0;
  size_t count = 0;
  while (pos < src.size() && count < max_codepoints) {
    (void)decodeOneUtf8(bytes, src.size(), pos);
    ++count;
  }
  return std::string(src.substr(0, pos));
}

CodePointSlice sliceHeadTailByCodePoints(std::string_view src, size_t head_cp, size_t tail_cp) {
  CodePointSlice out;
  if (src.empty()) return out;

  // 第一遍线性扫描统计总码点数，并记录第 head_cp 个码点的结束字节偏移
  const auto* bytes = reinterpret_cast<const uint8_t*>(src.data());
  size_t pos = 0;
  size_t head_end_byte = 0;
  while (pos < src.size()) {
    if (out.total_codepoints == head_cp) {
      head_end_byte = pos;
    }
    (void)decodeOneUtf8(bytes, src.size(), pos);
    ++out.total_codepoints;
  }
  if (head_cp >= out.total_codepoints) {
    head_end_byte = src.size();
  }

  if (out.total_codepoints <= head_cp + tail_cp) {
    out.head = std::string(src);
    return out;
  }

  out.omitted_codepoints = out.total_codepoints - head_cp - tail_cp;
  out.head = std::string(src.substr(0, head_end_byte));
  if (tail_cp == 0) {
    return out;
  }

  // 第二遍定位尾部起始码点的精确字节偏移，零堆分配完成头尾双切分
  const size_t tail_start_cp = out.total_codepoints - tail_cp;
  size_t tail_pos = head_end_byte;
  size_t cur_cp = head_cp;
  while (tail_pos < src.size() && cur_cp < tail_start_cp) {
    (void)decodeOneUtf8(bytes, src.size(), tail_pos);
    ++cur_cp;
  }
  out.tail = std::string(src.substr(tail_pos));
  return out;
}

std::string truncateUtf8Safe(std::string_view src, size_t max_bytes, std::string_view ellipsis) {
  if (max_bytes == 0) return {};
  std::string clean;
  clean.reserve(std::min<size_t>(src.size(), max_bytes + 8));
  bool prev_space = true;
  bool truncated = false;

  const auto* bytes = reinterpret_cast<const uint8_t*>(src.data());
  size_t pos = 0;
  while (pos < src.size()) {
    const uint8_t b0 = bytes[pos];
    if (b0 == ' ' || b0 == '\t' || b0 == '\r' || b0 == '\n') {
      if (!prev_space) {
        if (clean.size() + 1 > max_bytes) {
          truncated = true;
          break;
        }
        clean.push_back(' ');
        prev_space = true;
      }
      ++pos;
      continue;
    }

    const size_t prev_pos = pos;
    (void)decodeOneUtf8(bytes, src.size(), pos);
    const size_t char_len = pos - prev_pos;
    if (clean.size() + char_len > max_bytes) {
      truncated = true;
      break;
    }
    clean.append(src.data() + prev_pos, char_len);
    prev_space = false;
  }

  // 检查剩余尾部是否还有非空白字符
  if (!truncated && pos < src.size()) {
    for (size_t k = pos; k < src.size(); ++k) {
      const char c = src[k];
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
        truncated = true;
        break;
      }
    }
  }

  while (!clean.empty() && clean.back() == ' ') {
    clean.pop_back();
  }
  if (truncated && !ellipsis.empty()) {
    clean.append(ellipsis);
  }
  return clean;
}

size_t IncrementalWStringBuffer::appendUtf8(std::string_view chunk) {
  if (chunk.empty()) return 0;
  const size_t before = out_.size();
  const auto* bytes = reinterpret_cast<const uint8_t*>(chunk.data());
  size_t pos = 0;

  // 若上次残留了未完整的多字节序列，先补齐它
  if (pending_len_ > 0) {
    const size_t need = expectedUtf8Length(pending_[0]);
    while (pending_len_ < need && pos < chunk.size()) {
      // 若后续字节不是合法 continuation byte (10xxxxxx)，提前结算当前残缺序列
      if ((bytes[pos] & 0xC0) != 0x80) {
        break;
      }
      pending_[pending_len_++] = bytes[pos++];
    }
    if (pending_len_ < need) {
      if (pos == chunk.size()) {
        return 0;  // 仍在等待下一个 chunk
      }
      // 遇到了非法非续字节：先冲刷当前残缺序列，再继续处理剩余字节
      size_t p = 0;
      while (p < pending_len_) {
        appendCodepointWide(out_, decodeOneUtf8(pending_, pending_len_, p));
      }
      pending_len_ = 0;
    } else {
      size_t p = 0;
      while (p < pending_len_) {
        appendCodepointWide(out_, decodeOneUtf8(pending_, pending_len_, p));
      }
      pending_len_ = 0;
    }
  }

  // 解码 chunk 主体；末尾若存在截断的多字节序列则暂存到 pending_
  while (pos < chunk.size()) {
    const size_t need = expectedUtf8Length(bytes[pos]);
    if (pos + need > chunk.size()) {
      const size_t rem = chunk.size() - pos;
      for (size_t i = 0; i < rem; ++i) {
        pending_[i] = bytes[pos + i];
      }
      pending_len_ = static_cast<uint8_t>(rem);
      break;
    }
    appendCodepointWide(out_, decodeOneUtf8(bytes, chunk.size(), pos));
  }

  return out_.size() - before;
}

size_t IncrementalWStringBuffer::finish() {
  if (pending_len_ == 0) return 0;
  const size_t before = out_.size();
  size_t p = 0;
  while (p < pending_len_) {
    appendCodepointWide(out_, decodeOneUtf8(pending_, pending_len_, p));
  }
  pending_len_ = 0;
  return out_.size() - before;
}

void IncrementalWStringBuffer::clear() {
  out_.clear();
  pending_len_ = 0;
}

}  // namespace dsh::utf
