#pragma once

#include "base/result.h"
#include "compat/ssh_host_store.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::exec::ssh {

struct ResolvedSshEndpoint {
  std::string profile_id;
  std::string host;
  uint16_t port = 22;
  std::string user;
  std::string auth_kind = "agent";
  std::vector<std::filesystem::path> identity_files;
  std::string secret;  // 来自 CredentialStore 的密码或私钥口令（仅驻留内存）
  std::string proxy_jump;
  std::string default_remote_dir;
  int keepalive_interval_sec = 15;
  bool read_only = false;
  bool agent_tool_enabled = false;
};

struct SshWorkspaceUri {
  std::string host_id;
  std::string remote_path;  // 规范化 POSIX 绝对或相对路径，如 "/home/ubuntu/app"
};

// 判断并解析 ssh://<host_id>/<remote_path> 工作区 URI
bool isSshWorkspaceUri(std::string_view uri) noexcept;
std::optional<SshWorkspaceUri> parseSshWorkspaceUri(std::string_view uri);
std::string formatSshWorkspaceUri(std::string_view host_id, std::string_view remote_path);

// 纯字符串 POSIX 远端路径规范化与边界判定（在 Windows 宿主上亦严格保持 '/' 与大小写敏感）
std::string normalizeRemotePosixPath(std::string_view raw_path,
                                     std::string_view base_dir = "/");
bool isRemotePosixSubpath(std::string_view candidate_abs,
                          std::string_view root_abs) noexcept;
std::string shellQuotePosixSingle(std::string_view arg);

// 融合 SshHostStore 配置与本机 ~/.ssh/config（支持 Include、通配符首匹配、~/ 展开与默认密钥探测）
Result<ResolvedSshEndpoint> resolveSshEndpoint(
    const compat::SshHostStore& store,
    std::string_view host_id_or_jump,
    const std::filesystem::path& ssh_config_override = {});

std::filesystem::path defaultKnownHostsPath();

}  // namespace dsh::exec::ssh
