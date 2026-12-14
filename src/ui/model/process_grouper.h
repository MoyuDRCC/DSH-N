#pragma once

#include "ui/model/chat_models.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace dsh::ui {

// 单轮结构化运行态与耗时元数据（供两级过程分组裁决使用）
struct TurnProcessFacts {
  int turn = 0;
  int64_t start_ms = 0;
  int64_t end_ms = 0;
  bool closed = false;
  bool aborted = false;
  bool failed = false;
  bool has_steering = false;
};

enum class StepGroupingMode : uint8_t {
  Collapsed = 0,  // compact / standard：运行中与历史均显示可折叠分组头
  History = 1,    // detailed：运行态与延后收起态平铺，进入历史态后转为分组头
  None = 2,       // verbose：永不分组，始终平铺
};

// 对齐原版 presentation-policy.ts：四档展示模式的单一事实能力矩阵
struct ChatPresentationPolicy {
  bool fold_completed_turns = true;
  StepGroupingMode step_grouping = StepGroupingMode::Collapsed;
  bool live_process_detail = true;
  bool settled_reasoning_preview = true;
  bool program_calls_open = false;

  static ChatPresentationPolicy forMode(std::string_view mode) noexcept;
};

struct ProcessGroupingOptions {
  std::string step_display_mode = "standard";      // "compact" | "standard" | "detailed" | "verbose"
  std::string step_collapse_timing = "after_turn"; // "after_turn" | "next_input"
  std::string folded_replies = "all";              // "all" | "final_only"
  bool english = false;
};

// 对齐原版 message-chrome.ts formatRunDuration：向下取整秒数（最少 1 秒），支持小时/分/秒
std::wstring formatRunDuration(int64_t ms, bool english);

// 对齐原版 conversation-nodes 两级过程折叠引擎：
// - 一级 TurnProcess：覆盖所有已闭合轮次（耗时 / 已停止 / 失败），按内容与策略决定是否可折叠；
// - 二级 ProcessGroup：连续思考、上下文注入与工具步骤聚合为 15 类自然语言摘要容器，保证同轮多组唯一 stable_id；
// - 四档展示模式：精确控制思考、工具与上下文注入行的展示密度及历史展开限高滚动。
class ProcessGrouper {
public:
  static std::vector<ChatDisplayItem> buildGroupedChatStream(
      std::vector<ChatDisplayItem>&& raw_items,
      const std::map<int, TurnProcessFacts>& turn_facts,
      int max_human_turn,
      const ProcessGroupingOptions& opts);
};

}  // namespace dsh::ui
