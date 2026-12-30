#pragma once

#include "agent/dynamic_skill_registry.h"
#include "agent/interaction.h"
#include "agent/ptc_runtime.h"
#include "base/result.h"
#include "compat/attachments.h"
#include "llm/types.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::agent {

class IExecutionWorld;
struct BatchExecutionEnv;

// 工具作用域与动态可见性判定上下文
struct ToolActivationContext {
  std::string preset = "standard";  // "standard" | "creator" | "minimal"
  int delegation_depth = 0;
  bool plan_mode = false;
  bool model_supports_images = false;
  bool team_mode = false;
  std::unordered_set<std::string> loaded_skills;
  std::string session_id;
  std::unordered_set<std::string> loaded_mcp_tools;
  bool plan_entered = false;        // 当前会话是否曾进入过 Plan 模式（供 exit_plan_mode 渐进披露）
  std::string caller_tool;          // 受控子调用来源（run_code / cua_run_code），用于内部工具可见性
};

// 工具调用自描述 UI 卡片摘要（解耦投影器对具体工具名的硬编码）
struct ToolPresentation {
  std::string kind = "generic";  // "generic" | "read" | "edit" | "terminal" | "question" | "plan" | "image"
  std::string title;
  std::string subtitle;
  std::string file_path;
};

// 多模态 + 延迟注入 + 回合收敛统一工具结果结构
struct ToolResult {
  std::string output;
  bool is_error = false;
  std::optional<nlohmann::json> meta;             // 结构化可重放展示元数据（diffs / plan / deliverables / todos）
  std::optional<nlohmann::json> program_value;    // 仅驻留内存的程序化返回字段（仅 ctx.for_program 时填充，不落盘）
  std::vector<llm::ContentBlock> extra_blocks;    // 多模态附加内容块（仅存 AttachmentStore sha256 引用）
  std::vector<llm::Message> deferred_messages;    // 整批工具结算后紧邻注入的上下文消息（如 skill 正文）
  bool conclude_turn = false;                     // 置位后在完成当前步配对落盘后立即结束本轮（如 exit_plan_mode）
  std::optional<bool> next_plan_mode;             // 可选延迟 Plan 状态意图（在下一步 pre-step 边界提交）
  // 仅内存错误身份：由预执行门禁或工具写入，最终映射到上游 tool/result.error 的 name/code，不进入 meta 或独立落盘字段。
  std::string error_name;
  std::string error_code;
};

// 嵌套工具调用（如 PTC 程序内调用）携带的外层执行上下文
struct ToolCallParent {
  std::string token;           // 外层工具调用 ID
  std::string environment_id;  // 外层锁定的执行环境标识（"local" 或远端环境 ID）
  std::optional<std::chrono::steady_clock::time_point> deadline;  // 外层硬截止时间（供嵌套工具在到期前平滑晋升后台）
};

struct ToolExecutionContext {
  std::string session_id;
  std::string workspace_root;
  std::string call_id;
  std::optional<ToolCallParent> parent;
  std::string preset = "standard";
  int delegation_depth = 0;
  bool plan_mode = false;
  bool is_direct_human_turn = true;   // 当前轮是否为顶级直接人类提问轮（供 Goal 权威校验）
  int consecutive_goal_rounds = 0;    // 当前目标连续自主推进轮数（供 Goal blocked 3 轮阈值校验）
  bool model_supports_images = false;
  bool for_program = false;
  std::filesystem::path dsh_home;
  std::stop_token stop;
  // 当前步内用户新发 Steering 插话信号（仅等待类工具用于提前让出步边界，不中止普通工具）
  std::stop_token steer_stop;
  std::shared_ptr<IExecutionWorld> world;
  std::shared_ptr<compat::AttachmentStore> attachments;
  IUserInteractionGate* interaction = nullptr;
  // 当前工具调用所属批次环境；仅在一次 execute 内有效（cua_run_code 独立程序宿主复用 PTC 管线）
  BatchExecutionEnv* batch_env = nullptr;
  std::function<void(std::string_view event_type, nlohmann::json data)> emit_session_event;
  // 受控子工具调用通道：复用完整预检瀑布、沙箱/计划模式与人工审批门禁（透传单任务取消令牌）
  std::function<ToolResult(std::string_view sub_id,
                           std::string_view tool_name,
                           const nlohmann::json& args,
                           std::stop_token sub_stop)>
      invoke_guarded_subcall;
// 脱离调用栈帧的后台受控子调用通道（固定 approval_policy="never"，供后台受控任务安全走完拦截与审批门禁）
  std::function<ToolResult(std::string_view sub_id,
                           std::string_view tool_name,
                           const nlohmann::json& args,
                           std::stop_token sub_stop)>
      invoke_background_guarded_subcall;
};

class ITool {
public:
  virtual ~ITool() = default;
  virtual llm::ToolSchema schema() const = 0;
  // 按激活上下文（如 minimal 持久终端模式）按需返回裁剪后的工具 Schema，默认复用 schema()
  virtual llm::ToolSchema schemaFor(const ToolActivationContext& /*ctx*/) const { return schema(); }
  // 可选的结构化输出 JSON Schema（用于 PTC 模式自动生成精确 TypeScript ToolOutputMap 类型）
  virtual nlohmann::json outputSchema() const { return {}; }
  // 可选的 PTC 面向对象门面：非空时在 run_code 主 SDK 中替代平铺 tools.<name> 声明，并在会话首次运行前注入 JS 门面
  virtual std::string ptcFacadeDts() const { return {}; }
  virtual std::string ptcFacadeBootstrapJs() const { return {}; }
  // 该工具提供的只读 PTC 宿主模块（动态 import 可解析）；默认无模块
  virtual std::vector<PtcHostModule> ptcHostModules() const { return {}; }

  // 变更性与并发安全性：只读工具默认支持同波次并发执行，支持基于调用参数动态覆盖
  virtual bool isMutating() const noexcept { return false; }
  virtual bool isConcurrencySafe(const nlohmann::json& /*args*/) const noexcept { return !isMutating(); }
  // 声明工具内部是否会重入 AgentLoop / executeToolBatch，避免占用固定叶子工作池引发池饥饿死锁
  virtual bool spawnsNestedTurn() const noexcept { return false; }
  virtual int64_t defaultTimeoutMs() const noexcept { return 0; }
  // 工具自带受控计时（如 cua_run_code 的交互可暂停看门狗），外层不再另装看门狗
  virtual bool managesOwnTimeout() const noexcept { return false; }
  // 按激活上下文（如 minimal 持久终端模式）返回精准外层看门狗超时，默认复用 defaultTimeoutMs()
  virtual int64_t defaultTimeoutMs(const ToolActivationContext& /*ctx*/) const noexcept { return defaultTimeoutMs(); }
  // 显式参数 timeout_ms 允许的最大上限（外层看门狗按此上限裁剪，默认 600s）
  virtual int64_t maxTimeoutMs() const noexcept { return 600'000; }

  // 作用域可见性与按需拼装的工具使用规范提示词
  virtual bool isEnabled(const ToolActivationContext& /*ctx*/) const noexcept { return true; }
  virtual std::string promptGuidance() const { return {}; }
  // 仅 PTC 模式下追加的初始化指导（如 raw CUA 的 bridge 导入）
  virtual std::string ptcPromptGuidance() const { return {}; }
  virtual ToolPresentation presentCall(const nlohmann::json& args, std::string_view workspace_root) const;

  virtual ToolResult execute(const nlohmann::json& args, const ToolExecutionContext& ctx) = 0;
};

// 单调收敛的工具审批决策格（高限制等级永远覆盖低等级，与插件顺序无关）
enum class ApprovalDecision : uint8_t {
  Undecided = 0,  // 初始态：变更型工具按沙箱策略走用户审批
  Allow = 1,      // 自动放行（免人工弹窗确认）
  AskUser = 2,    // 强制人工确认（覆盖 Allow，即使只读工具也弹窗）
  Deny = 3,       // 硬阻断执行（最高等级，不可降级）
};

// Waterfall pre-execute 拦截上下文（PlanMode / 插件自动审查 / 审批门控 / 重复调用提醒）
struct ToolPreExecuteContext {
  std::string session_id;
  std::string workspace_root;
  int delegation_depth = 0;
  std::string tool_name;
  std::string call_id;
  std::string raw_arguments;
  nlohmann::json parsed_args;
  bool is_mutating = false;
  bool plan_mode = false;
  std::stop_token stop;
  ApprovalDecision decision = ApprovalDecision::Undecided;
  bool blocked = false;
  std::string block_reason;
  // 仅内存错误身份：门禁拒绝时随 blocked 一并带给工具结果。
  std::string error_name;
  std::string error_code;
  std::string injected_reminder;

  // 单调升级审批决策：Deny > AskUser > Allow > Undecided
  void propose(ApprovalDecision next, std::string_view why = {}) {
    if (static_cast<uint8_t>(next) > static_cast<uint8_t>(decision)) {
      decision = next;
      if (next == ApprovalDecision::Deny) {
        blocked = true;
        if (!why.empty()) block_reason.assign(why);
      } else if (!why.empty() && block_reason.empty()) {
        block_reason.assign(why);
      }
    }
  }
};

// 连续重复调用提醒器配置（支持自定义阈值与 include/exclude 通配符过滤）
struct RepeatToolReminderConfig {
  std::vector<int> thresholds = {3, 5, 8};
  std::vector<std::string> include;  // 空表示监控全部工具
  std::vector<std::string> exclude;  // 命中排除通配符的工具不触发重复提醒
};

// 连续重复调用提醒器（可配置阈值、通配符过滤、首档温和/高档带 500 字符参数预览）
class RepeatToolReminder {
public:
  void configure(RepeatToolReminderConfig cfg) { cfg_ = std::move(cfg); }
  std::optional<std::string> observe(std::string_view tool_name, std::string_view raw_args);
  void reset() noexcept;

private:
  RepeatToolReminderConfig cfg_;
  std::string last_signature_;
  int streak_ = 0;
};

// 作用域工具过滤规则（支持按 Preset 与显式 allow/deny 集合无侵入裁剪）
struct ScopedToolFilter {
  std::unordered_set<std::string> allow_only;
  std::unordered_set<std::string> deny;

  bool accepts(std::string_view name, std::string_view preset) const;
};

// 线程安全且输出顺序确定的工具注册表（按工具名字典序输出以保护前缀 KV Cache）
class ToolRegistry {
public:
  void registerTool(std::shared_ptr<ITool> tool);
  void unregisterTool(std::string_view name);
  std::shared_ptr<ITool> find(std::string_view name) const;

  std::vector<llm::ToolSchema> schemas() const;
  std::vector<llm::ToolSchema> schemasFor(const ToolActivationContext& ctx,
                                          const ScopedToolFilter* filter = nullptr) const;
  // 返回注册表内全部工具名（字典序，不受 isEnabled 或预设/权限过滤影响），供 toolOrder 校验已知全集
  std::vector<std::string> registeredToolNames() const;
  std::optional<ToolPresentation> presentToolCall(std::string_view name,
                                                  const nlohmann::json& args,
                                                  std::string_view workspace_root) const;
  size_t size() const;

  using TeamModeResolver = std::function<bool(std::string_view session_id)>;

  void setPtcRuntime(std::shared_ptr<IPtcRuntime> runtime);
  std::shared_ptr<IPtcRuntime> ptcRuntime() const;

  void setTeamModeResolver(TeamModeResolver resolver);
  bool isTeamModeEnabled(std::string_view session_id) const;

  // 返回挂载于工具注册表的上下文感知动态技能注册表（默认构造即非空）
  std::shared_ptr<DynamicSkillRegistry> dynamicSkills() const noexcept;

private:
  mutable std::shared_mutex mu_;
  std::unordered_map<std::string, std::shared_ptr<ITool>> tools_;
  std::shared_ptr<IPtcRuntime> ptc_runtime_;
  TeamModeResolver team_mode_resolver_;
  std::shared_ptr<DynamicSkillRegistry> dynamic_skills_ = std::make_shared<DynamicSkillRegistry>();
};

}  // namespace dsh::agent
