#pragma once

#include "agent/ptc_runtime.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace dsh::exec::ptcwire {

inline constexpr int kProtocolVersion = 1;
inline constexpr size_t kDefaultMaxFrameBytes = 32u * 1024u * 1024u;
inline constexpr size_t kVmMemoryLimitBytes = 64u * 1024u * 1024u;
inline constexpr size_t kVmStackLimitBytes = 2u * 1024u * 1024u;
inline constexpr size_t kVmGcThresholdBytes = 4u * 1024u * 1024u;
inline constexpr size_t kMaxPendingWaveCalls = 256;

// 只读字段访问辅助：协议边界解析不受信 JSON 时绝不因类型不符抛异常
inline std::string strOr(const nlohmann::json& j, const char* key, std::string fallback = {}) {
  if (!j.is_object()) return fallback;
  const auto it = j.find(key);
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::move(fallback);
}

inline bool boolOr(const nlohmann::json& j, const char* key, bool fallback = false) {
  if (!j.is_object()) return fallback;
  const auto it = j.find(key);
  return (it != j.end() && it->is_boolean()) ? it->get<bool>() : fallback;
}

inline int64_t intOr(const nlohmann::json& j, const char* key, int64_t fallback = 0) {
  if (!j.is_object()) return fallback;
  const auto it = j.find(key);
  if (it == j.end() || !it->is_number_integer()) return fallback;
  try {
    return it->get<int64_t>();
  } catch (...) {
    return fallback;
  }
}

inline uint64_t uintOr(const nlohmann::json& j, const char* key, uint64_t fallback = 0) {
  const int64_t v = intOr(j, key, -1);
  return v < 0 ? fallback : static_cast<uint64_t>(v);
}

inline nlohmann::json baseMessage(std::string_view type) {
  return {{"type", std::string(type)}, {"v", kProtocolVersion}};
}

inline nlohmann::json imageToJson(const std::optional<agent::PtcImageInfo>& image) {
  if (!image.has_value()) return nullptr;
  return {{"attachmentId", image->attachment_id},
          {"path", image->path},
          {"mediaType", image->media_type},
          {"width", image->width},
          {"height", image->height}};
}

inline std::optional<agent::PtcImageInfo> imageFromJson(const nlohmann::json& j) {
  if (!j.is_object()) return std::nullopt;
  agent::PtcImageInfo info;
  info.attachment_id = strOr(j, "attachmentId");
  info.path = strOr(j, "path");
  info.media_type = strOr(j, "mediaType", "image/png");
  info.width = static_cast<int>(intOr(j, "width", 0));
  info.height = static_cast<int>(intOr(j, "height", 0));
  if (info.attachment_id.empty()) return std::nullopt;
  return info;
}

inline nlohmann::json outcomeToJson(const agent::PtcSubCallOutcome& o) {
  return {{"ok", o.ok},
          {"toolName", o.tool_name},
          {"output", o.output},
          {"value", o.value},
          {"image", imageToJson(o.image)}};
}

inline bool outcomeFromJson(const nlohmann::json& j, agent::PtcSubCallOutcome& out) {
  if (!j.is_object()) return false;
  out.ok = boolOr(j, "ok", false);
  out.tool_name = strOr(j, "toolName");
  out.output = strOr(j, "output");
  out.value = j.contains("value") ? j.at("value") : nlohmann::json(nullptr);
  out.image = imageFromJson(j.contains("image") ? j.at("image") : nlohmann::json(nullptr));
  return true;
}

inline nlohmann::json specsToJson(const std::vector<agent::PtcSubCallSpec>& specs) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& s : specs) {
    arr.push_back({{"tool_name", s.tool_name},
                   {"args", s.args.is_object() ? s.args : nlohmann::json::object()}});
  }
  return arr;
}

inline bool specsFromJson(const nlohmann::json& arr, std::vector<agent::PtcSubCallSpec>& out) {
  if (!arr.is_array() || arr.size() > 4096) return false;
  out.clear();
  out.reserve(arr.size());
  for (const auto& item : arr) {
    if (!item.is_object()) return false;
    agent::PtcSubCallSpec spec;
    spec.tool_name = strOr(item, "tool_name");
    if (spec.tool_name.empty()) return false;
    spec.args = (item.contains("args") && item.at("args").is_object()) ? item.at("args")
                                                                        : nlohmann::json::object();
    out.push_back(std::move(spec));
  }
  return true;
}

inline nlohmann::json makeInitMessage(const std::string& session_id,
                                     const std::string& owner,
                                     bool ephemeral,
                                     const std::string& temp_dir,
                                     size_t memory_limit,
                                     size_t max_message_bytes) {
  nlohmann::json m = baseMessage("init");
  m["sessionId"] = session_id;
  m["owner"] = owner;
  m["ephemeral"] = ephemeral;
  m["tempDir"] = temp_dir;
  m["limits"] = {{"memoryBytes", static_cast<uint64_t>(memory_limit)},
                 {"stackBytes", static_cast<uint64_t>(kVmStackLimitBytes)},
                 {"maxMessageBytes", static_cast<uint64_t>(max_message_bytes)},
                 {"maxPendingWaveCalls", kMaxPendingWaveCalls}};
  return m;
}

inline nlohmann::json makeInitAck(bool ok, std::string error = {}) {
  nlohmann::json m = baseMessage("initAck");
  m["ok"] = ok;
  if (!error.empty()) m["error"] = std::move(error);
  return m;
}

inline nlohmann::json makeRunMessage(std::string_view run_id,
                                    const agent::PtcProgramRequest& req) {
  nlohmann::json m = baseMessage("run");
  m["runId"] = std::string(run_id);
  m["code"] = req.code;
  m["timeoutMs"] = req.timeout_ms;
  nlohmann::json facades = nlohmann::json::array();
  for (const auto& [name, js] : req.facade_bootstraps) {
    if (!name.empty() && !js.empty()) facades.push_back({name, js});
  }
  m["facadeBootstraps"] = std::move(facades);
  nlohmann::json modules = nlohmann::json::array();
  for (const auto& mod : req.host_modules) {
    if (!mod.specifier.empty() && !mod.source.empty()) {
      modules.push_back({{"specifier", mod.specifier}, {"source", mod.source}});
    }
  }
  m["hostModules"] = std::move(modules);
  return m;
}

inline nlohmann::json makeEventText(std::string_view kind, std::string_view text) {
  nlohmann::json m = baseMessage("event");
  m["kind"] = std::string(kind);
  m["text"] = std::string(text);
  return m;
}

inline nlohmann::json makeEventImage(std::string_view hash, std::string_view media_type) {
  nlohmann::json m = baseMessage("event");
  m["kind"] = "inspectImage";
  m["hash"] = std::string(hash);
  m["mediaType"] = std::string(media_type);
  return m;
}

inline nlohmann::json makeToolBatchMessage(std::string_view run_id,
                                          uint64_t call_id,
                                          const std::vector<agent::PtcSubCallSpec>& specs) {
  nlohmann::json m = baseMessage("toolBatch");
  m["runId"] = std::string(run_id);
  m["callId"] = call_id;
  m["specs"] = specsToJson(specs);
  return m;
}

inline nlohmann::json makeToolResultMessage(std::string_view run_id,
                                           uint64_t call_id,
                                           const std::vector<agent::PtcSubCallOutcome>& outcomes) {
  nlohmann::json m = baseMessage("toolResult");
  m["runId"] = std::string(run_id);
  m["callId"] = call_id;
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& o : outcomes) arr.push_back(outcomeToJson(o));
  m["outcomes"] = std::move(arr);
  return m;
}

inline nlohmann::json makeRunResultMessage(std::string_view run_id,
                                          bool ok,
                                          std::string error_code,
                                          std::string error_detail,
                                          bool has_state,
                                          bool state_invalidated,
                                          uint64_t vm_heap_bytes) {
  nlohmann::json m = baseMessage("runResult");
  m["runId"] = std::string(run_id);
  m["ok"] = ok;
  m["errorCode"] = std::move(error_code);
  m["errorDetail"] = std::move(error_detail);
  m["hasState"] = has_state;
  m["stateInvalidated"] = state_invalidated;
  m["vmHeapBytes"] = vm_heap_bytes;
  return m;
}

inline nlohmann::json makeCancelMessage(std::string_view run_id,
                                       std::string code,
                                       std::string detail) {
  nlohmann::json m = baseMessage("cancel");
  m["runId"] = std::string(run_id);
  m["code"] = std::move(code);
  m["detail"] = std::move(detail);
  return m;
}

inline nlohmann::json makeShutdownMessage() { return baseMessage("shutdown"); }

}  // namespace dsh::exec::ptcwire