#pragma once

#include "agent/agent_hooks.h"
#include "agent/interaction.h"
#include "ui/model/view_types.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

// 用户交互审批与澄清提问门控器（按 session_id 并发隔离，多会话审批/提问互不阻塞）
class InteractionGate final : public std::enable_shared_from_this<InteractionGate>,
                              public agent::IUserInteractionGate {
public:
  using PostUiFn = std::function<void(std::function<void()>)>;
  using BannerFn = std::function<void(std::string_view session_id, std::wstring)>;
  using QuestionWithdrawnFn = std::function<void(
      std::string session_id,
      std::string call_id,
      std::vector<agent::UserQuestionItem> questions)>;

  InteractionGate() = default;
  ~InteractionGate() override { shutdown(); }

  InteractionGate(const InteractionGate&) = delete;
  InteractionGate& operator=(const InteractionGate&) = delete;

  void bindCallbacks(PostUiFn post_ui, BannerFn on_banner, QuestionWithdrawnFn on_question_withdrawn = {});
  void shutdown();

  // UI 线程只读弹窗状态（按会话隔离过滤；SSH 首次信任 TOFU 单独走顶层安全弹窗）
  const std::optional<PendingApproval>& pendingApprovalFor(std::string_view session_id) const noexcept;
  const std::optional<PendingUserQuestion>& pendingUserQuestionFor(std::string_view session_id) const noexcept;
  const std::optional<PendingUserQuestion>& pendingSshTofuQuestion() const noexcept;
  void collectPendingSessions(std::unordered_set<std::string>& approval_sids,
                              std::unordered_set<std::string>& question_sids) const;
  // 返回当前存在 plan-review 同步审批待决问答的全部 session_id（供侧栏优先标注 "plan" 状态）
  std::unordered_set<std::string> pendingPlanReviewSessionIds() const;

  // 判定问答载荷是否属于 exit_plan_mode 同步方案审阅（intent_kind == "plan-review"）
  static bool isPlanReviewQuestions(const std::vector<agent::UserQuestionItem>& questions) noexcept {
    return !questions.empty() && questions[0].intent_kind == "plan-review";
  }
  static bool isPlanReviewQuestion(const PendingUserQuestion& pq) noexcept {
    return isPlanReviewQuestions(pq.questions);
  }

  // 后台 Agent 线程阻塞请求工具执行审批（不同会话并发等待，同会话串行）
  bool requestApproval(const agent::ToolPreExecuteContext& pre,
                       std::string& deny_reason,
                       std::stop_token app_stop);

  // 后台 Agent 线程阻塞提问（实现 agent::IUserInteractionGate）
  agent::UserQuestionResponse askQuestions(
      std::string_view session_id,
      std::string_view call_id,
      const std::vector<agent::UserQuestionItem>& questions,
      std::stop_token stop) override;

  // 统一策略源：仅非变更、非 shell/代码执行、非 SSH 密钥校验的只读工具允许会话级「始终允许」
  static bool canAlwaysAllowTool(std::string_view tool_name, bool is_mutating) noexcept;

  // UI 线程决议与清理（按会话隔离）
  void resolveApproval(bool approved,
                       std::string reason = {},
                       bool always_allow = false,
                       std::string_view expected_session_id = {});
  void resolveUserQuestion(bool cancelled,
                           std::vector<std::vector<std::string>> answers = {},
                           std::string_view expected_session_id = {});
  // holdUserQuestionDeadline 精确结果：区分无操作、成功锁定倒计时、以及临界点已超时撤回
  enum class DeadlineHoldResult : uint8_t {
    Noop = 0,
    Held = 1,
    Expired = 2,
  };

  // 永久取消指定会话当前阻塞提问的倒计时（要求非空 expected_session_id；用户移入鼠标、聚焦或按键时触发）
  DeadlineHoldResult holdUserQuestionDeadline(std::string_view expected_session_id);
  void resolveSshTofuQuestion(bool trust);
  void cancelPendingForSession(std::string_view session_id);
  void clearSessionAlwaysAllow(std::string_view session_id = {});
  void clearModalsForSession(std::string_view session_id) noexcept;

private:
  struct ApprovalWait {
    uint64_t req_seq = 0;
    bool ready = false;
    bool granted = false;
    std::string deny_reason;
  };

  struct QuestionWait {
    uint64_t req_seq = 0;
    bool ready = false;
    bool has_deadline = false;
    bool deadline_held = false;
    bool timed_out = false;
    std::chrono::steady_clock::time_point deadline{};
    agent::UserQuestionResponse response;
  };

  void notifyQuestionWithdrawnIfNeeded(PendingUserQuestion&& pq);

  PostUiFn post_ui_;
  BannerFn on_banner_;
  QuestionWithdrawnFn on_question_withdrawn_;
  std::atomic<bool> shutting_down_{false};

  // UI 线程独占读写：按 session_id 保存待决弹窗（值用 std::optional 便于零拷贝返回引用）
  std::unordered_map<std::string, std::optional<PendingApproval>> pending_approvals_;
  std::mutex approval_mu_;
  std::condition_variable approval_cv_;
  uint64_t approval_req_seq_ = 0;
  std::unordered_map<std::string, std::shared_ptr<ApprovalWait>> approval_waits_;
  std::unordered_map<std::string, std::unordered_set<std::string>> always_allowed_by_session_;

  std::unordered_map<std::string, std::optional<PendingUserQuestion>> pending_questions_;
  std::mutex question_mu_;
  std::condition_variable question_cv_;
  uint64_t question_req_seq_ = 0;
  std::unordered_map<std::string, std::shared_ptr<QuestionWait>> question_waits_;
};

}  // namespace dsh::ui
