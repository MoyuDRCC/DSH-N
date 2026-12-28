#pragma once

#include "agent/execution_world.h"
#include "agent/interaction.h"
#include "agent/managed_process.h"
#include "base/result.h"
#include "compat/ssh_host_store.h"
#include "exec/ssh/ssh_config.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::exec::ssh {

struct SshRemoteStat {
  bool exists = false;
  bool is_dir = false;
  bool is_regular = false;
  bool is_symlink = false;
  uint64_t size_bytes = 0;
  int64_t mtime_sec = 0;
  uint32_t permissions = 0;
};

struct SshConnectionTestReport {
  std::string host_id;
  std::string resolved_endpoint;
  std::string fingerprint;
  std::string remote_uname;
  std::string remote_home;
  int64_t handshake_ms = 0;
};

struct SshPortForwardInfo {
  std::string id;
  std::string host_id;
  std::string local_host;
  uint16_t local_port = 0;
  std::string remote_host;
  uint16_t remote_port = 0;
  size_t active_connections = 0;
};

struct SshConnectionRuntimeStats {
  size_t active_execs = 0;
  size_t active_ptys = 0;
  size_t active_forwards = 0;
};

struct SshActiveConnectionState {
  std::string host_id;
  std::string resolved_endpoint;
  std::string fingerprint;
  bool healthy = false;
  size_t active_execs = 0;
  size_t active_ptys = 0;
  size_t active_forwards = 0;
};

struct SshDisconnectReport {
  bool was_connected = false;
  size_t closed_forwards = 0;
};

struct SshKnownHostKeyEntry {
  std::string host_pattern;
  std::string algorithm;
  std::string fingerprint;
};

// SSH 连接阶段（按固定推进顺序排列，驱动连接弹窗阶段标签与比例进度条）
enum class SshConnectStage : uint8_t {
  Resolve = 0,    // 解析主机与 ~/.ssh/config 参数
  Connect = 1,    // 建立 TCP / ProxyJump 隧道
  Handshake = 2,  // SSH 协议握手与主机密钥核验
  Auth = 3,       // 身份认证
  Sftp = 4,       // 初始化 SFTP 文件系统子系统
  Ready = 5,      // 连接就绪
};

enum class SshProgressLogLevel : uint8_t {
  Info = 0,
  Warn = 1,
  Error = 2,
};

// 面向调用方的单次连接进度与诊断日志报告器（已复用活跃连接时静默零回调）
struct SshConnectProgressReporter {
  std::function<void(SshConnectStage)> on_stage;
  std::function<void(SshProgressLogLevel, std::string)> on_log;
};

// 单主机 libssh2 多路复用连接：
// 内部由唯一专属 I/O 泵线程通过 WSAPoll / poll 串行驱动非阻塞 LIBSSH2_SESSION，
// 安全并发承载 SFTP 子系统、多个 Exec 子进程通道、交互式 PTY 通道与 ProxyJump 隧道。
class SshHostConnection : public std::enable_shared_from_this<SshHostConnection> {
public:
  SshHostConnection(ResolvedSshEndpoint endpoint,
                    intptr_t connected_sock,
                    void* raw_session,
                    void* raw_sftp,
                    std::string fingerprint,
                    std::shared_ptr<SshHostConnection> jump_upstream = nullptr);
  ~SshHostConnection();

  SshHostConnection(const SshHostConnection&) = delete;
  SshHostConnection& operator=(const SshHostConnection&) = delete;

  void startPump();
  void close() noexcept;
  bool isHealthy() const noexcept;

  const ResolvedSshEndpoint& endpoint() const noexcept { return endpoint_; }
  const std::string& fingerprint() const noexcept { return fingerprint_; }
  const std::string& remoteHomeDir() const;

  // ---- SFTP 原子与流式原语 ----
  Result<std::string> sftpRealpath(std::string_view remote_path);
  Result<SshRemoteStat> sftpStat(std::string_view remote_path, bool follow_symlinks = true);
  // 从 offset 起读取至多 count 字节的窗口（短读按 EOF 实际字节数返回），不用于写操作。
  Result<std::string> sftpReadRange(std::string_view remote_path,
                                    uint64_t offset,
                                    uint64_t count,
                                    std::stop_token stop = {});
  Result<std::vector<agent::DirEntry>> sftpListDir(std::string_view remote_dir);
  Result<std::string> sftpReadBytes(std::string_view remote_path,
                                    size_t max_bytes,
                                    bool& out_truncated,
                                    std::stop_token stop = {});
  Result<void> sftpWriteAtomic(std::string_view remote_path,
                               std::string_view content,
                               bool create_dirs,
                               std::stop_token stop = {});
  Result<void> sftpRemoveFile(std::string_view remote_path);
  // 设置远端文件权限位（保留原 mode，例如 SFTP 原子替换后恢复 0755 可执行位）。
  Result<void> sftpSetPermissions(std::string_view remote_path, uint32_t permissions);

  Result<uint64_t> sftpDownloadStream(
      std::string_view remote_path,
      const std::function<Result<void>(std::span<const uint8_t>)>& on_chunk,
      std::stop_token stop);

  Result<uint64_t> sftpUploadStream(
      std::string_view remote_path,
      bool create_dirs,
      const std::function<Result<size_t>(std::span<uint8_t>)>& read_next_chunk,
      std::stop_token stop);

  // ---- 远程命令通道与交互式 PTY 通道 ----
  Result<std::shared_ptr<agent::ManagedProcess>> spawnExecProcess(
      std::string_view command,
      std::string_view cwd);

  // exec_command 为空时启动登录 shell；受限沙箱下传入 bwrap 包裹后的交互命令，经同一 PTY 通道执行。
  Result<std::unique_ptr<agent::IWorldPtySession>> openPtySession(
      std::string_view cwd,
      int cols,
      int rows,
      agent::IWorldPtySession::DataCallback on_data,
      agent::IWorldPtySession::ExitCallback on_exit,
      std::string_view exec_command = {});

  // 为下一跳 ProxyJump 建立本地 127.0.0.1 回环转发端口 -> 远端 direct-tcpip 通道
  Result<uint16_t> openLocalProxyJumpListener(std::string_view target_host, uint16_t target_port);

  // ---- 通用本地端口转发（L: local_host:local_port -> remote_host:remote_port）----
  Result<SshPortForwardInfo> openPortForward(std::string id,
                                             std::string local_host,
                                             uint16_t local_port,
                                             std::string remote_host,
                                             uint16_t remote_port);
  Result<bool> closePortForward(std::string_view forward_id);
  std::vector<SshPortForwardInfo> listPortForwards() const;
  SshConnectionRuntimeStats runtimeStats() const noexcept;

private:
  struct Impl;
  ResolvedSshEndpoint endpoint_;
  std::string fingerprint_;
  std::shared_ptr<Impl> impl_;
};

// 全局 / 宿主级 SSH 会话复用池（SshSessionPool::mu_ 遵循全局锁序）
class SshSessionPool : public std::enable_shared_from_this<SshSessionPool> {
public:
  explicit SshSessionPool(std::shared_ptr<compat::SshHostStore> host_store);
  ~SshSessionPool();

  SshSessionPool(const SshSessionPool&) = delete;
  SshSessionPool& operator=(const SshSessionPool&) = delete;

  const std::shared_ptr<compat::SshHostStore>& hostStore() const noexcept { return host_store_; }

  Result<std::shared_ptr<SshHostConnection>> acquire(
      std::string_view host_id,
      agent::IUserInteractionGate* interaction_gate = nullptr,
      std::stop_token stop = {},
      int jump_depth = 0,
      const SshConnectProgressReporter* progress = nullptr);

  Result<SshConnectionTestReport> testConnection(
      std::string_view host_id,
      agent::IUserInteractionGate* interaction_gate,
      std::stop_token stop = {});

  void evict(std::string_view host_id);
  SshDisconnectReport disconnect(std::string_view host_id);
  void closeAll();
  std::string cachedRemoteHome(std::string_view host_id) const;
  std::vector<SshActiveConnectionState> listActiveStates() const;

  Result<SshPortForwardInfo> openForward(
      std::string_view host_id,
      std::string local_host,
      uint16_t local_port,
      std::string remote_host,
      uint16_t remote_port,
      agent::IUserInteractionGate* interaction_gate = nullptr,
      std::stop_token stop = {});
  Result<bool> closeForward(std::string_view forward_id);
  std::vector<SshPortForwardInfo> listForwards(std::string_view host_filter = {}) const;

  Result<std::vector<SshKnownHostKeyEntry>> queryKnownHostFingerprints(std::string_view host_id) const;
  Result<size_t> forgetKnownHostKeys(std::string_view host_id);

private:
  std::shared_ptr<compat::SshHostStore> host_store_;
  mutable std::mutex mu_;
  std::unordered_map<std::string, std::shared_ptr<SshHostConnection>> active_;
  std::atomic<uint64_t> next_forward_seq_{1};
};

}  // namespace dsh::exec::ssh
