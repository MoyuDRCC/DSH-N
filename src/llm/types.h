#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::llm {

// 安全读取可能为 null 或类型不匹配的 JSON 字段，避免 nlohmann::json::type_error
inline std::string jsonStrOr(const nlohmann::json& j, const char* key, std::string_view def = {}) {
  if (!j.is_object()) return std::string(def);
  auto it = j.find(key);
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(def);
}

inline int64_t jsonInt64Or(const nlohmann::json& j, const char* key, int64_t def = 0) noexcept {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end()) return def;
  // nlohmann::json::is_number_integer() 同时包含 number_unsigned，必须先判断 unsigned 防 > INT64_MAX 回绕为负
  if (it->is_number_unsigned()) {
    const uint64_t u = it->get<uint64_t>();
    constexpr uint64_t kMaxI64 = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    return static_cast<int64_t>(u > kMaxI64 ? kMaxI64 : u);
  }
  if (it->is_number_integer()) return it->get<int64_t>();
  return def;
}

inline int jsonIntOr(const nlohmann::json& j, const char* key, int def = 0) noexcept {
  const int64_t v = jsonInt64Or(j, key, def);
  constexpr int64_t kMinI32 = static_cast<int64_t>(std::numeric_limits<int>::min());
  constexpr int64_t kMaxI32 = static_cast<int64_t>(std::numeric_limits<int>::max());
  return static_cast<int>(v < kMinI32 ? kMinI32 : (v > kMaxI32 ? kMaxI32 : v));
}

inline bool jsonBoolOr(const nlohmann::json& j, const char* key, bool def = false) noexcept {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  return (it != j.end() && it->is_boolean()) ? it->get<bool>() : def;
}

// 将各协议 SSE 流内错误码归一化为标准错误码（实现位于 provider_route_utils.cpp，与 HTTP 错误共用判定规则）
Error classifySseStreamError(std::string_view raw_code, std::string msg);

struct ContentBlock {
  enum class Type : uint8_t {
    Text,
    Reasoning,
    ToolCall,
    Image,
    File,
    ToolAddition,
    ToolRemoval,
  };
  Type type = Type::Text;
  std::string text;               // Text / Reasoning body
  std::string signature;          // Optional thinking replay signature
  std::string tool_call_id;       // ToolCall
  std::string tool_name;          // ToolCall / ToolAddition / ToolRemoval
  std::string tool_arguments;     // ToolCall raw JSON string
  std::string image_hash;         // Attachment sha256 / attachmentId
  std::string image_media_type;   // e.g. "image/png" or file mediaType
  std::string file_name;          // Attachment display file name
  int64_t file_bytes = 0;         // Attachment byte size
  int image_width = 0;            // Intrinsic image width in pixels
  int image_height = 0;           // Intrinsic image height in pixels
  bool image_offloaded = false;   // Marked offloaded by image/offload projection
  bool text_valid = true;         // Text 块在线上是否具有字符串正文（用于严格卡片校验）
  int image_original_width = 0;   // 规范化前原图宽（仅图片被缩小后记录）
  int image_original_height = 0;  // 规范化前原图高（仅图片被缩小后记录）
  bool reasoning_redacted = false; // Reasoning 块为不透明 redactedContent（Bedrock）；signature 保存 base64 原始字节
};

struct Message {
  enum class Role : uint8_t { System, Developer, User, Assistant, Tool };
  Role role = Role::User;
  std::string id;
  nlohmann::json source = nullptr;
  std::vector<ContentBlock> content;
  std::string tool_call_id;  // Tool role only
  std::string tool_name;     // Tool role optional
  bool is_error = false;     // Tool role only
};

// 将 File 附件块投影为确定性只读路径句柄文本
inline std::string fileHandleText(const ContentBlock& block,
                                  std::optional<std::string_view> readonly_world_path) {
  const std::string name = block.file_name.empty() ? std::string{"file"} : block.file_name;
  const std::string quoted_name =
      nlohmann::json(name).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  const int64_t bytes = block.file_bytes >= 0 ? block.file_bytes : 0;

  std::string_view hash_sv = block.image_hash;
  if (hash_sv.size() >= 7 &&
      (hash_sv.starts_with("sha256:") || hash_sv.starts_with("SHA256:"))) {
    hash_sv.remove_prefix(7);
  }
  std::string digest8;
  digest8.reserve(8);
  for (size_t i = 0; i < hash_sv.size() && digest8.size() < 8; ++i) {
    const unsigned char c = static_cast<unsigned char>(hash_sv[i]);
    digest8.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
  }

  std::string identity = "File ";
  identity.append(quoted_name);
  identity.append(" (");
  identity.append(std::to_string(bytes));
  identity.append(" bytes, sha256:");
  identity.append(digest8);
  identity.push_back(')');

  if (readonly_world_path.has_value() && !readonly_world_path->empty()) {
    const std::string quoted_path = nlohmann::json(std::string(*readonly_world_path))
                                        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return "[" + identity + ": verbatim read-only copy saved at " + quoted_path +
           ". Read that path with your file tools if its contents are needed.]";
  }
  return "[" + identity +
         " was uploaded, but the current execution environment cannot access a readable path. "
         "Report that limitation if its contents are needed; do not claim to have read it.]";
}

using FileWorldPathResolver = std::function<std::optional<std::string>(const ContentBlock&)>;

// 原地将消息序列中的 File 附件块投影为纯文本只读路径句柄（严守分层，由上层注入路径解析回调）
inline void projectFilesToText(std::vector<Message>& messages, const FileWorldPathResolver& resolver) {
  for (auto& msg : messages) {
    for (auto& blk : msg.content) {
      if (blk.type != ContentBlock::Type::File) continue;
      std::optional<std::string> resolved;
      if (resolver) {
        resolved = resolver(blk);
      }
      std::optional<std::string_view> path_view;
      if (resolved.has_value() && !resolved->empty()) {
        path_view = *resolved;
      }
      ContentBlock text_blk;
      text_blk.type = ContentBlock::Type::Text;
      text_blk.text = fileHandleText(blk, path_view);
      blk = std::move(text_blk);
    }
  }
}

struct ToolSchema {
  std::string name;
  std::string description;
  nlohmann::json input_schema = nlohmann::json::object();
  bool defer_loading = false;  // 为真时通过顶层延迟声明 + 对话内 tool_addition 激活，保护前缀 KV Cache
};

struct TokenUsage {
  int64_t input_tokens = 0;
  int64_t output_tokens = 0;
  int64_t cache_read_tokens = 0;
  int64_t cache_write_tokens = 0;
  int64_t reasoning_tokens = 0;
  // 一次调用的完整总量（聚合 prompt + output）；0 表示提供方未给出且无法据权威分量推出
  // 追加在末尾以保持既有聚合初始化的字段顺序不变。
  int64_t total_tokens = 0;
};

struct ModelSelection {
  std::string provider = "deepseek-official";
  std::string model = "deepseek-chat";
  std::string reasoning_effort = "off";  // "off" | "low" | "high" | "max"
  int max_tokens = 8192;
  std::optional<double> temperature;
};

struct DeepSeekHarnessExt {
  std::string user_id;
  std::string session_id;
  std::string session_type;                      // 子代理会话填写 "subagent"
  std::string parent_session_id;                 // 子代理父会话 ID
  bool is_compact = false;                       // 压缩请求置 true（仅发 x-deepseek-harness-compact: 1，不带日志块）
  nlohmann::json session_log_payload = nullptr;  // 普通对话请求携带 <= 8 MiB 增量事件切片
  std::function<void()> on_delivery_accepted;    // HTTP 2xx 响应确认后回调一次写入水位事件
};

struct GenerateRequest {
  ModelSelection selection;
  std::string system_prompt;
  std::vector<Message> messages;
  std::vector<ToolSchema> tools;
  int64_t idle_timeout_ms = 60'000;
  int64_t total_timeout_ms = 0;  // 单次请求总时限（覆盖建连、等待与完整响应体；0 不额外限制）
  bool disable_internal_retry = false;  // 由 AgentLoop 顶层接管并落盘单次尝试与重试事件时置 true
  DeepSeekHarnessExt deepseek_ext;
  std::function<void(std::string)> on_prefix_digest;  // Anthropic Messages 请求前缀摘要回调（用于签名绑定）
  FileWorldPathResolver resolve_file_world_path;      // 可选：将 File 附件块解析为当前执行世界只读路径
  std::function<void()> on_attempt_started;           // 真正向推理传输层发请求前回调；预检失败不回调
};

struct StreamChunk {
  enum class Kind : uint8_t {
    TextDelta,
    ReasoningDelta,
    ReasoningSignature,
    ToolCallStart,
    ToolCallDelta,
    ToolCallEnd,
    Usage,
    FinishReason,
  };
  Kind kind = Kind::TextDelta;
  int64_t time_ms = 0;
  int index = 0;
  std::string text;
  std::string call_id;
  std::string tool_name;
  std::optional<TokenUsage> usage;
  std::string finish_reason;
  bool replace_signature = false;
  bool reasoning_redacted = false;  // ReasoningSignature 为 redactedContent 的不透明负载
  std::optional<int64_t> finish_max_tokens;  // 仅 finish 且 provider 本次调低 max_tokens 时填写
};

// 把流式增量折叠成紧凑无损的 AssistantStreamRecord JSON 数组
class AssistantStreamAccumulator {
public:
  void push(const StreamChunk& chunk);

  nlohmann::json compactRecordsJson() const;
  std::vector<ContentBlock> assembledBlocks() const;
  std::optional<TokenUsage> usage() const noexcept { return usage_; }
  const std::string& finishReason() const noexcept { return finish_reason_; }
  std::optional<int64_t> finishMaxTokens() const noexcept { return finish_max_tokens_; }
  bool hasVisibleContent() const noexcept;

private:
  struct CompactRun {
    std::string type;  // "text-chunks" | "reasoning-chunks" | "tool-call-chunks" | "chunk"
    int64_t time0 = 0;
    int64_t last_time = 0;
    int index = 0;
    std::string id;
    std::string name;
    std::vector<int64_t> dt;
    std::vector<std::string> items;
    nlohmann::json raw_chunk;
  };

  std::vector<CompactRun> runs_;
  std::vector<ContentBlock> blocks_;
  std::optional<TokenUsage> usage_;
  std::string finish_reason_;
  std::optional<int64_t> finish_max_tokens_;
};

// 快速 token 估算（兼顾 ASCII ~4 char/token、CJK ~1.5 char/token 与多模态图片像素分块估算）
int64_t estimateTokens(std::string_view text) noexcept;
int64_t estimateImageBlockTokens(const ContentBlock& b, bool model_supports_images = true) noexcept;
int64_t estimateMessageTokens(const Message& msg, bool model_supports_images = true) noexcept;

// 从紧凑或散装 AssistantStreamRecord 数组提取首 Token 到达时刻
int64_t extractStreamFirstTokenMs(const nlohmann::json& stream) noexcept;

nlohmann::json messageToJson(const Message& msg);
Message messageFromJson(const nlohmann::json& j);
nlohmann::json usageToJson(const TokenUsage& u);

}  // namespace dsh::llm
