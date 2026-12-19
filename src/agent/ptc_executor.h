#pragma once

#include "agent/ptc_runtime.h"
#include "agent/tool.h"
#include "agent/tool_batch.h"

#include <string>
#include <utility>
#include <vector>

namespace dsh::agent {

struct PtcExecutorConfig {
  int max_sub_calls_per_minute = 1024;
  size_t max_parallel_sub_calls = 10;
  int64_t default_timeout_ms = 120'000;
  int64_t max_timeout_ms = 600'000;
  size_t max_output_bytes = 65'536;
  // 宿主额外注入的 PTC JS 门面引导脚本（名称、源码）：每个会话环境首次运行前安装一次，不拼入用户源码
  std::vector<std::pair<std::string, std::string>> facade_bootstraps;
};

struct PtcMcpSdkSection {
  std::string server_name;
  std::string section_name;  // "tools:sdk:mcp:<server>"
  std::string content;
};

// PTC 工具编排执行器：将激活工具集折叠为单一 run_code 传输工具、生成确定性 TypeScript SDK 并管控嵌套子调用
class PtcToolExecutor {
public:
  static llm::ToolSchema runCodeSchema(const PtcExecutorConfig& cfg = {});

  // 按字典序生成确定性主 TypeScript `.d.ts` SDK 提示词段落（排除按需加载的 MCP 工具以保护前缀 KV Cache）
  static std::string buildSystemSdkPrompt(const ToolRegistry& tools,
                                          const ToolActivationContext& act_ctx,
                                          const ScopedToolFilter& filter);

  // 为 PTC 模式下已按需加载的 MCP 工具按服务器生成独立 TypeScript SDK 声明小节（tools:sdk:mcp:<srv>）
  static std::vector<PtcMcpSdkSection> buildLoadedMcpSdkSections(
      const ToolRegistry& tools,
      const ToolActivationContext& act_ctx,
      const ScopedToolFilter& filter);

  // 执行单次 run_code 调用（含子调用配额核算、并发波次转发、图像提取与截断诊断）
  static ToolResult executeRunCode(const std::string& root_call_id,
                                   const nlohmann::json& parsed_args,
                                   const BatchExecutionEnv& env,
                                   std::stop_token call_stop,
                                   const PtcExecutorConfig& cfg = {},
                                   std::string_view caller_label = "run_code");
};

}  // namespace dsh::agent
