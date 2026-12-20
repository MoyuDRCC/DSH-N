#pragma once

#include "base/utf.h"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
extern "C" {
// 与 unistd.h 的 C 链接声明保持一致（先包含本头再包含 unistd.h 时不冲突）。
extern char** environ;
}
#endif

namespace dsh::exec {

// 子进程统一环境构造器（对齐原版 rc.4 scrubbedParentEnv + 显式 env 覆盖）：
// 宿主环境中的 *KEY* / *TOKEN* / *SECRET* / *PASSWORD*（不区分大小写）与 DSH_* 默认不传给子进程；
// 只有调用方显式给出的条目才可携带这些名称（例如插件身份 DSH_PLUGIN_ID、MCP 显式配置的凭据）。
// 头文件内联实现：dsh::agent、dsh::update、dsh::proto、dsh::plugin、dsh::exec 均可直接复用，无需新增链接依赖。
using ChildEnvEntries = std::vector<std::pair<std::string, std::string>>;

inline bool isSensitiveChildEnvName(std::string_view name) noexcept;

namespace child_env_detail {

inline bool containsAsciiIgnoreCase(std::string_view haystack, std::string_view needle) noexcept {
  if (needle.empty()) return true;
  if (needle.size() > haystack.size()) return false;
  for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    bool same = true;
    for (size_t j = 0; j < needle.size(); ++j) {
      unsigned char a = static_cast<unsigned char>(haystack[i + j]);
      unsigned char b = static_cast<unsigned char>(needle[j]);
      if (a >= 'a' && a <= 'z') a = static_cast<unsigned char>(a - 'a' + 'A');
      if (b >= 'a' && b <= 'z') b = static_cast<unsigned char>(b - 'a' + 'A');
      if (a != b) {
        same = false;
        break;
      }
    }
    if (same) return true;
  }
  return false;
}

inline bool startsWithAsciiIgnoreCase(std::string_view text, std::string_view prefix) noexcept {
  if (prefix.size() > text.size()) return false;
  for (size_t i = 0; i < prefix.size(); ++i) {
    unsigned char a = static_cast<unsigned char>(text[i]);
    unsigned char b = static_cast<unsigned char>(prefix[i]);
    if (a >= 'a' && a <= 'z') a = static_cast<unsigned char>(a - 'a' + 'A');
    if (b >= 'a' && b <= 'z') b = static_cast<unsigned char>(b - 'a' + 'A');
    if (a != b) return false;
  }
  return true;
}

inline std::string upperAscii(std::string_view text) {
  std::string out(text);
  for (char& ch : out) {
    if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
  }
  return out;
}

// 提取宿主环境：Windows 保留 "=C:" 形式的盘符当前目录项（名称以 '=' 开头，仅排序用）。
inline void appendAmbientEnvironment(ChildEnvEntries& out) {
#if defined(_WIN32)
  LPWCH raw = GetEnvironmentStringsW();
  if (raw == nullptr) return;
  const wchar_t* p = raw;
  while (*p != L'\0') {
    const size_t len = std::wcslen(p);
    const std::wstring_view line(p, len);
    p += len + 1;
    const size_t eq = line[0] == L'=' ? line.find(L'=', 1) : line.find(L'=');
    if (eq == std::wstring_view::npos || eq == 0) continue;
    const std::string name = utf::wideToUtf8(std::wstring(line.substr(0, eq)));
    if (name[0] != '=' && isSensitiveChildEnvName(name)) continue;
    out.emplace_back(name, utf::wideToUtf8(std::wstring(line.substr(eq + 1))));
  }
  FreeEnvironmentStringsW(raw);
#else
  if (environ == nullptr) return;
  for (char** p = environ; *p != nullptr; ++p) {
    const std::string_view entry(*p);
    const size_t eq = entry.find('=');
    if (eq == std::string_view::npos || eq == 0) continue;
    const std::string_view name = entry.substr(0, eq);
    if (isSensitiveChildEnvName(name)) continue;
    out.emplace_back(std::string(name), std::string(entry.substr(eq + 1)));
  }
#endif
}

}  // namespace child_env_detail

// 判断环境变量名是否属于默认剥离的敏感/宿主身份类别。
inline bool isSensitiveChildEnvName(std::string_view name) noexcept {
  if (name.empty()) return false;
  // DSH_* 是宿主内部身份/路径变量，绝不隐式外泄；故意的 DSH_* 只能通过显式 env 传入。
  if (child_env_detail::startsWithAsciiIgnoreCase(name, "DSH_")) return true;
  return child_env_detail::containsAsciiIgnoreCase(name, "KEY") ||
         child_env_detail::containsAsciiIgnoreCase(name, "PASSWORD") ||
         child_env_detail::containsAsciiIgnoreCase(name, "SECRET") ||
         child_env_detail::containsAsciiIgnoreCase(name, "TOKEN");
}

// 返回净化后的宿主环境并叠加显式覆盖（Windows 名称不区分大小写，显式项替换同名项）。
inline ChildEnvEntries buildChildEnvironment(const ChildEnvEntries& explicit_env = {}) {
  ChildEnvEntries out;
  child_env_detail::appendAmbientEnvironment(out);
  for (const auto& [name, value] : explicit_env) {
    if (name.empty()) continue;
    bool replaced = false;
    for (auto& existing : out) {
#if defined(_WIN32)
      if (child_env_detail::upperAscii(existing.first) == child_env_detail::upperAscii(name)) {
#else
      if (existing.first == name) {
#endif
        existing.first = name;
        existing.second = value;
        replaced = true;
        break;
      }
    }
    if (!replaced) out.emplace_back(name, value);
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
    const std::string ua = child_env_detail::upperAscii(a.first);
    const std::string ub = child_env_detail::upperAscii(b.first);
    return ua != ub ? ua < ub : a.first < b.first;
  });
  return out;
}

#if defined(_WIN32)
// 构造 CreateProcessW / CreateProcessAsUserW 使用的 UTF-16 环境块（按名称不区分大小写排序，双 NUL 结尾）。
inline std::vector<wchar_t> buildChildEnvironmentBlock(const ChildEnvEntries& explicit_env = {}) {
  const ChildEnvEntries entries = buildChildEnvironment(explicit_env);
  std::vector<wchar_t> block;
  for (const auto& [name, value] : entries) {
    std::wstring line = utf::utf8ToWide(name);
    line.push_back(L'=');
    line.append(utf::utf8ToWide(value));
    block.insert(block.end(), line.begin(), line.end());
    block.push_back(L'\0');
  }
  // 空环境也必须以双 NUL 结束（Windows 环境块要求）；非空时上一条目已带分隔 NUL，这里补终止 NUL 即成双 NUL。
  if (block.empty()) block.push_back(L'\0');
  block.push_back(L'\0');
  return block;
}
#endif

}  // namespace dsh::exec
