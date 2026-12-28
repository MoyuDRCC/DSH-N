#pragma once

#include "base/utf.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <nlohmann/json.hpp>

#include <climits>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <windows.h>
#endif

namespace dsh::plugin::host_query {
struct WorkspaceFilesContext;
}

namespace dsh::plugin::host_query::detail {

namespace fs = std::filesystem;
using proto::rpc::JsonRpcErrorException;

// search 预算（结果数、扫描条目与 3 秒时间窗）
inline constexpr size_t kMaxSearchResults = 512;
inline constexpr size_t kMaxSearchEntries = 100000;
inline constexpr int64_t kSearchTimeBudgetMs = 3000;
inline constexpr size_t kSessionSearchLimit = 20;
inline constexpr size_t kSessionSnippetCodePoints = 240;
inline constexpr int kMaxReadLines = 5000;
inline constexpr size_t kMaxReadPageBytes = 2u * 1024u * 1024u;
inline constexpr size_t kMaxReadBytes = 2u * 1024u * 1024u;
inline constexpr size_t kMaxReadFileBytes = 32u * 1024u * 1024u;
inline constexpr uint64_t kMaxSafeInteger = 9007199254740991ull;
inline constexpr size_t kMaxListEntries = 2000;

[[noreturn]] inline void fail(const char* slug, const std::string& detail, nlohmann::json data = nlohmann::json::object()) {
  if (!data.is_object()) data = nlohmann::json::object();
  data["code"] = slug;
  throw JsonRpcErrorException(-32002, std::string(slug) + ": " + detail, std::move(data));
}

inline uint32_t decodeUtf8One(std::string_view s, size_t pos, size_t& len) {
  const unsigned char b0 = static_cast<unsigned char>(s[pos]);
  if (b0 < 0x80u) { len = 1; return b0; }
  if ((b0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) { len = 2; return ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[pos + 1]) & 0x3Fu); }
  if ((b0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
    len = 3;
    return ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 6) |
           (static_cast<unsigned char>(s[pos + 2]) & 0x3Fu);
  }
  if ((b0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
    len = 4;
    return ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[pos + 1]) & 0x3Fu) << 12) |
           ((static_cast<unsigned char>(s[pos + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[pos + 3]) & 0x3Fu);
  }
  len = 1;
  return 0xFFFDu;
}

inline bool isJsWhitespace(uint32_t cp) {
  return cp == 0x09u || cp == 0x0Au || cp == 0x0Bu || cp == 0x0Cu || cp == 0x0Du || cp == 0x20u ||
         cp == 0xA0u || cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200Au) || cp == 0x2028u ||
         cp == 0x2029u || cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u || cp == 0xFEFFu;
}

inline std::string trimJsWhitespace(std::string_view s) {
  size_t b = 0;
  while (b < s.size()) {
    size_t len = 1;
    const uint32_t cp = decodeUtf8One(s, b, len);
    if (!isJsWhitespace(cp)) break;
    b += len;
  }
  size_t e = s.size();
  while (e > b) {
    size_t st = e - 1;
    while (st > b && (static_cast<unsigned char>(s[st]) & 0xC0u) == 0x80u) --st;
    size_t len = 1;
    const uint32_t cp = decodeUtf8One(s, st, len);
    if (!isJsWhitespace(cp) || st + len != e) break;
    e = st;
  }
  return std::string(s.substr(b, e - b));
}

inline std::string caseFoldUtf8(std::string_view s) {
#ifdef _WIN32
  const std::wstring wide_in = utf::utf8ToWide(s);
  if (!wide_in.empty() && wide_in.size() <= static_cast<size_t>(INT_MAX)) {
    const int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide_in.c_str(), static_cast<int>(wide_in.size()),
                                nullptr, 0, nullptr, nullptr, 0);
    if (n > 0) {
      std::wstring out(static_cast<size_t>(n), L'\0');
      const int m = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, wide_in.c_str(), static_cast<int>(wide_in.size()),
                                  out.data(), n, nullptr, nullptr, 0);
      if (m > 0) {
        out.resize(static_cast<size_t>(m));
        return utf::wideToUtf8(out);
      }
    }
  }
#endif
  std::wstring w = utf::utf8ToWide(s);
  for (wchar_t& c : w) c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
  return utf::wideToUtf8(w);
}

inline bool containsFolded(std::string_view hay, const std::string& folded_needle) {
  if (folded_needle.empty()) return true;
  return caseFoldUtf8(hay).find(folded_needle) != std::string::npos;
}

inline std::string joinWhitespace(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  bool prev_space = true;
  for (unsigned char c : raw) {
    if (c <= 0x20u || c == 0x7Fu) {
      if (!prev_space) {
        out.push_back(' ');
        prev_space = true;
      }
    } else {
      out.push_back(static_cast<char>(c));
      prev_space = false;
    }
  }
  if (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

// 会话当前执行主机绑定：单绑定，本地绑定 remote=false；SSH 绑定带 profile id 与远端 POSIX 根。
struct WorkspaceBinding {
  bool remote = false;
  std::string host_id;
  std::string root;
};

struct WorkspaceLocation {
  std::string path;
  std::optional<std::string> host_id;
};

struct LocalDirectoryAuth {
  fs::path target;
  std::string workspace_path;
};

struct ByteWindow {
  bool ranged = false;
  uint64_t offset = 0;
  uint64_t length = 0;
};

inline fs::path pathFromUtf8(std::string_view s) { return fs::path(utf::utf8ToWide(s)); }
inline std::string pathToUtf8(const fs::path& p) { return utf::wideToUtf8(p.wstring()); }

// 解析会话当前绑定：未知会话返回 nullopt；已知但无法验证/主机未注册时抛 host-unavailable。
std::optional<WorkspaceBinding> resolveWorkspaceBinding(const WorkspaceFilesContext& ctx,
                                                        const std::string& session_id);
// 解析 location{path, hostId?}；hostId 空串/NUL 或 path 非字符串按 gateway/bad-request 拒绝。
WorkspaceLocation parseWorkspaceLocation(const nlohmann::json& params);
// 按 rc.1 语义校验 hostId 与当前绑定主机匹配，不匹配抛 host-not-authorized。
void authorizeLocationHost(const WorkspaceBinding& binding, const std::optional<std::string>& host_id);
// 按绑定主机语法校验绝对路径：POSIX 主机仅接受 `/` 开头；本地接受 POSIX 根、UNC 与盘符绝对路径。
void assertAbsoluteRequestPath(const WorkspaceBinding& binding, std::string_view path, const char* path_field);
// 目录模式授权：解析规范路径并限制在授权根内（含根下符号链接按显示路径下降的 rc.1 规则）。
LocalDirectoryAuth authorizeLocalDirectory(const WorkspaceBinding& binding, const std::string& raw_path);
ByteWindow parseByteWindow(const nlohmann::json& params, const std::string& path_label);
bool containsNul(std::string_view s) noexcept;

// 本地/远端 search 与远端只读动作（host_query_search.cpp / host_query_remote.cpp）。
nlohmann::json actionSearchLocal(const fs::path& search_root, const std::string& requested_path,
                                 const nlohmann::json& params);
nlohmann::json workspaceFilesRemote(const WorkspaceFilesContext& ctx, const WorkspaceBinding& binding,
                                    std::string_view action, const WorkspaceLocation& location,
                                    const nlohmann::json& params);

inline const char* statusKind(const fs::file_status& st) {
  if (fs::is_directory(st)) return "directory";
  if (fs::is_regular_file(st)) return "file";
  return "other";
}

}  // namespace dsh::plugin::host_query::detail
