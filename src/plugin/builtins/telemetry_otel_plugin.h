#pragma once

#include "compat/session_types.h"

#include <cstdint>
#include <filesystem>
#include <string>

namespace dsh::plugin {

class PluginManager;

// OTLP 会话反馈遥测服务（经 ServiceRegistry 暴露，供 Live/冷写路径统一触发 FEEDBACK_ONLY 上报）
class TelemetryOtelService {
public:
  virtual ~TelemetryOtelService() = default;

  // 当前生效共享模式："feedback-only" 或 "disabled"
  virtual std::string sharingMode() const = 0;

  // 会话新追加规范事件通知：仅响应本会话新增的 feedback/* 事件并从磁盘回读前缀异步上报
  virtual void onSessionEventAppended(const std::string& session_id,
                                      const std::filesystem::path& log_path,
                                      const compat::SessionHeader& header,
                                      uint64_t inherited_event_count,
                                      const compat::SessionEvent& event) = 0;
};

// 注册内置 OTLP 遥测插件（ID: "telemetry-otel"，默认启用 FEEDBACK_ONLY）
void registerTelemetryOtelPlugin(PluginManager& mgr);

}  // namespace dsh::plugin
