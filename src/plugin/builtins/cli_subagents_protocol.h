#pragma once

#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::plugin {

struct CliSubagentConfig {
  std::string model;
  std::string permission_mode;
  std::vector<std::pair<std::string, std::string>> env;  // 脱敏后额外叠加的环境变量
  int64_t dispose_grace_ms = 3000;
};

// Claude Code `--output-format stream-json --verbose` 结构化解析结果
struct ClaudeStreamParseResult {
  bool ok = false;
  std::string answer;             // 成功时提取的最终 result 文本
  std::string stage;              // 失败阶段（query-run / process）
  std::string category;           // 诊断分类（limit / access-policy / product-error / invalid-result / unknown）
  std::string diagnostic;         // 面向调用方的结构化诊断正文
};

// Codex `app-server --stdio` JSON-RPC 2.0 单次任务执行结果
struct CodexAppServerResult {
  bool ok = false;
  bool cancelled = false;
  bool timed_out = false;
  std::string answer;             // 成功或 max-tokens 截断时采集的助手答复
  std::string stage;              // initialize / thread-start / turn-start / turn / process
  std::string category;           // limit / access-policy / service / transport / product-error / invalid-result / process / unknown
  std::string stop_reason;        // completed / max-tokens / cancelled / error
  std::optional<int> http_status;
  std::optional<int> exit_code;
  std::optional<int> signal;
  std::string diagnostic;         // 失败时的结构化诊断文本
};

// 解析 Claude Code stream-json NDJSON 输出流并归类诊断错误
ClaudeStreamParseResult parseClaudeStreamJsonOutput(std::string_view stdout_raw,
                                                    std::string_view stderr_tail,
                                                    int exit_code,
                                                    std::string_view permission_mode);

// 通过独立子进程与匿名双向管道运行 `codex app-server --stdio` 完整 JSON-RPC 2.0 闭环
CodexAppServerResult runCodexAppServer(const CliSubagentConfig& cfg,
                                       std::string_view prompt,
                                       std::string_view cwd,
                                       int64_t timeout_ms,
                                       std::stop_token stop);

}  // namespace dsh::plugin
