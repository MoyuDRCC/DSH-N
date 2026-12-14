#pragma once

#include "base/utf.h"

#include <span>
#include <string>
#include <string_view>

namespace dsh {

namespace detail {

// 按 Microsoft CommandLineToArgvW / CRT 规则转义单个 Windows 命令行参数
template <typename CharT>
std::basic_string<CharT> quoteWinArgImpl(std::basic_string_view<CharT> arg) {
  constexpr CharT kSpace = static_cast<CharT>(' ');
  constexpr CharT kTab = static_cast<CharT>('\t');
  constexpr CharT kNewline = static_cast<CharT>('\n');
  constexpr CharT kVtab = static_cast<CharT>('\v');
  constexpr CharT kQuote = static_cast<CharT>('"');
  constexpr CharT kBackslash = static_cast<CharT>('\\');

  bool needs_quote = arg.empty();
  if (!needs_quote) {
    for (CharT c : arg) {
      if (c == kSpace || c == kTab || c == kNewline || c == kVtab || c == kQuote) {
        needs_quote = true;
        break;
      }
    }
  }
  if (!needs_quote) {
    return std::basic_string<CharT>(arg);
  }

  std::basic_string<CharT> out;
  out.reserve(arg.size() + 4);
  out.push_back(kQuote);
  for (size_t i = 0; i < arg.size(); ++i) {
    size_t backslashes = 0;
    while (i < arg.size() && arg[i] == kBackslash) {
      ++backslashes;
      ++i;
    }
    if (i == arg.size()) {
      // 结尾反斜杠紧邻闭合引号，必须翻倍转义
      out.append(backslashes * 2, kBackslash);
      break;
    }
    if (arg[i] == kQuote) {
      // 双引号前的反斜杠翻倍并再加 1 个反斜杠转义双引号本身
      out.append(backslashes * 2 + 1, kBackslash);
      out.push_back(kQuote);
    } else {
      out.append(backslashes, kBackslash);
      out.push_back(arg[i]);
    }
  }
  out.push_back(kQuote);
  return out;
}

}  // namespace detail

// 按 Windows CreateProcessW / CommandLineToArgvW 规则安全转义宽字符参数
inline std::wstring quoteWinArg(std::wstring_view arg) {
  return detail::quoteWinArgImpl<wchar_t>(arg);
}

// 按相同规则安全转义 UTF-8 参数（UTF-8 多字节续字节均 >= 0x80，不会与 ASCII 控制/引号冲突）
inline std::string quoteWinArgUtf8(std::string_view arg) {
  return detail::quoteWinArgImpl<char>(arg);
}

// 拼接 CreateProcessW 可用的完整宽字符命令行（首项为可执行文件路径/程序名）
inline std::wstring buildWinCommandLine(std::wstring_view executable,
                                        std::span<const std::wstring> args) {
  std::wstring cmdline = quoteWinArg(executable);
  for (const auto& a : args) {
    cmdline.push_back(L' ');
    cmdline.append(quoteWinArg(a));
  }
  return cmdline;
}

// UTF-8 便捷重载：将可执行文件与参数数组转换为 CreateProcessW 可用的宽字符命令行
inline std::wstring buildWinCommandLine(std::string_view executable_utf8,
                                        std::span<const std::string> args_utf8) {
  std::wstring cmdline = quoteWinArg(utf::utf8ToWide(executable_utf8));
  for (const auto& a : args_utf8) {
    cmdline.push_back(L' ');
    cmdline.append(quoteWinArg(utf::utf8ToWide(a)));
  }
  return cmdline;
}

}  // namespace dsh
