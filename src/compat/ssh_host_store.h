#pragma once

#include "base/result.h"
#include "compat/credentials.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dsh::compat {

struct SshHostProfile {
  std::string id;                   // 唯一主机标识（[A-Za-z0-9._-]+），如 "prod-api"
  std::string title;                // 展示名称
  std::string host;                 // 域名或 IP
  uint16_t port = 22;
  std::string user;                 // 登录用户名
  std::string auth_kind = "agent";  // "agent" | "key" | "password"
  std::string identity_file;        // 私钥本地路径（auth_kind == "key"）
  std::string credential_ref;       // CredentialStore 加密凭据键（符合 POSIX 规范的 ssh_secret_* 键名）
  std::string proxy_jump;           // 可选跳板机（引用已配置 id 或 ~/.ssh/config Host）
  std::string default_remote_dir;   // 默认远端目录，如 "/home/ubuntu"
  bool agent_tool_enabled = true;   // 是否允许普通会话 AI 通过 ssh_* 工具连接
  bool read_only = false;           // 只读保护锁（禁止覆写/上传，远程命令强制人工审批）
  bool from_ssh_config = false;     // 是否源自 ~/.ssh/config 自动发现
  int64_t created_at_ms = 0;
  int64_t updated_at_ms = 0;
};

// SSH 主机配置存储（与原版 DSH 完全隔离）：
// - 主机元信息持久化于 $DSH_HOME/dsh-native/ssh_hosts.json；
// - 密码/私钥口令持久化于独立 0600 凭据文件 $DSH_HOME/dsh-native/.ssh-credentials.yaml，绝不写入原版 .credentials.yaml；
// - 用户显式新建配置默认 agent_tool_enabled = true；
// - ~/.ssh/config 自动发现的系统别名默认 agent_tool_enabled = false（防零点击横向渗透）；
// - 维护无锁原子标志 has_agent_enabled_host_ 供 ITool::isEnabled() O(1) 判定。
class SshHostStore {
public:
  explicit SshHostStore(std::filesystem::path dsh_home);

  static bool isValidHostId(std::string_view id) noexcept;
  static std::string makeSecretCredentialRef(std::string_view id);

  Result<void> reload();
  std::vector<SshHostProfile> listAll() const;
  std::vector<SshHostProfile> listAgentEnabled() const;
  std::optional<SshHostProfile> findById(std::string_view id) const;

  // O(1) 零磁盘 I/O 判断是否存在已授权普通会话 AI 工具连接的远程主机
  bool hasAgentEnabledHost() const noexcept {
    return has_agent_enabled_host_.load(std::memory_order_acquire);
  }

  // 新增或更新主机配置；secret_value 若非 nullopt 则写入（或空串清除）独立 SSH 凭据文件
  Result<SshHostProfile> upsert(SshHostProfile profile,
                                std::optional<std::string> secret_value = std::nullopt);

  Result<bool> remove(std::string_view id);

  // 重新扫描系统 ~/.ssh/config 非通配符 Host 别名并合并入展示列表
  Result<size_t> syncSystemSshConfig(const std::filesystem::path& ssh_config_override = {});

  bool hasSecret(std::string_view host_id) const;
  std::optional<std::string> readSecret(const SshHostProfile& profile) const;

private:
  Result<void> persistLocked();
  void refreshAtomicFlagLocked() noexcept;

  std::filesystem::path native_dir_;
  std::filesystem::path default_ssh_config_path_;
  CredentialStore credentials_;

  mutable std::mutex mu_;
  std::vector<SshHostProfile> explicit_hosts_;
  std::vector<SshHostProfile> discovered_hosts_;
  std::unordered_set<std::string> cached_secret_refs_;  // 内存缓存已落盘凭据键，避免 UI 渲染期读盘
  std::atomic<bool> has_agent_enabled_host_{false};
};

}  // namespace dsh::compat
