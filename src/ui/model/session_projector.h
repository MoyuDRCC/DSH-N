#pragma once

#include "agent/tool.h"
#include "compat/session_types.h"
#include "ui/model/chat_models.h"
#include "ui/model/process_grouper.h"
#include "ui/model/model_i18n.h"
#include "ui/model/ptc_projection.h"
#include "ui/model/tool_card_projector.h"
#include "ui/model/trajectory_projector.h"

#include <climits>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::compat {
class SessionStore;
struct SessionLogIndex;
}  // namespace dsh::compat

namespace dsh::ui {

// 工作区前缀剥离、代码语言推断、行级 Diff 计数、空白折叠预览截断与本地化时间戳格式化辅助
std::string stripWorkspacePrefixUtf8(std::string_view path, std::string_view ws_utf8);
std::wstring guessEditorLanguage(std::wstring_view path);
void computeLineDiffCounts(std::string_view old_s, std::string_view new_s, int& added, int& removed);
std::string collapsePreviewUtf8(std::string_view src, size_t max_codepoints);
std::wstring formatTimestampLabel(int64_t epoch_ms, bool english, const TrFn& tr = {});
std::wstring formatTurnTriggerTitle(std::string_view kind, bool english, const TrFn& tr = {});
std::wstring formatSubagentSettledTitle(std::string_view stop_reason, bool english, const TrFn& tr = {});

// Chat 自动启用判定：未显式选择、未记录预设、已有轮次且从未发送请求头的非隐藏子会话才自动启用
inline bool shouldAutoEnableChatOnProjection(bool chat_mode_selected,
                                             bool recorded_preset_empty,
                                             bool has_turn_start,
                                             bool has_request_header,
                                             std::string_view session_origin) noexcept {
  return !chat_mode_selected && recorded_preset_empty && has_turn_start && !has_request_header &&
         !compat::isHiddenChildOrigin(session_origin);
}

// 单遍无损流式会话投影器：
// - 展示层与模型 Prompt Surface 解耦，压缩检查点原位渲染为交互摘要条，完整保留压缩前全部历史轮次；
// - 委托 ToolCardProjector、ProcessGrouper 与 TrajectoryProjector 生成富工具卡片、两级折叠树与三级轨迹台账。
class SessionViewProjector {
public:
  struct Options {
    std::string workspace_utf8;
    std::string step_display_mode = "standard";
    std::string step_collapse_timing = "after_turn";
    std::string folded_replies = "all";
    bool english = false;
    // 控制器注入的 tr(zh,en) 六语种解析；未注入时按 english 回退中/英
    TrFn tr;
    // 当前界面语言代码（用于失败文案的标点连接）
    std::string language;
    bool session_live = false;
    bool include_trajectory = true;
    bool skip_initial_system_prompt = false;
    // 历史轮次滑动窗口上限：>0 时仅物化末尾窗口轮次；0 表示全量物化
    int max_materialized_turns = 0;
    // 自适应窗口参数（启用单遍索引尾窗加载时生效）：最少 min_materialized_turns 轮，
    // 向前扩展至满足字节/事件预算或 max_materialized_turns 上限，短对话最高扩至 short_session_max_turns 轮
    int min_materialized_turns = 2;
    int short_session_max_turns = 16;
    size_t tail_raw_byte_budget = 2u * 1024u * 1024u;
    size_t tail_event_budget = 1200u;
    // 可选跨轮基线上下文（供按轮区间增量前插复现与全量投影一致的折叠、反馈与旧格式压缩统计）
    int forced_max_human_turn = 0;
    const std::unordered_map<std::string, int>* preset_feedback_by_msg_id = nullptr;
    const std::unordered_map<std::string, CompactionShadowSeed>* preset_compaction_shadows = nullptr;
    const agent::ToolRegistry* tools = nullptr;
    std::string session_id;
    std::string session_origin;         // SessionHeader.origin（rewind 隐藏继承分隔线）
    std::string initial_header_preset;  // SessionHeader.agent_preset（空表示未在头记录预设）
    std::optional<uint64_t> latest_inherited_seed_seq;  // 仅在该位点发射唯一继承历史分隔线（跨分页不重复）
  };

  SessionViewProjector();
  explicit SessionViewProjector(Options opts);

  void feed(const compat::SessionEvent& ev);
  // 轻量全会话摘要喂入：跳过重型载荷 JSON 解析，仅更新轮次大纲、统计、上下文账本、Todo/Team/Goal/插件与反馈状态
  void feedSummaryEnvelope(const compat::SessionEventEnvelope& env,
                           std::string_view raw_line,
                           int source_version);
  ProjectedSessionView finish();

  static ProjectedSessionView projectEvents(const std::vector<compat::SessionEvent>& events,
                                            Options opts);

  // 单遍流式扫描磁盘日志：同步产出 SessionLogIndex，仅物化自适应尾部窗口轮次（跳过前序重型载荷解析与投影）
  struct IndexedLoadResult {
    ProjectedSessionView view;
    std::shared_ptr<compat::SessionLogIndex> index;
  };
  static Result<IndexedLoadResult> projectIndexedLogFile(
      const compat::SessionStore& store,
      const std::filesystem::path& log_path,
      Options opts,
      const std::function<bool()>& should_cancel = nullptr);

  // 基于已有 SessionLogIndex 仅解码并投影 [from_turn .. to_turn] 区间轮次，用于 O(页) 增量前插
  struct TurnRangeSlice {
    std::vector<ChatDisplayItem> items;
    std::map<int, size_t> turn_anchor_offsets;  // turn -> items 内相对锚点下标
  };
  static Result<TurnRangeSlice> projectTurnRangeFromIndex(
      const compat::SessionStore& store,
      const compat::SessionLogIndex& index,
      int from_turn,
      int to_turn,
      Options opts);

private:
  void handleUserMessageEvent(const compat::SessionEvent& ev);
  void handleAssistantEvent(const compat::SessionEvent& ev);
  void handleToolCallEvent(const compat::SessionEvent& ev);
  void handleToolResultEvent(const compat::SessionEvent& ev);
  void handleTurnEndEvent(const compat::SessionEvent& ev);
  void ensureToolCallItem(uint64_t seq,
                          int turn_num,
                          int step_num,
                          const std::string& call_id,
                          const std::string& tool_name,
                          const std::string& raw_args);
  void applySurfaceLedger(std::string_view ev_type,
                          uint64_t ev_seq,
                          int64_t ev_bytes,
                          const compat::SurfaceOp& surface_op,
                          const std::string& compaction_id,
                          const std::string& source_cmd_id);
  void applyTodoArgsJson(std::string_view raw_args_json);
  void accumulateUsageSummary(int turn_num,
                              int step_num,
                              int64_t in_t,
                              int64_t cr_t,
                              int64_t cw_t,
                              int64_t out_t,
                              int64_t rs_t);
  void flushPendingAttemptAsInterrupted(int turn_num, uint64_t seq);
  void emitTurnTailIfNeeded(int turn_num, uint64_t end_seq, bool allow_mid_insert = false);
  int resolveWindowCutoffTurn() const noexcept;
  void pruneMaterializedBeforeTurn(int cutoff_turn);

  struct SurfaceSpan {
    uint64_t seq = 0;
    int64_t bytes = 0;
    bool is_system = false;
    bool shadowed = false;
  };

  struct CompactionRecord {
    int shadowed_count = 0;
    int64_t shadowed_tokens = 0;
    bool manual = false;
    bool emitted = false;
    std::string summary_utf8;
  };

  struct TurnAccumulator {
    uint64_t start_seq = 0;
    uint64_t last_seq = 0;
    std::optional<uint64_t> turn_end_seq;  // 仅在收到正式 turn/end 时记录，供按轮精确分支
    int64_t start_ms = 0;
    int64_t end_ms = 0;
    bool has_human_opener = false;
    bool has_turn_opener = false;
    bool has_process_evidence = false;
    bool has_assistant_activity = false;
    bool has_asst_reply = false;
    bool has_post_prose_block = false;
    bool tail_emitted = false;
    bool hit_max_tokens = false;
    bool end_interrupted = false;  // turn/end 原因为 interrupted（崩溃/强制中断）时禁用分支
    int feedback = 0;
    std::string last_assistant_msg_id;
    std::string prompt_preview;
    std::string response_preview;
    TurnUsageBreakdown usage;
    std::vector<DeliverableFileItem> deliverables;
    std::vector<nlohmann::json> created_schedules;
    std::map<std::wstring, ChangedFileEntry> changed_files;
  };

  struct OpenStepState {
    bool active = false;
    int turn = 0;
    int step = 0;
    int64_t start_ms = 0;
    int64_t first_token_ms = -1;
    std::string provider;
    std::string model;
  };

  struct StepUsageRecord {
    bool valid = false;
    int turn = 0;
    int step = 0;
    int64_t uncached_in = 0;
    int64_t cache_read = 0;
    int64_t cache_write = 0;
    int64_t output = 0;
    int64_t reasoning = 0;
  };

  struct PendingAttemptState {
    bool active = false;
    int turn = 0;
    int step = 0;
    uint64_t seq = 0;
    std::string reasoning_utf8;
    std::string text_utf8;
  };

  struct PendingTeamCmd {
    uint64_t seq = 0;
    int turn = 0;
    std::string args;
  };

  Options opts_;
  TrajectoryProjector traj_proj_;
  PtcSubCallAggregator ptc_agg_;
  agent::TeamState team_state_;
  std::optional<agent::GoalRecord> active_goal_;
  std::unordered_map<std::string, PendingTeamCmd> pending_team_cmds_;
  std::vector<ChatDisplayItem> raw_items_;
  std::vector<TodoItemView> session_todos_;
  std::vector<SurfaceSpan> surface_spans_;
  std::vector<std::pair<std::string, nlohmann::json>> plugin_records_;
  std::vector<SubagentSpawnRecord> spawned_subagents_;

  std::map<int, TurnAccumulator> turns_;
  std::map<int, TurnProcessFacts> turn_facts_;
  std::unordered_map<std::string, size_t> call_to_item_idx_;
  std::unordered_map<std::string, std::string> call_raw_args_;
  std::unordered_map<std::string, std::vector<ToolDiffRecord>> call_diffs_;
  std::unordered_map<std::string, nlohmann::json> call_metas_;
  std::unordered_map<std::string, size_t> cmd_to_item_idx_;
  std::unordered_map<std::string, size_t> retry_to_item_idx_;
  std::unordered_map<uint64_t, size_t> retry_step_to_idx_;  // (turn<<32)|step -> 最近重试项
  std::unordered_map<std::string, CompactionRecord> compactions_;
  bool seen_initial_system_prompt_ = false;
  bool last_event_was_steering_ = false;
  std::unordered_map<std::string, size_t> subagent_idx_by_id_;
  std::unordered_map<std::string, size_t> subagent_idx_by_call_;
  std::unordered_map<std::string, int> feedback_by_msg_id_;
  std::unordered_map<std::string, int> msg_id_to_turn_;

  // 常数空间追踪末轮是否具备原地续跑资格
  struct ContinuationTracker {
    bool admitted = false;
    bool failed_attempt = false;
    uint64_t ending_seq = 0;

    void onTurnStart() noexcept {
      admitted = false;
      failed_attempt = false;
      ending_seq = 0;
    }
    void onStepOrAssistantMessage() noexcept { failed_attempt = false; }
    void onUserMessage(bool is_append, std::string_view src_kind, bool has_content) noexcept {
      if (!admitted && is_append &&
          ((src_kind == "user" && has_content) || (src_kind == "retry" && !has_content))) {
        admitted = true;
      }
    }
    void onAssistantAttempt() noexcept { failed_attempt = true; }
    void onTurnEnd(uint64_t seq, std::string_view reason_kind, std::string_view err_code) noexcept {
      const bool ok =
          (reason_kind == "error" && isContinuableFailureCode(err_code) && admitted && failed_attempt);
      admitted = false;
      failed_attempt = false;
      ending_seq = ok ? seq : 0;
    }
  };

  OpenStepState open_step_;
  StepUsageRecord last_step_usage_;
  PendingAttemptState pending_attempt_;
  ContinuationTracker continuation_;
  SessionStatsSummary stats_;

  uint64_t event_local_id_ = 1;
  std::unordered_map<std::string, int64_t> summary_call_start_ms_;
  nlohmann::json last_tools_json_;
  size_t last_human_item_idx_ = SIZE_MAX;
  // 当前无边界消息批次内的直接用户/引导消息索引（skill-invocation 回填到批内全部气泡）
  std::vector<size_t> skill_batch_human_indices_;
  int last_human_turn_ = 0;
  int max_human_turn_ = 0;
  int last_closed_turn_ = -1;
  int closed_turns_ = 0;
  int closed_steps_ = 0;
  int turn_count_ = 0;
  int step_count_ = 0;
  int window_min_turn_ = 0;
  int cur_turn_ = 1;
  int cur_step_ = 1;
  bool in_turn_ = false;
  int64_t tools_tokens_est_ = 0;
  int64_t reported_context_window_ = 0;
  int64_t last_reported_context_tokens_ = 0;
  int64_t min_time_ms_ = INT64_MAX;
  int64_t max_time_ms_ = 0;
  std::string active_provider_;
  std::string active_model_;
  std::string active_reasoning_effort_;
  bool plan_mode_ = false;
  std::string explicit_title_;
  std::string fallback_title_;
  std::string first_user_title_;
  std::string environment_id_;
  std::string environment_cwd_;
  std::string followed_environment_id_;
  std::string permission_preset_;
  std::string recorded_preset_;
  bool has_turn_start_ = false;
  bool has_request_header_ = false;
  compat::SessionPresetCommitment preset_commitment_ = compat::SessionPresetCommitment::Unrecorded;
  std::vector<std::string> side_conversation_ids_;
};

}  // namespace dsh::ui
