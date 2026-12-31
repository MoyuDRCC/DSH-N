#pragma once

#include "agent/tool.h"
#include "base/result.h"
#include "compat/attachments.h"
#include "compat/session_types.h"
#include "llm/types.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <shared_mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::llm { struct RetryPolicy; }

namespace dsh::agent {

// 贯穿所有插件钩子的轻量会话上下文标识
struct SessionRef {
  std::string session_id;
  std::string workspace_uri;
  int delegation_depth = 0;
  bool plan_mode = false;
  std::string origin;
};

// 首轮会话启动时由插件注入的结构化上下文条目
struct SessionBootstrapItem {
  // 三类上下文通道：
  // - SystemPrompt: 合并进 system/message 系统提示词段落（MCP 服务指令、Timeline 指引、目录插件提示词）
  // - RuntimeContext: 合并进单条 runtime-context 环境快照（subagent:identity、tool:subagent:depth 等）
  // - ContextMessage: 作为独立 user/message 上下文注入条目
  enum class Target { SystemPrompt, RuntimeContext, ContextMessage };

  std::string kind;     // 如 "plugin-context" / "mcp-instructions" / "runtime-context"
  std::string name;     // 段落或条目唯一标识，如 "subagent:identity" / "mcp:dbx"
  std::string content;  // 正文内容
  nlohmann::json metadata = nlohmann::json::object();
  Target target = Target::ContextMessage;
  int order = 0;
  bool required = false;
};

// 钩子 1：每步前会话上下文与工具遮蔽收集器（Waterfall）
struct SessionBootstrapContext {
  SessionRef session;
  bool enable_default_agents_md = true;
  bool enable_default_skills = true;
  std::vector<compat::SkillDescriptor> extra_skills;
  std::vector<SessionBootstrapItem> extra_items;
  int turn = 0;
  int step = 0;
  std::unordered_set<std::string> masked_tools;
};

// 钩子 2：单步模型请求前准备上下文（Waterfall）
// 注意：为保护前缀 KV Cache，仅在会话/回合级裁剪 tool_schemas，动态提醒追加至尾部
struct StepPrepareContext {
  SessionRef session;
  int turn = 0;
  int step = 0;
  llm::ModelSelection selection;
  std::vector<llm::ToolSchema> tool_schemas;
  std::vector<std::string> tail_reminders;
  std::vector<llm::Message> injected_user_messages;  // 需落盘为标准 user/message 的插件回执消息
};

// 钩子 4：工具执行后拦截上下文（Waterfall，位于 SpillPolicy 落盘前）
struct ToolPostExecuteContext {
  SessionRef session;
  int turn = 0;
  int step = 0;
  std::string tool_name;
  std::string call_id;
  nlohmann::json parsed_args;
  ToolResult result;
};

// 钩子 3b：助手回复级工具批审查（Waterfall，一次回复内全部调用共用一次裁决）
struct ToolBatchVerdict {
  enum class Kind : uint8_t { Allow, Deny, Stopped, Failed, Cancel };
  Kind kind = Kind::Allow;
  std::string message;     // 写入工具结果正文的完整说明
  std::string error_name;  // tool/result.error.name
  std::string error_code;  // tool/result.error.code
  std::string failure;     // Failed 时的技术原因（由批处理层整批询问用户一次）
  std::string error_reason;   // tool/result.error.reason：Denied 为 rationale、Stopped 为被拒调用理由列表、Failed/UserRejected 为 failure
  std::string risk;           // 审查模型给出的风险等级（low/medium/high）；未经审查的调用为空
  std::string user_approval;  // 与用户指令的关系（direct/indirect/forbidden/none）
  std::string decider;        // 谁裁决了该调用：reviewer/safe-call/user/nobody（工具行盾牌读取）
};

struct ToolBatchPreExecuteContext {
  SessionRef session;
  int turn = 0;
  int step = 0;
  struct Call {
    std::string call_id;
    std::string tool_name;
    std::string raw_arguments;
    nlohmann::json parsed_args = nlohmann::json::object();
    bool is_mutating = false;
  };
  std::vector<Call> calls;
  std::vector<ToolBatchVerdict> verdicts;  // 与 calls 等长；Allow 由批处理层按同批拒绝转换为 Stopped
  bool reviewed = false;                    // Auto 审查集成已完成整批裁决
  std::shared_ptr<IExecutionWorld> world;   // 当前会话执行世界（安全调用工作区判定）
  std::stop_token stop;                     // 当前轮次取消令牌
};

// 钩子 4b：轮次自然收尾前检查点（Waterfall，允许插件注入后续引导消息继续进入 step + 1）
struct TurnStoppingContext {
  SessionRef session;
  int turn = 0;
  int step = 0;
  std::string finish_reason;
  std::vector<llm::Message> continuation_messages;
};

// 钩子：每次模型请求 attempt 结束后的 request-finish waterfall。
// 内置 terminal 依序执行 compaction 恢复与 llm-retry；C++ 插件可通过 EventBus::intercept 获取。
struct RequestFinishContext {
  SessionRef session;
  int turn = 0;
  int step = 0;
  std::string attempt_id;
  llm::ModelSelection config;  // 发出请求时的选择（与 request/header.config 同值）
  std::string reason;          // stop | tool-calls | max-tokens | error | aborted
  std::optional<Error> failure;
  std::optional<llm::TokenUsage> usage;
  std::optional<int64_t> code_max_tokens;  // 仅 max-tokens 且 provider 本次调低上限时
  int64_t start_time_ms = 0;
  int64_t end_time_ms = 0;
  const llm::RetryPolicy* retry_policy = nullptr;
  std::stop_token signal;
  bool retry = false;
  std::vector<std::function<Result<void>()>> before_resend;
  std::optional<Error> listener_error;  // 监听器抛错/外部钩子失败
};

// 钩子 5a：会话事件落盘广播通知（Broadcast）
struct SessionEventNotice {
  SessionRef session;
  compat::SessionEvent event;
};

// 钩子 5b：新会话创建广播通知（供插件初始化会话级默认选择）
struct SessionCreatedNotice {
  std::string session_id;
  bool is_subagent = false;
  // 仅创建发起方显式声明的工作区归属（UI 首轮/显式 creator）；后台、插件、日程创建为空，宿主不得猜测。
  std::string creator_workspace_id;
};

// 钩子 5c：常驻会话淘汰或关闭广播通知（供维护会话态缓存的插件回收内存）
struct SessionDisposedNotice {
  std::string session_id;
};

// 工作区永久删除广播：先请求停止集合内会话的写入/运行，再在释放写占用后移走历史。
struct WorkspaceSessionStopNotice {
  std::vector<std::string> session_ids;
};
// 工作区永久删除完成广播：携带历史已真正移除的会话 id 集合。
struct WorkspaceSessionDeletedNotice {
  std::vector<std::string> session_ids;
};

// 会话标题更新事件（供动态标题插件通知 UI 刷新会话列表）
struct SessionTitleUpdatedNotice {
  std::string session_id;
  std::string title;
};

// 后台异步唤醒轮次状态通知（供桌面端与协议栈感知冷会话激活与完成）
struct BackgroundTurnStateNotice {
  std::string session_id;
  bool running = false;
};

// 前台/RPC 轮次退出后收件箱仍有待消费唤醒消息的通知（供 SessionTurnPump 无缝接力）
struct SessionIdlePendingWorkNotice {
  std::string session_id;
};

// 斜杠命令定义与执行结果（区分本地即时处理与改写提示词提交模型）
struct SlashCommandSpec {
  std::string name;                           // 不含前导 '/'，如 "worktree" / "timeline"
  std::string plugin_id;
  std::string summary_zh;
  std::string summary_en;
  std::string usage_hint;                     // 如 "/worktree [branch-name]"
  std::vector<std::string> aliases;           // 可选中英文别名，如 "目标"、"下载日志"、"导出"
  bool leading_only = false;                  // 仅在光标前全为空白时作为前导指令展示
  bool accept_attachments_on_submit = false;  // 回车提交时允许携带附件（如 goal / plan）
  bool builtin = false;                       // 是否为宿主统一注册的内置命令
};

struct SlashCommandInvocation {
  SessionRef session;
  std::string raw_args;
};

struct SlashCommandOutcome {
  enum class Kind : uint8_t {
    HandledLocally,  // 本地已处理完毕（message 可选展示在状态横幅），不发起 LLM Turn
    SubmitPrompt,    // 将 message_or_prompt 作为展开后的用户消息提交给 AgentLoop
  };
  Kind kind = Kind::HandledLocally;
  std::string message_or_prompt;
};

using SlashCommandHandler = std::function<Result<SlashCommandOutcome>(const SlashCommandInvocation&)>;

// 线程安全的全局斜杠命令注册表（支持插件热启停自动注册与注销，以及主名/UTF-8 别名匹配）
class SlashCommandRegistry {
public:
  void registerCommand(SlashCommandSpec spec, SlashCommandHandler handler) {
    if (spec.name.empty() || !handler) return;
    const std::string key = normalizeToken(spec.name);
    if (key.empty()) return;
    std::unique_lock lk(mu_);
    entries_[key] = Entry{std::move(spec), std::move(handler)};
  }

  void unregisterCommand(std::string_view name) {
    const std::string key = normalizeToken(name);
    if (key.empty()) return;
    std::unique_lock lk(mu_);
    entries_.erase(key);
  }

  std::vector<SlashCommandSpec> list() const {
    std::shared_lock lk(mu_);
    std::vector<SlashCommandSpec> out;
    out.reserve(entries_.size());
    for (const auto& [_, e] : entries_) {
      out.push_back(e.spec);
    }
    std::sort(out.begin(), out.end(),
              [](const SlashCommandSpec& a, const SlashCommandSpec& b) { return a.name < b.name; });
    return out;
  }

  // 按主名或 UTF-8 别名查找已注册命令（ASCII 大小写不敏感，主名优先于别名）
  std::optional<SlashCommandSpec> findByNameOrAlias(std::string_view token) const {
    if (token.empty()) return std::nullopt;
    std::shared_lock lk(mu_);
    const Entry* entry = findEntryLocked(token);
    if (!entry) return std::nullopt;
    return entry->spec;
  }

  std::optional<Result<SlashCommandOutcome>> tryDispatch(std::string_view input,
                                                         const SessionRef& session) const {
    if (input.empty() || input.front() != '/') return std::nullopt;
    std::string_view body = input.substr(1);
    const size_t sp = body.find_first_of(" \t\r\n");
    const std::string_view cmd_name = (sp == std::string_view::npos) ? body : body.substr(0, sp);
    if (cmd_name.empty()) return std::nullopt;

    std::string_view args_view = (sp == std::string_view::npos) ? std::string_view{} : body.substr(sp + 1);
    while (!args_view.empty() && (args_view.front() == ' ' || args_view.front() == '\t')) {
      args_view.remove_prefix(1);
    }

    SlashCommandHandler fn;
    {
      std::shared_lock lk(mu_);
      const Entry* entry = findEntryLocked(cmd_name);
      if (!entry) return std::nullopt;
      fn = entry->handler;
    }
    return fn(SlashCommandInvocation{session, std::string(args_view)});
  }

private:
  struct Entry {
    SlashCommandSpec spec;
    SlashCommandHandler handler;
  };

  // 将 ASCII 字母归一化为小写，原样保留 UTF-8 非 ASCII 字节，用于主名与中文别名匹配
  static std::string normalizeToken(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
      if (c >= 'A' && c <= 'Z') {
        out.push_back(static_cast<char>(c - 'A' + 'a'));
      } else {
        out.push_back(static_cast<char>(c));
      }
    }
    return out;
  }

  const Entry* findEntryLocked(std::string_view token) const {
    const std::string norm = normalizeToken(token);
    if (norm.empty()) return nullptr;
    if (auto it = entries_.find(norm); it != entries_.end()) {
      return &it->second;
    }
    const Entry* matched = nullptr;
    for (const auto& [_, entry] : entries_) {
      for (const auto& alias : entry.spec.aliases) {
        if (normalizeToken(alias) == norm) {
          // 多个命令共享别名时优先命中内置命令，其次按主名字典序保持确定性
          if (!matched || (entry.spec.builtin && !matched->spec.builtin) ||
              (entry.spec.builtin == matched->spec.builtin && entry.spec.name < matched->spec.name)) {
            matched = &entry;
          }
          break;
        }
      }
    }
    return matched;
  }

  mutable std::shared_mutex mu_;
  std::unordered_map<std::string, Entry> entries_;
};

}  // namespace dsh::agent
