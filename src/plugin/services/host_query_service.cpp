#include "plugin/services/host_query_service.h"

#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace dsh::plugin::host_query {

namespace {

namespace fs = std::filesystem;
using proto::rpc::JsonRpcErrorException;

constexpr int kMaxReadLines = 5000;
constexpr size_t kMaxReadPageBytes = 2u * 1024u * 1024u;
// readBytes 的窗口与整文件上限对齐 rc.4 默认配置（maxBytes / maxFileBytes）。
constexpr size_t kMaxReadBytes = 2u * 1024u * 1024u;
constexpr size_t kMaxReadFileBytes = 32u * 1024u * 1024u;
constexpr uint64_t kMaxSafeInteger = 9007199254740991ull;
constexpr size_t kMaxSearchResults = 512;
constexpr size_t kMaxSearchEntries = 100000;
constexpr int64_t kSearchTimeBudgetMs = 3000;
constexpr size_t kMaxListEntries = 2000;
constexpr size_t kSessionSearchLimit = 20;
constexpr size_t kSessionSnippetCodePoints = 240;

[[noreturn]] void fail(const char* slug, const std::string& detail, nlohmann::json data = nlohmann::json::object()) {
  if (!data.is_object()) data = nlohmann::json::object();
  data["code"] = slug;
  throw JsonRpcErrorException(-32002, std::string(slug) + ": " + detail, std::move(data));
}

// ---- Unicode 空白与大小写（对齐 JS String.prototype.trim / toLowerCase 的常用语义） ----

uint32_t decodeUtf8One(std::string_view s, size_t pos, size_t& len) {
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

bool isJsWhitespace(uint32_t cp) {
  return cp == 0x09u || cp == 0x0Au || cp == 0x0Bu || cp == 0x0Cu || cp == 0x0Du || cp == 0x20u ||
         cp == 0xA0u || cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200Au) || cp == 0x2028u ||
         cp == 0x2029u || cp == 0x202Fu || cp == 0x205Fu || cp == 0x3000u || cp == 0xFEFFu;
}

std::string trimJsWhitespace(std::string_view s) {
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

std::string caseFoldUtf8(std::string_view s) {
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

bool containsFolded(std::string_view hay, const std::string& folded_needle) {
  if (folded_needle.empty()) return true;
  return caseFoldUtf8(hay).find(folded_needle) != std::string::npos;
}

std::string joinWhitespace(std::string_view raw) {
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

// ---- 路径与工作区边界（逐分量前缀比较，跨盘符/UNC 不会因 fs::relative 返回空而误判） ----

fs::path pathFromUtf8(std::string_view s) { return fs::path(utf::utf8ToWide(s)); }
std::string pathToUtf8(const fs::path& p) { return utf::wideToUtf8(p.wstring()); }
std::string componentToUtf8(const fs::path& p) { return utf::wideToUtf8(p.wstring()); }

bool componentEqual(const fs::path& a, const fs::path& b) {
  const std::string sa = componentToUtf8(a);
  const std::string sb = componentToUtf8(b);
#ifdef _WIN32
  if (sa.size() != sb.size()) return false;
  for (size_t i = 0; i < sa.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(sa[i])) != std::tolower(static_cast<unsigned char>(sb[i]))) return false;
  }
  return true;
#else
  return sa == sb;
#endif
}

std::vector<fs::path> pathComponents(const fs::path& p) {
  std::vector<fs::path> comps;
  for (const auto& part : p) {
    if (part.empty()) continue;
    if (part == fs::path(".")) continue;
    comps.push_back(part);
  }
  return comps;
}

// 仅当 target 等于 root 或位于 root 之下才返回 true；rel 以 '/' 连接。
bool relativeWithinRoot(const fs::path& root, const fs::path& target, std::string& rel) {
  const auto r = pathComponents(root);
  const auto t = pathComponents(target);
  if (t.size() < r.size()) return false;
  for (size_t i = 0; i < r.size(); ++i) {
    if (!componentEqual(r[i], t[i])) return false;
  }
  rel.clear();
  for (size_t i = r.size(); i < t.size(); ++i) {
    if (!rel.empty()) rel.push_back('/');
    rel += componentToUtf8(t[i]);
  }
  return true;
}

struct SessionRoot {
  std::string session_id;
  fs::path root;
};

SessionRoot sessionRoot(const std::shared_ptr<agent::SessionManager>& sessions, const nlohmann::json& params) {
  const std::string sid = params.is_object() && params.contains("sessionId") && params["sessionId"].is_string()
                              ? params["sessionId"].get<std::string>()
                              : std::string();
  if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
  if (!sessions) throw JsonRpcErrorException(-32001, "SessionManager unavailable");
  const auto header = sessions->findKnownHeader(sid);
  if (!header || !header->cwd || header->cwd->empty()) {
    fail("workspace-file/not-found", "session has no workspace root: " + sid, {{"sessionId", sid}});
  }
  return {sid, pathFromUtf8(*header->cwd)};
}

fs::path canonicalOrNormalized(const fs::path& p) {
  std::error_code ec;
  fs::path c = fs::weakly_canonical(p, ec);
  if (!ec) return c;
  ec.clear();
  c = fs::absolute(p, ec);
  return ec ? p.lexically_normal() : c.lexically_normal();
}

// confine=true 用于 list（rc.4 的 confine：必须落在工作区内）；
// stat / read / readBytes 用 rc.4 locateFile 语义，允许工作区外的绝对路径（confine=false）。
bool resolveInRoot(const fs::path& root, const std::string& raw, std::string& rel_out, fs::path& target_out,
                   bool confine = true) {
  fs::path input = raw.empty() ? fs::path() : pathFromUtf8(raw);
  fs::path target;
  if (input.empty()) {
    target = root;
  } else if (input.is_absolute()) {
    target = input;
  } else if (input.has_root_name()) {
    // Windows 盘符相对路径（如 C:secret）：按系统语义先解析为绝对路径。
    std::error_code aec;
    target = fs::absolute(input, aec);
    if (aec) target = root.root_path() / input.relative_path();
  } else {
    target = root / input;
  }
  const fs::path root_c = canonicalOrNormalized(root);
  const fs::path target_c = canonicalOrNormalized(target);
  target_out = target_c;
  std::string rel;
  if (relativeWithinRoot(root_c, target_c, rel)) {
    rel_out = rel;
    return true;
  }
  if (confine) {
    fail("workspace-file/outside-workspace", "path is outside the session workspace: " + raw, {{"path", raw}});
  }
  rel_out.clear();
  return true;
}

const char* statusKind(const fs::file_status& st) {
  if (fs::is_directory(st)) return "directory";
  if (fs::is_regular_file(st)) return "file";
  return "other";
}

std::string versionToken(const fs::path& p) {
  std::error_code sec;
  const auto sz = fs::file_size(p, sec);
  std::error_code tec;
  const auto t = fs::last_write_time(p, tec);
  return std::to_string(t.time_since_epoch().count()) + ":" + std::to_string(sec ? 0 : sz);
}

nlohmann::json statJson(const fs::path& target) {
  std::error_code ec;
  const fs::file_status st = fs::status(target, ec);
  if (ec || !fs::exists(st)) {
    fail("workspace-file/not-found", "no entry exists at path: " + pathToUtf8(target));
  }
  nlohmann::json out = {{"absolutePath", pathToUtf8(target)}, {"version", versionToken(target)}};
  if (fs::is_regular_file(st)) {
    const auto sz = fs::file_size(target, ec);
    if (!ec) out["bytes"] = sz;
  }
  return out;
}

nlohmann::json actionScope(const SessionRoot& scope) {
  return {{"sessionId", scope.session_id}, {"workspaceRoot", pathToUtf8(scope.root)}};
}

nlohmann::json actionStat(const SessionRoot& scope, const nlohmann::json& params) {
  if (!params.contains("path") || !params["path"].is_string()) fail("gateway/bad-request", "path is required");
  const std::string raw = params["path"].get<std::string>();
  std::string rel;
  fs::path target;
  resolveInRoot(scope.root, raw, rel, target, /*confine=*/false);
  std::error_code ec;
  if (!fs::exists(target, ec)) fail("workspace-file/not-found", "no entry exists at path: " + raw, {{"path", raw}});
  return statJson(target);
}

nlohmann::json actionList(const SessionRoot& scope, const nlohmann::json& params) {
  const std::string raw = params.contains("path") && params["path"].is_string() ? params["path"].get<std::string>() : std::string();
  std::string rel;
  fs::path target;
  resolveInRoot(scope.root, raw, rel, target);
  std::error_code ec;
  const fs::file_status st = fs::status(target, ec);
  if (ec || !fs::exists(st)) fail("workspace-file/not-found", "no entry exists at path: " + raw, {{"path", raw}});
  if (!fs::is_directory(st)) {
    fail("workspace-file/not-directory", "path is not a directory: " + raw, {{"path", raw}, {"kind", statusKind(st)}});
  }
  struct Entry {
    std::string name;
    std::string type;
    std::optional<uint64_t> size;
  };
  std::vector<Entry> entries;
  bool truncated = false;
  fs::directory_iterator it(target, fs::directory_options::skip_permission_denied, ec);
  if (ec) fail("workspace-file/not-found", "cannot list directory: " + raw, {{"path", raw}});
  for (const auto& de : it) {
    std::error_code sec;
    const fs::file_status est = fs::status(de.path(), sec);
    Entry item{pathToUtf8(de.path().filename()), statusKind(est), std::nullopt};
    if (fs::is_regular_file(est)) {
      const auto sz = fs::file_size(de.path(), sec);
      if (!sec) item.size = sz;
    }
    entries.push_back(std::move(item));
  }
  // rc.4：先按名字排序再截前 maxEntries 条（截断集是字典序前缀）
  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
  if (entries.size() > kMaxListEntries) {
    truncated = true;
    entries.resize(kMaxListEntries);
  }
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& e : entries) {
    nlohmann::json j = {{"name", e.name}, {"type", e.type}};
    if (e.size) j["size"] = *e.size;
    arr.push_back(std::move(j));
  }
  return {{"path", rel}, {"entries", std::move(arr)}, {"truncated", truncated}};
}

// 按行范围流式读取，只有当前页参与 2 MiB 上限与 UTF-8/NUL 校验；不再对整个文件设 32 MiB 上限。
nlohmann::json actionRead(const SessionRoot& scope, const nlohmann::json& params) {
  if (!params.contains("path") || !params["path"].is_string()) fail("gateway/bad-request", "path is required");
  const std::string raw = params["path"].get<std::string>();
  std::string rel;
  fs::path target;
  resolveInRoot(scope.root, raw, rel, target, /*confine=*/false);
  std::error_code ec;
  const fs::file_status st = fs::status(target, ec);
  if (ec || !fs::exists(st)) fail("workspace-file/not-found", "no entry exists at path: " + raw, {{"path", raw}});
  if (!fs::is_regular_file(st)) {
    fail("workspace-file/not-regular-file", "path is not a regular file: " + raw,
         {{"path", raw}, {"kind", statusKind(st)}});
  }
  int offset = 1;
  if (params.contains("offset") && !params["offset"].is_null()) {
    if (!params["offset"].is_number_integer() || params["offset"].get<int64_t>() < 1) {
      fail("gateway/bad-request", "offset must be a safe integer of at least 1");
    }
    offset = static_cast<int>(std::min<int64_t>(params["offset"].get<int64_t>(), 1'000'000'000LL));
  }
  int limit = kMaxReadLines;
  if (params.contains("limit") && !params["limit"].is_null()) {
    if (!params["limit"].is_number_integer() || params["limit"].get<int64_t>() < 1) {
      fail("gateway/bad-request", "limit must be a safe integer of at least 1");
    }
    if (params["limit"].get<int64_t>() > kMaxReadLines) {
      fail("gateway/bad-request", "limit must be at most 5000");
    }
    limit = static_cast<int>(params["limit"].get<int64_t>());
  }
  nlohmann::json out = statJson(target);
  out["offset"] = offset;
  std::ifstream in(compat::toNativeLongPath(target), std::ios::binary);
  if (!in.is_open()) fail("workspace-file/not-found", "cannot open file: " + raw, {{"path", raw}});

  std::vector<std::string> lines;
  size_t page_bytes = 0;
  bool eof = false;
  // 逐字符读一行（1=读到一行，0=EOF 且无内容）；页内字节一超 2 MiB 立即拒绝，
  // 超长单行不会先整行读进内存（同 rc.4 cutPage 的逐段 admit）。
  auto readLine = [&](std::string& out_line) -> int {
    out_line.clear();
    bool any = false;
    for (;;) {
      const int c = in.get();
      if (c == std::char_traits<char>::eof()) return any ? 1 : 0;
      any = true;
      if (c == '\n') return 1;
      ++page_bytes;
      if (page_bytes > kMaxReadPageBytes) {
        fail("workspace-file/too-large", "requested page exceeds the 2 MiB byte cap: " + raw,
             {{"path", raw}, {"limit", kMaxReadPageBytes}});
      }
      out_line.push_back(static_cast<char>(c));
    }
  };
  // 页前的行只消费字符、不保留内容（rc.4 cutPage：页前只计数）
  auto skipLine = [&]() -> bool {
    for (;;) {
      const int c = in.get();
      if (c == std::char_traits<char>::eof()) return false;
      if (c == '\n') return true;
    }
  };

  std::string line;
  for (int skipped = 0; skipped < offset - 1; ++skipped) {
    if (!skipLine()) {
      out["text"] = "";
      out["lines"] = 0;
      out["eof"] = true;
      return out;
    }
  }

  while (static_cast<int>(lines.size()) < limit) {
    if (readLine(line) == 0) {
      eof = true;
      break;
    }
    if (!lines.empty()) {
      ++page_bytes;
      if (page_bytes > kMaxReadPageBytes) {
        fail("workspace-file/too-large", "requested page exceeds the 2 MiB byte cap: " + raw,
             {{"path", raw}, {"limit", kMaxReadPageBytes}});
      }
    }
    lines.push_back(line);
  }
  if (!eof) {
    // 到页尾后只探测是否还有下一字节，不继续解析/校验页外内容。
    int peek = in.peek();
    eof = (peek == std::char_traits<char>::eof());
  }
  std::string text;
  for (size_t i = 0; i < lines.size(); ++i) {
    if (i > 0) text.push_back('\n');
    text += lines[i];
  }
  if (text.find('\0') != std::string::npos || !utf::isValidUtf8(text)) {
    fail("workspace-file/not-text", "requested page is not valid UTF-8 text: " + raw, {{"path", raw}});
  }
  out["text"] = std::move(text);
  out["lines"] = lines.size();
  out["eof"] = eof;
  return out;
}

// 读取 rc.4 Number.isSafeInteger 语义的 0 起始无符号整数；NULL 由调用方先按缺省处理。
bool readSafeInteger(const nlohmann::json& v, uint64_t& out) {
  if (v.is_number_unsigned()) {
    const uint64_t u = v.get<uint64_t>();
    if (u > kMaxSafeInteger) return false;
    out = u;
    return true;
  }
  if (v.is_number_integer()) {
    const int64_t i = v.get<int64_t>();
    if (i < 0 || static_cast<uint64_t>(i) > kMaxSafeInteger) return false;
    out = static_cast<uint64_t>(i);
    return true;
  }
  if (v.is_number_float()) {
    const double d = v.get<double>();
    if (!std::isfinite(d) || d < 0.0 || std::floor(d) != d || d > static_cast<double>(kMaxSafeInteger)) return false;
    out = static_cast<uint64_t>(d);
    return true;
  }
  return false;
}

// baseFile 存在时 path 必须是相对路径：拒绝绝对路径、URL/盘符 scheme 与 NUL。
bool isRelativeTargetPath(const std::string& raw) {
  if (raw.empty() || raw.find('\0') != std::string::npos) return false;
  std::string s = raw;
  std::replace(s.begin(), s.end(), '\\', '/');
  if (s.front() == '/') return false;
  if (std::isalpha(static_cast<unsigned char>(s.front()))) {
    size_t i = 1;
    while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '+' || s[i] == '.' || s[i] == '-')) ++i;
    if (i < s.size() && s[i] == ':') return false;
  }
  return true;
}

// 按块读取指定窗口，短读按实际字节数返回；打开失败沿用 not-found。
std::string readByteWindow(const fs::path& target, uint64_t offset, uint64_t count, const std::string& raw) {
  std::ifstream in(compat::toNativeLongPath(target), std::ios::binary);
  if (!in.is_open()) fail("workspace-file/not-found", "cannot open file: " + raw, {{"path", raw}});
  if (count == 0) return {};
  in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
  std::string data(static_cast<size_t>(count), '\0');
  in.read(data.data(), static_cast<std::streamsize>(count));
  data.resize(static_cast<size_t>(in.gcount()));
  return data;
}

// rc.4 workspaceFiles.readBytes：二进制不拒绝，data 在 JSON 线上为 base64，由 JS 封装解码为 Uint8Array。
nlohmann::json actionReadBytes(const SessionRoot& scope, const nlohmann::json& params) {
  if (!params.contains("path") || !params["path"].is_string() || params["path"].get_ref<const std::string&>().empty()) {
    fail("gateway/bad-request", "path is required", {});
  }
  const std::string raw = params["path"].get<std::string>();
  std::string resolved = raw;
  if (params.contains("baseFile") && !params["baseFile"].is_null()) {
    if (!params["baseFile"].is_string()) fail("gateway/bad-request", "baseFile must be a string", {});
    if (!isRelativeTargetPath(raw)) fail("gateway/bad-request", "path must be relative when baseFile is provided", {});
    std::string base_rel;
    fs::path base_target;
    resolveInRoot(scope.root, params["baseFile"].get<std::string>(), base_rel, base_target, /*confine=*/false);
    std::error_code bec;
    const fs::file_status bst = fs::status(base_target, bec);
    if (bec || !fs::exists(bst)) {
      fail("workspace-file/not-found", "no entry exists at path: " + params["baseFile"].get<std::string>(),
           {{"path", params["baseFile"].get<std::string>()}});
    }
    if (!fs::is_regular_file(bst)) {
      fail("workspace-file/not-regular-file", "baseFile is not a regular file",
           {{"path", params["baseFile"].get<std::string>()}, {"kind", statusKind(bst)}});
    }
    std::string normalized = raw;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    resolved = pathToUtf8(base_target.parent_path() / pathFromUtf8(normalized));
  }
  std::string rel;
  fs::path target;
  resolveInRoot(scope.root, resolved, rel, target, /*confine=*/false);
  std::error_code ec;
  const fs::file_status st = fs::status(target, ec);
  if (ec || !fs::exists(st)) fail("workspace-file/not-found", "no entry exists at path: " + raw, {{"path", raw}});
  if (!fs::is_regular_file(st)) {
    fail("workspace-file/not-regular-file", "path is not a regular file: " + raw,
         {{"path", raw}, {"kind", statusKind(st)}});
  }
  nlohmann::json out = statJson(target);
  const uint64_t size = fs::file_size(target, ec);
  if (ec) fail("workspace-file/not-found", "cannot stat file: " + raw, {{"path", raw}});

  const bool ranged = params.contains("range") && !params["range"].is_null();
  uint64_t offset = 0;
  uint64_t length = ranged ? kMaxReadBytes : size;
  if (ranged) {
    if (!params["range"].is_object()) fail("gateway/bad-request", "range must be an object", {});
    const nlohmann::json& range = params["range"];
    if (range.contains("offset") && !range["offset"].is_null() &&
        (!readSafeInteger(range["offset"], offset))) {
      fail("gateway/bad-request", "offset must be a safe integer of at least 0", {});
    }
    if (range.contains("length") && !range["length"].is_null()) {
      if (!readSafeInteger(range["length"], length) || length < 1) {
        fail("gateway/bad-request", "length must be a safe integer of at least 1", {});
      }
    }
    if (length > kMaxReadBytes) {
      fail("workspace-file/too-large", "requested byte window exceeds the 2 MiB byte cap: " + raw,
           {{"path", raw}, {"limit", kMaxReadBytes}});
    }
    if (offset > kMaxSafeInteger - length) {
      fail("gateway/bad-request", "offset plus length must stay a safe integer", {});
    }
  } else if (size > kMaxReadFileBytes) {
    fail("workspace-file/too-large", "whole file exceeds the 32 MiB full-file cap: " + raw,
         {{"path", raw}, {"limit", kMaxReadFileBytes}});
  }

  uint64_t count = 0;
  if (offset < size) count = std::min(length, size - offset);
  std::string data = readByteWindow(target, offset, count, raw);
  out["offset"] = offset;
  out["data"] = crypto::toBase64(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data.data()), data.size()));
  out["dataEncoding"] = "base64";
  out["eof"] = ranged ? (offset + static_cast<uint64_t>(data.size()) >= size) : true;
  return out;
}

// ---- 工作区路径搜索与 .gitignore 常用规则 ----

struct IgnoreRule {
  std::string pattern;
  std::string base;  // 声明该规则的目录相对路径（根为空）
  bool negated = false;
  bool dir_only = false;
  bool anchored = false;
};

void appendIgnoreFileRules(const fs::path& file, const std::string& base, const std::string& path_prefix,
                           std::vector<IgnoreRule>& rules) {
  std::ifstream in(compat::toNativeLongPath(file), std::ios::binary);
  if (!in.is_open()) return;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t b = 0, e = line.size();
    while (b < e && (line[b] == ' ' || line[b] == '\t')) ++b;
    while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t') &&
           !(e > b + 1 && line[e - 2] == '\\')) --e;
    if (b >= e) continue;
    std::string pat = line.substr(b, e - b);
    if (pat[0] == '#') continue;
    bool escaped_bang = false;
    if (pat[0] == '\\' && pat.size() > 1 && (pat[1] == '#' || pat[1] == '!')) {
      escaped_bang = pat[1] == '!';
      pat.erase(0, 1);
    }
    // 转义尾空格（foo\ ）归一为字面空格。
    for (size_t k = 0; k + 1 < pat.size();) {
      if (pat[k] == '\\' && pat[k + 1] == ' ') { pat.erase(k, 1); }
      ++k;
    }
    IgnoreRule rule;
    rule.base = base;
    if (!escaped_bang && pat[0] == '!') {
      rule.negated = true;
      pat.erase(0, 1);
    }
    if (pat.empty()) continue;
    if (pat.back() == '/') {
      rule.dir_only = true;
      pat.pop_back();
      if (pat.empty()) continue;
    }
    const bool anchored = pat[0] == '/' || pat.find('/') != std::string::npos;
    if (pat[0] == '/') pat.erase(0, 1);
    if (pat.empty()) continue;
    // 祖先目录的锚定 pattern 相对该祖先；仅当它指向工作区根内部时剥掉 scope 前缀。
    if (anchored && !path_prefix.empty()) {
      const std::string lead = path_prefix + "/";
      if (pat.rfind(lead, 0) != 0) continue;
      pat.erase(0, lead.size());
    }
    rule.anchored = anchored;
    rule.pattern = std::move(pat);
    rules.push_back(std::move(rule));
  }
}

std::string trimAsciiSpace(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
  return std::string(s.substr(b, e - b));
}

// 读取单个 git config 的 core.excludesFile（支持常见 [core] + key = value 写法）。
bool readExcludesFileFromConfig(const fs::path& file, std::string& value) {
  std::ifstream in(compat::toNativeLongPath(file), std::ios::binary);
  if (!in.is_open()) return false;
  std::string line, section;
  bool found = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    const std::string t = trimAsciiSpace(line);
    if (t.empty() || t[0] == '#' || t[0] == ';') continue;
    if (t.front() == '[') {
      const size_t close = t.find(']');
      std::string name = close == std::string::npos ? t.substr(1) : t.substr(1, close - 1);
      const size_t quote = name.find('"');
      if (quote != std::string::npos) name = name.substr(0, quote);
      std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      section = trimAsciiSpace(name);
      continue;
    }
    if (section != "core") continue;
    const size_t eq = t.find('=');
    const std::string key = eq == std::string::npos ? trimAsciiSpace(t)
                                                     : trimAsciiSpace(std::string_view(t).substr(0, eq));
    std::string k = key;
    std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (k != "excludesfile") continue;
    value = eq == std::string::npos ? std::string() : trimAsciiSpace(std::string_view(t).substr(eq + 1));
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') value = value.substr(1, value.size() - 2);
    found = true;
  }
  return found;
}

std::string expandHomePath(std::string p) {
  if (p == "~" || p.rfind("~/", 0) == 0 || p.rfind("~\\", 0) == 0) {
    const char* home = std::getenv("HOME");
    if (!home || !*home) home = std::getenv("USERPROFILE");
    if (home && *home) return std::string(home) + p.substr(1);
  }
  return p;
}

// rc.4 用 ripgrep 的原生 ignore 规则；此处补齐 Git 全局 exclude：core.excludesFile 或 ~/.config/git/ignore。
void appendGlobalGitignoreRules(const fs::path& repo_root, const std::string& base, std::vector<IgnoreRule>& rules) {
  std::string configured;
  bool got = false;
  if (!repo_root.empty()) {
    std::error_code ec;
    const fs::path dot_git = repo_root / ".git";
    if (fs::is_directory(dot_git, ec)) {
      got = readExcludesFileFromConfig(dot_git / "config", configured);
    } else if (fs::is_regular_file(dot_git, ec)) {
      std::ifstream in(compat::toNativeLongPath(dot_git), std::ios::binary);
      std::string line;
      if (std::getline(in, line) && line.rfind("gitdir:", 0) == 0) {
        const fs::path gitdir = fs::path(pathFromUtf8(trimAsciiSpace(std::string_view(line).substr(7))));
        got = readExcludesFileFromConfig((gitdir.is_absolute() ? gitdir : repo_root / gitdir) / "config", configured);
      }
    }
  }
  if (!got) {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    if (!home || !*home) home = std::getenv("USERPROFILE");
    if (xdg && *xdg) got = readExcludesFileFromConfig(fs::path(pathFromUtf8(xdg)) / "git" / "config", configured);
    if (!got && home && *home) got = readExcludesFileFromConfig(fs::path(pathFromUtf8(home)) / ".gitconfig", configured);
  }
  std::string path = configured;
  if (!got || path.empty()) {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    const char* home = std::getenv("HOME");
    if (!home || !*home) home = std::getenv("USERPROFILE");
    if (xdg && *xdg) path = std::string(xdg) + "/git/ignore";
    else if (home && *home) path = std::string(home) + "/.config/git/ignore";
  }
  path = expandHomePath(path);
  if (!path.empty()) appendIgnoreFileRules(pathFromUtf8(path), base, std::string(), rules);
}

// 读取当前目录与父仓库的 ignore 文件：全局 exclude、.gitignore/.ignore、祖先 .gitignore、.git/info/exclude。
// 复杂转义仍按简化子集处理。
void appendGitignoreRules(const fs::path& dir, const std::string& base, std::vector<IgnoreRule>& rules) {
  if (!base.empty()) {
    appendIgnoreFileRules(dir / ".gitignore", base, std::string(), rules);
    appendIgnoreFileRules(dir / ".ignore", base, std::string(), rules);
    return;
  }
  fs::path repo_root = dir;
  std::error_code ec;
  for (int depth = 0; depth < 16 && !fs::exists(repo_root / ".git", ec); ++depth) {
    const fs::path parent = repo_root.parent_path();
    if (parent.empty() || parent == repo_root) { repo_root.clear(); break; }
    repo_root = parent;
  }
  // 全局 exclude 只在这里（根帧 base 为空）加载一次，始终先于仓库/目录 .gitignore；子帧在函数开头早返回。
  appendGlobalGitignoreRules(repo_root, base, rules);
  if (repo_root.empty() || !fs::exists(repo_root / ".git", ec)) {
    appendIgnoreFileRules(dir / ".gitignore", base, std::string(), rules);
    appendIgnoreFileRules(dir / ".ignore", base, std::string(), rules);
    return;
  }
  auto prefixFor = [&](const fs::path& ancestor) {
    std::error_code rel_ec;
    std::string prefix = pathToUtf8(fs::relative(dir, ancestor, rel_ec));
    if (rel_ec) return std::string();
    std::replace(prefix.begin(), prefix.end(), '\\', '/');
    if (prefix == ".") prefix.clear();
    return prefix;
  };
  // exclude 优先级低于 .gitignore，所以先装 exclude，再按从外到内装祖先与当前目录。
  appendIgnoreFileRules(repo_root / ".git" / "info" / "exclude", base, prefixFor(repo_root), rules);
  if (repo_root != dir) {
    std::vector<fs::path> ancestors;
    for (fs::path p = dir.parent_path(); !p.empty(); p = p.parent_path()) {
      ancestors.push_back(p);
      if (p == repo_root) break;
      const fs::path parent = p.parent_path();
      if (parent.empty() || parent == p) break;
    }
    std::reverse(ancestors.begin(), ancestors.end());
    for (const auto& p : ancestors) {
      const std::string prefix = prefixFor(p);
      appendIgnoreFileRules(p / ".gitignore", base, prefix, rules);
      appendIgnoreFileRules(p / ".ignore", base, prefix, rules);
    }
  }
  appendIgnoreFileRules(dir / ".gitignore", base, std::string(), rules);
  appendIgnoreFileRules(dir / ".ignore", base, std::string(), rules);
}

bool globMatchRec(std::string_view p, std::string_view t, size_t pi, size_t ti,
                  std::set<std::pair<size_t, size_t>>& failed) {
  const auto key = std::make_pair(pi, ti);
  if (failed.contains(key)) return false;
  bool result = false;
  if (pi == p.size()) {
    result = (ti == t.size());
  } else if (p[pi] == '*') {
    // 只有完整路径段的 ** 才跨目录；其它连续 * 等同单个 *（不匹配 '/'）
    const bool whole_segment = pi + 1 < p.size() && p[pi + 1] == '*' &&
                               (pi == 0 || p[pi - 1] == '/') &&
                               (pi + 2 == p.size() || p[pi + 2] == '/');
    if (whole_segment) {
      // ** 可匹配任意字符（含 '/'）；"**/" 也可匹配零层目录。
      if (pi + 2 < p.size() && p[pi + 2] == '/' && globMatchRec(p, t, pi + 3, ti, failed)) result = true;
      if (!result && globMatchRec(p, t, pi + 2, ti, failed)) result = true;
      if (!result && ti < t.size() && globMatchRec(p, t, pi, ti + 1, failed)) result = true;
    } else {
      if (globMatchRec(p, t, pi + 1, ti, failed)) result = true;
      if (!result && ti < t.size() && t[ti] != '/' && globMatchRec(p, t, pi, ti + 1, failed)) result = true;
    }
  } else if (p[pi] == '?') {
    result = ti < t.size() && t[ti] != '/' && globMatchRec(p, t, pi + 1, ti + 1, failed);
  } else if (p[pi] == '[') {
    size_t close = p.find(']', pi + 1);
    if (close != std::string_view::npos && ti < t.size() && t[ti] != '/') {
      bool negate = false;
      size_t k = pi + 1;
      if (k < close && (p[k] == '!' || p[k] == '^')) { negate = true; ++k; }
      const char ch = t[ti];
      bool hit = false;
      while (k < close) {
        if (k + 2 < close && p[k + 1] == '-') {
          if (ch >= p[k] && ch <= p[k + 2]) hit = true;
          k += 3;
        } else {
          if (ch == p[k]) hit = true;
          ++k;
        }
      }
      if (hit != negate) result = globMatchRec(p, t, close + 1, ti + 1, failed);
    }
  } else if (ti < t.size() && p[pi] == t[ti]) {
    result = globMatchRec(p, t, pi + 1, ti + 1, failed);
  }
  if (!result) failed.insert(key);
  return result;
}

bool globMatch(std::string_view pattern, std::string_view text) {
  std::set<std::pair<size_t, size_t>> failed;
  return globMatchRec(pattern, text, 0, 0, failed);
}

std::vector<std::string> splitSlash(std::string_view rel) {
  std::vector<std::string> out;
  size_t start = 0;
  while (start <= rel.size()) {
    size_t pos = rel.find('/', start);
    if (pos == std::string_view::npos) pos = rel.size();
    if (pos > start) out.emplace_back(rel.substr(start, pos - start));
    if (pos == rel.size()) break;
    start = pos + 1;
  }
  return out;
}

bool matchesIgnoreRule(const IgnoreRule& rule, const std::string& rel, bool is_dir) {
  std::string_view r = rel;
  if (!rule.base.empty()) {
    if (r.size() <= rule.base.size() || r.compare(0, rule.base.size(), rule.base) != 0) return false;
    if (r[rule.base.size()] != '/') return false;
    r.remove_prefix(rule.base.size() + 1);
  }
  if (r.empty()) return false;
  if (!rule.anchored) {
    const auto comps = splitSlash(r);
    if (rule.dir_only) {
      const size_t count = is_dir ? comps.size() : (comps.empty() ? 0 : comps.size() - 1);
      for (size_t i = 0; i < count; ++i) {
        if (globMatch(rule.pattern, comps[i])) return true;
      }
      return false;
    }
    for (const auto& c : comps) {
      if (globMatch(rule.pattern, c)) return true;
    }
    return false;
  }
  if (rule.dir_only) {
    size_t pos = 0;
    while ((pos = r.find('/', pos)) != std::string_view::npos) {
      if (globMatch(rule.pattern, r.substr(0, pos))) return true;
      ++pos;
    }
    return is_dir && globMatch(rule.pattern, r);
  }
  return globMatch(rule.pattern, r);
}

bool isIgnoredPath(const std::string& rel, bool is_dir, const std::vector<IgnoreRule>& rules) {
  bool ignored = false;
  for (const auto& rule : rules) {
    if (matchesIgnoreRule(rule, rel, is_dir)) ignored = !rule.negated;
  }
  return ignored;
}

bool excluded(const std::vector<std::string>& rules, const std::string& rel, const std::string& name) {
  for (const auto& r : rules) {
    if (r.empty()) continue;
    if (r.find('/') != std::string::npos) {
      if (rel == r) return true;
    } else if (name == r) {
      return true;
    }
  }
  return false;
}

bool hardSkipDir(const std::string& name) {
  // rc.4 始终按 VCS 名排除元数据目录（即使 --no-ignore）；其余目录由 ignore 规则决定。
  return name == ".git" || name == ".svn" || name == ".hg" || name == ".bzr" || name == ".jj" || name == ".sl";
}

nlohmann::json actionSearch(const SessionRoot& scope, const nlohmann::json& params) {
  const std::string query = trimJsWhitespace(params.contains("query") && params["query"].is_string()
                                                  ? params["query"].get<std::string>()
                                                  : std::string());
  if (query.empty()) fail("gateway/bad-request", "query must not be blank");
  const std::string qfolded = caseFoldUtf8(query);
  const bool by_path = query.find('/') != std::string::npos;
  const bool include_hidden = params.value("includeHidden", false);
  const bool respect_gitignore = params.value("respectGitignore", true);
  std::vector<std::string> excluded_paths;
  if (params.contains("excludedPaths") && params["excludedPaths"].is_array()) {
    for (const auto& e : params["excludedPaths"]) {
      if (e.is_string()) excluded_paths.push_back(e.get<std::string>());
    }
  }
  std::error_code ec;
  const fs::file_status root_st = fs::status(scope.root, ec);
  if (ec || !fs::exists(root_st)) {
    fail("workspace-file/not-found", "session workspace root does not exist: " + pathToUtf8(scope.root));
  }
  if (!fs::is_directory(root_st)) {
    fail("workspace-file/not-directory", "session workspace root is not a directory: " + pathToUtf8(scope.root),
         {{"path", pathToUtf8(scope.root)}, {"kind", statusKind(root_st)}});
  }

  struct Match {
    std::string path;
    std::string type;
  };
  struct Frame {
    fs::path dir;
    std::string rel;
    std::vector<IgnoreRule> rules;
  };
  std::set<std::string> hit_paths;
  std::vector<Match> matches;
  std::vector<Frame> stack;
  Frame root_frame{scope.root, std::string(), {}};
  if (respect_gitignore) appendGitignoreRules(scope.root, std::string(), root_frame.rules);
  stack.push_back(std::move(root_frame));

  size_t visited = 0;   // 已计入的「文件」数（rc.4 maxEntries 只计文件）
  size_t scanned = 0;   // 扫描到的条目数（含目录），仅用于 deadline 采样
  bool truncated = false;
  bool incomplete = false;
  bool stop_scan = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kSearchTimeBudgetMs);

  while (!stack.empty() && !stop_scan) {
    if (std::chrono::steady_clock::now() > deadline) {
      // rc.4：search 超时报 workspace-file/search-failed，而不是带 incomplete 的成功结果
      fail("workspace-file/search-failed", "Workspace file search timed out; narrow the workspace", {});
    }
    Frame frame = std::move(stack.back());
    stack.pop_back();
    std::error_code dec;
    fs::directory_iterator it(frame.dir, fs::directory_options::skip_permission_denied, dec);
    if (dec) {
      incomplete = true;
      continue;
    }
    // 与 rc.4 --sort=path 对齐：目录项先按名字排序再遍历，10 万文件上限截断的是排序后的前缀
    std::vector<fs::directory_entry> entries;
    for (fs::directory_iterator end; it != end; it.increment(dec)) {
      if (dec) {
        incomplete = true;
        break;
      }
      entries.push_back(*it);
    }
    std::stable_sort(entries.begin(), entries.end(), [](const fs::directory_entry& a, const fs::directory_entry& b) {
      return a.path().filename().native() < b.path().filename().native();
    });
    std::vector<Frame> child_frames;
    for (const fs::directory_entry& de : entries) {
      ++scanned;
      if ((scanned & 255u) == 0 && std::chrono::steady_clock::now() > deadline) {
        fail("workspace-file/search-failed", "Workspace file search timed out; narrow the workspace", {});
      }
      const std::string name = pathToUtf8(de.path().filename());
      std::string rel = frame.rel;
      if (!rel.empty()) rel.push_back('/');
      rel += name;
      std::error_code sec;
      const bool is_link = de.is_symlink(sec);
      if (sec) { incomplete = true; continue; }
      if (is_link) continue;  // rc.4 search 不跟随符号链接，避免环与工作区外读取
      const fs::file_status est = de.status(sec);
      if (sec) { incomplete = true; continue; }
      const bool is_dir = fs::is_directory(est);
      if (is_dir && hardSkipDir(name)) continue;
      if (!include_hidden && !name.empty() && name.front() == '.') continue;
      if (excluded(excluded_paths, rel, name)) continue;
      const bool ignored = respect_gitignore && isIgnoredPath(rel, is_dir, frame.rules);
      if (is_dir) {
        // git/rg 语义：父目录已被忽略，其内文件不能靠 ! 规则复活，直接不进入
        if (ignored) continue;
        Frame child{de.path(), rel, frame.rules};
        if (respect_gitignore) appendGitignoreRules(de.path(), rel, child.rules);
        // 目录不直接成为命中项：只从命中的文件推导祖先目录（空目录/符号链接不出现）。
        child_frames.push_back(std::move(child));
      } else {
        if (ignored) continue;
        if (visited >= kMaxSearchEntries) {
          incomplete = true;
          stop_scan = true;
          break;
        }
        ++visited;
        const bool match = by_path ? containsFolded(rel, qfolded) : containsFolded(name, qfolded);
        if (match && hit_paths.insert(rel).second) matches.push_back({rel, statusKind(est)});
        // rc.4：祖先目录同上参与匹配，只有自身也命中 query 才作为 directory 收录
        for (std::string_view anc = rel; ;) {
          if (std::chrono::steady_clock::now() > deadline) {
            fail("workspace-file/search-failed", "Workspace file search timed out; narrow the workspace", {});
          }
          const size_t slash = anc.rfind('/');
          if (slash == std::string_view::npos) break;
          anc = anc.substr(0, slash);
          const size_t head = anc.rfind('/');
          const std::string_view anc_name = anc.substr(head == std::string_view::npos ? 0 : head + 1);
          const bool anc_match = by_path ? containsFolded(anc, qfolded) : containsFolded(anc_name, qfolded);
          if (!anc_match) continue;
          const std::string anc_str(anc);
          if (hit_paths.insert(anc_str).second) matches.push_back({anc_str, "directory"});
        }
        if (stop_scan) break;
      }
    }
    // 逆序压栈：出栈时子目录按名字升序 DFS
    for (auto rit = child_frames.rbegin(); rit != child_frames.rend(); ++rit) stack.push_back(std::move(*rit));
  }
  // rc.4：先对全部结果按深度+路径排序，再取前 maxResults 条并置 truncated
  std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
    const auto da = std::count(a.path.begin(), a.path.end(), '/');
    const auto db = std::count(b.path.begin(), b.path.end(), '/');
    if (da != db) return da < db;
    return a.path < b.path;
  });
  if (matches.size() > kMaxSearchResults) {
    truncated = true;
    matches.resize(kMaxSearchResults);
  }
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& m : matches) arr.push_back({{"path", m.path}, {"type", m.type}});
  return {{"matches", std::move(arr)}, {"truncated", truncated}, {"incomplete", incomplete}};
}

std::string messageContentText(const compat::SessionEvent& ev) {
  if (ev.type != "user/message" && ev.type != "assistant/message") return {};
  if (!ev.data.is_object()) return {};
  const nlohmann::json* content = nullptr;
  if (ev.type == "assistant/message") {
    if (ev.data.contains("message") && ev.data["message"].is_object() && ev.data["message"].contains("content")) {
      content = &ev.data["message"]["content"];
    }
  } else if (ev.data.contains("content")) {
    content = &ev.data["content"];
  }
  std::string out;
  auto append = [&](std::string_view s) {
    if (s.empty()) return;
    if (!out.empty()) out.push_back('\n');
    out.append(s);
  };
  if (content && content->is_string()) {
    append(content->get_ref<const std::string&>());
  } else if (content && content->is_array()) {
    for (const auto& block : *content) {
      if (!block.is_object()) continue;
      if (block.value("type", std::string()) != "text") continue;
      if (block.contains("text") && block["text"].is_string()) append(block["text"].get_ref<const std::string&>());
    }
  }
  if (out.empty() && ev.type == "user/message" && ev.data.contains("text") && ev.data["text"].is_string()) {
    append(ev.data["text"].get_ref<const std::string&>());
  }
  return out;
}

std::string centeredSnippet(std::string_view text, const std::string& qfolded) {
  const std::string folded = caseFoldUtf8(text);
  const size_t pos = folded.find(qfolded);
  const std::string src = (folded.size() == text.size()) ? std::string(text) : folded;
  const size_t match_pos = (pos == std::string::npos) ? 0 : pos;
  size_t start = match_pos > 96 ? match_pos - 96 : 0;
  while (start > 0 && (static_cast<unsigned char>(src[start]) & 0xC0u) == 0x80u) --start;
  std::string window = joinWhitespace(std::string_view(src).substr(start));
  std::string out = start > 0 ? "…" : "";
  out += utf::capUtf8CodePoints(window, kSessionSnippetCodePoints);
  return utf::capUtf8CodePoints(out, kSessionSnippetCodePoints);
}

}  // namespace

nlohmann::json workspaceFiles(const std::shared_ptr<agent::SessionManager>& sessions,
                              std::string_view action,
                              const nlohmann::json& params) {
  if (!params.is_object()) throw JsonRpcErrorException::invalidParams("params must be an object");
  if (action == "scopeOf" || action == "scope_of") {
    // rc.4 scopeOf 对未知/无 cwd 的 session 返回 undefined；JSON 线上以 null 表示。
    const std::string sid = params.contains("sessionId") && params["sessionId"].is_string()
                                ? params["sessionId"].get<std::string>()
                                : std::string();
    if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
    if (!sessions) throw JsonRpcErrorException(-32001, "SessionManager unavailable");
    const auto header = sessions->findKnownHeader(sid);
    if (!header || !header->cwd || header->cwd->empty()) return nullptr;
    return {{"sessionId", sid}, {"workspaceRoot", *header->cwd}};
  }
  const SessionRoot scope = sessionRoot(sessions, params);
  if (action == "list") return actionList(scope, params);
  if (action == "stat") return actionStat(scope, params);
  if (action == "read") return actionRead(scope, params);
  if (action == "readBytes" || action == "read_bytes") return actionReadBytes(scope, params);
  if (action == "search") return actionSearch(scope, params);
  throw JsonRpcErrorException::methodNotFound("Unsupported workspaceFiles method: " + std::string(action));
}

nlohmann::json searchSessions(const std::shared_ptr<agent::SessionManager>& sessions,
                              const nlohmann::json& params) {
  if (!params.is_object()) throw JsonRpcErrorException::invalidParams("params must be an object");
  if (!params.contains("query") || !params["query"].is_string()) {
    throw JsonRpcErrorException::invalidParams("query must be a string");
  }
  const std::string raw = params["query"].get<std::string>();
  const std::string query = trimJsWhitespace(raw);
  if (query.empty()) throw JsonRpcErrorException::invalidParams("session search query must not be empty");
  if (utf::utf8ToUtf16(query).size() > 500) {
    throw JsonRpcErrorException::invalidParams("session search query must contain at most 500 UTF-16 code units");
  }
  if (query.find('\0') != std::string::npos) {
    throw JsonRpcErrorException::invalidParams("session search query must not contain NUL");
  }
  if (!sessions) throw JsonRpcErrorException(-32001, "SessionManager unavailable");
  const std::string qfolded = caseFoldUtf8(query);
  auto summaries = sessions->refreshSummaries();
  if (!summaries) throw JsonRpcErrorException(-32002, "session search failed: " + summaries.error().message);
  nlohmann::json items = nlohmann::json::array();
  bool has_more = false;
  for (const auto& s : summaries.value()) {
    // rc.4 list.ts: 仅侧栏可见会话（cwd 存在，排除 subagent/side；rewind 保留）。
    if (!s.header.cwd || s.header.cwd->empty()) continue;
    if (s.header.origin && (*s.header.origin == "subagent" || *s.header.origin == "side")) continue;
    auto events = sessions->readKnownSessionEvents(s.header.id);
    std::unordered_set<uint64_t> active_seqs;
    for (const auto& node : agent::buildSurfaceNodes(events)) active_seqs.insert(node.seq);
    std::string snippet;
    for (const auto& ev : events) {
      if ((ev.type != "user/message" && ev.type != "assistant/message") || !active_seqs.contains(ev.seq)) continue;
      const std::string text = messageContentText(ev);
      if (text.empty() || !containsFolded(text, qfolded)) continue;
      snippet = centeredSnippet(text, qfolded);
      if (snippet.empty()) snippet = utf::capUtf8CodePoints(joinWhitespace(text), kSessionSnippetCodePoints);
      break;
    }
    if (snippet.empty()) continue;
    if (items.size() >= kSessionSearchLimit) {
      has_more = true;
      break;
    }
    items.push_back({{"sessionId", s.header.id}, {"snippet", snippet}});
  }
  return {{"items", std::move(items)}, {"hasMore", has_more}};
}

}  // namespace dsh::plugin::host_query
