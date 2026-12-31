#include "exec/tools/tool_registrars.h"

#include "agent/preset_registry.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/runtime/job_manager.h"
#include "exec/runtime/persistent_shell.h"
#include "exec/runtime/sandbox_runner.h"
#include "exec/runtime/shell_probe.h"
#include "exec/tools/shell_args.h"
#include "exec/world/local_world.h"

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
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::exec {

namespace {
std::atomic<int64_t> g_shell_default_timeout_ms{120'000};
std::atomic<size_t> g_shell_max_output_bytes{64'000};
std::atomic<uint64_t> g_shell_spill_seq{1};
}  // namespace

void setShellRuntimeLimits(ShellRuntimeLimits limits) noexcept {
  g_shell_default_timeout_ms.store(std::max<int64_t>(1, limits.default_timeout_ms),
                                   std::memory_order_relaxed);
  g_shell_max_output_bytes.store(std::max<size_t>(1, limits.max_output_bytes),
                                 std::memory_order_relaxed);
}

ShellRuntimeLimits shellRuntimeLimits() noexcept {
  return {
      g_shell_default_timeout_ms.load(std::memory_order_relaxed),
      g_shell_max_output_bytes.load(std::memory_order_relaxed),
  };
}

}  // namespace dsh::exec

namespace dsh::exec::detail {

namespace {

// UTF-8 安全尾部截断：跳过切断点处的 UTF-8 续字节，保留命令末尾的关键报错与退出摘要
std::string utf8TailSafe(std::string_view src, size_t max_bytes) {
  if (src.size() <= max_bytes) return std::string(src);
  if (max_bytes == 0) return {};
  size_t start = src.size() - max_bytes;
  while (start < src.size() && (static_cast<unsigned char>(src[start]) & 0xC0u) == 0x80u) {
    ++start;
  }
  return std::string(src.substr(start));
}

struct CappedStream {
  std::string display_text;  // 带截断提示尾标（供文本结果展示）
  std::string text;          // 纯净截断后文本（供结构化 stdout.text / stderr.text）
  bool truncated = false;
  std::string spill_path;
};

// 单流输出超出上限时保留尾部并将完整输出转存至临时文件（落盘总量封顶 64 MiB）
CappedStream capStreamOutput(const std::string& text,
                             std::string_view stream_name,
                             size_t max_bytes,
                             const std::filesystem::path& dsh_home) {
  if (text.size() <= max_bytes) {
    return {text, text, false, {}};
  }
  constexpr size_t kMaxSpillBytes = 64u * 1024u * 1024u;
  std::string tail = utf8TailSafe(text, max_bytes);
  std::string display = tail;
  std::string spill_u8;
  std::error_code ec;
  std::filesystem::path dir = dsh_home.empty()
                                  ? (std::filesystem::temp_directory_path(ec) / "dsh-shell-output")
                                  : (dsh_home / "tmp" / "shell-output");
  std::filesystem::create_directories(dir, ec);
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const uint64_t seq = g_shell_spill_seq.fetch_add(1, std::memory_order_relaxed);
  const std::filesystem::path spill_path =
      dir / (std::string(stream_name) + "_" + std::to_string(now_ms) + "_" + std::to_string(seq) + ".log");
  std::ofstream ofs(spill_path, std::ios::binary | std::ios::trunc);
  if (ofs) {
    const bool spill_capped = text.size() > kMaxSpillBytes;
    size_t write_len = spill_capped ? kMaxSpillBytes : text.size();
    if (spill_capped) {
      // 在 UTF-8 码点边界回退，避免截断多字节字符
      while (write_len > 0 && (static_cast<unsigned char>(text[write_len]) & 0xC0u) == 0x80u) {
        --write_len;
      }
    }
    if (write_len > 0) {
      ofs.write(text.data(), static_cast<std::streamsize>(write_len));
    }
    if (spill_capped) {
      const std::string notice = "\n\n[spill file truncated at 64 MiB limit; " +
                                 std::to_string(text.size() - write_len) + " bytes omitted]\n";
      ofs.write(notice.data(), static_cast<std::streamsize>(notice.size()));
    }
    ofs.close();
    spill_u8 = utf::wideToUtf8(spill_path.wstring());
    if (spill_capped) {
      display += "\n[output truncated; spilled first 64 MiB (truncated) to: " + spill_u8 + "]";
    } else {
      display += "\n[output truncated; full output: " + spill_u8 + "]";
    }
  } else {
    display += "\n[output truncated]";
  }
  return {std::move(display), std::move(tail), true, std::move(spill_u8)};
}

nlohmann::json cappedStreamToJson(const CappedStream& s) {
  nlohmann::json obj = {
      {"text", s.text},
      {"truncated", s.truncated},
  };
  if (!s.spill_path.empty()) obj["spillPath"] = s.spill_path;
  return obj;
}

nlohmann::json shellStreamOutputSchema() {
  return {
      {"type", "object"},
      {"additionalProperties", false},
      {"properties", {
          {"text", {{"type", "string"}}},
          {"truncated", {{"type", "boolean"}}},
          {"spillPath", {{"type", "string"}}},
      }},
      {"required", nlohmann::json::array({"text", "truncated"})},
  };
}

nlohmann::json jobViewOutputSchema() {
  return {
      {"type", "object"},
      {"additionalProperties", false},
      {"properties", {
          {"id", {{"type", "string"}}},
          {"kind", {{"type", "string"}}},
          {"label", {{"type", "string"}}},
          {"status", {{"type", "string"},
                      {"enum", nlohmann::json::array({"running", "stopping", "completed", "killed", "failed"})}}},
          {"progress", {{"type", "string"}}},
          {"detail", {{"type", "string"}}},
          {"startedAt", {{"type", "integer"}}},
          {"finishedAt", {{"type", "integer"}}},
      }},
      {"required", nlohmann::json::array({"id", "kind", "label", "status", "startedAt"})},
  };
}

nlohmann::json jobViewToProgramJson(const JobView& j) {
  const char* status = j.isRunning() ? "running" : (j.wasCanceled() ? "killed" : (j.exit_code == 0 ? "completed" : "failed"));
  nlohmann::json obj = {
      {"id", j.job_id},
      {"kind", "shell"},
      {"label", j.description.empty() ? utf::truncateUtf8Safe(j.command, 72, "…") : j.description},
      {"status", status},
      {"startedAt", j.started_at_ms},
  };
  if (!j.isRunning()) {
    obj["detail"] = j.detail.empty() ? "exit code " + std::to_string(j.exit_code) : j.detail;
    if (j.finished_at_ms > 0) obj["finishedAt"] = j.finished_at_ms;
  } else if (!j.progress.empty()) {
    obj["progress"] = j.progress;
  }
  return obj;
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

// 清洗不可信的宿主 DSH_* 环境变量并注入标准运行时变量，保持用户命令退出码原样传递
std::string wrapCommandWithSanitizedEnv(std::string_view raw_cmd,
                                        bool is_remote,
                                        const agent::ToolExecutionContext& ctx) {
  const std::string dsh_home_utf8 = ctx.dsh_home.empty() ? std::string{} : utf::wideToUtf8(ctx.dsh_home.wstring());
  if (is_remote) {
    std::string pre =
        "for _dsh_k in $(env | sed -n 's/^\\(DSH_[A-Za-z0-9_]*\\)=.*/\\1/p'); do unset \"$_dsh_k\"; done\n"
        "export DSH_SHELL='1' DSH_SESSION_ID=" +
        posixSingleQuote(ctx.session_id) +
        " NO_COLOR='1' PAGER='cat' GIT_PAGER='cat'\n";
    pre.append(raw_cmd);
    return pre;
  }

  const auto& shell = detectHostShellRuntime();
  if (shell.kind == ShellKind::Pwsh7 || shell.kind == ShellKind::PowerShell5) {
    std::string pre =
        "Get-ChildItem Env:DSH_* -ErrorAction SilentlyContinue | Remove-Item -ErrorAction SilentlyContinue\n";
    if (!dsh_home_utf8.empty()) {
      pre += "$env:DSH_HOME = " + psSingleQuote(dsh_home_utf8) + "\n";
    }
    pre += "$env:DSH_SHELL = '1'\n"
           "$env:DSH_SESSION_ID = " +
           psSingleQuote(ctx.session_id) +
           "\n"
           "$env:NO_COLOR = '1'\n"
           "$env:PAGER = 'cat'\n"
           "$env:GIT_PAGER = 'cat'\n";
    pre.append(raw_cmd);
    return pre;
  }

#if defined(_WIN32)
  if (shell.kind == ShellKind::Cmd) {
    std::string pre;
    if (LPWCH env_block = GetEnvironmentStringsW()) {
      for (LPCWSTR p = env_block; *p != L'\0';) {
        const std::wstring entry(p);
        p += entry.size() + 1;
        const size_t eq = entry.find(L'=');
        if (eq == 0 || eq == std::wstring::npos) continue;
        const std::string name = utf::wideToUtf8(entry.substr(0, eq));
        if (name.size() >= 4 &&
            std::toupper(static_cast<unsigned char>(name[0])) == 'D' &&
            std::toupper(static_cast<unsigned char>(name[1])) == 'S' &&
            std::toupper(static_cast<unsigned char>(name[2])) == 'H' &&
            name[3] == '_') {
          pre += "set \"" + name + "=\"& ";
        }
      }
      FreeEnvironmentStringsW(env_block);
    }
    auto sanitizeCmdVal = [](std::string s) {
      s.erase(std::remove_if(s.begin(), s.end(), [](char c) { return c == '"' || c == '\r' || c == '\n'; }), s.end());
      return s;
    };
    if (!dsh_home_utf8.empty()) pre += "set \"DSH_HOME=" + sanitizeCmdVal(dsh_home_utf8) + "\"& ";
    pre += "set \"DSH_SHELL=1\"& set \"DSH_SESSION_ID=" + sanitizeCmdVal(ctx.session_id) +
           "\"& set \"NO_COLOR=1\"& set \"PAGER=cat\"& set \"GIT_PAGER=cat\"& ";
    pre.append(raw_cmd);
    return pre;
  }
#endif

  std::string pre =
      "for _dsh_k in $(env | sed -n 's/^\\(DSH_[A-Za-z0-9_]*\\)=.*/\\1/p'); do unset \"$_dsh_k\"; done\n";
  if (!dsh_home_utf8.empty()) {
    pre += "export DSH_HOME=" + posixSingleQuote(dsh_home_utf8) + "\n";
  }
  pre += "export DSH_SHELL='1' DSH_SESSION_ID=" + posixSingleQuote(ctx.session_id) +
         " NO_COLOR='1' PAGER='cat' GIT_PAGER='cat'\n";
  pre.append(raw_cmd);
  return pre;
}

std::string formatForegroundShellOutput(const std::string& out_txt,
                                        const std::string& err_txt,
                                        int exit_code) {
  std::string body;
  if (!out_txt.empty()) body = out_txt;
  if (!err_txt.empty()) {
    if (!body.empty() && body.back() != '\n') body.push_back('\n');
    body += "[stderr]\n" + err_txt;
  }
  if (body.empty()) body = "(no output)";
  if (exit_code != 0) {
    if (!body.empty() && body.back() != '\n') body.push_back('\n');
    body += "[exit code: " + std::to_string(exit_code) + "]";
  }
  return body;
}

const std::shared_ptr<agent::IExecutionWorld>& selectWorld(
    const agent::ToolExecutionContext& ctx,
    const std::shared_ptr<agent::IExecutionWorld>& fallback) {
  return ctx.world ? ctx.world : fallback;
}

// 判定当前预设是否为极简模式（含继承 base="minimal" 的自定义预设）
bool isMinimalPreset(std::string_view preset) {
  if (preset == "minimal") return true;
  if (preset.empty() || preset == "standard" || preset == "ptc" || preset == "cordis") return false;
  if (auto desc = agent::AgentPresetRegistry::shared().find(preset);
      desc.has_value() && !desc->isBroken()) {
    return desc->base_preset_id == "minimal";
  }
  return false;
}

// 构造极简模式专用的持久 Shell 工具 Schema（仅暴露 command 单参数）
llm::ToolSchema buildMinimalPersistentShellSchema(const ShellRuntimeInfo& info) {
  const bool is_pwsh = (info.kind == ShellKind::Pwsh7 || info.kind == ShellKind::PowerShell5);
  const std::string desc = is_pwsh
      ? "Run commands in a PowerShell shell\n"
        "* When invoking this tool, the contents of the \"command\" parameter does NOT need to be XML-escaped.\n"
        "* You don't have access to the internet via this tool.\n"
        "* State is persistent across command calls and discussions with the user.\n"
        "* Use native Windows paths (C:\\...) and $env:NAME variables; this is PowerShell, not bash.\n"
        "* Please avoid commands that may produce a very large amount of output.\n"
        "* Please run long lived commands in the background, e.g. 'Start-Job' or start a server with Start-Process."
      : "Run commands in a bash shell\n"
        "* When invoking this tool, the contents of the \"command\" parameter does NOT need to be XML-escaped.\n"
        "* Network access depends on the task environment. Prefer configured mirrors/proxies when they are available.\n"
        "* State is persistent across command calls and discussions with the user.\n"
        "* To inspect a particular line range of a file, e.g. lines 10-25, try 'sed -n 10,25p /path/to/the/file'.\n"
        "* Please avoid commands that may produce a very large amount of output.\n"
        "* Please run long lived commands in the background, e.g. 'sleep 10 &' or start a server in the background.";
  const std::string cmd_desc = is_pwsh
      ? "The PowerShell command to run. Relative path is preferred in the command."
      : "The bash command to run. Relative path is preferred in the command.";
  return {
      is_pwsh ? "pwsh" : "bash",
      desc,
      {{"type", "object"},
       {"properties", {{"command", {{"type", "string"}, {"description", cmd_desc}}}}},
       {"required", nlohmann::json::array({"command"})}},
  };
}

class BashTool final : public agent::ITool {
public:
  explicit BashTool(std::shared_ptr<agent::IExecutionWorld> w) : world_(std::move(w)) {}

  llm::ToolSchema schema() const override {
    const auto& info = detectHostShellRuntime();
    const bool is_pwsh = (info.kind == ShellKind::Pwsh7 || info.kind == ShellKind::PowerShell5);
    return {
        is_pwsh ? "pwsh" : "bash",
        buildShellToolDescription(info),
        {{"type", "object"},
         {"properties", {
             {"description", {{"type", "string"},
                             {"description", "Clear, concise description of what this command does in active voice, "
                                             "5-10 words (shown in the UI). Examples: \"ls\" → \"List files in current directory\"; "
                                             "\"git status\" → \"Show working tree status\"; "
                                             "\"npm install\" → \"Install package dependencies\". "
                                             "Provide `description` before `command` in the arguments."}}},
             {"command", {{"type", "string"}, {"description", "Command or script to execute."}}},
             {"workdir", {{"type", "string"}, {"description", "Optional working directory (alias: `cwd`)."}}},
             {"cwd", {{"type", "string"}, {"description", "Optional working directory inside the workspace."}}},
             {"timeoutMs", {{"type", "number"},
                            {"description", "Optional foreground wait timeout in milliseconds (positive number; uses configured shell default when omitted)."}}},
             {"timeout", {{"type", "number"}, {"description", "Alias for `timeoutMs` in milliseconds."}}},
             {"sandbox_permissions",
              {{"type", "string"},
               {"enum", nlohmann::json::array({"workspace-write", "danger-full-access", "use_default", "require_escalated"})},
               {"description", "Sandbox permission scope (`workspace-write` or `danger-full-access`)."}}},
             {"justification", {{"type", "string"},
                                {"description", "Reason shown to the user when widening `sandbox_permissions`."}}},
             {"run_in_background", {{"type", "boolean"}, {"description", "Start immediately in background and return job_id."}}},
         }},
         {"required", nlohmann::json::array({"description", "command"})}},
    };
  }

  llm::ToolSchema schemaFor(const agent::ToolActivationContext& ctx) const override {
    if (isMinimalPreset(ctx.preset)) {
      return buildMinimalPersistentShellSchema(detectHostShellRuntime());
    }
    return schema();
  }

  nlohmann::json outputSchema() const override {
    nlohmann::json bg_arm = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"kind", {{"const", "background"}}},
            {"jobId", {{"type", "string"}}},
            {"cwd", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"kind", "jobId", "cwd"})},
    };
    nlohmann::json promoted_arm = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"kind", {{"const", "promoted"}}},
            {"cwd", {{"type", "string"}}},
            {"jobId", {{"type", "string"}}},
            {"timeoutMs", {{"type", "integer"}}},
            {"output", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"kind", "cwd", "jobId", "timeoutMs", "output"})},
    };
    nlohmann::json fg_arm = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"kind", {{"const", "foreground"}}},
            {"cwd", {{"type", "string"}}},
            {"exitCode", {{"type", nlohmann::json::array({"integer", "null"})}}},
            {"signal", {{"type", nlohmann::json::array({"string", "null"})}}},
            {"timedOut", {{"type", "boolean"}}},
            {"aborted", {{"type", "boolean"}}},
            {"stopped", {{"type", "string"}}},
            {"timeoutMs", {{"type", "integer"}}},
            {"stdout", shellStreamOutputSchema()},
            {"stderr", shellStreamOutputSchema()},
        }},
        {"required", nlohmann::json::array({"kind", "cwd", "exitCode", "signal", "timedOut", "aborted", "timeoutMs", "stdout", "stderr"})},
    };
    return {{"oneOf", nlohmann::json::array({std::move(bg_arm), std::move(promoted_arm), std::move(fg_arm)})}};
  }

  bool isMutating() const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override { return shellRuntimeLimits().default_timeout_ms + 15'000; }
  int64_t defaultTimeoutMs(const agent::ToolActivationContext& act) const noexcept override {
    const int64_t base = isMinimalPreset(act.preset) ? 300'000 : shellRuntimeLimits().default_timeout_ms;
    return base + 15'000;
  }
  std::string promptGuidance() const override { return buildShellPromptGuidance(detectHostShellRuntime()); }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    agent::ToolPresentation p;
    p.kind = "terminal";
    p.title = detectHostShellRuntime().display_name;
    // 仅作未知工具兜底路径的防异常读取，不承担内置 Shell 卡参数校验
    const auto str = [&](const char* key) -> std::string {
      if (!args.is_object()) return {};
      const auto it = args.find(key);
      return (it != args.end() && it->is_string()) ? it->get<std::string>() : std::string{};
    };
    const std::string desc = str("description");
    const std::string cmd = str("command");
    p.subtitle = utf::truncateUtf8Safe(desc.empty() ? cmd : desc, 96, "…");
    return p;
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const auto& w = selectWorld(ctx, world_);
    if (!w) return {"Execution world unavailable", true};

    // 与展示侧共用同一纯谓词校验基础字段；仅执行侧追加提权字段配对校验
    const dsh::shell::ParsedShellArgs parsed = dsh::shell::parseShellArgs(args);
    if (!parsed.ok) return {parsed.error, true};
    const std::string escalation_error = dsh::shell::validateEscalationArgs(args);
    if (!escalation_error.empty()) return {escalation_error, true};
    bool promote_on_timeout = true;
    if (const auto it = args.find("promote_on_timeout"); it != args.end()) {
      if (!it->is_boolean()) return {"Invalid 'promote_on_timeout' argument: expected a boolean", true};
      promote_on_timeout = it->get<bool>();
    }
    const std::string raw_command = parsed.command;

    const auto limits = shellRuntimeLimits();
    const bool minimal_mode = isMinimalPreset(ctx.preset);
    const int64_t preset_default_timeout = minimal_mode ? 300'000 : limits.default_timeout_ms;

    const std::string sp = args.contains("sandbox_permissions")
                               ? args["sandbox_permissions"].get<std::string>() : std::string{"use_default"};
    const bool want_full_access = (sp == "danger-full-access" || sp == "require_escalated");

    agent::ProcessRequest req;
    req.command = wrapCommandWithSanitizedEnv(raw_command, w->isRemote(), ctx);
    req.cwd = parsed.workdir.value_or(std::string{});
    req.timeout_ms = parsed.timeout_ms.value_or(preset_default_timeout);

    const std::string desc = parsed.description.value_or(std::string{});
    const bool run_bg = parsed.run_in_background;
    const bool has_explicit_cwd = !req.cwd.empty();
    const auto host_shell_kind = detectHostShellRuntime().kind;
    const std::string job_kind = (host_shell_kind == ShellKind::Pwsh7 || host_shell_kind == ShellKind::PowerShell5)
                                     ? "pwsh" : "bash";

    if (has_explicit_cwd) {
      if (!w->isRemote() && want_full_access) {
        std::error_code ec;
        std::filesystem::path raw_p(utf::utf8ToWide(req.cwd));
        if (raw_p.is_relative()) {
          raw_p = std::filesystem::path(utf::utf8ToWide(w->workspaceRoot())) / raw_p;
        }
        const auto canon = std::filesystem::weakly_canonical(raw_p, ec);
        if (ec || !std::filesystem::is_directory(canon, ec)) {
          return {"Invalid working directory: " + req.cwd, true};
        }
        req.cwd = utf::wideToUtf8(canon.wstring());
      } else {
        auto cwd_check = w->resolveWorldPath(req.cwd, false);
        if (!cwd_check) return {cwd_check.error().message, true};
        req.cwd = cwd_check.value();
      }
    }
    const std::string effective_cwd = req.cwd.empty() ? w->workspaceRoot() : req.cwd;

    // minimal 预设前台执行默认复用会话绑定的本地 ConPTY/PTY 持久 Shell；直接下发原始命令以保留跨调用环境变量与工作目录状态
    if (!w->isRemote() && !want_full_access && minimal_mode && !run_bg && !ctx.session_id.empty()) {
      // 持久 Shell 与一次性受限进程共享同一沙箱边界：传递当前世界的 linked worktree 可写目录与只读子路径。
      std::vector<std::string> extra_writable_dirs;
      std::vector<std::string> extra_readonly_subpaths;
      if (const auto* local = dynamic_cast<const LocalWorld*>(w.get())) {
        extra_writable_dirs = local->sandboxExtraWritableDirs();
        extra_readonly_subpaths = local->sandboxExtraReadonlySubpaths();
      }
      auto tid = PersistentShellManager::shared().ensureDefaultForSession(
          ctx.session_id, effective_cwd, w->sandboxMode(), w->workspaceRoot(),
          extra_writable_dirs, extra_readonly_subpaths);
      if (tid) {
        bool cwd_matches = !has_explicit_cwd;
        if (has_explicit_cwd) {
          for (const auto& s : PersistentShellManager::shared().listSessions(ctx.session_id)) {
            if (s.id == tid.value()) {
              std::error_code ec;
              cwd_matches = std::filesystem::equivalent(
                  std::filesystem::path(utf::utf8ToWide(s.cwd)),
                  std::filesystem::path(utf::utf8ToWide(req.cwd)), ec) && !ec;
              break;
            }
          }
        }
        if (cwd_matches) {
          auto pty_res = PersistentShellManager::shared().execCommand(
              tid.value(), raw_command, req.timeout_ms, ctx.stop);
          if (pty_res) {
            if (pty_res.value().timed_out) {
              const CappedStream capped =
                  capStreamOutput(pty_res.value().output, "stdout", limits.max_output_bytes, ctx.dsh_home);
              return {"Command timed out after " + std::to_string(req.timeout_ms) + " ms.\n" + capped.display_text,
                      true,
                      nlohmann::json{{"kind", "persistent"}, {"timedOut", true}, {"cwd", pty_res.value().cwd}}};
            }
            const CappedStream capped =
                capStreamOutput(pty_res.value().output, "stdout", limits.max_output_bytes, ctx.dsh_home);
            const std::string out_body = formatForegroundShellOutput(capped.display_text, {}, pty_res.value().exit_code);
            agent::ToolResult tr{
                out_body,
                false,
                nlohmann::json{{"kind", "persistent"},
                               {"exitCode", pty_res.value().exit_code},
                               {"cwd", pty_res.value().cwd}},
            };
            if (ctx.for_program) {
              tr.program_value = nlohmann::json{
                  {"kind", "foreground"},
                  {"cwd", pty_res.value().cwd},
                  {"exitCode", pty_res.value().exit_code},
                  {"signal", nullptr},
                  {"timedOut", false},
                  {"aborted", false},
                  {"timeoutMs", req.timeout_ms},
                  {"stdout", cappedStreamToJson(capped)},
                  {"stderr", {{"text", ""}, {"truncated", false}}},
              };
            }
            return tr;
          }
        }
      }
    }

    std::shared_ptr<agent::IExecutionWorld> exec_world = LocalWorld::resolveEscalated(w, sp);

    if (ctx.stop.stop_requested()) {
      return {"Command cancelled.", true, nlohmann::json{{"kind", "cancelled"}, {"cwd", effective_cwd}}};
    }

    auto spawned = exec_world->spawnProcess(req, ctx.stop);
    if (!spawned) return {spawned.error().message, true};
    auto proc = spawned.value();

    if (run_bg) {
      const std::string job_id = BackgroundJobManager::shared().adoptProcess(
          ctx.session_id, raw_command, desc, effective_cwd, proc, 0, 0, job_kind);
      if (ctx.emit_session_event) {
        const std::string label = desc.empty() ? utf::truncateUtf8Safe(raw_command, 80, "…") : desc;
        nlohmann::json ev = {
            {"jobId", job_id},
            {"owner", ctx.session_id},
            {"kind", "shell"},
            {"label", label.empty() ? job_id : label},
            {"startedAt", nowEpochMs()},
        };
        if (!ctx.call_id.empty()) {
          ev["toolCall"] = {{"callId", ctx.call_id}, {"rootCallId", ctx.call_id}};
        }
        ctx.emit_session_event("job/registered", std::move(ev));
      }
      agent::ToolResult tr{
          "Started background job `" + job_id + "` in " + effective_cwd +
              ".\nUse `job_output` to read incremental output or wait, and `job_kill` to terminate.",
          false,
          nlohmann::json{{"kind", "background"}, {"jobId", job_id}, {"cwd", effective_cwd}},
      };
      if (ctx.for_program) {
        tr.program_value = nlohmann::json{
            {"kind", "background"},
            {"jobId", job_id},
            {"cwd", effective_cwd},
        };
      }
      return tr;
    }

    // 嵌套在 run_code 中且允许超时晋升时，在父级硬截止前预留晋升余量，避免被外层看门狗撞车误杀
    int64_t fg_wait_ms = req.timeout_ms;
    if (ctx.for_program && promote_on_timeout && ctx.parent.has_value() && ctx.parent->deadline.has_value()) {
      const int64_t remain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    *ctx.parent->deadline - std::chrono::steady_clock::now())
                                    .count();
      if (remain_ms > 0) {
        const int64_t margin_ms = std::min<int64_t>(5'000, std::max<int64_t>(100, remain_ms / 5));
        const int64_t budget_wait = std::clamp<int64_t>(remain_ms - margin_ms, 50, remain_ms);
        fg_wait_ms = std::min(fg_wait_ms, budget_wait);
      }
    }

    const bool exited = proc->waitForExit(fg_wait_ms, ctx.stop);
    if (!exited) {
      if (ctx.stop.stop_requested()) {
        proc->terminateTree();
        (void)proc->waitForExit(2000, {});
        const CappedStream out_cap =
            capStreamOutput(proc->stdoutBuffer().readAll(), "stdout", limits.max_output_bytes, ctx.dsh_home);
        return {"Command cancelled.\n" + out_cap.display_text, true,
                nlohmann::json{{"kind", "cancelled"}, {"cwd", effective_cwd}}};
      }
      if (promote_on_timeout) {
        uint64_t out_cur = 0;
        uint64_t err_cur = 0;
        const CappedStream out_so_far =
            capStreamOutput(proc->stdoutBuffer().readDelta(out_cur), "stdout", limits.max_output_bytes, ctx.dsh_home);
        const CappedStream err_so_far =
            capStreamOutput(proc->stderrBuffer().readDelta(err_cur), "stderr", limits.max_output_bytes, ctx.dsh_home);
        const std::string job_id = BackgroundJobManager::shared().adoptProcess(
            ctx.session_id, raw_command, desc, effective_cwd, proc, out_cur, err_cur, job_kind);
        if (ctx.emit_session_event) {
          const std::string label = desc.empty() ? utf::truncateUtf8Safe(raw_command, 80, "…") : desc;
          nlohmann::json ev = {
              {"jobId", job_id},
              {"owner", ctx.session_id},
              {"kind", "shell"},
              {"label", label.empty() ? job_id : label},
              {"startedAt", nowEpochMs()},
          };
          if (!ctx.call_id.empty()) {
            ev["toolCall"] = {{"callId", ctx.call_id}, {"rootCallId", ctx.call_id}};
          }
          ctx.emit_session_event("job/registered", std::move(ev));
        }
        std::string partial_output;
        if (!out_so_far.display_text.empty()) partial_output = out_so_far.display_text;
        if (!err_so_far.display_text.empty()) {
          if (!partial_output.empty() && partial_output.back() != '\n') partial_output.push_back('\n');
          partial_output += "[stderr]\n" + err_so_far.display_text;
        }
        std::ostringstream ss;
        ss << "Command exceeded foreground timeout (" << fg_wait_ms
           << " ms) and continues running in background as `" << job_id << "`.\n";
        if (!partial_output.empty()) ss << partial_output << "\n";
        ss << "Call `job_output` with `job_id: \"" << job_id << "\"` to inspect further progress or wait.";
        agent::ToolResult tr{
            ss.str(),
            false,
            nlohmann::json{{"kind", "promoted"}, {"jobId", job_id}, {"cwd", effective_cwd}},
        };
        if (ctx.for_program) {
          tr.program_value = nlohmann::json{
              {"kind", "promoted"},
              {"cwd", effective_cwd},
              {"jobId", job_id},
              {"timeoutMs", fg_wait_ms},
              {"output", partial_output},
          };
        }
        return tr;
      }

      proc->terminateTree();
      (void)proc->waitForExit(2000, {});
      std::ostringstream ss;
      ss << "Command timed out after " << req.timeout_ms << " ms.\n";
      const CappedStream out_cap =
          capStreamOutput(proc->stdoutBuffer().readAll(), "stdout", limits.max_output_bytes, ctx.dsh_home);
      const CappedStream err_cap =
          capStreamOutput(proc->stderrBuffer().readAll(), "stderr", limits.max_output_bytes, ctx.dsh_home);
      if (!out_cap.display_text.empty()) ss << out_cap.display_text << "\n";
      if (!err_cap.display_text.empty()) ss << "[stderr]\n" << err_cap.display_text << "\n";
      return {ss.str(), true, nlohmann::json{{"exitCode", proc->exitCode()}, {"timedOut", true}, {"cwd", effective_cwd}}};
    }

    const int code = proc->exitCode();
    const CappedStream out_cap =
        capStreamOutput(proc->stdoutBuffer().readAll(), "stdout", limits.max_output_bytes, ctx.dsh_home);
    const CappedStream err_cap =
        capStreamOutput(proc->stderrBuffer().readAll(), "stderr", limits.max_output_bytes, ctx.dsh_home);

    agent::ToolResult tr{
        formatForegroundShellOutput(out_cap.display_text, err_cap.display_text, code),
        false,
        nlohmann::json{{"kind", "foreground"}, {"exitCode", code}, {"cwd", effective_cwd}},
    };
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"kind", "foreground"},
          {"cwd", effective_cwd},
          {"exitCode", code},
          {"signal", nullptr},
          {"timedOut", false},
          {"aborted", false},
          {"timeoutMs", req.timeout_ms},
          {"stdout", cappedStreamToJson(out_cap)},
          {"stderr", cappedStreamToJson(err_cap)},
      };
    }
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> world_;
};

class JobOutputTool final : public agent::ITool {
public:
  llm::ToolSchema schema() const override {
    return {
        "job_output",
        "Read incremental output from a background shell job, optionally blocking up to timeout ms for exit.",
        {{"type", "object"},
         {"properties", {
             {"job_id", {{"type", "string"}, {"description", "Target background job ID (e.g. `job_1`)."}}},
             {"block", {{"type", "boolean"}, {"description", "Block until job completion or timeout (default false)."}}},
             {"timeout", {{"type", "integer"}, {"description", "Maximum wait time in ms when block=true (default 30000)."}}},
             {"from_start", {{"type", "boolean"}, {"description", "Read buffered output from beginning instead of incremental delta."}}},
         }},
         {"required", nlohmann::json::array({"job_id"})}},
    };
  }

  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"text", {{"type", "string"}}},
            {"job", jobViewOutputSchema()},
        }},
        {"required", nlohmann::json::array({"text", "job"})},
    };
  }

  std::string promptGuidance() const override {
    return "Track every background job id you start. You are notified in-session when a job finishes — do not "
           "busy-poll or sleep on one; keep working on independent steps and do not duplicate a running job's work. "
           "Before giving a final answer, collect every still-relevant job with job_output (set block: true only when "
           "you are genuinely blocked on it), and job_kill jobs that stopped mattering.";
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"terminal", "读取后台作业", args.value("job_id", std::string{}), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string jid = args.value("job_id", std::string{});
    const bool wait = args.value("block", args.value("wait", false));
    const int64_t timeout_ms =
        std::clamp<int64_t>(args.value("timeout", args.value("timeout_ms", int64_t{30'000})), 50, 300'000);
    const bool from_start = args.value("from_start", false);

    std::stop_source wait_stop_src;
    std::stop_callback turn_cb(ctx.stop, [&wait_stop_src]() { wait_stop_src.request_stop(); });
    std::stop_callback steer_cb(ctx.steer_stop, [&wait_stop_src]() { wait_stop_src.request_stop(); });
    const auto effective_stop = wait ? wait_stop_src.get_token() : ctx.stop;

    auto res = BackgroundJobManager::shared().readOutput(
        jid, wait, timeout_ms, from_start, effective_stop, ctx.session_id);
    if (!res) return {res.error().message, true};

    const auto& chunk = res.value();
    const bool steered_early =
        wait && chunk.view.isRunning() && ctx.steer_stop.stop_requested() && !ctx.stop.stop_requested();
    if (!chunk.view.isRunning() && ctx.emit_session_event) {
      const std::string label = chunk.view.description.empty()
                                    ? utf::truncateUtf8Safe(chunk.view.command, 80, "…")
                                    : chunk.view.description;
      const int64_t now_ms = nowEpochMs();
      const std::string status = chunk.view.wasCanceled() ? "killed" : "completed";
      nlohmann::json ev = {
          {"jobId", jid},
          {"owner", chunk.view.session_id.empty() ? ctx.session_id : chunk.view.session_id},
          {"kind", "shell"},
          {"label", label.empty() ? jid : label},
          {"startedAt", chunk.view.started_at_ms > 0 ? chunk.view.started_at_ms : now_ms},
          {"finishedAt", chunk.view.finished_at_ms > 0 ? chunk.view.finished_at_ms : now_ms},
          {"status", status},
          {"cause", chunk.view.wasCanceled() ? "kill" : "producer"},
          {"producerReported", true},
          {"detail", chunk.view.detail.empty() ? "exit code: " + std::to_string(chunk.view.exit_code) : chunk.view.detail},
      };
      ctx.emit_session_event("job/settled", std::move(ev));
    }

    std::ostringstream ss;
    ss << "job_id=" << chunk.view.job_id << " status="
       << (chunk.view.isRunning() ? "running" : (chunk.view.wasCanceled() ? "killed" : "exited"));
    if (!chunk.view.isRunning()) ss << " exit_code=" << chunk.view.exit_code;
    if (steered_early) ss << " (user steered; paused wait early)";
    else if (chunk.timed_out_waiting) ss << " (still running after wait window)";
    ss << "\n";
    const size_t max_bytes = shellRuntimeLimits().max_output_bytes;
    const CappedStream out_delta = capStreamOutput(chunk.stdout_delta, "stdout", max_bytes, ctx.dsh_home);
    const CappedStream err_delta = capStreamOutput(chunk.stderr_delta, "stderr", max_bytes, ctx.dsh_home);
    std::string body_text;
    if (!out_delta.display_text.empty()) {
      ss << out_delta.display_text << "\n";
      body_text = out_delta.display_text;
    }
    if (!err_delta.display_text.empty()) {
      ss << "[stderr]\n" << err_delta.display_text << "\n";
      if (!body_text.empty() && body_text.back() != '\n') body_text.push_back('\n');
      body_text += "[stderr]\n" + err_delta.display_text;
    }
    if (out_delta.display_text.empty() && err_delta.display_text.empty()) ss << "(no new output)\n";

    nlohmann::json meta = {
        {"jobId", chunk.view.job_id},
        {"running", chunk.view.isRunning()},
        {"exitCode", chunk.view.exit_code},
    };
    if (steered_early) meta["steered"] = true;
    agent::ToolResult tr{ss.str(), false, std::move(meta)};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"text", std::move(body_text)},
          {"job", jobViewToProgramJson(chunk.view)},
      };
    }
    return tr;
  }
};

class JobListTool final : public agent::ITool {
public:
  llm::ToolSchema schema() const override {
    return {
        "job_list",
        "List all background shell jobs associated with the current session.",
        {{"type", "object"}, {"properties", nlohmann::json::object()}},
    };
  }

  nlohmann::json outputSchema() const override {
    return {
        {"type", "array"},
        {"items", jobViewOutputSchema()},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json&, std::string_view) const override {
    return {"terminal", "查看后台作业列表", {}, {}};
  }

  agent::ToolResult execute(const nlohmann::json&, const agent::ToolExecutionContext& ctx) override {
    const auto jobs = BackgroundJobManager::shared().listJobs(ctx.session_id);
    if (jobs.empty()) {
      agent::ToolResult tr{"(no background jobs in this session)", false};
      if (ctx.for_program) tr.program_value = nlohmann::json::array();
      return tr;
    }
    std::ostringstream ss;
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& j : jobs) {
        ss << "- " << j.job_id << " [" << (j.isRunning() ? "running" : (j.wasCanceled() ? "killed" : "exited")) << "]";
        if (!j.isRunning()) ss << " (exit=" << j.exit_code << ")";
      ss << ": " << (j.description.empty() ? utf::truncateUtf8Safe(j.command, 72, "…") : j.description) << "\n";
      if (ctx.for_program) arr.push_back(jobViewToProgramJson(j));
    }
    agent::ToolResult tr{ss.str(), false, nlohmann::json{{"count", jobs.size()}}};
    if (ctx.for_program) tr.program_value = std::move(arr);
    return tr;
  }
};

class JobKillTool final : public agent::ITool {
public:
  llm::ToolSchema schema() const override {
    return {
        "job_kill",
        "Terminate a running background job and its entire child process tree.",
        {{"type", "object"},
         {"properties", {
             {"job_id", {{"type", "string"}, {"description", "Background job ID to terminate."}}},
             {"reason", {{"type", "string"}, {"description", "Optional reason for terminating the job."}}},
         }},
         {"required", nlohmann::json::array({"job_id"})}},
    };
  }

  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"outcome", {{"type", "string"},
                         {"enum", nlohmann::json::array({"cancellation-requested", "already-finished"})}}},
            {"job", jobViewOutputSchema()},
        }},
        {"required", nlohmann::json::array({"outcome", "job"})},
    };
  }

  bool isMutating() const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"terminal", "终止后台作业", args.value("job_id", std::string{}), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string jid = args.value("job_id", std::string{});
    const std::string reason = args.value("reason", std::string{});
    bool was_running = false;
    auto res = BackgroundJobManager::shared().killJob(jid, ctx.session_id, &was_running, reason);
    if (!res) return {res.error().message, true};
    if (was_running && ctx.emit_session_event) {
      const auto& view = res.value();
      const std::string label = view.description.empty()
                                    ? utf::truncateUtf8Safe(view.command, 80, "…")
                                    : view.description;
      const int64_t now_ms = nowEpochMs();
      nlohmann::json ev = {
          {"jobId", jid},
          {"owner", view.session_id.empty() ? ctx.session_id : view.session_id},
          {"kind", "shell"},
          {"label", label.empty() ? jid : label},
          {"startedAt", view.started_at_ms > 0 ? view.started_at_ms : now_ms},
          {"finishedAt", view.finished_at_ms > 0 ? view.finished_at_ms : now_ms},
          {"status", "killed"},
          {"cause", "kill"},
          {"producerReported", true},
      };
      if (!reason.empty()) ev["detail"] = reason;
      ctx.emit_session_event("job/settled", std::move(ev));
    }
    std::string msg = was_running ? ("Terminated background job `" + jid + "`")
                                  : ("Background job `" + jid + "` had already finished");
    if (was_running && !reason.empty()) msg += " (" + reason + ")";
    msg += ".";
    agent::ToolResult tr{std::move(msg), false, nlohmann::json{{"jobId", jid}, {"killed", was_running}}};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"outcome", was_running ? "cancellation-requested" : "already-finished"},
          {"job", jobViewToProgramJson(res.value())},
      };
    }
    return tr;
  }
};

}  // namespace

void registerShellAndJobTools(agent::ToolRegistry& registry,
                              std::shared_ptr<agent::IExecutionWorld> default_world) {
  registry.registerTool(std::make_shared<BashTool>(std::move(default_world)));
  registry.registerTool(std::make_shared<JobOutputTool>());
  registry.registerTool(std::make_shared<JobListTool>());
  registry.registerTool(std::make_shared<JobKillTool>());
}

}  // namespace dsh::exec::detail
