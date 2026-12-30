#include "agent/exec_host_policy.h"

#include "base/utf.h"

#include <filesystem>

namespace dsh::agent::exec_host_policy {

namespace {

// 与 SshHostStore::isValidHostId 一致：DSH-N 私有 SSH profile id 语法。
bool validHostId(std::string_view id) {
  if (id.empty() || id.size() > 128 || id == "." || id == "..") return false;
  for (char c : id) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

// 与 parseSshWorkspaceUri/normalizeRemotePosixPath 语义一致：ssh:// 路径按 POSIX 规范化（不依赖 exec 层）。
std::string normalizeRemotePath(std::string_view raw) {
  if (raw.empty()) raw = "/";
  std::string combined(raw);
  if (combined == "/~") {
    combined = "~";
  } else if (combined.starts_with("/~/")) {
    combined.erase(0, 1);
  }
  for (char& c : combined) {
    if (c == '\\') c = '/';
  }
  if (combined.empty()) combined = "/";
  if (combined.front() != '/' && combined != "~" && !combined.starts_with("~/")) combined.insert(0, "/");
  const bool tilde_rel = combined == "~" || combined.starts_with("~/");
  std::vector<std::string_view> stack;
  size_t pos = tilde_rel ? 1 : 0;
  while (pos < combined.size()) {
    while (pos < combined.size() && combined[pos] == '/') ++pos;
    if (pos >= combined.size()) break;
    const size_t next = combined.find('/', pos);
    const std::string_view seg = std::string_view(combined).substr(
        pos, next == std::string::npos ? std::string_view::npos : next - pos);
    if (seg == "..") {
      if (!stack.empty()) stack.pop_back();
    } else if (!seg.empty() && seg != ".") {
      stack.push_back(seg);
    }
    if (next == std::string::npos) break;
    pos = next + 1;
  }
  std::string out = tilde_rel ? "~" : "";
  if (stack.empty()) return tilde_rel ? "~" : "/";
  for (const auto& seg : stack) {
    out.push_back('/');
    out.append(seg);
  }
  return out;
}

bool sameMachine(const ExecHost& a, const ExecHost& b) {
  if (a.kind != b.kind) return false;
  return a.kind == ExecHost::Kind::Local || a.id == b.id;
}

// 严格解析一条 allowed-hosts payload；任何未知键、空表、空 id、重复机器都视作损坏整条跳过。
std::optional<std::vector<ExecHost>> parseAllowedHosts(const nlohmann::json& data) {
  if (!data.is_object() || data.size() != 1 || !data.contains("hosts") || !data["hosts"].is_array()) {
    return std::nullopt;
  }
  const auto& items = data["hosts"];
  if (items.empty()) return std::nullopt;
  std::vector<ExecHost> out;
  out.reserve(items.size());
  for (const auto& item : items) {
    if (!item.is_object() || !item.contains("kind") || !item["kind"].is_string()) return std::nullopt;
    const std::string kind = item["kind"].get<std::string>();
    if (kind == "local") {
      if (item.size() != 1) return std::nullopt;
      out.push_back(ExecHost::local());
    } else if (kind == "exec-host") {
      if (item.size() != 3 || !item.contains("id") || !item["id"].is_string() ||
          !item.contains("cwd") || !item["cwd"].is_string()) {
        return std::nullopt;
      }
      const std::string id = item["id"].get<std::string>();
      if (id.empty()) return std::nullopt;
      out.push_back(ExecHost::exec(id, item["cwd"].get<std::string>()));
    } else {
      return std::nullopt;
    }
  }
  for (size_t i = 0; i < out.size(); ++i) {
    for (size_t j = 0; j < i; ++j) {
      if (sameMachine(out[i], out[j])) return std::nullopt;
    }
  }
  return out;
}

// 折叠日志中的 allowed-hosts 记录并报告是否存在至少一条有效记录。
bool foldAllowedHosts(const std::vector<compat::SessionEvent>& events, std::vector<ExecHost>& allowed) {
  bool found = false;
  for (const auto& ev : events) {
    // 与上游 pluginRecordOf 一致：只认 ignorable 插件记录。
    if (!ev.ignorable || std::string_view(ev.type) != kAllowedHostsRecordType) continue;
    if (auto parsed = parseAllowedHosts(ev.data)) {
      allowed = std::move(*parsed);
      found = true;
    }
  }
  return found;
}

// 本地路径规范化用于“是否真实移动目录”和 worktree 包含判定；ssh:// 身份不做本地规范化。
std::string normalizedLocalPath(std::string_view raw) {
  std::filesystem::path input(utf::utf8ToWide(std::string(raw)));
  std::error_code ec;
  auto canon = std::filesystem::weakly_canonical(input, ec);
  if (ec) {
    ec.clear();
    auto abs = std::filesystem::absolute(input, ec);
    canon = ec ? input.lexically_normal() : abs.lexically_normal();
  }
  std::string out = utf::wideToUtf8(canon.generic_wstring());
#ifdef _WIN32
  for (char& ch : out) {
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  }
#endif
  return out;
}

}  // namespace

std::optional<std::pair<std::string, std::string>> parseWorkspaceHost(std::string_view workspace_root) {
  if (!workspace_root.starts_with("ssh://")) return std::nullopt;
  const std::string_view rest = workspace_root.substr(6);
  if (rest.empty()) return std::nullopt;
  const size_t slash = rest.find('/');
  const std::string_view host = slash == std::string_view::npos ? rest : rest.substr(0, slash);
  if (!validHostId(host)) return std::nullopt;
  std::string path = slash == std::string_view::npos ? std::string("/") : normalizeRemotePath(rest.substr(slash));
  return std::make_pair(std::string(host), std::move(path));
}

std::string normalizeExecutionHostId(std::string_view host_id) {
  if (!host_id.starts_with("ssh://")) return std::string(host_id);
  if (auto parsed = parseWorkspaceHost(host_id)) return parsed->first;
  return std::string(host_id);
}

std::string normalizeExecutionHostCwd(std::string_view host_cwd) {
  if (!host_cwd.starts_with("ssh://")) return std::string(host_cwd);
  if (auto parsed = parseWorkspaceHost(host_cwd)) return parsed->second;
  return std::string(host_cwd);
}

bool isLocalAlias(std::string_view host_id) { return host_id == kLocalAlias; }

std::map<std::string, std::string> foldHostCwds(const std::vector<compat::SessionEvent>& events) {
  std::map<std::string, std::string> cwds;
  for (const auto& ev : events) {
    if (ev.type != "workspace-root/change" || !ev.data.is_object()) continue;
    const auto hit = ev.data.find("host");
    if (hit != ev.data.end() && hit->is_object()) {
      const std::string id = normalizeExecutionHostId(hit->value("id", std::string{}));
      std::string cwd = normalizeExecutionHostCwd(hit->value("cwd", std::string{}));
      if (cwd.empty()) {
        if (auto from_cwd = parseWorkspaceHost(ev.data.value("cwd", std::string{}));
            from_cwd && from_cwd->first == id) cwd = from_cwd->second;
      }
      if (!id.empty() && !isLocalAlias(id)) cwds[id] = std::move(cwd);
    } else if (auto from_cwd = parseWorkspaceHost(ev.data.value("cwd", std::string{})); from_cwd) {
      cwds[from_cwd->first] = from_cwd->second;
    }
  }
  return cwds;
}

std::optional<std::pair<std::string, std::string>> selectedHostFromEvents(
    const std::vector<compat::SessionEvent>& events, std::string_view current_workspace) {
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type != "workspace-root/change" || !it->data.is_object()) continue;
    const auto hit = it->data.find("host");
    if (hit != it->data.end() && hit->is_object()) {
      const std::string id = normalizeExecutionHostId(hit->value("id", std::string{}));
      const std::string cwd = normalizeExecutionHostCwd(hit->value("cwd", std::string{}));
      if (!id.empty() && !isLocalAlias(id)) return std::make_pair(id, cwd);
    }
    if (auto from_cwd = parseWorkspaceHost(it->data.value("cwd", std::string{})); from_cwd) return *from_cwd;
    return std::nullopt;
  }
  return parseWorkspaceHost(current_workspace);
}

std::string lastLocalWorkspaceCwd(const std::vector<compat::SessionEvent>& events,
                                  std::string_view current_workspace) {
  for (auto it = events.rbegin(); it != events.rend(); ++it) {
    if (it->type != "workspace-root/change" || !it->data.is_object()) continue;
    const std::string cwd = it->data.value("cwd", std::string{});
    if (!cwd.empty() && !cwd.starts_with("ssh://")) return cwd;
  }
  if (!current_workspace.starts_with("ssh://")) return std::string(current_workspace);
  return {};
}

bool isAliasConflictHost(const ExecHost& host) {
  return host.kind == ExecHost::Kind::Exec && std::string_view(host.id) == kLocalAlias;
}

std::string aliasConflictMessage(std::string_view host_id) {
  return "execution host \"" + std::string(host_id) +
         "\" has the name of the local host; rename the SSH host profile so its id does not conflict with the local alias.";
}

std::vector<ExecHost> allowedForSession(const std::vector<compat::SessionEvent>& events,
                                        std::string_view current_workspace) {
  std::vector<ExecHost> allowed;
  if (foldAllowedHosts(events, allowed)) return allowed;
  if (auto host = parseWorkspaceHost(current_workspace)) {
    return {ExecHost::exec(std::move(host->first), std::move(host->second))};
  }
  return {ExecHost::local()};
}

bool hasValidAllowedHostsRecord(const std::vector<compat::SessionEvent>& events) {
  return lastAllowedHostsRecord(events).has_value();
}

std::optional<std::vector<ExecHost>> lastAllowedHostsRecord(const std::vector<compat::SessionEvent>& events) {
  std::vector<ExecHost> allowed;
  if (!foldAllowedHosts(events, allowed)) return std::nullopt;
  return allowed;
}

bool sameHosts(const std::vector<ExecHost>& left, const std::vector<ExecHost>& right) {
  if (left.size() != right.size()) return false;
  for (size_t i = 0; i < left.size(); ++i) {
    if (!sameMachine(left[i], right[i])) return false;
    if (left[i].kind == ExecHost::Kind::Exec && left[i].cwd != right[i].cwd) return false;
  }
  return true;
}

bool holdsMachine(const std::vector<ExecHost>& allowed, std::optional<std::string_view> host_id) {
  for (const auto& host : allowed) {
    if (!host_id.has_value()) {
      if (host.kind == ExecHost::Kind::Local) return true;
    } else if (host.kind == ExecHost::Kind::Exec && !isAliasConflictHost(host) &&
               std::string_view(host.id) == *host_id) {
      return true;
    }
  }
  return false;
}

Result<void> validateAllowedHosts(const std::vector<ExecHost>& hosts) {
  if (hosts.empty()) {
    return Error::make(ErrorDomain::Tool, "EXEC_HOST_SELECTION_INVALID",
                       "Allowed hosts must name at least one machine");
  }
  for (size_t i = 0; i < hosts.size(); ++i) {
    if (hosts[i].kind == ExecHost::Kind::Exec && hosts[i].id.empty()) {
      return Error::make(ErrorDomain::Tool, "EXEC_HOST_SELECTION_INVALID",
                         "Execution host entries require a non-empty id");
    }
    for (size_t j = 0; j < i; ++j) {
      if (sameMachine(hosts[i], hosts[j])) {
        return Error::make(ErrorDomain::Tool, "EXEC_HOST_SELECTION_INVALID",
                           "An allowed hosts list may name each machine only once");
      }
    }
  }
  return Result<void>::success();
}

compat::SessionEvent makeAllowedHostsRecord(compat::SessionSeq seq, int64_t time_ms,
                                            const std::vector<ExecHost>& hosts) {
  nlohmann::json list = nlohmann::json::array();
  for (const auto& host : hosts) {
    if (host.kind == ExecHost::Kind::Local) {
      list.push_back({{"kind", "local"}});
    } else {
      list.push_back({{"kind", "exec-host"}, {"id", host.id}, {"cwd", host.cwd}});
    }
  }
  compat::SessionEvent ev;
  ev.type = std::string(kAllowedHostsRecordType);
  ev.seq = seq;
  ev.time_ms = time_ms;
  ev.data = {{"hosts", std::move(list)}};
  ev.ignorable = true;
  return ev;
}

std::string allowedHostNames(const std::vector<ExecHost>& allowed) {
  std::string names;
  for (const auto& host : allowed) {
    // 与上游 aliases.list 一致：handle 等于 local 别名的主机视为冲突，不出现在可用名称中。
    if (isAliasConflictHost(host)) continue;
    const std::string name = host.kind == ExecHost::Kind::Local ? std::string(kLocalAlias) : host.id;
    if (!names.empty()) names += ", ";
    names += "\"" + name + "\"";
  }
  return names.empty() ? "none" : names;
}

std::string hostNotAllowedMessage(const std::vector<ExecHost>& allowed,
                                  std::optional<std::string_view> host_id,
                                  std::string_view next) {
  const std::string where = host_id.has_value() ? "host \"" + std::string(*host_id) + "\""
                                                : "the local machine, host \"local\"";
  const std::string names = allowedHostNames(allowed);
  if (names == "none") {
    return "Tool calls of this session cannot run on " + where + ". None of its allowed hosts is available.";
  }
  std::string message = "Tool calls of this session cannot run on " + where + ". Allowed hosts: " + names + ".";
  if (!next.empty()) message += " " + std::string(next);
  return message;
}

std::string localMoveNotAllowedMessage(const std::vector<ExecHost>& allowed) {
  const std::string change =
      "The local directory of this session cannot change: its tool calls cannot run on the local machine.";
  const std::string names = allowedHostNames(allowed);
  if (names == "none") return change + " None of its allowed hosts is available.";
  return change + " Allowed hosts: " + names + ".";
}

std::string worktreeHostUnsupportedMessage(std::string_view host_id) {
  return "A worktree is a directory on the local machine, and this session's tool calls run on host \"" +
         std::string(host_id) +
         "\". Create or enter a worktree while its tool calls run on the local machine.";
}

std::string worktreeSwitchUnsupportedMessage(std::string_view host_id, std::string_view worktree_path) {
  return "Tool calls of this session cannot run on host \"" + std::string(host_id) +
         "\" while its working directory is in the worktree \"" + std::string(worktree_path) +
         "\", whose files are on the local machine. Leave the worktree first, then select the host.";
}

bool isDirectoryMove(std::string_view current_root, std::string_view new_root) {
  if (current_root == new_root) return false;
  if (current_root.find("://") != std::string_view::npos || new_root.find("://") != std::string_view::npos) {
    return current_root != new_root;
  }
  return normalizedLocalPath(current_root) != normalizedLocalPath(new_root);
}

bool isWithinLocalPath(std::string_view parent, std::string_view child) {
  if (parent.empty() || child.empty()) return false;
  if (parent.find("://") != std::string_view::npos || child.find("://") != std::string_view::npos) return false;
  const std::string p = normalizedLocalPath(parent);
  const std::string c = normalizedLocalPath(child);
  if (p == c) return true;
  return c.size() > p.size() && c.compare(0, p.size(), p) == 0 &&
         (p.back() == '/' || c[p.size()] == '/');
}

}  // namespace dsh::agent::exec_host_policy
