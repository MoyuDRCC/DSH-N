#include "plugin/services/host_query_service.h"

#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "proto/rpc/jsonrpc_peer.h"
#include "plugin/services/host_query_internal.h"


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
using namespace detail;


namespace {

namespace fs = std::filesystem;
using proto::rpc::JsonRpcErrorException;

constexpr int kMaxReadLines = 5000;
constexpr size_t kMaxReadPageBytes = 2u * 1024u * 1024u;
// readBytes 的窗口与整文件上限对齐 rc.4 默认配置（maxBytes / maxFileBytes）。
constexpr size_t kMaxReadBytes = 2u * 1024u * 1024u;
constexpr size_t kMaxReadFileBytes = 32u * 1024u * 1024u;
constexpr uint64_t kMaxSafeInteger = 9007199254740991ull;
constexpr size_t kMaxListEntries = 2000;


// ---- Unicode 空白与大小写（对齐 JS String.prototype.trim / toLowerCase 的常用语义） ----


// ---- 路径与工作区边界（逐分量前缀比较，跨盘符/UNC 不会因 fs::relative 返回空而误判） ----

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
