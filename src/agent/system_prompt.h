#pragma once

#include "agent/agent_hooks.h"
#include "agent/preset_registry.h"
#include "agent/tool.h"
#include "compat/attachments.h"
#include "compat/session_types.h"
#include "agent/execution_world.h"
#include "llm/types.h"

#include <cstdint>
#include <atomic>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::compat {
struct ModelDefinition;
}  // namespace dsh::compat

namespace dsh::llm {
class ILlmProvider;
}  // namespace dsh::llm

namespace dsh::agent {

// 协议层工具定义中途变更能力模式
enum class ToolUpdateMode : uint8_t {
  LeadingOnly = 0,   // 不支持对话中途工具变更：每步直接发送当前生效工具集，无 defer_loading
  AdditionOnly = 1,  // 仅支持对话中途追加工具（如 deepseek-flash）：保留基线前缀并以 defer_loading=true 追加新增
  InHistory = 2,     // 支持对话中途新增与移除工具：按存活集合及活跃引用投影并标注中途新增 defer_loading=true
};

// 解析指定 Provider 协议与模型选择的工具变更能力（含 deepseek-messages + deepseek-flash 回退）
ToolUpdateMode resolveToolUpdateMode(std::string_view protocol,
                                     const compat::ModelDefinition* mdef,
                                     const llm::ModelSelection& sel) noexcept;
ToolUpdateMode resolveToolUpdateMode(const llm::ILlmProvider* provider,
                                     const compat::ModelDefinition* mdef,
                                     const llm::ModelSelection& sel) noexcept;

// 34 个标准段落排序槽位
namespace SectionOrders {
inline constexpr int kHarnessIdentity = -1000;
inline constexpr int kDeploymentPersonaPrefix = 0;
inline constexpr int kBehaviorProgressUpdates = 100;
inline constexpr int kPlanPolicy = 500;
inline constexpr int kPlanStatus = 501;
inline constexpr int kSidechatPolicy = 502;
inline constexpr int kTeamPolicy = 600;
inline constexpr int kPtcOnly = 800;
inline constexpr int kFileReference = 900;
inline constexpr int kToolBash = 1000;
inline constexpr int kToolPwsh = 1010;
inline constexpr int kToolRead = 1100;
inline constexpr int kToolWrite = 1200;
inline constexpr int kToolEdit = 1300;
inline constexpr int kToolApplyPatch = 1350;
inline constexpr int kToolGlob = 1400;
inline constexpr int kToolGrep = 1500;
inline constexpr int kToolJobs = 1600;
inline constexpr int kToolPty = 1700;
inline constexpr int kToolPtyPanel = 1710;
inline constexpr int kToolWebSearch = 2000;
inline constexpr int kToolWebFetch = 2100;
inline constexpr int kToolLsp = 2200;
inline constexpr int kToolSessionQuery = 2300;
inline constexpr int kToolGoal = 2400;
inline constexpr int kToolSchedule = 2500;
inline constexpr int kToolSubagent = 2800;
inline constexpr int kToolReport = 2900;
inline constexpr int kToolComputerUse = 3000;
inline constexpr int kMcpServers = 3100;
inline constexpr int kToolsSdk = 5000;
inline constexpr int kDeliverableFileReferences = 9000;
inline constexpr int kStructuredOutput = 9900;
inline constexpr int kHarnessSource = 10000;
inline constexpr int kWebSurface = 10100;
inline constexpr int kDeploymentPersonaSuffix = 10200;
}  // namespace SectionOrders

struct PromptSectionSpec {
  std::string name;
  int order = 0;
  std::string text;
  bool interpolate = true;
  bool complete = false;
  // std::nullopt 使用默认替换通知；显式空串表示静默替换（不注入替换通知块）
  std::optional<std::string> replacement_notice;
  std::string retirement_notice;
};

struct RuntimeContextEntry {
  std::string name;
  int order = 0;
  std::string text;
  bool required = false;
};

// 上游 system-prompt 的保留占位名：toolOrder 在此处插入未列出的其余工具
inline constexpr std::string_view kToolOrderRest = "<unlisted-tools>";

// 系统提示实时开关：Agent 每个步骤通过共享快照读取，配置热更新无需重建会话
struct PromptLiveSettings {
  std::atomic<bool> include_harness_identity{true};
  std::atomic<bool> include_runtime_context{true};

  // 每次更新 toolOrder 配置时调用：重复或缺少 rest 占位时记录警告并保留上次有效顺序；
  // nullopt（未配置或 null）恢复字典序。返回 true 表示本次配置被接受。
  bool updateToolOrder(const std::optional<std::vector<std::string>>& configured);
  // 读取当前生效的 toolOrder（nullopt 表示按工具名字典序）
  std::optional<std::vector<std::string>> currentToolOrder() const;

private:
  mutable std::mutex tool_order_mu_;
  std::optional<std::vector<std::string>> last_seen_tool_order_;
  std::optional<std::vector<std::string>> accepted_tool_order_;
  bool has_seen_tool_order_ = false;
  bool last_seen_tool_order_valid_ = true;
};

struct SystemPromptAssemblyInput {
  ResolvedSessionPreset preset;
  std::string custom_persona_override;
  llm::ModelSelection selection;
  ToolActivationContext activation;
  ScopedToolFilter tool_filter;
  const ToolRegistry* tools = nullptr;
  std::string workspace_root;
  SandboxMode sandbox_mode = SandboxMode::WorkspaceWrite;
  std::string approval_policy = "on-request";
  int delegation_depth = 0;
  std::string subagent_role;  // 委派角色放入 runtime-context 而非 system_prompt 首部，保持父子前缀缓存一致
  std::vector<PromptSectionSpec> extra_sections;
  std::vector<RuntimeContextEntry> extra_runtime_context;
  bool disable_progress_updates = false;
  bool include_harness_identity = true;
  bool include_runtime_context = true;
};

// 严格变量插值（替换 {{provider}} / {{model}} 等已注册变量）
std::string interpolatePromptVariables(
    std::string_view raw,
    const std::unordered_map<std::string, std::string>& vars);

// 校验 toolOrder 配置形状：无重复项且必须包含一个 kToolOrderRest 占位。
// 错误消息与上游契约一致（ErrorDomain::Format，code="INVALID_TOOL_ORDER"）。
Result<void> validateToolOrder(const std::optional<std::vector<std::string>>& tool_order);

// 按 toolOrder 排序面向模型的工具 schema：
// - tool_order 为 nullopt 时按工具名字典序；
// - 列出的工具按声明顺序输出，在 kToolOrderRest 处插入未列出的可见工具（字典序）；
// - known_names 是排序前已知工具全集（含被限制/未激活的工具），列表中已知但未提供的名字视为正常缺席；
// - schemas 含保留名或 tool_order 引用未知工具时返回错误（code="INVALID_TOOL_ORDER"）。
Result<std::vector<llm::ToolSchema>> orderToolSchemas(
    const std::vector<llm::ToolSchema>& schemas,
    const std::optional<std::vector<std::string>>& tool_order,
    const std::vector<std::string>& known_names);

// 组装当前步骤全部有序活跃系统提示词段落
std::vector<PromptSectionSpec> collectActivePromptSections(const SystemPromptAssemblyInput& input);

// 将当前活跃段落与会话已提交的 Surface 状态对账：
// - 首轮生成带多 text 块与精确 source.sections 的初始 system/message；
// - 运行期仅对新增/变更/退役段落追加增量 system/message；
// - Compaction 发生后若存在增量碎片，自动通过 SurfaceReplace 原位重建 nodes[0]。
std::optional<compat::SessionEvent> reconcileSystemPromptEvent(
    const std::vector<compat::SessionEvent>& existing_events,
    const std::vector<PromptSectionSpec>& desired_sections,
    int turn,
    int step,
    int64_t now_ms);

// 组装当前会话环境快照（working-directory / sandbox-policy / approval-policy / subagent-delegation），
// 仅当活跃 Surface 上的快照缺失（如首轮或已被 Compaction 遮蔽）或字段变化时追加缓存安全的 runtime-context 消息。
std::optional<compat::SessionEvent> reconcileRuntimeContextEvent(
    const std::vector<compat::SessionEvent>& existing_events,
    const SystemPromptAssemblyInput& input,
    int64_t now_ms);

// 10 分钟节流的时间上下文注入（首轮或距上次活跃 time-context 超过 10 分钟时追加）
std::optional<compat::SessionEvent> reconcileTimeContextEvent(
    const std::vector<compat::SessionEvent>& existing_events,
    int64_t now_ms);

// 基于规范 SHA-256 指纹对账会话技能目录，
// 支持首次发布、动态技能变更替换更新（source.update = true）与清空技能后的空列表替换
std::optional<compat::SessionEvent> reconcileSkillCatalogEvent(
    const std::vector<compat::SessionEvent>& existing_events,
    const std::vector<compat::SkillDescriptor>& all_skills,
    int64_t now_ms);

// 对账会话 AGENTS.md 指令快照、技能目录与首轮插件引导项（首轮、技能变化或被 Compaction 遮蔽后自动补回）
std::vector<compat::SessionEvent> reconcileBootstrapContextEvents(
    const std::vector<compat::SessionEvent>& existing_events,
    const SessionBootstrapContext& boot,
    const ResolvedSessionPreset& preset,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& ws_opt,
    const std::vector<compat::SkillDescriptor>& all_skills,
    bool& boot_extra_emitted,
    int64_t now_ms);

// 去重维护 request/header、动态工具增删 developer/message、defer_loading 工具投影与路由窗口追踪
class RequestHeaderTracker {
public:
  explicit RequestHeaderTracker(const std::vector<compat::SessionEvent>& existing_events);

  // resumed_header_pending 标记首请求/压缩后的强制头；
  // request_header_logged 与 request_surface_generation 记录请求头日志与表面内容代次，
  // current_surface_generation 是本次构请求时的表面内容代次（替换或投影各推进一代）。
  std::vector<compat::SessionEvent> reconcile(const llm::ModelSelection& sel,
                                              const std::vector<llm::ToolSchema>& tool_schemas,
                                              int64_t context_window,
                                              bool& resumed_header_pending,
                                              bool& request_header_logged,
                                              uint64_t& request_surface_generation,
                                              uint64_t current_surface_generation,
                                              compat::SessionSeq next_seq,
                                              int turn,
                                              int step,
                                              int64_t now_ms);

  // 统计事件日志中的表面内容代次：有效 SurfaceReplace 与命中活跃节点的 image/offload 各推进一代
  static uint64_t computeSurfaceGeneration(const std::vector<compat::SessionEvent>& events);

  // 返回最近一次已提交 request/header 的工具列表与路由信息（供 Compaction 复用热前缀与切小窗预压缩）
  const std::vector<llm::ToolSchema>& previousHeaderTools() const noexcept { return last_header_tools_ordered_; }
  const std::optional<llm::ModelSelection>& previousSelection() const noexcept { return last_header_selection_; }
  int64_t previousContextWindow() const noexcept { return last_context_window_; }

  // 按协议工具变更模式（LeadingOnly / AdditionOnly / InHistory）投影本次请求 wire tools
  std::vector<llm::ToolSchema> projectWireTools(const std::vector<compat::SessionEvent>& events,
                                                const std::vector<llm::ToolSchema>& current_tools,
                                                ToolUpdateMode mode) const;

private:
  nlohmann::json last_header_json_;
  std::map<std::string, llm::ToolSchema> last_header_tools_;
  std::vector<llm::ToolSchema> last_header_tools_ordered_;
  std::optional<llm::ModelSelection> last_header_selection_;
  int64_t last_context_window_ = 0;
  bool has_any_header_ = false;
  std::string prev_route_key_;
};

}  // namespace dsh::agent
