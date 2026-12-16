#pragma once

#include "base/result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

// 判断环境变量名是否属于需默认剥离的敏感或宿主内部变量（DSH_*、NODE_OPTIONS 或含 KEY/PASSWORD/SECRET/TOKEN，不区分大小写）
bool isSensitiveEnvKey(std::string_view key) noexcept;

// 原地剥离环境变量表中的敏感与宿主内部变量
void scrubSensitiveEnv(std::unordered_map<std::string, std::string>& env);

// 受控 CLI 子进程执行选项
struct CliProcessOptions {
  std::filesystem::path executable;  // 绝对路径可执行文件
  std::vector<std::string> args;     // 原生命令行参数（不含 argv[0]）
  std::filesystem::path cwd;         // 工作目录；为空时默认使用用户主目录 homedir()
  std::unordered_map<std::string, std::string> env;  // 调用方显式叠加的额外环境变量（在脱敏后覆盖）
  int64_t timeout_ms = 30'000;       // 非交互命令超时（awaits_user 为 true 时使用 600s）
  bool awaits_user = false;          // 浏览器授权等待命令（固定 600s 超时）
  std::function<void(std::string_view line)> on_stdout_line;
  std::function<void(std::string_view line)> on_stderr_line;
};

// 受控 CLI 子进程执行结果（stdout 留头 1 MiB，stderr 留尾 4 KiB）
struct CliProcessResult {
  std::optional<int> exit_code;  // 仅在正常退出且未溢出/未超时/未取消/未信号终止时有值
  std::string stdout_text;       // 最多保留头部 1 MiB（UTF-8）
  std::string stderr_text;       // 最多保留尾部 4 KiB（按 UTF-8 首字节边界截断）
  bool stdout_overflowed = false;
  bool timed_out = false;
  bool cancelled = false;
  bool terminated_by_signal = false;
  int signal_number = 0;
};

// 跨平台受控 CLI 进程执行器（零 Shell 注入、句柄白名单隔离、防子孙进程管道死锁）
class CliProcessRunner {
public:
  static constexpr size_t kMaxStdoutBytes = 1024u * 1024u;     // 1 MiB
  static constexpr size_t kMaxStderrTailBytes = 4096u;         // 4 KiB
  static constexpr int64_t kDefaultCommandTimeoutMs = 30'000;  // 30 s
  static constexpr int64_t kAwaitsUserTimeoutMs = 600'000;     // 600 s
  static constexpr int64_t kDrainAfterExitMs = 2'000;          // 2 s
  static constexpr int64_t kTerminateGraceMs = 2'000;          // 2 s

  // 同步执行 CLI 进程，保证所有 on_stdout_line / on_stderr_line 回调均在返回前完成
  static Result<CliProcessResult> run(const CliProcessOptions& opts, std::stop_token stop = {});

  // 解析当前用户主目录（Windows: USERPROFILE/HOME；POSIX: HOME）
  static std::filesystem::path userHomeDir();
};

}  // namespace dsh::plugin
