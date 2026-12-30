#include "plugin/services/host_query_service.h"

#include "agent/agent_loop.h"
#include "agent/exec_host_policy.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/ssh_host_store.h"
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

namespace detail {

bool containsNul(std::string_view s) noexcept { return s.find('\0') != std::string_view::npos; }

namespace {

bool isLocalAbsoluteRequest(std::string_view raw) {
  if (raw.empty() || containsNul(raw)) return false;
  if (raw.front() == '/') return true;
  if (raw.size() >= 2 && raw[0] == '\\' && raw[1] == '\\') return true;
  return raw.size() >= 3 && std::isalpha(static_cast<unsigned char>(raw[0])) && raw[1] == ':' &&
         (raw[2] == '/' || raw[2] == '\\');
}

// 把已校验的本地绝对路径转成 fs::path；Windows 下 /foo 这类仅带根目录的写法补成当前盘符绝对路径。
fs::path localAbsolutePath(std::string_view raw) {
  fs::path input = pathFromUtf8(raw);
  if (!input.is_absolute()) {
    std::error_code ec;
    fs::path abs = fs::absolute(input, ec);
    if (!ec) return abs.lexically_normal();
  }
  return input;
}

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

fs::path canonicalOrNormalized(const fs::path& p) {
  std::error_code ec;
  fs::path c = fs::weakly_canonical(p, ec);
  if (!ec) return c;
  ec.clear();
  c = fs::absolute(p, ec);
  return ec ? p.lexically_normal() : c.lexically_normal();
}

}  // namespace

std::optional<WorkspaceBinding> resolveWorkspaceBinding(const WorkspaceFilesContext& ctx,
                                                        const std::string& session_id) {
  if (!ctx.sessions) throw JsonRpcErrorException(-32001, "SessionManager unavailable");

  auto verifyRemote = [&](WorkspaceBinding binding) -> WorkspaceBinding {
    if (!ctx.ssh_hosts || !ctx.ssh_pool || !ctx.ssh_hosts->findById(binding.host_id).has_value()) {
      fail("workspace-file/host-unavailable",
           "Execution host \"" + binding.host_id + "\" is unavailable: host is not registered",
           {{"host", binding.host_id}});
    }
    return binding;
  };

  if (auto live = ctx.sessions->findLiveSession(session_id); live) {
    const agent::AgentOptions opts = live->options();
    const auto events = live->eventsSnapshot();
    // 以会话选中的执行主机为准（含 change_host 记录到 workspace-root/change.host 的选择，此时 header/workspace_root 仍为本地目录）。
    if (auto selected = agent::exec_host_policy::selectedHostFromEvents(events, opts.workspace_root);
        selected.has_value()) {
      std::string host_root = selected->second;
      if (host_root.empty() && opts.world && opts.world->isRemote() &&
          opts.world->executionHostId() == selected->first) {
        host_root = opts.world->executionHostRoot();
      }
      if (host_root.empty()) {
        fail("workspace-file/host-unavailable", "Session execution host could not be verified");
      }
      return verifyRemote(WorkspaceBinding{true, selected->first, std::move(host_root)});
    }
    std::string local_root = agent::exec_host_policy::lastLocalWorkspaceCwd(events, opts.workspace_root);
    if (local_root.empty() && opts.workspace_root.empty() && opts.world && !opts.world->isRemote()) {
      local_root = opts.world->workspaceRoot();
    }
    if (!local_root.empty() && !local_root.starts_with("ssh://")) {
      return WorkspaceBinding{false, {}, std::move(local_root)};
    }
    fail("workspace-file/host-unavailable", "Session local workspace root could not be verified");
  }

  const auto header = ctx.sessions->findKnownHeader(session_id);
  if (!header) return std::nullopt;
  if (!header->cwd || header->cwd->empty()) {
    fail("workspace-file/host-unavailable", "Session execution host could not be verified");
  }
  const std::string& persisted_cwd = *header->cwd;
  if (persisted_cwd.starts_with("ssh://")) {
    // 冷 SSH 会话没有活动的执行世界可验证当前绑定，按 fail-closed 拒绝。
    fail("workspace-file/host-unavailable", "Session execution host could not be verified");
  }

  // 冷本地会话读取整段日志确认最后一次 workspace-root/change 仍指向本地；失败或最后为主机事件则拒绝。
  auto events = ctx.sessions->readKnownSessionEventsChecked(session_id);
  if (!events) fail("workspace-file/host-unavailable", "Session execution host could not be verified");
  std::string root = persisted_cwd;
  bool last_host_remote = false;
  for (const auto& ev : events.value()) {
    if (ev.type != "workspace-root/change" || !ev.data.is_object()) continue;
    last_host_remote = ev.data.contains("host") && ev.data["host"].is_object();
    if (ev.data.contains("cwd") && ev.data["cwd"].is_string() &&
        !ev.data["cwd"].get_ref<const std::string&>().empty()) {
      root = ev.data["cwd"].get<std::string>();
    }
  }
  if (last_host_remote || root.starts_with("ssh://")) {
    fail("workspace-file/host-unavailable", "Session execution host could not be verified");
  }
  return WorkspaceBinding{false, {}, root};
}

WorkspaceLocation parseWorkspaceLocation(const nlohmann::json& params) {
  if (!params.contains("location") || !params["location"].is_object()) {
    fail("gateway/bad-request", "location must be an object");
  }
  const nlohmann::json& loc = params["location"];
  if (!loc.contains("path") || !loc["path"].is_string()) {
    fail("gateway/bad-request", "location.path must be a string");
  }
  WorkspaceLocation out;
  out.path = loc["path"].get<std::string>();
  if (loc.contains("hostId")) {
    if (!loc["hostId"].is_string()) {
      fail("gateway/bad-request", "hostId must be a non-empty string when provided");
    }
    std::string hid = loc["hostId"].get<std::string>();
    if (hid.empty() || containsNul(hid)) {
      fail("gateway/bad-request", "hostId must be a non-empty string when provided");
    }
    out.host_id = std::move(hid);
  }
  return out;
}

void authorizeLocationHost(const WorkspaceBinding& binding, const std::optional<std::string>& host_id) {
  if (!host_id.has_value()) {
    if (!binding.remote) return;
    fail("workspace-file/host-not-authorized", "Local host is not authorized for this Session");
  }
  if (binding.remote && binding.host_id == *host_id) return;
  fail("workspace-file/host-not-authorized",
       "Execution host \"" + *host_id + "\" is not authorized for this Session", {{"host", *host_id}});
}

void assertAbsoluteRequestPath(const WorkspaceBinding& binding, std::string_view path, const char* path_field) {
  bool ok = false;
  if (binding.remote) {
    // SSH 绑定的路径语法是纯 POSIX：只接受 '/' 开头，Windows 盘符/UNC/反斜杠相对写法均拒绝。
    ok = !path.empty() && path.front() == '/' && !containsNul(path);
  } else {
    ok = isLocalAbsoluteRequest(path);
  }
  if (!ok) fail("gateway/bad-request", std::string(path_field) + " must be an absolute path");
}

LocalDirectoryAuth authorizeLocalDirectory(const WorkspaceBinding& binding, const std::string& raw_path) {
  const fs::path input = localAbsolutePath(raw_path);
  const fs::path root_input = localAbsolutePath(binding.root);
  const fs::path root_c = canonicalOrNormalized(root_input);
  const fs::path target_c = canonicalOrNormalized(input);
  LocalDirectoryAuth out;
  out.target = target_c;
  if (relativeWithinRoot(root_c, target_c, out.workspace_path)) return out;
  fail("workspace-file/outside-workspace", "\"" + raw_path + "\" is outside the workspace", {{"path", raw_path}});
}

}  // namespace detail

namespace {

using proto::rpc::JsonRpcErrorException;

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
  if (ec || !fs::exists(st)) fail("workspace-file/not-found", "no entry exists at path: " + pathToUtf8(target));
  nlohmann::json out = {{"absolutePath", pathToUtf8(target)}, {"version", versionToken(target)}};
  if (fs::is_regular_file(st)) {
    const auto sz = fs::file_size(target, ec);
    if (!ec) out["bytes"] = sz;
  }
  return out;
}

// rc.1 locateFile：lstat 拒绝对不存在/非普通文件（含末端符号链接），再解析规范目标并复核常规文件。
struct LocalLocatedFile {
  fs::path canonical;
};

LocalLocatedFile locateLocalFile(const std::string& raw, const std::string& data_path) {
  const fs::path input = localAbsolutePath(raw);
  std::error_code ec;
  const fs::file_status st = fs::status(input, ec);
  if (ec || !fs::exists(st)) {
    fail("workspace-file/not-found", "no entry at \"" + raw + "\"", {{"path", data_path}});
  }
  if (!fs::is_regular_file(st)) {
    const char* kind = statusKind(st);
    fail("workspace-file/not-regular-file", "\"" + raw + "\" is a " + kind, {{"path", data_path}, {"kind", kind}});
  }
  fs::path canon = fs::canonical(input, ec);
  if (ec) fail("workspace-file/not-found", "no entry at \"" + raw + "\"", {{"path", data_path}});
  return {canon};
}

nlohmann::json actionListLocal(const LocalDirectoryAuth& auth, const std::string& raw) {
  const fs::path input = localAbsolutePath(raw);
  std::error_code ec;
  const fs::file_status st = fs::status(input, ec);
  if (ec || !fs::exists(st)) {
    fail("workspace-file/not-found", "no entry at \"" + raw + "\"", {{"path", raw}});
  }
  if (!fs::is_directory(st)) {
    const char* kind = statusKind(st);
    fail("workspace-file/not-directory", "\"" + raw + "\" is a " + kind, {{"path", raw}, {"kind", kind}});
  }
  struct Entry {
    std::string name;
    std::string type;
    std::optional<uint64_t> size;
  };
  std::vector<Entry> entries;
  bool truncated = false;
  fs::directory_iterator it(auth.target, fs::directory_options::skip_permission_denied, ec);
  if (ec) fail("workspace-file/not-found", "cannot list directory: " + raw, {{"path", raw}});
  for (const auto& de : it) {
    std::error_code sec;
    const fs::file_status est = fs::status(de.path(), sec);
    std::string type = (sec || !fs::exists(est)) ? "other" : std::string(statusKind(est));
    Entry item{pathToUtf8(de.path().filename()), std::move(type), std::nullopt};
    if (item.type == "file") {
      const auto sz = fs::file_size(de.path(), sec);
      if (!sec) item.size = sz;
    }
    entries.push_back(std::move(item));
  }
  // 先按名字排序再截前 maxEntries 条（截断集是字典序前缀）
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
  return {{"path", auth.workspace_path}, {"entries", std::move(arr)}, {"truncated", truncated}};
}

// 按行范围流式读取，只有当前页参与 2 MiB 上限与 UTF-8/NUL 校验；不再对整个文件设 32 MiB 上限。
nlohmann::json actionReadLocal(const WorkspaceLocation& location, const nlohmann::json& params) {
  const std::string& raw = location.path;
  LocalLocatedFile file = locateLocalFile(raw, raw);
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
  nlohmann::json out = statJson(file.canonical);
  out["offset"] = offset;
  std::ifstream in(compat::toNativeLongPath(file.canonical), std::ios::binary);
  if (!in.is_open()) fail("workspace-file/not-found", "cannot open file: " + raw, {{"path", raw}});

  std::vector<std::string> lines;
  size_t page_bytes = 0;
  bool eof = false;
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
    const int peek = in.peek();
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

// workspaceFiles.readBytes：二进制不拒绝，data 在 JSON 线上为 base64，由 JS 封装解码为 Uint8Array。
nlohmann::json actionReadBytesLocal(const WorkspaceLocation& location, const nlohmann::json& params) {
  const std::string& raw = location.path;
  fs::path target;
  if (params.contains("baseFile") && !params["baseFile"].is_null()) {
    const std::string base = params["baseFile"].get<std::string>();
    LocalLocatedFile base_file = locateLocalFile(base, base);
    std::string normalized = raw;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    const fs::path resolved = (base_file.canonical.parent_path() / pathFromUtf8(normalized)).lexically_normal();
    const std::string resolved_u8 = pathToUtf8(resolved);
    LocalLocatedFile target_file = locateLocalFile(resolved_u8, resolved_u8);
    target = target_file.canonical;
  } else {
    LocalLocatedFile target_file = locateLocalFile(raw, raw);
    target = target_file.canonical;
  }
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

  const ByteWindow window = parseByteWindow(params, raw);
  uint64_t offset = 0;
  uint64_t length = size;
  if (window.ranged) {
    offset = window.offset;
    length = window.length;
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
  out["eof"] = window.ranged ? (offset + static_cast<uint64_t>(data.size()) >= size) : true;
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

namespace detail {

ByteWindow parseByteWindow(const nlohmann::json& params, const std::string& path_label) {
  ByteWindow window;
  if (!params.contains("range") || params["range"].is_null()) return window;
  window.ranged = true;
  if (!params["range"].is_object()) fail("gateway/bad-request", "range must be an object");
  const nlohmann::json& range = params["range"];
  if (range.contains("offset") && !range["offset"].is_null()) {
    if (!readSafeInteger(range["offset"], window.offset)) {
      fail("gateway/bad-request", "offset must be a safe integer of at least 0");
    }
  }
  window.length = kMaxReadBytes;
  if (range.contains("length") && !range["length"].is_null()) {
    if (!readSafeInteger(range["length"], window.length) || window.length < 1) {
      fail("gateway/bad-request", "length must be a safe integer of at least 1");
    }
  }
  if (window.length > kMaxReadBytes) {
    fail("workspace-file/too-large", "requested byte window exceeds the 2 MiB byte cap: " + path_label,
         {{"path", path_label}, {"limit", kMaxReadBytes}});
  }
  if (window.offset > kMaxSafeInteger - window.length) {
    fail("gateway/bad-request", "offset plus length must stay a safe integer");
  }
  return window;
}

}  // namespace detail

nlohmann::json workspaceFiles(const WorkspaceFilesContext& ctx,
                              std::string_view action,
                              const nlohmann::json& params) {
  if (!params.is_object()) throw JsonRpcErrorException::invalidParams("params must be an object");
  const std::string sid = params.contains("sessionId") && params["sessionId"].is_string()
                              ? params["sessionId"].get<std::string>()
                              : std::string();
  if (sid.empty()) throw JsonRpcErrorException::invalidParams("sessionId is required");
  if (action == "scopeOf" || action == "scope_of") {
    auto binding = resolveWorkspaceBinding(ctx, sid);
    if (!binding) return nullptr;
    nlohmann::json host = binding->remote
                              ? nlohmann::json{{"kind", "exec-host"}, {"id", binding->host_id}}
                              : nlohmann::json{{"kind", "local"}};
    nlohmann::json roots = nlohmann::json::array();
    roots.push_back({{"host", std::move(host)}, {"rootDir", binding->root}});
    return {{"sessionId", sid}, {"roots", std::move(roots)}};
  }
  if (action == "changes" || action == "watch") {
    auto binding = resolveWorkspaceBinding(ctx, sid);
    if (!binding) fail("workspace-file/not-found", "session not found: " + sid, {{"sessionId", sid}});
    WorkspaceLocation location = parseWorkspaceLocation(params);
    // 先校验主机授权与绝对路径：未授权 hostId 报 host-not-authorized、相对路径报 bad-request、冷未验证报 host-unavailable。
    authorizeLocationHost(*binding, location.host_id);
    assertAbsoluteRequestPath(*binding, location.path, "path");
    if (!binding->remote) {
      throw JsonRpcErrorException::methodNotFound("Unsupported workspaceFiles method: " + std::string(action));
    }
    return workspaceFilesRemote(ctx, *binding, "watch", location, params);
  }
  if (action != "list" && action != "stat" && action != "read" && action != "readBytes" &&
      action != "read_bytes" && action != "search") {
    throw JsonRpcErrorException::methodNotFound("Unsupported workspaceFiles method: " + std::string(action));
  }
  auto binding = resolveWorkspaceBinding(ctx, sid);
  if (!binding) fail("workspace-file/not-found", "session not found: " + sid, {{"sessionId", sid}});
  WorkspaceLocation location = parseWorkspaceLocation(params);
  authorizeLocationHost(*binding, location.host_id);

  if (action == "list" || action == "search") {
    assertAbsoluteRequestPath(*binding, location.path, "path");
    if (binding->remote) return workspaceFilesRemote(ctx, *binding, action, location, params);
    const LocalDirectoryAuth auth = authorizeLocalDirectory(*binding, location.path);
    if (action == "list") return actionListLocal(auth, location.path);
    return actionSearchLocal(auth.target, location.path, params);
  }

  if (action == "readBytes" || action == "read_bytes") {
    const bool has_base = params.contains("baseFile") && !params["baseFile"].is_null();
    if (has_base) {
      if (!params["baseFile"].is_string()) fail("gateway/bad-request", "baseFile must be a string");
      assertAbsoluteRequestPath(*binding, params["baseFile"].get<std::string>(), "baseFile");
      if (!isRelativeTargetPath(location.path)) {
        fail("gateway/bad-request", "path must be relative when baseFile is provided");
      }
    } else {
      assertAbsoluteRequestPath(*binding, location.path, "path");
    }
    if (binding->remote) return workspaceFilesRemote(ctx, *binding, "readBytes", location, params);
    return actionReadBytesLocal(location, params);
  }

  assertAbsoluteRequestPath(*binding, location.path, "path");
  if (binding->remote) return workspaceFilesRemote(ctx, *binding, action, location, params);
  if (action == "stat") {
    const LocalLocatedFile file = locateLocalFile(location.path, location.path);
    return statJson(file.canonical);
  }
  return actionReadLocal(location, params);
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
    // list: 仅侧栏可见会话（cwd 存在，排除 subagent/side；rewind 保留）。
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
