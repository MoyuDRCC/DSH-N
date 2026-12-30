#pragma once

#include "base/result.h"
#include "compat/session_types.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::agent::exec_host_policy {

// 会话允许使用的执行主机列表记录（与上游 rc.1 exec-host-policy 完全同形）。
inline constexpr std::string_view kAllowedHostsRecordType = "plugin:exec-host-policy/allowed-hosts";
inline constexpr std::string_view kLocalAlias = "local";

// 一个允许的机器：本地机器，或 DSH-N 私有 SSH 主机（id 为 SSH 配置 id，cwd 为远端 POSIX 根）。
struct ExecHost {
  enum class Kind : uint8_t { Local, Exec };
  Kind kind = Kind::Local;
  std::string id;
  std::string cwd;
  static ExecHost local() { return {}; }
  static ExecHost exec(std::string host_id, std::string host_cwd) {
    ExecHost h;
    h.kind = Kind::Exec;
    h.id = std::move(host_id);
    h.cwd = std::move(host_cwd);
    return h;
  }
};

// 解析 DSH-N 私有 ssh://<profile>/<remote_path> 工作区身份；不改变 workspace-root 的 ssh:// 身份。
std::optional<std::pair<std::string, std::string>> parseWorkspaceHost(std::string_view workspace_root);
// 读取旧 DSH-N 事件时仅内存归一化 host 坐标（id 从 ssh://<profile> 取 profile，cwd 从 ssh:// URI 取远端 POSIX 路径）。
std::string normalizeExecutionHostId(std::string_view host_id);
std::string normalizeExecutionHostCwd(std::string_view host_cwd);
// 折叠各执行主机最后一次 workspace-root/change.host.cwd（兼容旧 ssh:// 事件内存归一化）。
std::map<std::string, std::string> foldHostCwds(const std::vector<compat::SessionEvent>& events);
// 折叠最后一条 workspace-root/change 选中的远端主机（id, cwd）；最后选择本地或无记录时回退 current_workspace 解析。
std::optional<std::pair<std::string, std::string>> selectedHostFromEvents(
    const std::vector<compat::SessionEvent>& events, std::string_view current_workspace);
// 会话最近记录的本地工作目录（最后一条非 ssh:// 的 workspace-root/change.cwd；无则回退非 ssh:// 的 current_workspace）。
std::string lastLocalWorkspaceCwd(const std::vector<compat::SessionEvent>& events,
                                  std::string_view current_workspace);
bool isLocalAlias(std::string_view host_id);
bool isAliasConflictHost(const ExecHost& host);
std::string aliasConflictMessage(std::string_view host_id);

// 折叠最后一条有效 allowed-hosts 记录；非法 payload 跳过并沿用上一条。没有有效记录时默认只允许 local；
// 当前持久化工作区为 ssh:// 且无有效记录时按 D2 读取侧派生当前主机（不写日志）。
std::vector<ExecHost> allowedForSession(const std::vector<compat::SessionEvent>& events,
                                        std::string_view current_workspace);
bool hasValidAllowedHostsRecord(const std::vector<compat::SessionEvent>& events);
// 最后一条有效 allowed-hosts 记录（不套用默认值/D2 派生）；无法解析的损坏 payload 跳过。
std::optional<std::vector<ExecHost>> lastAllowedHostsRecord(const std::vector<compat::SessionEvent>& events);
bool sameHosts(const std::vector<ExecHost>& left, const std::vector<ExecHost>& right);
bool holdsMachine(const std::vector<ExecHost>& allowed, std::optional<std::string_view> host_id);
// 主机选择/写入前的列表校验（空表、空 id、重复机器或非法 SSH profile handle）。
Result<void> validateAllowedHosts(const std::vector<ExecHost>& hosts);

// 构造上游同形 allowed-hosts 插件记录（ignorable=true；hosts 只含声明字段）。
compat::SessionEvent makeAllowedHostsRecord(compat::SessionSeq seq, int64_t time_ms,
                                            const std::vector<ExecHost>& hosts);

std::string allowedHostNames(const std::vector<ExecHost>& allowed);
std::string hostNotAllowedMessage(const std::vector<ExecHost>& allowed,
                                  std::optional<std::string_view> host_id,
                                  std::string_view next = {});
std::string localMoveNotAllowedMessage(const std::vector<ExecHost>& allowed);
std::string worktreeHostUnsupportedMessage(std::string_view host_id);
std::string worktreeSwitchUnsupportedMessage(std::string_view host_id, std::string_view worktree_path);

bool isDirectoryMove(std::string_view current_root, std::string_view new_root);
bool isWithinLocalPath(std::string_view parent, std::string_view child);

}  // namespace dsh::agent::exec_host_policy
