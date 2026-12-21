#include "plugin/services/host_query_service.h"

#include "base/utf.h"
#include "proto/rpc/jsonrpc_peer.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

namespace dsh::plugin::host_query {

namespace {

namespace fs = std::filesystem;
using proto::rpc::JsonRpcErrorException;

constexpr int64_t kMaxFileBytes = 32LL * 1024LL * 1024LL;
constexpr int kMaxReadLines = 5000;
constexpr size_t kMaxSearchResults = 512;
constexpr size_t kSessionSearchLimit = 20;
constexpr size_t kSessionSnippetCodePoints = 240;

[[noreturn]] void fail(const char* slug, const std::string& detail, nlohmann::json data = nlohmann::json::object()) {
  if (!data.is_object()) data = nlohmann::json::object();
  data["code"] = slug;
  throw JsonRpcErrorException(-32002, std::string(slug) + ": " + detail, std::move(data));
}

std::string trimAscii(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

bool containsCaseInsensitive(std::string_view hay, const std::string& needle_lower) {
  if (needle_lower.empty()) return true;
  if (hay.size() < needle_lower.size()) return false;
  for (size_t i = 0; i + needle_lower.size() <= hay.size(); ++i) {
    size_t k = 0;
    while (k < needle_lower.size() &&
           static_cast<char>(std::tolower(static_cast<unsigned char>(hay[i + k]))) == needle_lower[k]) {
      ++k;
    }
    if (k == needle_lower.size()) return true;
  }
  return false;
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

fs::path pathFromUtf8(std::string_view s) { return fs::path(utf::utf8ToWide(s)); }
std::string pathToUtf8(const fs::path& p) { return utf::wideToUtf8(p.wstring()); }
std::string relativePosix(const fs::path& p) {
  std::string out = utf::wideToUtf8(p.generic_wstring());
  std::replace(out.begin(), out.end(), '\\', '/');
  return out;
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

std::string normalizeRoot(const fs::path& root) {
  std::error_code ec;
  fs::path canon = fs::weakly_canonical(root, ec);
  return pathToUtf8(ec ? root.lexically_normal() : canon);
}

// 解析会话工作区内的路径；绝对路径也接受，但结果必须仍位于工作区根内。
fs::path resolveInRoot(const fs::path& root, const std::string& raw, std::string& rel_out) {
  fs::path input = raw.empty() ? fs::path() : pathFromUtf8(raw);
  fs::path target = input.is_absolute() ? input : (root / input);
  std::error_code ec;
  fs::path root_c = fs::weakly_canonical(root, ec);
  if (ec) root_c = root.lexically_normal();
  ec.clear();
  fs::path target_c = fs::weakly_canonical(target, ec);
  if (ec) target_c = target.lexically_normal();
  ec.clear();
  fs::path rel = fs::relative(target_c, root_c, ec);
  if (ec || rel.empty() || rel.native().starts_with(L"..")) {
    if (rel.native() == L".." || rel.native().starts_with(L"..\\") || rel.native().starts_with(L"../")) {
      fail("workspace-file/outside-workspace", "path is outside the session workspace: " + raw, {{"path", raw}});
    }
  }
  if (!ec && (rel.native() == L".." || rel.native().starts_with(L"..\\") || rel.native().starts_with(L"../"))) {
    fail("workspace-file/outside-workspace", "path is outside the session workspace: " + raw, {{"path", raw}});
  }
  rel_out = rel.empty() ? std::string() : relativePosix(rel);
  return target_c;
}

const char* statusKind(const fs::file_status& st) {
  if (fs::is_directory(st)) return "directory";
  if (fs::is_regular_file(st)) return "file";
  return "other";
}

std::string versionToken(const fs::path& p) {
  std::error_code ec;
  const auto sz = fs::file_size(p, ec);
  const auto t = fs::last_write_time(p, ec);
  return std::to_string(t.time_since_epoch().count()) + ":" + std::to_string(ec ? 0 : sz);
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
  if (!params.contains("path") || !params["path"].is_string()) {
    throw JsonRpcErrorException::invalidParams("path is required");
  }
  const std::string raw = params["path"].get<std::string>();
  std::string rel;
  fs::path target = resolveInRoot(scope.root, raw, rel);
  std::error_code ec;
  if (!fs::exists(target, ec)) fail("workspace-file/not-found", "no entry exists at path: " + raw, {{"path", raw}});
  return statJson(target);
}

nlohmann::json actionList(const SessionRoot& scope, const nlohmann::json& params) {
  const std::string raw = params.contains("path") && params["path"].is_string() ? params["path"].get<std::string>() : std::string();
  std::string rel;
  fs::path target = resolveInRoot(scope.root, raw, rel);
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
    if (entries.size() >= 2000) {
      truncated = true;
      break;
    }
    std::error_code sec;
    const fs::file_status est = fs::status(de.path(), sec);
    Entry item{pathToUtf8(de.path().filename()), statusKind(est), std::nullopt};
    if (fs::is_regular_file(est)) {
      const auto sz = fs::file_size(de.path(), sec);
      if (!sec) item.size = sz;
    }
    entries.push_back(std::move(item));
  }
  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.name < b.name; });
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& e : entries) {
    nlohmann::json j = {{"name", e.name}, {"type", e.type}};
    if (e.size) j["size"] = *e.size;
    arr.push_back(std::move(j));
  }
  return {{"path", rel}, {"entries", std::move(arr)}, {"truncated", truncated}};
}

nlohmann::json actionRead(const SessionRoot& scope, const nlohmann::json& params) {
  if (!params.contains("path") || !params["path"].is_string()) {
    throw JsonRpcErrorException::invalidParams("path is required");
  }
  const std::string raw = params["path"].get<std::string>();
  std::string rel;
  fs::path target = resolveInRoot(scope.root, raw, rel);
  std::error_code ec;
  const fs::file_status st = fs::status(target, ec);
  if (ec || !fs::exists(st)) fail("workspace-file/not-found", "no entry exists at path: " + raw, {{"path", raw}});
  if (!fs::is_regular_file(st)) {
    fail("workspace-file/not-regular-file", "path is not a regular file: " + raw,
         {{"path", raw}, {"kind", statusKind(st)}});
  }
  const auto file_size = fs::file_size(target, ec);
  if (ec || file_size > static_cast<uintmax_t>(kMaxFileBytes)) {
    fail("workspace-file/too-large", "file exceeds the 32 MiB read cap: " + raw,
         {{"path", raw}, {"limit", kMaxFileBytes}});
  }
  std::ifstream in(target, std::ios::binary);
  if (!in.is_open()) fail("workspace-file/not-found", "cannot open file: " + raw, {{"path", raw}});
  std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (content.find('\0') != std::string::npos || !utf::isValidUtf8(content)) {
    fail("workspace-file/not-text", "file is not valid UTF-8 text: " + raw, {{"path", raw}});
  }
  std::vector<std::string> lines;
  if (!content.empty()) {
    size_t start = 0;
    while (start < content.size()) {
      size_t nl = content.find('\n', start);
      if (nl == std::string::npos) {
        lines.push_back(content.substr(start));
        break;
      }
      lines.push_back(content.substr(start, nl - start));
      start = nl + 1;
    }
  }
  int offset = 1;
  if (params.contains("offset") && !params["offset"].is_null()) {
    if (!params["offset"].is_number_integer() || params["offset"].get<int64_t>() < 1) {
      throw JsonRpcErrorException::invalidParams("offset must be a positive integer");
    }
    offset = static_cast<int>(std::min<int64_t>(params["offset"].get<int64_t>(), 1'000'000'000LL));
  }
  int limit = kMaxReadLines;
  if (params.contains("limit") && !params["limit"].is_null()) {
    if (!params["limit"].is_number_integer() || params["limit"].get<int64_t>() < 1 ||
        params["limit"].get<int64_t>() > kMaxReadLines) {
      throw JsonRpcErrorException::invalidParams("limit must be an integer in 1..5000");
    }
    limit = static_cast<int>(params["limit"].get<int64_t>());
  }
  const size_t begin = static_cast<size_t>(offset - 1);
  nlohmann::json out = statJson(target);
  out["offset"] = offset;
  if (begin >= lines.size()) {
    out["text"] = "";
    out["lines"] = 0;
    out["eof"] = true;
    return out;
  }
  const size_t end = std::min(lines.size(), begin + static_cast<size_t>(limit));
  std::string text;
  for (size_t i = begin; i < end; ++i) {
    if (i > begin) text.push_back('\n');
    text += lines[i];
  }
  out["text"] = std::move(text);
  out["lines"] = end - begin;
  out["eof"] = end >= lines.size();
  return out;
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

nlohmann::json actionSearch(const SessionRoot& scope, const nlohmann::json& params) {
  const std::string query = trimAscii(params.contains("query") && params["query"].is_string()
                                           ? params["query"].get<std::string>()
                                           : std::string());
  if (query.empty()) throw JsonRpcErrorException::invalidParams("workspace search query must not be empty");
  const std::string qlower = toLowerAscii(query);
  const bool by_path = query.find('/') != std::string::npos;
  bool include_hidden = params.value("includeHidden", false);
  std::vector<std::string> excluded_paths;
  if (params.contains("excludedPaths") && params["excludedPaths"].is_array()) {
    for (const auto& e : params["excludedPaths"]) {
      if (e.is_string()) excluded_paths.push_back(e.get<std::string>());
    }
  }
  struct Match {
    std::string path;
    std::string type;
  };
  std::set<std::string> hit_paths;
  std::vector<Match> matches;
  std::error_code ec;
  fs::recursive_directory_iterator it(scope.root, fs::directory_options::skip_permission_denied, ec);
  fs::recursive_directory_iterator end;
  for (; !ec && it != end; it.increment(ec)) {
    const fs::directory_entry& de = *it;
    const std::string name = pathToUtf8(de.path().filename());
    const fs::path rel_path = fs::relative(de.path(), scope.root, ec);
    const std::string rel = relativePosix(rel_path);
    if (name == ".git") {
      if (de.is_directory(ec)) it.disable_recursion_pending();
      continue;
    }
    if (!include_hidden && !name.empty() && name.front() == '.') {
      if (de.is_directory(ec)) it.disable_recursion_pending();
      continue;
    }
    if (excluded(excluded_paths, rel, name)) {
      if (de.is_directory(ec)) it.disable_recursion_pending();
      continue;
    }
    const bool match = by_path ? containsCaseInsensitive(rel, qlower) : containsCaseInsensitive(name, qlower);
    if (!match) continue;
    std::error_code sec;
    const fs::file_status st = de.status(sec);
    const char* type = statusKind(st);
    if (!hit_paths.insert(rel).second) continue;
    matches.push_back({rel, type});
    if (matches.size() > kMaxSearchResults) break;
  }
  // 为命中的文件补充推断祖先目录（rc.4 的 matches 同时含文件与祖先目录）。
  for (size_t i = 0; i < matches.size(); ++i) {
    fs::path p(matches[i].path);
    p = p.parent_path();
    while (!p.empty()) {
      const std::string ps = relativePosix(p);
      if (hit_paths.insert(ps).second) matches.push_back({ps, "directory"});
      p = p.parent_path();
    }
  }
  const bool truncated = matches.size() > kMaxSearchResults;
  if (truncated) matches.resize(kMaxSearchResults);
  std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
    const auto da = std::count(a.path.begin(), a.path.end(), '/');
    const auto db = std::count(b.path.begin(), b.path.end(), '/');
    if (da != db) return da < db;
    return a.path < b.path;
  });
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& m : matches) arr.push_back({{"path", m.path}, {"type", m.type}});
  return {{"matches", std::move(arr)}, {"truncated", truncated}, {"incomplete", false}};
}

void collectStrings(const nlohmann::json& v, std::vector<std::string>& out) {
  if (v.is_string()) {
    if (out.size() < 16384) out.push_back(v.get<std::string>());
  } else if (v.is_object()) {
    for (auto it = v.begin(); it != v.end(); ++it) collectStrings(it.value(), out);
  } else if (v.is_array()) {
    for (const auto& e : v) collectStrings(e, out);
  }
}

bool findSnippet(const nlohmann::json& data, const std::string& qlower, std::string& snippet) {
  std::vector<std::string> strings;
  collectStrings(data, strings);
  for (const auto& s : strings) {
    if (!containsCaseInsensitive(s, qlower)) continue;
    snippet = utf::capUtf8CodePoints(joinWhitespace(s), kSessionSnippetCodePoints);
    return true;
  }
  return false;
}

}  // namespace

nlohmann::json workspaceFiles(const std::shared_ptr<agent::SessionManager>& sessions,
                              std::string_view action,
                              const nlohmann::json& params) {
  if (!params.is_object()) throw JsonRpcErrorException::invalidParams("params must be an object");
  const SessionRoot scope = sessionRoot(sessions, params);
  if (action == "scopeOf" || action == "scope_of") return actionScope(scope);
  if (action == "list") return actionList(scope, params);
  if (action == "stat") return actionStat(scope, params);
  if (action == "read") return actionRead(scope, params);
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
  if (raw.find('\0') != std::string::npos) throw JsonRpcErrorException::invalidParams("query must not contain NUL");
  const std::string query = trimAscii(raw);
  if (query.empty()) throw JsonRpcErrorException::invalidParams("session search query must not be empty");
  if (query.size() > 500) throw JsonRpcErrorException::invalidParams("session search query must contain at most 500 UTF-16 code units");
  if (!sessions) throw JsonRpcErrorException(-32001, "SessionManager unavailable");
  const std::string qlower = toLowerAscii(query);
  auto summaries = sessions->refreshSummaries();
  if (!summaries) throw JsonRpcErrorException(-32002, "session search failed: " + summaries.error().message);
  nlohmann::json items = nlohmann::json::array();
  bool has_more = false;
  for (const auto& s : summaries.value()) {
    std::string snippet;
    auto events = sessions->readKnownSessionEvents(s.header.id);
    for (const auto& ev : events) {
      if (findSnippet(ev.data, qlower, snippet)) break;
    }
    if (snippet.empty()) {
      // 标题也参与匹配，便于仅凭会话主题定位历史记录。
      if (containsCaseInsensitive(s.title, qlower)) snippet = utf::capUtf8CodePoints(joinWhitespace(s.title), kSessionSnippetCodePoints);
      else continue;
    }
    if (items.size() >= kSessionSearchLimit) {
      has_more = true;
      break;
    }
    items.push_back({{"sessionId", s.header.id}, {"snippet", snippet}});
  }
  return {{"items", std::move(items)}, {"hasMore", has_more}};
}

}  // namespace dsh::plugin::host_query
