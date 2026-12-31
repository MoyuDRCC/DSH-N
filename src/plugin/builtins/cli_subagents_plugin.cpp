#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/cli_subagents_protocol.h"

#include "agent/multi/async_agents.h"

#include "base/thread_pool.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/runtime/job_manager.h"
#include "exec/runtime/shell_probe.h"
#include "exec/tools/builtin_tools.h"
#include "llm/types.h"
#include "plugin/services/cli_process_runner.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::plugin {

namespace {

enum class CliProductKind : uint8_t {
  Codex,
  ClaudeCode,
};

constexpr int64_t kDefaultDisposeGraceMs = 3000;
constexpr int64_t kMinDisposeGraceMs = 500;
constexpr int64_t kMaxDisposeGraceMs = 30'000;
constexpr int64_t kDefaultSubagentTimeoutMs = 600'000;
constexpr size_t kClaudeStreamMaxOutputBytes = 16u * 1024u * 1024u;  // 16 MiB 防 stream-json 截断末尾 result

// 受控后台子智能体任务协调器：统一投递线程池、追踪在途任务并在插件停用时广播取消并等待归零
class CliSubagentTaskCoordinator final : public std::enable_shared_from_this<CliSubagentTaskCoordinator> {
public:
  explicit CliSubagentTaskCoordinator(ThreadPool* pool) noexcept : pool_(pool) {}

  bool submit(std::function<void(std::stop_token)> task) {
    if (!task) return false;
    {
      std::scoped_lock lk(mu_);
      if (stopping_) return false;
      ++active_bg_tasks_;
    }
    auto self = shared_from_this();
    // 在投递前构造 RAII 计数释放守卫并捕获进闭包，确保线程池停机直接丢弃未执行任务时也能归零唤醒 shutdown
    std::shared_ptr<void> finish_guard(nullptr, [self](void*) {
      {
        std::scoped_lock lk(self->mu_);
        if (self->active_bg_tasks_ > 0) --self->active_bg_tasks_;
      }
      self->cv_.notify_all();
    });
    ThreadPool* target = pool_ ? pool_ : &globalToolWorkerPool();
    target->post([finish_guard = std::move(finish_guard), self = std::move(self), fn = std::move(task)]() mutable {
      try {
        fn(self->stop_src_.get_token());
      } catch (...) {
      }
      fn = nullptr;
      finish_guard.reset();
    });
    return true;
  }

  void shutdown() {
    {
      std::scoped_lock lk(mu_);
      stopping_ = true;
    }
    stop_src_.request_stop();
    std::unique_lock lk(mu_);
    cv_.wait(lk, [this]() { return active_bg_tasks_ == 0; });
  }

private:
  ThreadPool* pool_ = nullptr;
  std::stop_source stop_src_;
  std::mutex mu_;
  std::condition_variable cv_;
  size_t active_bg_tasks_ = 0;
  bool stopping_ = false;
};

bool isValidEnvName(std::string_view name) noexcept {
  if (name.empty()) return false;
  const unsigned char first = static_cast<unsigned char>(name.front());
  if (!std::isalpha(first) && first != '_') return false;
  for (size_t i = 1; i < name.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(name[i]);
    if (!std::isalnum(c) && c != '_') return false;
  }
  return true;
}

std::string_view trimAsciiSv(std::string_view sv) noexcept {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

// 解析按行 KEY=VALUE 格式或 JSON 对象格式的额外环境变量，过滤非法变量名防止注入
std::vector<std::pair<std::string, std::string>> parseExtraEnv(const nlohmann::json& j) {
  std::vector<std::pair<std::string, std::string>> out;
  if (!j.is_object() || !j.contains("env")) return out;
  const auto& raw = j["env"];
  if (raw.is_string()) {
    const std::string& text = raw.get_ref<const std::string&>();
    size_t pos = 0;
    while (pos <= text.size()) {
      const size_t nl = text.find('\n', pos);
      std::string_view line = (nl == std::string::npos) ? std::string_view(text).substr(pos)
                                                        : std::string_view(text).substr(pos, nl - pos);
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      const std::string_view trimmed = trimAsciiSv(line);
      if (!trimmed.empty() && trimmed.front() != '#') {
        const size_t eq = line.find('=');
        if (eq != std::string_view::npos) {
          const std::string_view key = trimAsciiSv(line.substr(0, eq));
          if (isValidEnvName(key)) {
            out.emplace_back(std::string(key), std::string(line.substr(eq + 1)));
          }
        }
      }
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
  } else if (raw.is_object()) {
    for (const auto& [k, v] : raw.items()) {
      if (v.is_string() && isValidEnvName(k)) {
        out.emplace_back(k, v.get<std::string>());
      }
    }
  }
  return out;
}

class SharedCliSubagentConfig {
public:
  explicit SharedCliSubagentConfig(CliSubagentConfig cfg) : cfg_(std::move(cfg)) {}

  void set(CliSubagentConfig cfg) {
    std::scoped_lock lk(mu_);
    cfg_ = std::move(cfg);
  }

  CliSubagentConfig get() const {
    std::scoped_lock lk(mu_);
    return cfg_;
  }

private:
  mutable std::mutex mu_;
  CliSubagentConfig cfg_;
};

bool isValidCliPermissionMode(CliProductKind kind, std::string_view m) noexcept {
  if (kind == CliProductKind::Codex) {
    return m == "never" || m == "approve-for-me" || m == "dangerously-bypass-approvals-and-sandbox";
  }
  return m == "dontAsk" || m == "acceptEdits" || m == "auto" || m == "plan" || m == "bypassPermissions";
}

CliSubagentConfig parseCliSubagentConfig(const nlohmann::json& j, CliProductKind kind) {
  CliSubagentConfig c;
  c.model = llm::jsonStrOr(j, "model");
  const std::string def_mode = (kind == CliProductKind::Codex) ? "never" : "dontAsk";
  c.permission_mode = llm::jsonStrOr(j, "permission_mode", def_mode);
  if (!isValidCliPermissionMode(kind, c.permission_mode)) {
    c.permission_mode = def_mode;
  }
  c.env = parseExtraEnv(j);
  const int64_t grace = llm::jsonInt64Or(j, "dispose_grace_ms", kDefaultDisposeGraceMs);
  c.dispose_grace_ms = std::clamp<int64_t>(grace, kMinDisposeGraceMs, kMaxDisposeGraceMs);
  return c;
}

// 启动激活时清理超过 1 小时的残留临时提示词文件（如后台任务被强杀遗留）
void pruneStalePromptTempFiles(const std::filesystem::path& dsh_home) {
  std::error_code ec;
  const auto dir = dsh_home.empty()
                       ? (std::filesystem::temp_directory_path(ec) / "dsh-cli-subagent")
                       : (dsh_home / "tmp" / "cli-subagent");
  if (ec || !std::filesystem::exists(dir, ec)) return;
  const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(1);
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec || !entry.is_regular_file(ec)) continue;
    const std::string fname = utf::wideToUtf8(entry.path().filename().wstring());
    if (!fname.starts_with("prompt_") || !fname.ends_with(".txt")) continue;
    const auto mtime = entry.last_write_time(ec);
    if (!ec && mtime < cutoff) {
      std::filesystem::remove(entry.path(), ec);
    }
  }
}

std::string psSingleQuote(std::string_view s) {
  std::string out = "'";
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\'') out += "''";
    else out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

std::string posixSingleQuote(std::string_view s) {
  std::string out = "'";
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\'') out += "'\\''";
    else out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

std::string utf8TailSafe(std::string_view src, size_t max_bytes) {
  if (src.size() <= max_bytes) return std::string(src);
  if (max_bytes == 0) return {};
  size_t start = src.size() - max_bytes;
  while (start < src.size() && (static_cast<unsigned char>(src[start]) & 0xC0u) == 0x80u) {
    ++start;
  }
  return std::string(src.substr(start));
}

// 将提示词原文写入独立 UTF-8 临时文件，供本地 Windows Shell 经 stdin 管道喂入 Claude CLI
std::optional<std::filesystem::path> writeTempPromptFile(std::string_view prompt,
                                                         const std::filesystem::path& dsh_home) {
  static std::atomic<uint64_t> s_seq{1};
  std::error_code ec;
  const auto dir = dsh_home.empty()
                       ? (std::filesystem::temp_directory_path(ec) / "dsh-cli-subagent")
                       : (dsh_home / "tmp" / "cli-subagent");
  if (ec) return std::nullopt;
  std::filesystem::create_directories(dir, ec);
  if (ec) return std::nullopt;
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const auto pfile = dir / ("prompt_" + std::to_string(now_ms) + "_" +
                            std::to_string(s_seq.fetch_add(1, std::memory_order_relaxed)) + ".txt");
  std::ofstream ofs(pfile, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) return std::nullopt;
  ofs.write(prompt.data(), static_cast<std::streamsize>(prompt.size()));
  ofs.flush();
  if (!ofs.good()) {
    ofs.close();
    std::filesystem::remove(pfile, ec);
    return std::nullopt;
  }
  return pfile;
}

// 构造不可与提示词正文冲突的 POSIX heredoc 分隔符
std::string makeUniqueHeredocDelimiter(std::string_view prompt) {
  static std::atomic<uint64_t> s_seq{1};
  while (true) {
    std::string delim = "__DSH_CLAUDE_PROMPT_" +
                        std::to_string(s_seq.fetch_add(1, std::memory_order_relaxed)) + "__";
    if (prompt.find(delim) == std::string_view::npos) return delim;
  }
}

// 构造 Claude Code CLI（--output-format stream-json --verbose）脱敏环境变量调用脚本，统一经 stdin 喂入提示词
Result<std::string> buildClaudeInvocationCommand(const CliSubagentConfig& cfg,
                                                 std::string_view prompt,
                                                 bool is_remote,
                                                 std::optional<std::filesystem::path>& out_temp_prompt_file,
                                                 const std::filesystem::path& dsh_home) {
  auto buildClaudeFlags = [&](auto quoteFn) -> std::string {
    std::string flags = "-p --output-format stream-json --verbose --no-session-persistence --permission-mode " +
                        quoteFn(cfg.permission_mode);
    if (cfg.permission_mode == "bypassPermissions") {
      flags += " --allow-dangerously-skip-permissions";
    }
    const std::string_view disallowed =
        (cfg.permission_mode == "plan") ? "AskUserQuestion,ExitPlanMode" : "AskUserQuestion";
    flags += " --disallowedTools " + quoteFn(disallowed);
    if (!cfg.model.empty()) {
      flags += " --model " + quoteFn(cfg.model);
    }
    return flags;
  };

  if (!is_remote) {
    const auto& shell = exec::detectHostShellRuntime();
    if (shell.kind == exec::ShellKind::Pwsh7 || shell.kind == exec::ShellKind::PowerShell5) {
      std::string cmd;
#if defined(_WIN32)
      if (LPWCH env_block = GetEnvironmentStringsW()) {
        for (LPCWSTR p = env_block; *p != L'\0';) {
          const std::wstring entry(p);
          p += entry.size() + 1;
          const size_t eq = entry.find(L'=');
          if (eq == 0 || eq == std::wstring::npos) continue;
          const std::string name = utf::wideToUtf8(entry.substr(0, eq));
          if (isValidEnvName(name) && isSensitiveEnvKey(name)) {
            cmd += "Remove-Item -Path ('Env:' + " + psSingleQuote(name) + ") -ErrorAction SilentlyContinue\n";
          }
        }
        FreeEnvironmentStringsW(env_block);
      }
#endif
      cmd += "Get-ChildItem Env: | Where-Object { $_.Name -imatch '^(DSH_|NODE_OPTIONS$)|KEY|PASSWORD|SECRET|TOKEN' } "
             "| Remove-Item -ErrorAction SilentlyContinue\n"
             "$env:NO_COLOR = '1'\n";
      for (const auto& [k, v] : cfg.env) {
        cmd += "$env:" + k + " = " + psSingleQuote(v) + "\n";
      }
      // 经 UTF-8 临时文件 + PowerShell 管道喂入 stdin，彻底规避 '-' 开头被当选项及 Windows 32KB 命令行上限
      out_temp_prompt_file = writeTempPromptFile(prompt, dsh_home);
      // 只读沙箱下 Windows PowerShell 处于 ConstrainedLanguage：避免 ::new 与 .NET 方法调用，用 cmdlet 读取 UTF-8 临时提示词。
      cmd += "$OutputEncoding = [System.Text.Encoding]::UTF8\n"
             "try { [Console]::OutputEncoding = [System.Text.Encoding]::UTF8 } catch {}\n";
      if (out_temp_prompt_file.has_value()) {
        const std::string p_utf8 = utf::wideToUtf8(out_temp_prompt_file->wstring());
        cmd += "Get-Content -LiteralPath " + psSingleQuote(p_utf8) +
               " -Raw -Encoding UTF8 | & claude " + buildClaudeFlags(psSingleQuote);
      } else {
        cmd += psSingleQuote(prompt) + " | & claude " + buildClaudeFlags(psSingleQuote);
      }
      return cmd;
    }

#if defined(_WIN32)
    if (shell.kind == exec::ShellKind::Cmd) {
      std::string pre;
      if (LPWCH env_block = GetEnvironmentStringsW()) {
        for (LPCWSTR p = env_block; *p != L'\0';) {
          const std::wstring entry(p);
          p += entry.size() + 1;
          const size_t eq = entry.find(L'=');
          if (eq == 0 || eq == std::wstring::npos) continue;
          const std::string name = utf::wideToUtf8(entry.substr(0, eq));
          if (isValidEnvName(name) && isSensitiveEnvKey(name)) {
            pre += "set \"" + name + "=\"& ";
          }
        }
        FreeEnvironmentStringsW(env_block);
      }
      out_temp_prompt_file = writeTempPromptFile(prompt, dsh_home);
      auto cmdSanitize = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) {
          if (c != '"' && c != '\r' && c != '\n') out.push_back(c);
        }
        return out;
      };
      auto cmdQuote = [&](std::string_view s) { return "\"" + cmdSanitize(s) + "\""; };
      pre += "set \"NO_COLOR=1\"& ";
      for (const auto& [k, v] : cfg.env) {
        pre += "set \"" + k + "=" + cmdSanitize(v) + "\"& ";
      }
      const std::string p_utf8 = out_temp_prompt_file ? utf::wideToUtf8(out_temp_prompt_file->wstring()) : std::string{};
      if (p_utf8.empty()) {
        return Error::make(ErrorDomain::Io, "TEMP_PROMPT_WRITE_FAILED",
                           "Failed to write temporary prompt file for Claude Code CLI under cmd.exe");
      }
      const std::string cli_cmd = "claude " + buildClaudeFlags(cmdQuote);
      pre += "type " + cmdQuote(p_utf8) + " | " + cli_cmd;
      return pre;
    }
#endif
  }

  // POSIX / SSH 远端经由单引号 heredoc 管道喂入 stdin，保留原样字节且规避选项注入与参数长度限制
  std::string cmd =
      "for _dsh_k in $(env | cut -d= -f1); do "
      "case \"$(printf '%s' \"$_dsh_k\" | tr '[:lower:]' '[:upper:]')\" in "
      "DSH_*|NODE_OPTIONS|*KEY*|*PASSWORD*|*SECRET*|*TOKEN*) unset \"$_dsh_k\" ;; "
      "esac; done\n"
      "export NO_COLOR='1'\n";
  for (const auto& [k, v] : cfg.env) {
    cmd += "export " + k + "=" + posixSingleQuote(v) + "\n";
  }
  const std::string delim = makeUniqueHeredocDelimiter(prompt);
  cmd += "claude " + buildClaudeFlags(posixSingleQuote) + " <<'" + delim + "'\n";
  cmd.append(prompt);
  if (prompt.empty() || prompt.back() != '\n') cmd.push_back('\n');
  cmd += delim;
  return cmd;
}

void emitJobRegisteredEvent(const agent::ToolExecutionContext& ctx,
                            const std::string& job_id,
                            const std::string& product_id,
                            const std::string& desc) {
  if (!ctx.emit_session_event) return;
  nlohmann::json ev = {
      {"jobId", job_id},
      {"owner", ctx.session_id},
      {"kind", product_id},
      {"label", desc.empty() ? product_id : desc},
      {"startedAt", nowEpochMs()},
  };
  if (!ctx.call_id.empty()) {
    ev["toolCall"] = {{"callId", ctx.call_id}, {"rootCallId", ctx.call_id}};
  }
  ctx.emit_session_event("job/registered", std::move(ev));
}

// 统一 external provider 的同步 runner：复用既有产品协议，把结果映射到 stopReason 词汇
agent::ExternalSubagentRunResult runCliExternalSync(CliProductKind kind,
                                                    const CliSubagentConfig& base_cfg,
                                                    const std::shared_ptr<exec::WorldRegistry>& worlds,
                                                    const agent::ExternalSubagentRunRequest& req,
                                                    int64_t timeout_ms,
                                                    std::stop_token stop) {
  agent::ExternalSubagentRunResult out;
  CliSubagentConfig cfg = base_cfg;
  if (!req.model.empty()) cfg.model = req.model;
  auto fail = [&out](std::string diagnostic) {
    out.ok = false;
    out.stop_reason = "error";
    out.diagnostic = std::move(diagnostic);
    return out;
  };
  if (!worlds) return fail("Execution world registry is unavailable.");
  auto w = worlds->resolve(req.session_id, req.workspace_root);
  if (!w) return fail("Execution world is unavailable.");
  const std::string effective_cwd = req.workspace_root.empty() ? w->workspaceRoot() : req.workspace_root;
  const size_t cap_bytes = exec::shellRuntimeLimits().max_output_bytes;

  if (kind == CliProductKind::Codex) {
    if (w->isRemote()) return fail("codex app-server stdio protocol requires a local execution world.");
    const CodexAppServerResult res =
        runCodexAppServer(cfg, req.prompt, effective_cwd, timeout_ms, stop);
    out.output = utf8TailSafe(res.answer, cap_bytes);
    out.meta = {{"product", "codex"}, {"stage", res.stage}, {"category", res.category}, {"cwd", effective_cwd}};
    if (res.http_status.has_value()) out.meta["httpStatus"] = *res.http_status;
    if (res.exit_code.has_value()) out.meta["exitCode"] = *res.exit_code;
    if (res.signal.has_value()) out.meta["signal"] = *res.signal;
    if (res.ok) {
      out.ok = true;
      out.stop_reason = res.stop_reason.empty() ? "completed"
                                                : (res.stop_reason == "cancelled" ? "aborted" : res.stop_reason);
    } else {
      out.ok = false;
      out.stop_reason = (res.cancelled || res.stop_reason == "cancelled" || stop.stop_requested())
                            ? "aborted"
                            : (res.stop_reason.empty() || res.stop_reason == "completed" ? "error" : res.stop_reason);
      out.diagnostic = res.diagnostic;
    }
    return out;
  }

  std::optional<std::filesystem::path> temp_prompt_file;
  struct TempFileGuard {
    std::optional<std::filesystem::path> path;
    explicit TempFileGuard(std::optional<std::filesystem::path> p) : path(std::move(p)) {}
    TempFileGuard(const TempFileGuard&) = delete;
    TempFileGuard& operator=(const TempFileGuard&) = delete;
    ~TempFileGuard() {
      if (path.has_value()) {
        std::error_code ec;
        std::filesystem::remove(*path, ec);
      }
    }
  };
  auto cmd_res = buildClaudeInvocationCommand(cfg, req.prompt, w->isRemote(), temp_prompt_file, req.dsh_home);
  TempFileGuard cleanup(std::move(temp_prompt_file));
  if (!cmd_res) return fail(cmd_res.error().message);

  agent::ProcessRequest pr;
  pr.command = std::move(cmd_res.value());
  pr.cwd = effective_cwd;
  pr.timeout_ms = timeout_ms;
  pr.max_output_bytes = kClaudeStreamMaxOutputBytes;
  auto spawned = w->spawnProcess(pr, stop);
  if (!spawned) return fail(spawned.error().message);
  auto proc = spawned.value();
  const bool exited = proc->waitForExit(timeout_ms, stop);
  if (!exited) {
    proc->terminateTree();
    (void)proc->waitForExit(cfg.dispose_grace_ms, {});
    out.ok = false;
    out.stop_reason = stop.stop_requested() ? "aborted" : "error";
    out.diagnostic = stop.stop_requested()
                         ? std::string("claude-code subagent cancelled.")
                         : ("claude-code subagent timed out after " + std::to_string(timeout_ms) + " ms.");
    return out;
  }
  const int code = proc->exitCode();
  const std::string stdout_raw = proc->stdoutBuffer().readAll();
  const std::string err_txt = utf8TailSafe(proc->stderrBuffer().readAll(), cap_bytes);
  const ClaudeStreamParseResult parsed =
      parseClaudeStreamJsonOutput(stdout_raw, err_txt, code, cfg.permission_mode);
  out.meta = {{"product", "claude-code"}, {"stage", parsed.stage}, {"category", parsed.category},
              {"cwd", effective_cwd}, {"exitCode", code}};
  if (parsed.ok) {
    out.ok = true;
    out.output = utf8TailSafe(parsed.answer, cap_bytes);
    out.stop_reason = "completed";
  } else {
    out.ok = false;
    out.stop_reason = stop.stop_requested() ? "aborted" : "error";
    out.diagnostic = parsed.diagnostic;
  }
  return out;
}

// 外部产品单任务委派工具（Codex app-server --stdio / Claude Code stream-json）
class CliProductSubagentTool final : public agent::ITool {
public:
  CliProductSubagentTool(CliProductKind kind,
                         std::shared_ptr<SharedCliSubagentConfig> cfg,
                         std::shared_ptr<exec::WorldRegistry> worlds,
                         std::shared_ptr<CliSubagentTaskCoordinator> coordinator)
      : kind_(kind),
        cfg_(std::move(cfg)),
        worlds_(std::move(worlds)),
        coordinator_(std::move(coordinator)) {}

  llm::ToolSchema schema() const override {
    const bool is_codex = (kind_ == CliProductKind::Codex);
    return {
        is_codex ? "subagent_codex" : "subagent_claude_code",
        is_codex
            ? "Delegate one self-contained task to Codex (`codex app-server --stdio`) using its native authentication and settings."
            : "Delegate one self-contained task to Claude Code (`claude -p --output-format stream-json`) using its native authentication and settings.",
        {{"type", "object"},
         {"properties", {
             {"description", {{"type", "string"}, {"description", "Short (3-5 word) summary of the delegated task."}}},
             {"prompt", {{"type", "string"}, {"description", "Complete, standalone task instructions (no parent conversation history is inherited)."}}},
             {"cwd", {{"type", "string"}, {"description", "Optional working directory inside the workspace."}}},
             {"run_in_background", {{"type", "boolean"}, {"description", "Run asynchronously as a background job and return job_id."}}},
         }},
         {"required", nlohmann::json::array({"description", "prompt"})}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  // 统一 subagent 运行时挂载时隐藏旧产品专用工具，避免模型同时看到两个重复入口；统一插件禁用时仍可回退使用
  bool isEnabled(const agent::ToolActivationContext&) const noexcept override {
    return !agent::AsyncAgentRegistry::unifiedRuntimeActive();
  }
  int64_t defaultTimeoutMs() const noexcept override { return kDefaultSubagentTimeoutMs; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string label = (kind_ == CliProductKind::Codex) ? "Codex 子智能体" : "Claude Code 子智能体";
    const std::string desc = llm::jsonStrOr(args, "description", llm::jsonStrOr(args, "prompt"));
    return {"generic", label, utf::truncateUtf8Safe(desc, 80, "…"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string prompt = llm::jsonStrOr(args, "prompt");
    if (prompt.empty()) return {"Missing required 'prompt' argument", true};
    const std::string desc = llm::jsonStrOr(
        args, "description", kind_ == CliProductKind::Codex ? "Codex task" : "Claude Code task");

    std::shared_ptr<agent::IExecutionWorld> w = ctx.world;
    if (!w && worlds_ && !ctx.workspace_root.empty()) {
      w = worlds_->resolve(ctx.session_id, ctx.workspace_root);
    }
    if (!w) return {"Execution world is unavailable", true};

    std::string resolved_cwd;
    const std::string raw_cwd = llm::jsonStrOr(args, "cwd");
    if (!raw_cwd.empty()) {
      auto checked = w->resolveWorldPath(raw_cwd, false);
      if (!checked) return {checked.error().message, true};
      resolved_cwd = checked.value();
    }
    const std::string effective_cwd = resolved_cwd.empty() ? w->workspaceRoot() : resolved_cwd;

    // 权限策略严格由宿主插件配置决定，不接受模型入参覆盖
    CliSubagentConfig cfg = cfg_ ? cfg_->get() : CliSubagentConfig{};
    if (!isValidCliPermissionMode(kind_, cfg.permission_mode)) {
      cfg.permission_mode = (kind_ == CliProductKind::Codex) ? "never" : "dontAsk";
    }
    const bool background = llm::jsonBoolOr(args, "run_in_background", false);

    if (kind_ == CliProductKind::Codex) {
      return executeCodex(cfg, prompt, desc, effective_cwd, w->isRemote(), background, ctx);
    }
    return executeClaudeCode(cfg, prompt, desc, resolved_cwd, effective_cwd, w, background, ctx);
  }

private:
  // Codex 走独立双向管道 JSON-RPC 2.0 协议（codex app-server --stdio）
  agent::ToolResult executeCodex(const CliSubagentConfig& cfg,
                                 const std::string& prompt,
                                 const std::string& desc,
                                 const std::string& effective_cwd,
                                 bool is_remote,
                                 bool run_in_background,
                                 const agent::ToolExecutionContext& ctx) const {
    if (is_remote) {
      return {"subagent_codex app-server stdio protocol requires a local execution world.", true};
    }

    if (run_in_background) {
      if (!coordinator_) return {"subagent task coordinator is unavailable.", true};
      auto [job_id, vjob] = exec::BackgroundJobManager::shared().createVirtualJob(
          ctx.session_id, "codex: " + desc, desc, effective_cwd, "subagent");
      const bool scheduled = coordinator_->submit([vjob, cfg, prompt, effective_cwd](std::stop_token plugin_stop) {
        std::stop_source combined;
        std::stop_callback cb_plugin(plugin_stop, [&]() { combined.request_stop(); });
        std::stop_callback cb_job(vjob->stopToken(), [&]() { combined.request_stop(); });
        const CodexAppServerResult res =
            runCodexAppServer(cfg, prompt, effective_cwd, kDefaultSubagentTimeoutMs, combined.get_token());
        if (res.ok) {
          const size_t cap_bytes = exec::shellRuntimeLimits().max_output_bytes;
          const std::string ans = utf8TailSafe(res.answer, cap_bytes);
          vjob->appendStdout(ans);
          vjob->complete(0, ans);
        } else {
          vjob->appendStderr(res.diagnostic);
          vjob->complete(res.exit_code.value_or(1), res.diagnostic);
        }
      });
      if (!scheduled) {
        vjob->complete(-1, "codex subagent plugin is shutting down.");
        return {"codex subagent plugin is shutting down.", true};
      }
      emitJobRegisteredEvent(ctx, job_id, "codex", desc);
      return {"Started background codex job `" + job_id + "` in " + effective_cwd +
                  ". Use `job_output` or `job_kill` to inspect or stop it.",
              false,
              nlohmann::json{{"kind", "background"}, {"jobId", job_id}, {"product", "codex"}, {"cwd", effective_cwd}}};
    }

    const CodexAppServerResult res = runCodexAppServer(cfg, prompt, effective_cwd, kDefaultSubagentTimeoutMs, ctx.stop);
    if (!res.ok) {
      nlohmann::json meta = {
          {"product", "codex"},
          {"stage", res.stage},
          {"category", res.category},
          {"stopReason", res.stop_reason},
          {"cwd", effective_cwd},
      };
      if (res.http_status.has_value()) meta["httpStatus"] = *res.http_status;
      if (res.exit_code.has_value()) meta["exitCode"] = *res.exit_code;
      if (res.signal.has_value()) meta["signal"] = *res.signal;
      return {res.diagnostic, true, std::move(meta)};
    }

    const size_t cap_bytes = exec::shellRuntimeLimits().max_output_bytes;
    return {utf8TailSafe(res.answer, cap_bytes),
            false,
            nlohmann::json{{"cardType", "subagent"},
                           {"product", "codex"},
                           {"role", desc},
                           {"stopReason", res.stop_reason},
                           {"exitCode", res.exit_code.value_or(0)},
                           {"cwd", effective_cwd}}};
  }

  // Claude Code 走 `--output-format stream-json --verbose` 结构化事件流解析与归类诊断
  agent::ToolResult executeClaudeCode(const CliSubagentConfig& cfg,
                                      const std::string& prompt,
                                      const std::string& desc,
                                      const std::string& resolved_cwd,
                                      const std::string& effective_cwd,
                                      const std::shared_ptr<agent::IExecutionWorld>& w,
                                      bool run_in_background,
                                      const agent::ToolExecutionContext& ctx) const {
    std::optional<std::filesystem::path> temp_prompt_file;
    struct TempFileGuard {
      std::optional<std::filesystem::path> path;
      explicit TempFileGuard(std::optional<std::filesystem::path> p) : path(std::move(p)) {}
      TempFileGuard(const TempFileGuard&) = delete;
      TempFileGuard& operator=(const TempFileGuard&) = delete;
      ~TempFileGuard() {
        if (path.has_value()) {
          std::error_code ec;
          std::filesystem::remove(*path, ec);
        }
      }
    };

    auto cmd_res = buildClaudeInvocationCommand(cfg, prompt, w->isRemote(), temp_prompt_file, ctx.dsh_home);
    auto owned_temp = std::make_shared<TempFileGuard>(std::move(temp_prompt_file));
    if (!cmd_res) return {cmd_res.error().message, true};

    agent::ProcessRequest req;
    req.command = std::move(cmd_res.value());
    req.cwd = resolved_cwd;
    req.timeout_ms = kDefaultSubagentTimeoutMs;
    req.max_output_bytes = kClaudeStreamMaxOutputBytes;

    auto spawned = w->spawnProcess(req, ctx.stop);
    if (!spawned) return {spawned.error().message, true};
    auto proc = spawned.value();

    if (run_in_background) {
      if (!coordinator_) {
        proc->terminateTree();
        return {"subagent task coordinator is unavailable.", true};
      }
      auto [job_id, vjob] = exec::BackgroundJobManager::shared().createVirtualJob(
          ctx.session_id, "claude-code: " + desc, desc, effective_cwd, "subagent");
      // 后台任务同样经虚拟作业与协调器托管，结束后通过 stream-json 解析器提取最终答案或结构化诊断
      const bool scheduled = coordinator_->submit(
          [vjob, proc, cfg, timeout_ms = req.timeout_ms, owned_temp = std::move(owned_temp)](
              std::stop_token plugin_stop) mutable {
            std::stop_source combined;
            std::stop_callback cb_plugin(plugin_stop, [&]() { combined.request_stop(); });
            std::stop_callback cb_job(vjob->stopToken(), [&]() { combined.request_stop(); });

            const bool exited = proc->waitForExit(timeout_ms, combined.get_token());
            if (!exited) {
              proc->terminateTree();
              (void)proc->waitForExit(cfg.dispose_grace_ms, {});
              const std::string msg = combined.stop_requested()
                                          ? std::string("claude-code subagent cancelled.")
                                          : ("claude-code subagent timed out after " + std::to_string(timeout_ms) + " ms.");
              vjob->appendStderr(msg);
              vjob->complete(-1, msg);
              return;
            }

            const int code = proc->exitCode();
            const size_t cap_bytes = exec::shellRuntimeLimits().max_output_bytes;
            const std::string stdout_raw = proc->stdoutBuffer().readAll();
            const std::string err_txt = utf8TailSafe(proc->stderrBuffer().readAll(), cap_bytes);
            const ClaudeStreamParseResult parsed =
                parseClaudeStreamJsonOutput(stdout_raw, err_txt, code, cfg.permission_mode);
            if (parsed.ok) {
              const std::string ans = utf8TailSafe(parsed.answer, cap_bytes);
              vjob->appendStdout(ans);
              vjob->complete(0, ans);
            } else {
              vjob->appendStderr(parsed.diagnostic);
              vjob->complete(code != 0 ? code : 1, parsed.diagnostic);
            }
          });
      if (!scheduled) {
        proc->terminateTree();
        vjob->complete(-1, "claude-code subagent plugin is shutting down.");
        return {"claude-code subagent plugin is shutting down.", true};
      }
      emitJobRegisteredEvent(ctx, job_id, "claude-code", desc);
      return {"Started background claude-code job `" + job_id + "` in " + effective_cwd +
                  ". Use `job_output` or `job_kill` to inspect or stop it.",
              false,
              nlohmann::json{{"kind", "background"}, {"jobId", job_id}, {"product", "claude-code"}, {"cwd", effective_cwd}}};
    }

    const bool exited = proc->waitForExit(req.timeout_ms, ctx.stop);
    if (!exited) {
      proc->terminateTree();
      (void)proc->waitForExit(cfg.dispose_grace_ms, {});
      if (ctx.stop.stop_requested()) {
        return {"claude-code subagent cancelled.", true};
      }
      return {"claude-code subagent timed out after " + std::to_string(req.timeout_ms) + " ms.", true};
    }

    const int code = proc->exitCode();
    const size_t cap_bytes = exec::shellRuntimeLimits().max_output_bytes;
    const std::string stdout_raw = proc->stdoutBuffer().readAll();
    const std::string err_txt = utf8TailSafe(proc->stderrBuffer().readAll(), cap_bytes);
    const ClaudeStreamParseResult parsed =
        parseClaudeStreamJsonOutput(stdout_raw, err_txt, code, cfg.permission_mode);

    if (!parsed.ok) {
      return {parsed.diagnostic,
              true,
              nlohmann::json{{"product", "claude-code"},
                             {"stage", parsed.stage},
                             {"category", parsed.category},
                             {"exitCode", code},
                             {"cwd", effective_cwd}}};
    }

    return {utf8TailSafe(parsed.answer, cap_bytes),
            false,
            nlohmann::json{{"cardType", "subagent"},
                           {"product", "claude-code"},
                           {"role", desc},
                           {"exitCode", code},
                           {"cwd", effective_cwd}}};
  }

  CliProductKind kind_;
  std::shared_ptr<SharedCliSubagentConfig> cfg_;
  std::shared_ptr<exec::WorldRegistry> worlds_;
  std::shared_ptr<CliSubagentTaskCoordinator> coordinator_;
};

class CliSubagentBuiltinPlugin final : public IPlugin {
public:
  explicit CliSubagentBuiltinPlugin(CliProductKind kind) : kind_(kind) {}

  Result<void> activate(PluginContext& ctx) override {
    pruneStalePromptTempFiles(ctx.dshHome());
    cfg_holder_ = std::make_shared<SharedCliSubagentConfig>(parseCliSubagentConfig(ctx.config(), kind_));
    auto coordinator = std::make_shared<CliSubagentTaskCoordinator>(ctx.threadPool());
    ctx.defer([coordinator]() { coordinator->shutdown(); });
    auto worlds = ctx.worldRegistryPtr();
    agent::ExternalSubagentProvider provider;
    provider.id = (kind_ == CliProductKind::Codex) ? "codex" : "claude-code";
    provider.display_name = (kind_ == CliProductKind::Codex) ? "Codex" : "Claude Code";
    provider.continuable = false;
    provider.description = (kind_ == CliProductKind::Codex)
                               ? "Codex app-server one-shot external subagent"
                               : "Claude Code CLI one-shot external subagent";
    auto cfg = cfg_holder_;
    const CliProductKind kind = kind_;
    provider.run = [kind, cfg, worlds](const agent::ExternalSubagentRunRequest& req, std::stop_token stop) {
      CliSubagentConfig current = cfg ? cfg->get() : CliSubagentConfig{};
      if (!isValidCliPermissionMode(kind, current.permission_mode)) {
        current.permission_mode = (kind == CliProductKind::Codex) ? "never" : "dontAsk";
      }
      return runCliExternalSync(kind, current, worlds, req, kDefaultSubagentTimeoutMs, stop);
    };
    const uint64_t provider_token = agent::ExternalSubagentProviderRegistry::instance().registerProvider(std::move(provider));
    ctx.defer([id = (kind_ == CliProductKind::Codex) ? std::string("codex") : std::string("claude-code"),
               provider_token]() {
      agent::ExternalSubagentProviderRegistry::instance().unregisterProvider(id, provider_token);
    });
    ctx.registerTool(std::make_shared<CliProductSubagentTool>(kind_, cfg_holder_, ctx.worldRegistryPtr(), coordinator));
    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_cfg) override {
    if (cfg_holder_) cfg_holder_->set(parseCliSubagentConfig(new_cfg, kind_));
    return true;
  }

private:
  CliProductKind kind_;
  std::shared_ptr<SharedCliSubagentConfig> cfg_holder_;
};

}  // namespace

void registerCliSubagentPlugins(PluginManager& mgr) {
  {
    PluginManifest m;
    m.id = "subagent-codex";
    m.package_name = "@deepseek-ai/dsh-subagent-codex";
    m.name_zh = "Codex 子智能体";
    m.name_en = "Codex subagent";
    m.desc_zh = "使用 Codex 原生认证和设置委派单个任务。";
    m.desc_en = "Delegate one task to Codex using its native authentication and settings.";
    m.icon = "subagent";
    m.experimental = false;
    m.listed_by_default = false;
    m.on_demand_official = true;
    m.default_enabled = false;
    m.declared_components = {
        {"tool", "subagent_codex", "Delegate one standalone task to Codex app-server", true, true,
         "将单个独立任务委派给本机 Codex app-server 执行"},
    };
    m.config_schema = {
        {"model", "指定模型（可选）", "Model override (optional)",
         "留空则沿用本机 Codex 自身的默认模型设置。",
         "Leave empty to use your native Codex default model configuration.",
         ConfigFieldKind::String, "", 0, 0, {}},
        {"permission_mode", "非交互权限策略", "Permission mode",
         "控制被委派的 Codex app-server 线程权限与沙箱策略。",
         "Control non-interactive approval and sandbox behavior for Codex app-server threads.",
         ConfigFieldKind::Select, "never", 0, 0,
         {{"never", "静默执行且不询问 (never)"},
          {"approve-for-me", "自动审查模式 (approve-for-me)"},
          {"dangerously-bypass-approvals-and-sandbox", "跳过全部审批与沙箱 (dangerously-bypass-approvals-and-sandbox)"}},
         {{"never", "Never request approval (approvalPolicy=never)"},
          {"approve-for-me", "Auto-review in workspace-write sandbox (approvalPolicy=on-request, approvalsReviewer=auto_review, sandbox=workspace-write)"},
          {"dangerously-bypass-approvals-and-sandbox", "Bypass approvals and sandbox (approvalPolicy=never, sandbox=danger-full-access)"}}},
        {"env", "额外环境变量（可选）", "Extra environment variables (optional)",
         "每行一个 KEY=VALUE，在剥离敏感父进程环境变量后额外注入给子进程。",
         "One KEY=VALUE per line, overlaid onto the scrubbed child environment.",
         ConfigFieldKind::String, "", 0, 0, {}},
        {"dispose_grace_ms", "终止等待时长（毫秒）", "Termination grace period (ms)",
         "取消或超时终止子进程后的回收等待时长（默认 3000，范围 500–30000）。",
         "Wait time in milliseconds after terminating the child process on cancel or timeout (default 3000, range 500–30000).",
         ConfigFieldKind::Int, kDefaultDisposeGraceMs, kMinDisposeGraceMs, kMaxDisposeGraceMs, {}},
    };
    mgr.registerBuiltin(std::move(m),
                        []() { return std::make_unique<CliSubagentBuiltinPlugin>(CliProductKind::Codex); });
  }

  {
    PluginManifest m;
    m.id = "subagent-claude-code";
    m.package_name = "@deepseek-ai/dsh-subagent-claude-code";
    m.name_zh = "Claude Code 子智能体";
    m.name_en = "Claude Code subagent";
    m.desc_zh = "使用 Claude Code 原生认证和设置委派单个任务。";
    m.desc_en = "Delegate one task to Claude Code using its native authentication and settings.";
    m.icon = "subagent";
    m.experimental = false;
    m.listed_by_default = false;
    m.on_demand_official = true;
    m.default_enabled = false;
    m.declared_components = {
        {"tool", "subagent_claude_code", "Delegate one standalone task to Claude Code CLI", true, true,
         "将单个独立任务委派给本机 Claude Code CLI 执行"},
    };
    m.config_schema = {
        {"model", "指定模型（可选）", "Model override (optional)",
         "留空则沿用本机 Claude Code 自身的默认模型设置。",
         "Leave empty to use your native Claude Code default model configuration.",
         ConfigFieldKind::String, "", 0, 0, {}},
        {"permission_mode", "非交互权限策略", "Permission mode",
         "对应 Claude Code 原生 --permission-mode 参数。",
         "Maps to Claude Code's native --permission-mode setting.",
         ConfigFieldKind::Select, "dontAsk", 0, 0,
         {{"dontAsk", "拒绝未授权提示 (dontAsk)"},
          {"acceptEdits", "自动接受文件编辑 (acceptEdits)"},
          {"auto", "自动权限审查模式 (auto)"},
          {"plan", "只读规划模式 (plan)"},
          {"bypassPermissions", "跳过全部权限检查 (bypassPermissions)"}},
         {{"dontAsk", "Deny unapproved actions (dontAsk)"},
          {"acceptEdits", "Auto-accept file edits (acceptEdits)"},
          {"auto", "Automatic permission classifier (auto)"},
          {"plan", "Read-only plan mode (plan)"},
          {"bypassPermissions", "Bypass permission checks (bypassPermissions)"}}},
        {"env", "额外环境变量（可选）", "Extra environment variables (optional)",
         "每行一个 KEY=VALUE，在剥离敏感父进程环境变量后额外注入给子进程。",
         "One KEY=VALUE per line, overlaid onto the scrubbed child environment.",
         ConfigFieldKind::String, "", 0, 0, {}},
        {"dispose_grace_ms", "终止等待时长（毫秒）", "Termination grace period (ms)",
         "取消或超时终止子进程后的回收等待时长（默认 3000，范围 500–30000）。",
         "Wait time in milliseconds after terminating the child process on cancel or timeout (default 3000, range 500–30000).",
         ConfigFieldKind::Int, kDefaultDisposeGraceMs, kMinDisposeGraceMs, kMaxDisposeGraceMs, {}},
    };
    mgr.registerBuiltin(std::move(m),
                        []() { return std::make_unique<CliSubagentBuiltinPlugin>(CliProductKind::ClaudeCode); });
  }
}

}  // namespace dsh::plugin
