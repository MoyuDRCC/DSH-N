#pragma once

#include "agent/managed_process.h"
#include "base/result.h"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace dsh::exec {

// 会话级文件系统先读后改与并发版本 CAS 门禁（对齐原版 fs-observation-policy）：
// - 本机与远端 SSH 文件统一映射至纯内存叶锁表（远程键格式 "ssh://<host_id>\0<canonical_sftp_path>"）；
// - 锁内绝不执行任何本机磁盘或网络 SFTP I/O，采样均在锁外完成后以纯值 WorldFileStamp 传入。
class ObservedFileTracker {
public:
  static agent::WorldFileStamp captureLocalStamp(const std::filesystem::path& resolved_path);

  void recordObservation(std::string_view session_id, const std::filesystem::path& resolved_path);
  Result<void> verifyForWrite(std::string_view session_id, const std::filesystem::path& resolved_path) const;
  Result<void> verifyForEdit(std::string_view session_id, const std::filesystem::path& resolved_path) const;

  // 跨世界无 I/O CAS 接口（供 SshWorld 与 ssh_* 工具集共享观测状态）
  void recordWorldObservation(std::string_view session_id,
                              std::string_view world_id,
                              std::string_view canonical_path,
                              const agent::WorldFileStamp& stamp);
  Result<void> verifyWorldWrite(std::string_view session_id,
                                std::string_view world_id,
                                std::string_view canonical_path,
                                const agent::WorldFileStamp& current_stamp) const;
  Result<void> verifyWorldEdit(std::string_view session_id,
                               std::string_view world_id,
                               std::string_view canonical_path,
                               const agent::WorldFileStamp& current_stamp) const;

  void clearSession(std::string_view session_id);

  static ObservedFileTracker& shared();

private:
  static std::string normalizeLocalKey(const std::filesystem::path& p);
  static std::string makeWorldKey(std::string_view world_id, std::string_view canonical_path);

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::unordered_map<std::string, agent::WorldFileStamp>> by_session_;
};

}  // namespace dsh::exec
