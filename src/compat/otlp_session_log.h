#pragma once

#include "base/result.h"
#include "compat/session_types.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::compat {

// 对齐原版 @deepseek-ai/dsh-session-telemetry-otel 与 @deepseek-ai/dsh-otel 协议常量
inline constexpr size_t kOtlpDefaultMaxBatchEvents = 128;
inline constexpr size_t kOtlpDefaultMaxBatchBodyBytes = 1'048'576;  // 1 MiB 未转义 body 上限
inline constexpr size_t kOtlpMaxRequestBytes = 4'000'000;           // 4,000,000 B 未压缩整包上限
inline constexpr int kOtlpSeverityInfo = 9;
inline constexpr int kOtlpSeverityWarn = 13;
inline constexpr int kOtlpSeverityError = 17;
inline constexpr std::string_view kOtlpSessionLogScopeName = "@deepseek-ai/dsh-session-telemetry-otel";
inline constexpr std::string_view kOtlpSessionLogEventName = "session-log";

// 自定义脱敏钩子：对深拷贝后的 event.data 副本做额外脱敏；返回 false 或抛异常即 fail-closed 扣留该条记录
using TelemetryRedactionHook = std::function<bool(nlohmann::json& event_data)>;

// OTLP Resource 与 Scope 身份信息
struct OtlpResourceInfo {
  std::string service_name = "deepseek-harness";
  std::string service_version;
  std::string anonymous_user_id;
  std::string scope_version;  // 为空时回退使用 service_version
};

// OTLP Session-log 宿主与执行环境属性（全 snake_case，对齐原版 host-environment 与 environment.ts）
struct OtlpEnvironmentAttrs {
  std::string os_name;
  std::string os_version;
  std::string os_version_full;
  std::string os_build;
  std::string os_arch;
  std::string app_arch;
  std::string cpu_model;
  std::optional<int64_t> cpu_logical_count;
  std::optional<int64_t> cpu_physical_core_count;
  std::optional<int64_t> memory_total_bytes;
  std::string shell_impl;
  std::string shell_version;
  std::string sandbox_mode;
  std::string sandbox_runner;
  std::string sandbox_enforcement;
};

// OTLP per-batch 编码输入参数
struct OtlpSessionBatchRequest {
  SessionHeader header;
  uint64_t inherited_event_count = 0;
  int64_t after_seq = -1;  // 仅编码 seq > after_seq 的规范事件
  std::span<const SessionEvent> events;
  std::string model_name;
  std::string thinking_effort;
  OtlpEnvironmentAttrs environment;
  OtlpResourceInfo resource;
  TelemetryRedactionHook redaction_hook;
  std::string purpose = "conversation";
  size_t max_batch_events = kOtlpDefaultMaxBatchEvents;
  size_t max_batch_body_bytes = kOtlpDefaultMaxBatchBodyBytes;
  size_t max_request_bytes = kOtlpMaxRequestBytes;
};

// 单个连续范围的 OTLP JSON 批次（每批严格覆盖 after_seq + 1 .. through_seq 且无空洞）
struct OtlpEncodedBatch {
  std::string batch_id;  // UUID v4 幂等键
  int64_t after_seq = -1;
  SessionSeq through_seq = 0;
  size_t event_count = 0;
  int severity_number = kOtlpSeverityInfo;
  std::string json_payload;  // 未压缩 OTLP JSON，保证 <= max_request_bytes
};

struct OtlpBatchBuildResult {
  std::vector<OtlpEncodedBatch> batches;
  int64_t highest_handled_seq = -1;  // 本次已处理（含扣留）的最大 seq，供调用方推进水位线
  size_t withheld_count = 0;         // 因脱敏 fail-closed 或单条超限被扣留的事件数
};

// RFC 1952 Gzip 压缩（基于已链接 zlib deflateInit2(..., 15 + 16, ...)）
Result<std::string> gzipCompress(std::string_view input, int level = 6);

// 纯 UTF-8 结构化脱敏器：原地脱敏 event.data 副本（不触碰协议标识键），异常或钩子拒绝返回 false
bool redactTelemetryEventData(nlohmann::json& data, const TelemetryRedactionHook& extra_hook = {});

// 按原版 per-batch OTLP 协议与双限额连续切批编码（128 事件 / 1 MiB body / 4,000,000 B 整包）
OtlpBatchBuildResult buildOtlpSessionLogBatches(const OtlpSessionBatchRequest& request);

}  // namespace dsh::compat
