#pragma once

#include "agent/interaction.h"
#include "base/result.h"
#include "exec/ssh/ssh_config.h"

#include <libssh2.h>

#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::exec::ssh {

using SshSocketWaitFn = std::function<bool(int timeout_ms, std::stop_token stop)>;

struct KnownHostKeyEntry {
  std::string host_pattern;  // 如 "10.0.1.24" 或 "[10.0.1.24]:2222"
  std::string algorithm;     // 如 "ssh-ed25519" / "ecdsa-sha2-nistp256" / "ssh-rsa"
  std::string fingerprint;   // 标准格式 "SHA256:<base64>"
};

// 查询 ~/.ssh/known_hosts 中匹配指定主机与端口的所有已信任公钥指纹
Result<std::vector<KnownHostKeyEntry>> queryKnownHostFingerprints(
    std::string_view host,
    uint16_t port,
    const std::filesystem::path& known_hosts_override = {});

// 清除 ~/.ssh/known_hosts 中匹配指定主机与端口的记录并原子写回，返回移除条数
Result<size_t> forgetKnownHostKeys(
    std::string_view host,
    uint16_t port,
    const std::filesystem::path& known_hosts_override = {});

// 强校验 ~/.ssh/known_hosts 主机公钥：
// - 指纹冲突立即硬阻断返回 SSH_HOST_KEY_MISMATCH；
// - 未知主机通过按次传入的 interaction_gate 请求人工确认 SHA-256 指纹后原子落盘；
// - 成功后写入 out_fingerprint（格式 "SHA256:<base64>"）。
Result<std::string> verifyOrTrustHostKey(LIBSSH2_SESSION* session,
                                         const ResolvedSshEndpoint& endpoint,
                                         agent::IUserInteractionGate* interaction_gate,
                                         std::stop_token stop);

// 多级非阻塞 SSH 身份认证链：
// - 按 auth_kind 优先顺序执行：系统 SSH Agent（含 Windows \\.\pipe\openssh-ssh-agent / Pageant / SSH_AUTH_SOCK）
//   -> IdentityFile 私钥（含加密口令） -> CredentialStore 密码 / Keyboard-Interactive。
Result<void> authenticateSshSession(LIBSSH2_SESSION* session,
                                    const ResolvedSshEndpoint& endpoint,
                                    const SshSocketWaitFn& wait_socket,
                                    std::stop_token stop);

}  // namespace dsh::exec::ssh
