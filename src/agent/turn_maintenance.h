#pragma once

#include "agent/agent_hooks.h"
#include "agent/agent_loop.h"
#include "agent/preset_registry.h"
#include "agent/system_prompt.h"

#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::agent {

std::string cancelCauseKindString(AgentCancelCause::Kind k);
bool isContextOverflowError(const Error& err);
bool isImageOffloadError(const Error& err);

// 解析图片超限错误建议批量卸载张数，并构造合并后的 image/offload 事件（无可卸载图片返回 nullopt）
size_t requestedImageOffloadCount(const Error& err);
std::vector<std::pair<compat::SessionSeq, size_t>> findOffloadableImages(
    const std::vector<compat::SessionEvent>& snap,
    size_t max_count);
std::optional<compat::SessionEvent> buildBatchImageOffloadEvent(
    const std::vector<compat::SessionEvent>& snap,
    const Error& err,
    int64_t now_ms);

// 合并预设级与会话级工具过滤器
ScopedToolFilter mergeToolFilters(const ScopedToolFilter& preset_filter,
                                  const ScopedToolFilter& session_filter);

// 对齐原版 compaction-basic：按可用上下文窗口 16% 动态缩放尾部保留预算（不超过触发阈值一半）
int64_t computeScaledRetainTokens(int64_t ctx_win,
                                  int max_out_tokens,
                                  int64_t compact_trigger,
                                  int64_t base_retain_tokens) noexcept;

// 构造标准 V4 turn/end reason 对象
nlohmann::json buildTurnEndReasonJson(std::string_view end_kind,
                                      const AgentCancelCause& cancel_cause,
                                      const std::optional<Error>& end_error);

// 构造中断时的残余助手消息事件（仅在存在可见正文时写 assistant/message，纯思考仅写 assistant/attempt）
compat::SessionEvent buildAbortedAssistantEvent(const llm::AssistantStreamAccumulator& acc,
                                                const llm::ModelSelection& sel,
                                                int turn,
                                                int step,
                                                int64_t now_ms);

// 构造 llm/retry 与 llm/retry-started 审计事件（严格对齐原版 @deepseek-ai/dsh-llm-retry 结构）
compat::SessionEvent buildLlmRetryEvent(int turn,
                                        int step,
                                        std::string_view retry_id,
                                        std::string_view provider,
                                        std::string_view mode,
                                        std::string_view policy_key,
                                        int retry,
                                        std::optional<int> max_retries,
                                        int64_t delay_ms,
                                        const Error& err,
                                        int64_t now_ms);
compat::SessionEvent buildLlmRetryStartedEvent(int turn,
                                               int step,
                                               std::string_view retry_id,
                                               int retry,
                                               int64_t now_ms);

// 构造消息反馈写入/删除事件（保留首次 createdAt 与单调递增 updatedAt）
compat::SessionEvent buildMessageFeedbackEvent(const std::vector<compat::SessionEvent>& existing_events,
                                               std::string_view session_id,
                                               std::string message_id,
                                               int rating,
                                               const std::vector<std::string>& categories,
                                               std::string_view note,
                                               int64_t now_ms);

void sleepInterruptibly(int64_t total_ms, std::stop_token stop);
int64_t applyRetryJitter(int64_t delay_ms, double jitter_ratio);

void hydrateMessageAttachments(std::vector<llm::Message>& messages,
                               const compat::AttachmentStore& attachments);

// 仅检查 seq >= from_seq 的本进程新增事件中是否存在仍在后台运行的子代理（不依赖向量下标，兼容内存历史裁剪）
bool hasRunningBackgroundSubagent(const std::vector<compat::SessionEvent>& events, compat::SessionSeq from_seq);

// 从会话事件历史提取当前会话已成功加载的技能名称集合（含恢复/分叉会话继承的 Office 工具声明）
std::unordered_set<std::string> collectLoadedSkillsFromEvents(
    const std::vector<compat::SessionEvent>& events,
    bool is_ptc_mode = false);

// 扫描全量会话事件（不受 Compaction 遮蔽影响），收集本会话已按需加载的 MCP 工具规范名集合
std::unordered_set<std::string> collectLoadedMcpToolsFromEvents(
    const std::vector<compat::SessionEvent>& events);

// 收集并过滤当前步骤可见的本地磁盘、动态注册表、内置与插件技能列表
std::vector<compat::SkillDescriptor> collectStepActiveSkills(
    const SessionBootstrapContext& boot,
    const ResolvedSessionPreset& preset,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& ws_opt,
    const DynamicSkillRegistry* dynamic_skills = nullptr,
    const SkillQueryContext& query_ctx = {});

// 对账单步系统提示词、首轮工作区引导、运行时环境与时间上下文事件
std::vector<compat::SessionEvent> buildStepReconcileBatch(
    const std::vector<compat::SessionEvent>& snap,
    const SystemPromptAssemblyInput& sp_in,
    const SessionBootstrapContext& boot,
    const ResolvedSessionPreset& preset,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& ws_opt,
    const std::vector<compat::SkillDescriptor>& all_skills,
    bool& boot_extra_emitted,
    int turn,
    int step,
    int64_t ts_ms);

// 生成自动或手动上下文压缩检查点事件批次（失败时透传错误并保持原历史完整，不以残缺大纲覆写上下文）
Result<std::vector<compat::SessionEvent>> generateCompactionBatch(
    const std::vector<compat::SessionEvent>& snap,
    const std::shared_ptr<llm::ProviderRegistry>& providers,
    const llm::ModelSelection& sel,
    const std::vector<llm::ToolSchema>& tool_schemas,
    const compat::AttachmentStore* attachments,
    int64_t retain_recent_tokens,
    int summary_max_tokens,
    size_t fallback_keep_turns,
    std::optional<int> turn,
    std::string_view manual_summary,
    std::stop_token stop,
    std::string_view session_id = {});

}  // namespace dsh::agent
