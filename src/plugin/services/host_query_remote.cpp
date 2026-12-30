#include "plugin/services/host_query_service.h"

#include "agent/agent_loop.h"
#include "agent/managed_process.h"
#include "base/crypto.h"
#include "base/utf.h"
#include "exec/ssh/ssh_config.h"
#include "exec/ssh/ssh_session_pool.h"
#include "exec/ssh/ssh_world.h"
#include "plugin/services/host_query_internal.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace dsh::plugin::host_query {
using namespace detail;

namespace {

using exec::ssh::SshHostConnection;
using exec::ssh::SshRemoteStat;

constexpr std::string_view kVcsNames[] = {".git", ".svn", ".hg", ".bzr", ".jj", ".sl"};

[[noreturn]] void remoteUnavailable(const WorkspaceBinding& binding, std::string_view detail_message) {
  fail("workspace-file/host-unavailable",
       "Execution host \"" + binding.host_id + "\" is unavailable: " + std::string(detail_message),
       {{"host", binding.host_id}});
}

std::shared_ptr<SshHostConnection> connectRemote(const WorkspaceFilesContext& ctx,
                                                 const WorkspaceBinding& binding) {
  exec::ssh::SshWorld world(ctx.ssh_pool, binding.host_id, binding.root,
                            agent::SandboxMode::DangerFullAccess, nullptr);
  auto conn = world.connectWorkspaceFiles();
  if (!conn) remoteUnavailable(binding, conn.error().message);
  return conn.value();
}

// 规范目标路径：realpath 成功取规范路径；尚不存在或悬空链接则取最近真实祖先规范路径 + 词法后缀。
std::string remoteCanonicalOrLexical(const std::shared_ptr<SshHostConnection>& conn, std::string_view raw) {
  const std::string norm = exec::ssh::normalizeRemotePosixPath(raw, "/");
  if (auto rp = conn->sftpRealpath(norm); rp) return rp.value();
  std::vector<std::string> suffix;
  std::string cur = norm;
  for (int depth = 0; depth < 128; ++depth) {
    const size_t slash = cur.rfind('/');
    const std::string leaf = (slash == std::string::npos) ? cur : cur.substr(slash + 1);
    if (!leaf.empty()) suffix.push_back(leaf);
    cur = (slash == 0 || slash == std::string::npos) ? "/" : cur.substr(0, slash);
    if (auto rp = conn->sftpRealpath(cur); rp) {
      std::string out = rp.value();
      for (auto it = suffix.rbegin(); it != suffix.rend(); ++it) {
        if (out != "/") out.push_back('/');
        out.append(*it);
      }
      return out;
    }
    if (cur == "/") break;
  }
  return norm;
}

std::optional<std::string> remoteRelativeUnder(std::string_view root, std::string_view target) {
  if (root == "/") {
    if (target.empty() || target.front() != '/') return std::nullopt;
    return std::string(target.substr(1));
  }
  if (target == root) return std::string{};
  if (target.size() > root.size() && target.starts_with(root) && target[root.size()] == '/') {
    return std::string(target.substr(root.size() + 1));
  }
  return std::nullopt;
}

struct RemoteDirAuth {
  std::string canonical;
  std::string workspace_path;
};

RemoteDirAuth authorizeRemoteDirectory(const std::shared_ptr<SshHostConnection>& conn,
                                       const WorkspaceBinding& binding,
                                       const WorkspaceLocation& location) {
  const std::string root_norm = exec::ssh::normalizeRemotePosixPath(binding.root, "/");
  std::string root_canon = root_norm;
  if (auto rr = conn->sftpRealpath(root_norm); rr) root_canon = rr.value();
  const std::string target_canon = remoteCanonicalOrLexical(conn, location.path);
  if (auto rel = remoteRelativeUnder(root_canon, target_canon)) return {target_canon, *rel};
  fail("workspace-file/outside-workspace", "\"" + location.path + "\" is outside the workspace",
       {{"path", location.path}});
}

struct RemoteFile {
  std::string canonical;
  SshRemoteStat stat;
};

const char* remoteKind(const SshRemoteStat& st) {
  if (st.is_symlink) return "symlink";
  if (st.is_dir) return "directory";
  if (st.is_regular) return "file";
  return "other";
}

// rc.1 locateFile：lstat 拒绝末端符号链接/非普通文件，解析规范目标后以 follow stat 复核。
RemoteFile locateRemoteFile(const std::shared_ptr<SshHostConnection>& conn,
                            const WorkspaceBinding& binding,
                            const std::string& raw,
                            const std::string& data_path) {
  auto ls = conn->sftpStat(raw, false);
  if (!ls) remoteUnavailable(binding, ls.error().message);
  if (!ls->exists) fail("workspace-file/not-found", "no entry at \"" + raw + "\"", {{"path", data_path}});
  if (ls->is_symlink || !ls->is_regular) {
    const char* kind = remoteKind(*ls);
    fail("workspace-file/not-regular-file", "\"" + raw + "\" is a " + kind,
         {{"path", data_path}, {"kind", kind}});
  }
  auto canon = conn->sftpRealpath(raw);
  if (!canon) remoteUnavailable(binding, canon.error().message);
  auto st = conn->sftpStat(canon.value(), true);
  if (!st) remoteUnavailable(binding, st.error().message);
  if (!st->exists) fail("workspace-file/not-found", "no entry at \"" + raw + "\"", {{"path", data_path}});
  if (!st->is_regular) {
    const char* kind = remoteKind(*st);
    fail("workspace-file/not-regular-file", "\"" + raw + "\" is a " + kind,
         {{"path", data_path}, {"kind", kind}});
  }
  return {canon.value(), *st};
}

nlohmann::json remoteStatJson(const RemoteFile& file) {
  nlohmann::json out = {{"absolutePath", file.canonical},
                        {"version", std::to_string(file.stat.mtime_sec) + ":" +
                                        std::to_string(file.stat.size_bytes)}};
  out["bytes"] = file.stat.size_bytes;
  return out;
}

nlohmann::json remoteStat(const WorkspaceFilesContext& ctx, const WorkspaceBinding& binding,
                          const WorkspaceLocation& location) {
  auto conn = connectRemote(ctx, binding);
  const RemoteFile file = locateRemoteFile(conn, binding, location.path, location.path);
  return remoteStatJson(file);
}

nlohmann::json remoteRead(const WorkspaceFilesContext& ctx, const WorkspaceBinding& binding,
                          const WorkspaceLocation& location, const nlohmann::json& params) {
  auto conn = connectRemote(ctx, binding);
  const std::string& raw = location.path;
  const RemoteFile file = locateRemoteFile(conn, binding, raw, raw);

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

  struct PageState {
    int offset = 1;
    int limit = kMaxReadLines;
    int line_number = 1;
    std::string current;
    std::vector<std::string> lines;
    size_t page_bytes = 0;
    bool page_full = false;
    bool stopped_after_page = false;
    std::string fail_slug;
    std::string fail_detail;
    nlohmann::json fail_data;
  } state;
  state.offset = offset;
  state.limit = limit;

  auto markFail = [&](const char* slug, const std::string& detail, nlohmann::json data) -> Result<void> {
    state.fail_slug = slug;
    state.fail_detail = detail;
    state.fail_data = std::move(data);
    return Error::make(ErrorDomain::Cancelled, "SFTP_READ_STOP", "stop");
  };

  auto on_chunk = [&](std::span<const uint8_t> chunk) -> Result<void> {
    for (const uint8_t byte : chunk) {
      const char c = static_cast<char>(byte);
      if (state.page_full) {
        state.stopped_after_page = true;
        return Error::make(ErrorDomain::Cancelled, "SFTP_READ_STOP", "stop");
      }
      if (c == '\n') {
        if (state.line_number >= state.offset) {
          if (!state.lines.empty()) {
            ++state.page_bytes;
            if (state.page_bytes > kMaxReadPageBytes) {
              return markFail("workspace-file/too-large",
                              "requested page exceeds the 2 MiB byte cap: " + raw,
                              {{"path", raw}, {"limit", kMaxReadPageBytes}});
            }
          }
          state.lines.push_back(state.current);
          state.current.clear();
          if (static_cast<int>(state.lines.size()) >= state.limit) state.page_full = true;
        } else {
          state.current.clear();
        }
        ++state.line_number;
      } else if (state.line_number >= state.offset) {
        ++state.page_bytes;
        if (state.page_bytes > kMaxReadPageBytes) {
          return markFail("workspace-file/too-large", "requested page exceeds the 2 MiB byte cap: " + raw,
                          {{"path", raw}, {"limit", kMaxReadPageBytes}});
        }
        state.current.push_back(c);
      }
    }
    return {};
  };

  auto stream_res = conn->sftpDownloadStream(file.canonical, on_chunk, {});
  if (!stream_res) {
    if (!state.fail_slug.empty()) {
      fail(state.fail_slug.c_str(), state.fail_detail, state.fail_data);
    }
    if (stream_res.error().code != "SFTP_READ_STOP") {
      remoteUnavailable(binding, stream_res.error().message);
    }
  }
  // 页在最后一行换行符处结束且流恰好 EOF：无后续字节即 eof=true；否则已见后续字节 eof=false。
  const bool eof = !state.stopped_after_page;
  if (!state.page_full && !state.stopped_after_page && state.line_number >= state.offset &&
      !state.current.empty()) {
    if (!state.lines.empty()) {
      ++state.page_bytes;
      if (state.page_bytes > kMaxReadPageBytes) {
        fail("workspace-file/too-large", "requested page exceeds the 2 MiB byte cap: " + raw,
             {{"path", raw}, {"limit", kMaxReadPageBytes}});
      }
    }
    state.lines.push_back(state.current);
  }
  std::string text;
  for (size_t i = 0; i < state.lines.size(); ++i) {
    if (i > 0) text.push_back('\n');
    text += state.lines[i];
  }
  if (text.find('\0') != std::string::npos) {
    fail("workspace-file/not-text", "\"" + raw + "\" contains NUL bytes", {{"path", raw}});
  }
  if (!utf::isValidUtf8(text)) {
    fail("workspace-file/not-text", "\"" + raw + "\" is not UTF-8 text", {{"path", raw}});
  }
  nlohmann::json out = remoteStatJson(file);
  out["offset"] = offset;
  out["text"] = std::move(text);
  out["lines"] = state.lines.size();
  out["eof"] = eof;
  return out;
}

nlohmann::json remoteReadBytes(const WorkspaceFilesContext& ctx, const WorkspaceBinding& binding,
                               const WorkspaceLocation& location, const nlohmann::json& params) {
  auto conn = connectRemote(ctx, binding);
  const std::string& raw = location.path;
  RemoteFile file;
  if (params.contains("baseFile") && !params["baseFile"].is_null()) {
    const std::string base = params["baseFile"].get<std::string>();
    const RemoteFile base_file = locateRemoteFile(conn, binding, base, base);
    const size_t slash = base_file.canonical.rfind('/');
    const std::string dir = (slash == 0 || slash == std::string::npos) ? "/" : base_file.canonical.substr(0, slash);
    std::string normalized = raw;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    const std::string resolved = exec::ssh::normalizeRemotePosixPath(normalized, dir);
    file = locateRemoteFile(conn, binding, resolved, resolved);
  } else {
    file = locateRemoteFile(conn, binding, raw, raw);
  }

  const uint64_t size = file.stat.size_bytes;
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
  std::string data;
  if (count > 0) {
    auto bytes = conn->sftpReadRange(file.canonical, offset, count, {});
    if (!bytes) remoteUnavailable(binding, bytes.error().message);
    data = bytes.value();
  }
  nlohmann::json out = remoteStatJson(file);
  out["offset"] = offset;
  out["data"] = crypto::toBase64(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data.data()), data.size()));
  out["dataEncoding"] = "base64";
  out["eof"] = window.ranged ? (offset + static_cast<uint64_t>(data.size()) >= size) : true;
  return out;
}

nlohmann::json remoteList(const WorkspaceFilesContext& ctx, const WorkspaceBinding& binding,
                          const WorkspaceLocation& location) {
  auto conn = connectRemote(ctx, binding);
  const std::string& raw = location.path;
  const RemoteDirAuth auth = authorizeRemoteDirectory(conn, binding, location);

  auto ls = conn->sftpStat(raw, false);
  if (!ls) remoteUnavailable(binding, ls.error().message);
  if (!ls->exists) fail("workspace-file/not-found", "no entry at \"" + raw + "\"", {{"path", raw}});
  if (!ls->is_dir && !ls->is_symlink) {
    const char* kind = remoteKind(*ls);
    fail("workspace-file/not-directory", "\"" + raw + "\" is a " + kind, {{"path", raw}, {"kind", kind}});
  }
  if (ls->is_symlink) {
    auto followed = conn->sftpStat(raw, true);
    if (!followed) remoteUnavailable(binding, followed.error().message);
    if (!followed->exists || !followed->is_dir) {
      fail("workspace-file/not-directory", "\"" + raw + "\" does not resolve to a directory",
           {{"path", raw}, {"kind", "symlink"}});
    }
  }
  auto listed = conn->sftpListDir(auth.canonical);
  if (!listed) remoteUnavailable(binding, listed.error().message);

  struct Entry {
    std::string name;
    std::string type;
    std::optional<uint64_t> size;
  };
  std::vector<Entry> entries;
  for (const auto& child : listed.value()) {
    Entry item;
    item.name = child.name;
    item.type = "other";
    auto lst = conn->sftpStat(child.path, false);
    if (!lst) remoteUnavailable(binding, lst.error().message);
    if (lst->exists) {
      const SshRemoteStat* target = nullptr;
      SshRemoteStat followed;
      if (lst->is_symlink) {
        auto st = conn->sftpStat(child.path, true);
        if (!st) remoteUnavailable(binding, st.error().message);
        if (st->exists) {
          followed = *st;
          target = &followed;
        }
      } else {
        followed = *lst;
        target = &followed;
      }
      if (target != nullptr) {
        if (target->is_dir) {
          item.type = "directory";
        } else if (target->is_regular) {
          item.type = "file";
          item.size = target->size_bytes;
        }
      }
    }
    entries.push_back(std::move(item));
  }
  std::sort(entries.begin(), entries.end(),
            [](const Entry& a, const Entry& b) { return a.name < b.name; });
  bool truncated = false;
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

std::string escapeGlobLiteral(std::string_view path) {
  std::string out;
  out.reserve(path.size() + 4);
  for (char c : path) {
    if (c == '\\' || c == '*' || c == '?' || c == '[' || c == ']' || c == '{' || c == '}' || c == '!') {
      out.push_back('\\');
    }
    out.push_back(c);
  }
  return out;
}

std::vector<std::string> remoteSearchArgv(const std::string& query, const std::vector<std::string>& excluded,
                                           bool include_hidden, bool respect_gitignore, bool sorted) {
  (void)query;
  std::vector<std::string> argv;
  // --no-config：远端 ripgrep 配置不得改变列举格式或引入预处理器。
  argv.push_back("--no-config");
  argv.push_back("--files");
  if (sorted) argv.push_back("--sort=path");
  argv.push_back("--null");
  argv.push_back("--path-separator=/");
  if (include_hidden) argv.push_back("--hidden");
  if (!respect_gitignore) argv.push_back("--no-ignore");
  auto exclusion = [&](std::string_view path) {
    std::string glob = "--glob=!";
    if (path.find('/') != std::string_view::npos) glob.push_back('/');
    glob += escapeGlobLiteral(path);
    argv.push_back(std::move(glob));
  };
  for (const auto name : kVcsNames) exclusion(name);
  for (const auto& e : excluded) exclusion(e);
  return argv;
}

struct SearchListing {
  int exit_code = -1;
  bool stopped = false;
  std::map<std::string, std::string> entries;
};

nlohmann::json remoteSearch(const WorkspaceFilesContext& ctx, const WorkspaceBinding& binding,
                            const WorkspaceLocation& location, const nlohmann::json& params) {
  const std::string query = trimJsWhitespace(params.contains("query") && params["query"].is_string()
                                                 ? params["query"].get<std::string>()
                                                 : std::string());
  if (query.empty()) fail("gateway/bad-request", "query must not be blank");
  const std::string needle = caseFoldUtf8(query);
  const bool by_path = query.find('/') != std::string::npos;
  const bool include_hidden = params.value("includeHidden", false);
  const bool respect_gitignore = params.value("respectGitignore", true);
  std::vector<std::string> excluded_paths;
  if (params.contains("excludedPaths") && params["excludedPaths"].is_array()) {
    for (const auto& e : params["excludedPaths"]) {
      if (e.is_string()) excluded_paths.push_back(e.get<std::string>());
    }
  }

  auto conn = connectRemote(ctx, binding);
  const RemoteDirAuth auth = authorizeRemoteDirectory(conn, binding, location);
  auto st = conn->sftpStat(auth.canonical, true);
  if (!st) remoteUnavailable(binding, st.error().message);
  if (!st->exists) fail("workspace-file/not-found", "no entry at \"" + location.path + "\"", {{"path", location.path}});
  if (!st->is_dir) {
    const char* kind = remoteKind(*st);
    fail("workspace-file/not-directory", "\"" + location.path + "\" is a " + kind,
         {{"path", location.path}, {"kind", kind}});
  }

  auto admit = [&](std::map<std::string, std::string>& entries, const std::string& path, const char* type) {
    const size_t slash = path.rfind('/');
    const std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    const std::string subject = by_path ? path : name;
    if (containsFolded(subject, needle)) entries[path] = type;
  };

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kSearchTimeBudgetMs);
  auto scan = [&](bool sorted) -> SearchListing {
    const auto now = std::chrono::steady_clock::now();
    const int64_t remaining_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    if (remaining_ms <= 0) {
      fail("workspace-file/search-failed", "Workspace file search timed out; narrow the workspace", {});
    }
    const auto argv = remoteSearchArgv(query, excluded_paths, include_hidden, respect_gitignore, sorted);
    std::string command = "rg";
    for (const auto& arg : argv) command += " " + exec::ssh::shellQuotePosixSingle(arg);
    auto proc_res = conn->spawnExecProcess(command, auth.canonical);
    if (!proc_res) {
      fail("workspace-file/search-failed",
           "Could not run workspace file search on the execution host: " + proc_res.error().message, {});
    }
    const auto& proc = proc_res.value();
    bool finished = proc->waitForExit(remaining_ms, {});
    if (!finished) {
      proc->terminateTree();
      (void)proc->waitForExit(1500, {});
      fail("workspace-file/search-failed", "Workspace file search timed out; narrow the workspace", {});
    }
    const int exit_code = proc->exitCode();
    std::string stdout_text = proc->stdoutBuffer().readAll();
    const bool stdout_truncated = proc->stdoutBuffer().totalWritten() > stdout_text.size();
    const std::string stderr_text = proc->stderrBuffer().readAll();
    if (exit_code != 0 && exit_code != 1 && exit_code != 2) {
      fail("workspace-file/search-failed",
           "Workspace file search exited with code " + std::to_string(exit_code) +
               (stderr_text.empty() ? std::string{} : ": " + stderr_text), {});
    }

    SearchListing listing;
    listing.exit_code = exit_code;
    bool stopped = stdout_truncated;
    size_t start = 0;
    if (stdout_truncated) {
      // 输出缓冲保留尾部：开头记录可能被截断，丢弃首个片段并标记不完整。
      const size_t nul = stdout_text.find('\0');
      start = (nul == std::string::npos) ? stdout_text.size() : nul + 1;
    }
    size_t listed = 0;
    while (start < stdout_text.size()) {
      const size_t nul = stdout_text.find('\0', start);
      const std::string path = stdout_text.substr(start, nul == std::string::npos ? std::string::npos : nul - start);
      start = (nul == std::string::npos) ? stdout_text.size() : nul + 1;
      if (path.empty() || path.front() == '/' || path.find("//") != std::string::npos || path.back() == '/') continue;
      if (listed == kMaxSearchEntries) {
        stopped = true;
        break;
      }
      ++listed;
      admit(listing.entries, path, "file");
      size_t end = path.rfind('/');
      while (end != std::string::npos && end > 0) {
        admit(listing.entries, path.substr(0, end), "directory");
        end = path.rfind('/', end - 1);
      }
    }
    listing.stopped = stopped;
    return listing;
  };

  SearchListing listing = scan(false);
  if (listing.stopped) listing = scan(true);
  const bool incomplete = listing.stopped || listing.exit_code == 2;

  struct Match {
    std::string path;
    std::string type;
  };
  std::vector<Match> matches;
  matches.reserve(listing.entries.size());
  for (auto& [path, type] : listing.entries) matches.push_back({std::move(path), std::move(type)});
  std::stable_sort(matches.begin(), matches.end(), [](const Match& a, const Match& b) {
    const auto da = std::count(a.path.begin(), a.path.end(), '/');
    const auto db = std::count(b.path.begin(), b.path.end(), '/');
    if (da != db) return da < db;
    return a.path < b.path;
  });
  bool truncated = false;
  if (matches.size() > kMaxSearchResults) {
    truncated = true;
    matches.resize(kMaxSearchResults);
  }
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& m : matches) arr.push_back({{"path", m.path}, {"type", m.type}});
  return {{"matches", std::move(arr)}, {"truncated", truncated}, {"incomplete", incomplete}};
}

}  // namespace

namespace detail {

nlohmann::json workspaceFilesRemote(const WorkspaceFilesContext& ctx, const WorkspaceBinding& binding,
                                    std::string_view action, const WorkspaceLocation& location,
                                    const nlohmann::json& params) {
  if (action == "watch") {
    // 远端执行主机不支持文件监听：在建立 SFTP 连接前拒绝，且不触碰远端文件。
    fail("workspace-file/watch-unsupported", "Watching files is not supported on execution hosts",
         {{"host", binding.host_id}, {"path", location.path}});
  }
  if (action == "stat") return remoteStat(ctx, binding, location);
  if (action == "read") return remoteRead(ctx, binding, location, params);
  if (action == "readBytes" || action == "read_bytes") return remoteReadBytes(ctx, binding, location, params);
  if (action == "list") return remoteList(ctx, binding, location);
  if (action == "search") return remoteSearch(ctx, binding, location, params);
  throw proto::rpc::JsonRpcErrorException::methodNotFound("Unsupported workspaceFiles method: " +
                                                          std::string(action));
}

}  // namespace detail

}  // namespace dsh::plugin::host_query
