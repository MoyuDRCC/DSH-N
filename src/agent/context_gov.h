#pragma once

#include "agent/compaction_recent_messages.h"
#include "base/result.h"
#include "compat/attachments.h"
#include "compat/compaction_config.h"
#include "compat/session_types.h"
#include "agent/token_meter.h"
#include "llm/provider.h"
#include "llm/types.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

struct ContextGovConfig {
  int64_t max_inline_tool_tokens = 12'500;   // SpillPolicy 内联预算
  size_t prune_threshold_chars = 8192;       // ToolResultPruner 码点阈值
  size_t prune_head_chars = 4096;
  size_t prune_tail_chars = 1024;
  int64_t auto_compact_trigger_tokens = 0;   // 0 表示由 computeAutoCompactTrigger 按模型上下文窗口动态计算
  int64_t headroom_tokens = 32'768;          // headroomTokens：为压缩留出输出余量
  int64_t retain_recent_tokens = 20'000;     // 常规压力压缩尾部保留预算
  int64_t summary_max_tokens = 65'536;       // 默认 maxTokens = 已配置 headroomTokens，否则 65536（受目标模型 max_tokens 上限约束）
  compat::ResolvedCompactionPolicy compaction;  // compaction-basic 全局默认（完整政策）
  std::vector<compat::ResolvedCompactionModelPolicy> compaction_model_policies;
  bool compaction_auto = true;
  bool compaction_config_valid = true;
  std::string compaction_config_error;
};

// 将严格校验后的 compaction-basic 原始配置复制/解析到运行期政策；无效时整行默认且停用自动压缩。
void applyCompactionBasicConfig(ContextGovConfig& cfg, const compat::CompactionBasicConfig& raw,
                                bool valid = true, std::string_view error = {});

// 精确 provider/model 政策选择；无匹配返回全局 compaction。
const compat::ResolvedCompactionPolicy& resolveCompactionPolicy(const ContextGovConfig& cfg,
                                                                std::string_view provider,
                                                                std::string_view model);

enum class CompactionTrigger : uint8_t {
  Pressure,
  ContextOverflow,
  Manual,
};

// 已应答、工具成对平衡的当前 Surface 闭区间；route_tokens 为计量器对区间各节点的路由价。
struct CompactionRange {
  size_t start_idx = 0;
  size_t end_idx = 0;
  compat::SessionSeq start_seq = 0;
  compat::SessionSeq end_seq = 0;
  std::vector<compat::SessionSeq> shadowed_seqs;
  int64_t shadowed_tokens = 0;
  int64_t route_tokens = 0;
};

// 一次压缩事务的范围/引用/摘要限额参数；三入口只在这里选择 keepUnread 与保留尾部。
struct CompactionRunOptions {
  int64_t retain_tokens = 0;
  bool keep_unread = true;
  int64_t quote_tokens = 0;
  int64_t max_summary_omissions = 0;
  bool quote_before_summary = false;
  bool include_failed_tool_calls = false;
  CompactionToolResultLimits summary_tool_result_limits;
  std::optional<int64_t> pressure_limit_tokens;  // 压力口径的绝对 checkpoint 上限来源
  std::optional<int64_t> checkpoint_limit_tokens;  // 事务内按 range 计算后的 checkpoint 上限
  std::vector<compat::SessionSeq> omitted_seqs;  // 摘要请求略去的已选节点（C 缩容前置）
  std::optional<CompactionToolResultLimits> tool_result_limits;  // 摘要请求实际截断限额（C 缩容前置）
  bool summary_paused = false;  // 连续失败达到 maxPressureFailures 后仅 prune
};

struct CompactionSpec {
  int64_t context_window = 0;
  int64_t message_budget_tokens = 0;
  int64_t threshold_tokens = 0;
  int64_t retain_tokens = 0;
  int64_t quote_tokens = 0;
};

struct CompactionSpecError {
  std::string target_key;
  std::string message;
};

// 路由 W/O/policy 的 trigger 公式；native autoCompactTokens 仅作上限收紧。
std::optional<CompactionSpec> resolveCompactionSpec(const compat::ResolvedCompactionPolicy& policy,
                                                    int64_t context_window,
                                                    int64_t reserved_output_tokens,
                                                    int64_t native_override_tokens = 0,
                                                    CompactionSpecError* error = nullptr);

// 由解析后的政策与窗口/输出预算形成 B 的引用与保留参数；触发阈值/缩容/计数仍由 C 负责。
CompactionRunOptions makeCompactionRunOptions(const compat::ResolvedCompactionPolicy& policy,
                                               CompactionTrigger trigger,
                                               int64_t context_window,
                                               int64_t reserved_output_tokens);

// 1. SpillPolicy：超长单次工具输出自动落盘 $DSH_HOME/spill/ 并按码点边界填充内联头尾预览（豁免 read 工具；
// 扣减 spill 提示与伴随图片块的 token 预算，确保总内联体积不超标）
std::string applySpillPolicy(std::string_view raw_output,
                             const compat::AttachmentStore& attachments,
                             const ContextGovConfig& cfg = {},
                             std::string_view tool_name = {},
                             size_t inline_image_count = 0);

// 2. ToolResultPruner：按 Unicode 码点安全切分早期超大 tool/result，每条替换前紧邻产出标准 compaction/prune 事件
std::vector<compat::SessionEvent> buildToolResultPruneEvents(
    const std::vector<compat::SessionEvent>& existing_events,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    const ContextGovConfig& cfg = {});

// 3. 已应答范围选择：跳过 system 头，终点落在最后有效 assistant/message 与其配对 tool/result；
// keepUnread/retainTokens 保留尾部整节点且不拆工具对；overflow 传 keepUnread=false 可连未读结果一起压。
std::optional<CompactionRange> selectCompactionRange(
    const std::vector<compat::SessionEvent>& existing_events,
    const TokenMeasurement& measurement,
    int64_t retain_tokens,
    bool keep_unread);

// 4. 构造确定性 V4 压缩事务事件序列：[compaction/start, compaction/summary, user/message(compact-checkpoint), compaction/end]
std::vector<compat::SessionEvent> buildCompactionEvents(
    const std::vector<compat::SessionEvent>& existing_events,
    std::string_view summary_markdown,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    const CompactionRunOptions& run_options,
    std::optional<int> open_turn = std::nullopt,
    std::optional<std::string> source_command_id = std::nullopt);

// 检查事件流中是否存在未配对 compaction/end 的 compaction/start（用作持久化并发锁）
bool hasUnclosedCompactionStart(const std::vector<compat::SessionEvent>& events) noexcept;

// 5. 复用当前会话前缀 KV Cache 的流式 LLM 检查点摘要生成与事务组装
Result<std::vector<compat::SessionEvent>> runStreamingLlmCompaction(
    const std::vector<compat::SessionEvent>& existing_events,
    const CompactionRange& span,
    const CompactionRunOptions& compaction_options,
    const std::shared_ptr<llm::ProviderRegistry>& providers,
    const llm::ModelSelection& fallback_selection,
    const std::vector<llm::ToolSchema>& active_tools,
    const compat::AttachmentStore* attachments,
    compat::SessionSeq next_seq,
    int64_t now_ms,
    std::optional<int> open_turn,
    std::optional<std::string> source_command_id,
    int64_t summary_max_tokens,
    std::stop_token stop,
    std::string_view session_id = {},
    std::string_view preset_compaction_id = {},
    bool emit_start_event = true,
    std::string_view focus_instructions = {},
    std::function<std::optional<std::vector<compat::SessionEvent>>()> on_image_offload = {},
    const ContextGovConfig* context_gov = nullptr,
    const llm::ModelSelection* current_selection = nullptr);

// 估算当前 Surface 总 token 数
int64_t estimateSurfaceTokens(const std::vector<compat::SessionEvent>& events);

}  // namespace dsh::agent
