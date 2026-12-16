#pragma once

#include "base/result.h"
#include "compat/session_types.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

class AttachmentStore;

enum class SessionExportFormat : uint8_t {
  Markdown = 0,
  Json = 1,
  Jsonl = 2,
};

struct SessionExportOptions {
  bool include_thinking = true;
  bool include_tool_calls = true;
  bool include_usage = true;
};

struct SessionArchiveEntry {
  SessionHeader header;
  std::vector<SessionEvent> events;
};

struct SessionArchiveExportInput {
  SessionArchiveEntry root;
  std::vector<SessionArchiveEntry> subagents;
  const AttachmentStore* attachments = nullptr;  // 用于定位图片与文件附件
};

struct SessionArchiveExportStats {
  size_t session_count = 0;
  size_t media_count = 0;
  size_t file_count = 0;
  size_t missing_attachment_count = 0;
  uint64_t archive_bytes = 0;
};

// 统一会话日志导出器（供桌面端、CLI 与插件共享，输出 Markdown / JSON / JSONL）
std::string exportSessionLog(const SessionHeader& header,
                             const std::vector<SessionEvent>& events,
                             SessionExportFormat format,
                             const SessionExportOptions& opts = {});

// 生成规范归档默认文件名（dsh-session-<safeId>.zip）
std::string sessionArchiveZipFilename(std::string_view session_id);

// 流式导出规范 V4 会话归档 ZIP（包含根会话、子代理日志、图片/文件附件与缺失清单）
Result<SessionArchiveExportStats> exportSessionArchiveZip(
    const SessionArchiveExportInput& input,
    const std::filesystem::path& out_zip_path);

}  // namespace dsh::compat
