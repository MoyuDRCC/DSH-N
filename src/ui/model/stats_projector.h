#pragma once

#include "compat/session_types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace dsh::ui {

// 8 色调工具胶囊分类（对齐原版 Stats 视图工具标签色谱）
enum class ToolPillTone : uint8_t {
  Read = 0,
  Edit = 1,
  Shell = 2,
  Search = 3,
  Web = 4,
  Subagent = 5,
  Mcp = 6,
  Other = 7,
};

struct StatsToolCallRow {
  std::string call_id;
  std::string tool_name;
  std::wstring label;
  ToolPillTone tone = ToolPillTone::Other;
  int64_t duration_ms = 0;
  bool is_error = false;
};

struct StatsStepRow {
  int step = 0;
  std::wstring model;
  int64_t input_tokens = 0;
  int64_t cache_read_tokens = 0;
  int64_t cache_write_tokens = 0;
  int64_t output_tokens = 0;
  int64_t reasoning_tokens = 0;
  int64_t total_tokens = 0;
  int64_t duration_ms = 0;
  int64_t ttft_ms = 0;
  std::vector<StatsToolCallRow> calls;

  int cacheHitPercent() const noexcept {
    const int64_t denom = input_tokens + cache_read_tokens;
    return denom > 0 ? static_cast<int>((cache_read_tokens * 100) / denom) : 0;
  }
};

struct StatsTurnRow {
  int turn = 0;
  std::wstring prompt_preview;
  int64_t input_tokens = 0;
  int64_t cache_read_tokens = 0;
  int64_t cache_write_tokens = 0;
  int64_t output_tokens = 0;
  int64_t reasoning_tokens = 0;
  int64_t total_tokens = 0;
  int64_t duration_ms = 0;
  int64_t ttft_ms = 0;
  int tool_call_count = 0;
  std::vector<StatsStepRow> steps;

  int cacheHitPercent() const noexcept {
    const int64_t denom = input_tokens + cache_read_tokens;
    return denom > 0 ? static_cast<int>((cache_read_tokens * 100) / denom) : 0;
  }
};

struct SessionStatsTable {
  int total_turns = 0;
  int total_steps = 0;
  int total_calls = 0;
  int64_t input_tokens = 0;
  int64_t cache_read_tokens = 0;
  int64_t cache_write_tokens = 0;
  int64_t output_tokens = 0;
  int64_t reasoning_tokens = 0;
  int64_t total_tokens = 0;
  int64_t duration_ms = 0;
  int64_t avg_ttft_ms = 0;
  std::vector<StatsTurnRow> turns;

  int cacheHitPercent() const noexcept {
    const int64_t denom = input_tokens + cache_read_tokens;
    return denom > 0 ? static_cast<int>((cache_read_tokens * 100) / denom) : 0;
  }
};

ToolPillTone classifyStatsToolTone(std::string_view tool_name) noexcept;

// 从 V4 SessionEvent 流投影 11 列统计表（Turn -> Step -> Call 三级手风琴 + 吸顶汇总行）
SessionStatsTable projectSessionStatsTable(const std::vector<compat::SessionEvent>& events);

}  // namespace dsh::ui
