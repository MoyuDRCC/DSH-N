#pragma once

#include "compat/session_types.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace dsh::compat {

struct DeepSeekSessionLogSlice {
  nlohmann::json payload;
  SessionSeq through_seq = 0;
};

// session-log-deepseek environment 扩展字段（可选，缺省时省略）
struct WireExecutionFacts {
  std::string shell_impl;           // "pwsh-7" | "pwsh-5" | "gnu-bash" | "zsh" | ...
  std::string shell_version;        // 例如 "7.4.6" / "5.1.26100.2161"
  std::string sandbox_mode;         // "read-only" | "workspace-write" | "danger-full-access"
  std::string sandbox_runner;       // "windows-acl" | "bwrap" | "landlock"
  std::string sandbox_enforcement;  // "full" | "partial"
};

// 读取或首次生成持久化的 Harness 用户匿名标识（$DSH_HOME/storages/harness_user_id.json）
std::string resolveOrCreateHarnessUserId(const std::filesystem::path& dsh_home);

// 计算当前会话已确认送达的最大事件序号；尚未确认过时返回 -1
int64_t computeDeepSeekAcceptedThroughSeq(const SessionHeader& header,
                                          const std::vector<SessionEvent>& events);

// 构造官方 DeepSeek API 请求附带的 dsh_session_log 增量切片（单次上限默认 8 MiB）
std::optional<DeepSeekSessionLogSlice> buildDeepSeekSessionLogSlice(
    const SessionHeader& header,
    const std::vector<SessionEvent>& events,
    uint64_t inherited_event_count = 0,
    size_t max_bytes = 8u * 1024u * 1024u,
    const WireExecutionFacts& exec_facts = {});

// 从指定确认水位开始读取原始事件，仅构造单个上传包。
std::optional<DeepSeekSessionLogSlice> readDeepSeekSessionLogSlice(
    const SessionHeader& header, const std::filesystem::path& path, int64_t after_seq,
    uint64_t inherited_event_count, size_t max_bytes, const WireExecutionFacts& exec_facts);

}  // namespace dsh::compat
