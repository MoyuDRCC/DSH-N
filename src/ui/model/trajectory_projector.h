#pragma once

#include "compat/session_types.h"
#include "ui/model/trajectory_models.h"
#include "ui/model/model_i18n.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

// 三级轨迹与检查器台账投影器（TurnGroup -> StepGroup (#Req) -> Cell -> SubCell）
class TrajectoryProjector {
public:
  TrajectoryProjector(std::string workspace_utf8, bool english, TrFn tr = {});

  void feed(const compat::SessionEvent& ev, int cur_turn, int cur_step);

  // 追加一条 PTC 子工具调用行（挂载在当前 StepGroup 下）
  size_t appendSubToolCall(uint64_t seq,
                           int64_t time_ms,
                           int turn,
                           int step,
                           const std::string& sub_call_id,
                           const std::string& tool_name,
                           const std::string& summary_utf8,
                           const std::string& raw_args_utf8);

  void settleSubToolCall(size_t row_idx,
                         uint64_t end_seq,
                         int64_t end_time_ms,
                         bool is_error,
                         const std::string& output_utf8,
                         const std::string& preview_utf8);

  // 从单条会话事件中按需提取轨迹检查器大文本载荷；返回 true 表示需继续扫描后续事件
  static bool collectRowDetail(const compat::SessionEvent& ev,
                               uint64_t seq,
                               uint64_t result_seq,
                               TrajectoryRowDetail& detail);

  void markShadowedRange(uint64_t start_seq, uint64_t end_seq);
  void markShadowedSeqs(const std::vector<uint64_t>& seqs);

  std::vector<TrajectoryRow> finish();

private:
  void ensureTurnRow(int turn, uint64_t seq, int64_t time_ms);
  void ensureStepRow(int turn, int step, uint64_t seq, int64_t time_ms);

  struct TurnTrack {
    size_t row_idx = SIZE_MAX;
    uint64_t key = 0;
    int64_t start_ms = 0;
    int64_t end_ms = 0;
    int64_t total_tokens = 0;
    int step_count = 0;
  };

  struct StepTrack {
    size_t row_idx = SIZE_MAX;
    uint64_t key = 0;
    uint64_t turn_key = 0;
    int turn = 0;
    int step = 0;
    int request_num = 0;
    int64_t start_ms = 0;
    int64_t first_token_ms = -1;
    int64_t end_ms = 0;
    std::string provider;
    std::string model;
    std::shared_ptr<const std::string> options_json;
    std::shared_ptr<const std::string> sys_prompt;
    std::shared_ptr<const std::string> prev_sys_prompt;
    std::shared_ptr<const std::string> tools_json;
    std::shared_ptr<const std::string> prev_tools_json;
  };

  std::string workspace_utf8_;
  bool english_ = false;
  TrFn tr_;
  int next_request_num_ = 1;
  int64_t min_time_ms_ = INT64_MAX;
  int64_t max_time_ms_ = 0;
  int64_t latest_context_tokens_ = 0;

  std::shared_ptr<const std::string> active_sys_prompt_;
  std::shared_ptr<const std::string> prev_sys_prompt_;
  std::shared_ptr<const std::string> active_tools_json_;
  std::shared_ptr<const std::string> prev_tools_json_;
  std::string active_provider_;
  std::string active_model_;
  std::shared_ptr<const std::string> active_options_json_;

  std::vector<TrajectoryRow> rows_;
  std::map<int, TurnTrack> turns_;
  std::map<std::pair<int, int>, StepTrack> steps_;
  std::unordered_map<std::string, size_t> call_to_row_idx_;
  std::unordered_map<uint64_t, std::vector<size_t>> seq_to_row_indices_;
};

}  // namespace dsh::ui
