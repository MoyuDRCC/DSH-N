#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace dsh::ui {

// 轨迹时间轴度量模式（对齐原版 TrajectoryView 四模式切换）
enum class TrajectoryTimelineMode : uint8_t {
  Duration = 0,  // 按单步/工具调用相对持续时长
  Actual = 1,    // 按真实挂钟起止区间（含空闲间隔）
  Time = 2,      // 按发生时刻散点位置
  Sequence = 3,  // 按事件序列号均匀排布
};

// 轨迹单元格语义分类
enum class TrajectoryCellKind : uint8_t {
  System = 0,
  User = 1,
  Context = 2,
  Compacted = 3,
  Assistant = 4,
  Tool = 5,
  SubTool = 6,
  Event = 7,
};

// 右侧轨迹检查器按需水合的单行大文本载荷（避免在全量 TrajectoryRow 上常驻数十 MB 原始 JSON 与正文）
struct TrajectoryRowDetail {
  std::string rendered_markdown;
  std::string input_text;
  std::string output_text;
  std::string raw_json;
};

// 右侧轨迹检查器（Inspector）多标签数据源（共享大字符串指针，正文与原始 JSON 按需懒加载）
struct TrajectoryInspectorData {
  uint64_t seq = 0;
  uint64_t result_seq = 0;
  int turn = 0;
  int step = 0;
  int request_num = 0;
  int64_t timestamp_ms = 0;
  int64_t duration_ms = 0;
  int64_t ttft_ms = -1;
  int64_t decode_ms = -1;

  std::string event_type;
  std::string call_id;
  std::string tool_name;
  std::string provider;
  std::string model;
  std::string finish_reason;

  int64_t uncached_input_tokens = 0;
  int64_t cache_read_tokens = 0;
  int64_t cache_write_tokens = 0;
  int64_t output_tokens = 0;
  int64_t reasoning_tokens = 0;
  int64_t cumulative_context_tokens = 0;

  std::string schema_json;

  std::shared_ptr<const std::string> options_json;
  std::shared_ptr<const std::string> system_prompt;
  std::shared_ptr<const std::string> prev_system_prompt;
  std::shared_ptr<const std::string> tools_json;
  std::shared_ptr<const std::string> prev_tools_json;

  bool has_rendered = false;
  bool has_input = false;
  bool has_output = false;
  bool is_error = false;
  bool shadowed_by_compaction = false;
};

// 三级可折叠轨迹台账行（Turn -> Step/Request -> Cell -> SubCell）
struct TrajectoryRow {
  enum class Level : uint8_t {
    TurnGroup = 0,
    StepGroup = 1,
    Cell = 2,
    SubCell = 3,
  };

  uint64_t seq = 0;
  uint64_t group_key = 0;
  uint64_t parent_turn_key = 0;
  uint64_t parent_step_key = 0;

  Level level = Level::Cell;
  TrajectoryCellKind cell_kind = TrajectoryCellKind::Event;
  int turn = 0;
  int step = 0;
  int request_num = 0;
  int lane = 0;  // 0 = 输入/上下文, 1 = 模型响应, 2 = 工具调用

  std::string call_id;
  std::wstring role_tag;
  std::wstring type;
  std::wstring summary;
  std::wstring raw_preview;
  std::wstring model_badge;

  int64_t timestamp_ms = 0;
  int64_t duration_ms = 0;
  int64_t tokens = 0;
  int64_t context_tokens = 0;
  int child_count = 0;

  // 四种时间轴模式下的归一化条带参数 [0, 1]
  float rel_start = 0.f;
  float rel_width = 0.04f;
  float actual_start = 0.f;
  float actual_width = 0.04f;
  float dur_start = 0.f;
  float dur_width = 0.04f;
  float duration_ratio = 0.04f;
  float time_pos = 0.f;

  bool is_error = false;
  bool compacted = false;

  TrajectoryInspectorData inspector;
};

}  // namespace dsh::ui
