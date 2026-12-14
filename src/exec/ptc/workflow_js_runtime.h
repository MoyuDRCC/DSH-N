#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::exec {

struct WorkflowAgentTask {
  std::string prompt;
  std::string role;
  std::string name;
  std::string model;
  nlohmann::json output_schema;
  int64_t timeout_ms = 0;
};

struct WorkflowAgentOutcome {
  bool ok = false;
  nlohmann::json value;
  std::string error;
  std::string child_session_id;
  int64_t duration_ms = 0;
};

struct WorkflowToolOutcome {
  bool ok = false;
  std::string output;
  bool is_error = false;
};

struct WorkflowHostCallbacks {
  std::function<void(std::string_view title)> on_phase;
  std::function<void(std::string_view message)> on_log;
  std::function<WorkflowAgentOutcome(const WorkflowAgentTask&, std::stop_token)> run_agent;
  std::function<WorkflowToolOutcome(std::string_view tool_name, const nlohmann::json& args, std::stop_token)> call_tool;
};

struct WorkflowScriptRequest {
  std::string script;
  nlohmann::json args = nlohmann::json::object();
  int64_t timeout_ms = 600'000;
};

struct WorkflowScriptResult {
  bool ok = false;
  nlohmann::json result_value;
  std::string stdout_text;
  std::string error_text;
  int phases_count = 0;
  int agent_calls = 0;
};

// 轻量 JSON Schema 校验器（覆盖 type / required / properties / items / enum）
std::string validateJsonAgainstSchema(const nlohmann::json& value,
                                      const nlohmann::json& schema,
                                      std::string_view path = "$");

// 在独立 QuickJS-NG 运行时中执行 JS/TS 工作流脚本
// 支持顶层 await / return、args / phase / log / agent / agent.task / parallel / parallel_map / pipeline / call_tool 与 Promise.all
WorkflowScriptResult runWorkflowJsScript(const WorkflowScriptRequest& req,
                                         const WorkflowHostCallbacks& host,
                                         std::stop_token stop);

}  // namespace dsh::exec
