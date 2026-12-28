#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <concepts>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace dsh::compat {

inline constexpr int kSessionFormatVersion = 4;

using SessionId = std::string;
using SessionSeq = uint64_t;

struct SurfaceReplace {
  SessionSeq start_seq = 0;
  SessionSeq end_seq = 0;
};

// monostate = 非 surface 事件；bool(true) = "append"；SurfaceReplace = { op: "replace", startSeq, endSeq }
using SurfaceOp = std::variant<std::monostate, bool, SurfaceReplace>;

struct SessionHeader {
  int version = kSessionFormatVersion;
  SessionId id;
  int64_t created_at_ms = 0;
  std::optional<std::string> cwd;
  std::optional<SessionId> parent_session;
  bool is_seeded = false;
  std::optional<std::string> origin;  // "subagent" | "side" | "rewind"
  int delegation_depth = 0;
  std::optional<std::string> agent_preset;
};

// 会话 origin 语义分类辅助（subagent 与 side 均为从属子会话，在主工作区列表中隐藏；rewind 为撤回接替主会话，正常展示）
inline bool isSubagentOrigin(std::string_view origin) noexcept {
  return origin == "subagent";
}

template <typename T>
  requires std::same_as<std::remove_cvref_t<T>, std::optional<std::string>>
inline bool isSubagentOrigin(const T& origin) noexcept {
  return origin.has_value() && *origin == "subagent";
}

inline bool isSideOrigin(std::string_view origin) noexcept {
  return origin == "side";
}

template <typename T>
  requires std::same_as<std::remove_cvref_t<T>, std::optional<std::string>>
inline bool isSideOrigin(const T& origin) noexcept {
  return origin.has_value() && *origin == "side";
}

inline bool isRewindOrigin(std::string_view origin) noexcept {
  return origin == "rewind";
}

template <typename T>
  requires std::same_as<std::remove_cvref_t<T>, std::optional<std::string>>
inline bool isRewindOrigin(const T& origin) noexcept {
  return origin.has_value() && *origin == "rewind";
}

inline bool isHiddenChildOrigin(std::string_view origin) noexcept {
  return origin == "subagent" || origin == "side";
}

template <typename T>
  requires std::same_as<std::remove_cvref_t<T>, std::optional<std::string>>
inline bool isHiddenChildOrigin(const T& origin) noexcept {
  return origin.has_value() && (*origin == "subagent" || *origin == "side");
}

// 侧边对话持久化插件记录名（落盘必须保持 ignorable: true，供 pluginRecordOf() 读取）
inline constexpr std::string_view kSidechatForkedRecordType = "plugin:client-ui-sidechat/forked";

struct SessionEvent {
  std::string type;
  SessionSeq seq = 0;
  int64_t time_ms = 0;
  nlohmann::json data = nlohmann::json::object();
  // 解析 JSONL 原始行时记录的 "data" 字段 UTF-8 字节长（0 表示内存构造事件）
  uint32_t raw_data_bytes = 0;
  bool ignorable = false;
  SurfaceOp surface_op;
  std::vector<SessionSeq> source_event_seqs;
  // 保留未知顶层键以实现往返保真
  std::optional<nlohmann::json> extra_fields;
  // 仅内存运行期无损压缩载荷：对尚未被遮蔽的大块 tool/result 正文（>=8 KiB 且压缩收益 >=30%）用 Zstd 1 级存储，不参与落盘
  std::string packed_tool_content;
  // 仅内存运行期锚点快照缓存：锚点后发生 SurfaceReplace 剪枝时缓存锚点时刻的文本/多模态估算 token（<0 表示未缓存）
  int64_t cached_anchor_tokens_text = -1;
  int64_t cached_anchor_tokens_vision = -1;
};

// 零分配顶层事件信封视图：用于单遍索引与轻量摘要扫描，避免对重型载荷构造 nlohmann::json DOM
struct SessionEventEnvelope {
  std::string_view type;
  SessionSeq seq = 0;
  bool has_seq = false;
  int64_t time_ms = 0;
  std::string_view data_raw;
  bool ignorable = false;
  bool has_surface_op = false;
  bool surface_is_append = false;
  bool surface_is_replace = false;
  SessionSeq replace_start_seq = 0;
  SessionSeq replace_end_seq = 0;
  int data_turn = 0;
  bool has_data_turn = false;
  int data_step = 0;
  bool has_data_step = false;
  bool needs_full_parse = false;  // 降级回退行标记：提示摘要投影器直接走完整解析
};

// assistant/message 轻量元数据切片（跳过巨型 thinking 与常规 tool_use 参数，仅提炼用量/耗时/回复预览/Todo 调用）
struct AssistantLightSummary {
  bool has_turn = false;
  int turn = 0;
  bool has_step = false;
  int step = 0;
  int64_t first_token_ms = -1;
  bool has_usage = false;
  int64_t input_tokens = 0;
  int64_t output_tokens = 0;
  int64_t cache_read_tokens = 0;
  int64_t cache_write_tokens = 0;
  int64_t reasoning_tokens = 0;
  std::string msg_id;
  std::string last_text_utf8;
  std::vector<std::string> todo_tool_args_json;
};

struct SessionSummary {
  SessionHeader header;
  std::filesystem::path log_path;
  int physical_version = kSessionFormatVersion;
  uint64_t file_bytes = 0;
  int64_t modified_ms = 0;
  std::string title;  // 从 projection cache 或首条用户消息提取
};

inline bool isSurfaceEventType(std::string_view type) noexcept {
  return type == "system/message" ||
         type == "developer/message" ||
         type == "user/message" ||
         type == "assistant/message" ||
         type == "tool/result";
}

// 插件事件名正则：plugin:<seg>(/<seg>)*，每段 [a-z0-9][a-z0-9._-]*
inline bool isCanonicalPluginRecordType(std::string_view type) noexcept {
  if (!type.starts_with("plugin:") || type.size() <= 7) return false;
  std::string_view rest = type.substr(7);
  size_t pos = 0;
  while (pos < rest.size()) {
    const size_t slash = rest.find('/', pos);
    const std::string_view seg = (slash == std::string_view::npos) ? rest.substr(pos) : rest.substr(pos, slash - pos);
    if (seg.empty()) return false;
    const auto isAlphaNum = [](char c) noexcept {
      return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
    };
    if (!isAlphaNum(seg.front())) return false;
    for (char c : seg) {
      if (!isAlphaNum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    if (slash == std::string_view::npos) return true;
    pos = slash + 1;
    if (pos == rest.size()) return false;
  }
  return false;
}

// 兼容读取历史双冒号 plugin:<id>:<name> 与斜杠 plugin:<id>/<name> 插件记录
inline bool isPluginRecordType(std::string_view type) noexcept {
  return type.starts_with("plugin:") && type.size() > 7;
}

// 已知会话事件类型白名单（66 项）；
// 凡不在此白名单内的事件，写入 V4 日志时必须带顶层 ignorable: true，否则 DSH 会 Fail-Closed 拒绝加载
inline bool isUpstreamKnownSessionEventType(std::string_view type) noexcept {
  return type == "action-cards/decision" ||
         type == "agent-preset/selected" ||
         type == "agent/inbox/spliced" ||
         type == "approval/asked" ||
         type == "approval/decided" ||
         type == "approval/policy" ||
         type == "assistant/attempt" ||
         type == "assistant/message" ||
         type == "command/done" ||
         type == "command/run" ||
         type == "compaction/end" ||
         type == "compaction/prune" ||
         type == "compaction/start" ||
         type == "compaction/summary" ||
         type == "deliverables/presented" ||
         type == "developer/message" ||
         type == "feedback/message-delete" ||
         type == "feedback/message-put" ||
         type == "feedback/record" ||
         type == "goal/change" ||
         type == "hook/invoked" ||
         type == "hook/result" ||
         type == "image/offload" ||
         type == "job/registered" ||
         type == "job/settled" ||
         type == "llm/retry" ||
         type == "llm/retry-started" ||
         type == "model/selection" ||
         type == "permission/preset" ||
         type == "plan/mode" ||
         type == "request/context" ||
         type == "request/header" ||
         type == "sandbox/mode" ||
         type == "schedule/change" ||
         type == "session-log-deepseek/delivery-accepted" ||
         type == "session/end-seed" ||
         type == "session/title" ||
         type == "session/title-llm-request" ||
         type == "step/end" ||
         type == "step/start" ||
         type == "subagent/catalog" ||
         type == "subagent/descriptor" ||
         type == "subagent/model-selection-policy" ||
         type == "system/message" ||
         type == "team/member" ||
         type == "team/message/delivered" ||
         type == "team/message/queued" ||
         type == "team/mode" ||
         type == "team/task" ||
         type == "todo/write" ||
         type == "tool-workflow/agent-end" ||
         type == "tool-workflow/agent-start" ||
         type == "tool-workflow/run-end" ||
         type == "tool-workflow/run-start" ||
         type == "tool/call" ||
         type == "tool/ptc-dispatch" ||
         type == "tool/ptc-dispatch-start" ||
         type == "tool/result" ||
         type == "turn/end" ||
         type == "turn/start" ||
         type == "user/message" ||
         type == "web/deepseek-search-llm-request" ||
         type == "working-directory/change" ||
         type == "environment/change" ||
         type == "workspace-root/change" ||
         type == "workspace/changes";
}

// environment/change 读取校验：只需对象且 id 为非空字符串，允许上游/扩展写入附加不透明字段。
inline bool isValidEnvironmentChangeData(const nlohmann::json& data) noexcept {
  return data.is_object() && data.contains("id") &&
         data["id"].is_string() && !data["id"].get_ref<const std::string&>().empty();
}

// environment/change 写入约束：DSH-N 只写环境 id，禁止夹带目录/资源等额外键。
inline bool isExactEnvironmentChangeData(const nlohmann::json& data) noexcept {
  return isValidEnvironmentChangeData(data) && data.size() == 1;
}

// DSH-N 已知事件全集：包含 66 项白名单与 DSH-N 扩展/历史兼容读取别名
inline bool isKnownSessionEventType(std::string_view type) noexcept {
  return isUpstreamKnownSessionEventType(type) ||
         type == "feedback/submit" ||
         type == "goal/update" ||
         type == "permission/change" ||
         type == "subagent/end" ||
         type == "subagent/spawn" ||
         type == "todo/update" ||
         type == "tool-workflow/log" ||
         type == "tool-workflow/phase" ||
         type == "user-question/answer" ||
         type == "user-question/ask";
}

// 会话级预设提交状态（三态状态机）
enum class SessionPresetCommitment : uint8_t {
  Unrecorded = 0,  // 日志尚未记录任何预设（如导入会话或无预设创建），turn/start 不会锁定
  Recorded = 1,    // 头部或 agent-preset/selected 已记录预设，但尚未在该预设下开启轮次
  Started = 2,     // 已在记录的预设下开启过轮次，永久锁定不可再切换
};

struct SessionPresetState {
  std::string recorded_preset;  // 空表示日志中从未记录过预设
  SessionPresetCommitment commitment = SessionPresetCommitment::Unrecorded;
  bool selectable = true;       // commitment != Started
  bool has_started_turn = false;
};

inline SessionPresetState resolveSessionPresetState(const SessionHeader& header,
                                                    std::span<const SessionEvent> events) {
  SessionPresetState st;
  if (header.agent_preset.has_value() && !header.agent_preset->empty()) {
    st.recorded_preset = *header.agent_preset;
    st.commitment = SessionPresetCommitment::Recorded;
  }
  for (const auto& ev : events) {
    if (ev.type == "agent-preset/selected" && ev.data.is_object() &&
        ev.data.contains("agentPreset") && ev.data["agentPreset"].is_string()) {
      const std::string p = ev.data["agentPreset"].get<std::string>();
      if (!p.empty()) {
        st.recorded_preset = p;
        if (st.commitment != SessionPresetCommitment::Started) {
          st.commitment = SessionPresetCommitment::Recorded;
        }
      }
    } else if (ev.type == "turn/start") {
      st.has_started_turn = true;
      if (st.commitment == SessionPresetCommitment::Recorded) {
        st.commitment = SessionPresetCommitment::Started;
      }
    }
  }
  st.selectable = (st.commitment != SessionPresetCommitment::Started);
  return st;
}

}  // namespace dsh::compat
