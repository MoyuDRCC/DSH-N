#pragma once

#include "compat/session_types.h"

#include <string>
#include <vector>

namespace dsh::compat {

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

// 统一会话日志导出器（供桌面端、CLI 与插件共享，输出 Markdown / JSON / JSONL）
std::string exportSessionLog(const SessionHeader& header,
                             const std::vector<SessionEvent>& events,
                             SessionExportFormat format,
                             const SessionExportOptions& opts = {});

}  // namespace dsh::compat
