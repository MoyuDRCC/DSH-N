#include "plugin/builtins/builtin_registrars.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/runtime/job_manager.h"
#include "exec/runtime/shell_probe.h"
#include "exec/tools/builtin_tools.h"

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
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace dsh::plugin {

namespace {

enum class CliProductKind : uint8_t {
  Codex,
  ClaudeCode,
};

struct CliSubagentConfig {
  std::string model;
  std::string permission_mode;
};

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
  c.model = j.value("model", std::string{});
  const std::string def_mode = (kind == CliProductKind::Codex) ? "never" : "dontAsk";
  c.permission_mode = j.value("permission_mode", def_mode);
  if (!isValidCliPermissionMode(kind, c.permission_mode)) {
    c.permission_mode = def_mode;
  }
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

// 构造清除全部不可信 DSH_* 环境变量后的产品 CLI 调用脚本
std::string buildCliInvocationCommand(CliProductKind kind,
                                      const CliSubagentConfig& cfg,
                                      std::string_view prompt,
                                      bool is_remote,
                                      std::optional<std::filesystem::path>& out_temp_prompt_file,
                                      const std::filesystem::path& dsh_home) {
  auto buildCodexFlags = [&](auto quoteFn) -> std::string {
    std::string flags = "exec --color never";
    if (cfg.permission_mode == "dangerously-bypass-approvals-and-sandbox") {
      flags += " --dangerously-bypass-approvals-and-sandbox";
    } else if (cfg.permission_mode == "approve-for-me") {
      flags += " --full-auto";
    } else {
      flags += " -a never -s workspace-write";
    }
    if (!cfg.model.empty()) {
      flags += " -m " + quoteFn(cfg.model);
    }
    return flags;
  };

  auto buildClaudeFlags = [&](auto quoteFn) -> std::string {
    std::string flags = "-p --output-format text --permission-mode " + quoteFn(cfg.permission_mode);
    if (!cfg.model.empty()) {
      flags += " --model " + quoteFn(cfg.model);
    }
    return flags;
  };

  if (!is_remote) {
    const auto& shell = exec::detectHostShellRuntime();
    if (shell.kind == exec::ShellKind::Pwsh7 || shell.kind == exec::ShellKind::PowerShell5) {
      std::string cmd =
          "Get-ChildItem Env:DSH_* -ErrorAction SilentlyContinue | Remove-Item -ErrorAction SilentlyContinue\n"
          "$env:NO_COLOR = '1'\n";
      if (kind == CliProductKind::Codex) {
        cmd += "& codex " + buildCodexFlags(psSingleQuote) + " " + psSingleQuote(prompt);
      } else {
        cmd += "& claude " + buildClaudeFlags(psSingleQuote) + " " + psSingleQuote(prompt);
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
      static std::atomic<uint64_t> s_seq{1};
      std::error_code ec;
      const auto dir = dsh_home.empty()
                           ? (std::filesystem::temp_directory_path(ec) / "dsh-cli-subagent")
                           : (dsh_home / "tmp" / "cli-subagent");
      std::filesystem::create_directories(dir, ec);
      const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count();
      const auto pfile = dir / ("prompt_" + std::to_string(now_ms) + "_" +
                                std::to_string(s_seq.fetch_add(1, std::memory_order_relaxed)) + ".txt");
      {
        std::ofstream ofs(pfile, std::ios::binary | std::ios::trunc);
        ofs.write(prompt.data(), static_cast<std::streamsize>(prompt.size()));
      }
      out_temp_prompt_file = pfile;
      auto cmdQuote = [](std::string_view s) {
        std::string q = "\"";
        for (char c : s) {
          if (c != '"' && c != '\r' && c != '\n') q.push_back(c);
        }
        q.push_back('"');
        return q;
      };
      const std::string p_utf8 = utf::wideToUtf8(pfile.wstring());
      const std::string cli_cmd = (kind == CliProductKind::Codex)
                                      ? ("codex " + buildCodexFlags(cmdQuote) + " -")
                                      : ("claude " + buildClaudeFlags(cmdQuote));
      pre += "set \"NO_COLOR=1\"& cmd /d /v:on /c \"(type " + cmdQuote(p_utf8) + " | " + cli_cmd +
             ") & set _ec=!ERRORLEVEL! & del /f /q " + cmdQuote(p_utf8) + " >nul 2>nul & exit /b !_ec!\"";
      return pre;
    }
#endif
  }

  std::string cmd =
      "for _dsh_k in $(env | sed -n 's/^\\(DSH_[A-Za-z0-9_]*\\)=.*/\\1/p'); do unset \"$_dsh_k\"; done\n"
      "export NO_COLOR='1'\n";
  if (kind == CliProductKind::Codex) {
    cmd += "codex " + buildCodexFlags(posixSingleQuote) + " " + posixSingleQuote(prompt);
  } else {
    cmd += "claude " + buildClaudeFlags(posixSingleQuote) + " " + posixSingleQuote(prompt);
  }
  return cmd;
}

// 外部产品单任务委派工具（Codex / Claude Code）
class CliProductSubagentTool final : public agent::ITool {
public:
  CliProductSubagentTool(CliProductKind kind,
                         std::shared_ptr<SharedCliSubagentConfig> cfg,
                         std::shared_ptr<exec::WorldRegistry> worlds)
      : kind_(kind), cfg_(std::move(cfg)), worlds_(std::move(worlds)) {}

  llm::ToolSchema schema() const override {
    const bool is_codex = (kind_ == CliProductKind::Codex);
    nlohmann::json perm_enum =
        is_codex
            ? nlohmann::json::array({"never", "approve-for-me", "dangerously-bypass-approvals-and-sandbox"})
            : nlohmann::json::array({"dontAsk", "acceptEdits", "auto", "plan", "bypassPermissions"});
    return {
        is_codex ? "subagent_codex" : "subagent_claude_code",
        is_codex
            ? "Delegate one self-contained task to Codex CLI (`codex exec`) using its native authentication and settings."
            : "Delegate one self-contained task to Claude Code CLI (`claude -p`) using its native authentication and settings.",
        {{"type", "object"},
         {"properties", {
             {"description", {{"type", "string"}, {"description", "Short (3-5 word) summary of the delegated task."}}},
             {"prompt", {{"type", "string"}, {"description", "Complete, standalone task instructions (no parent conversation history is inherited)."}}},
             {"cwd", {{"type", "string"}, {"description", "Optional working directory inside the workspace."}}},
             {"permission_mode", {{"type", "string"}, {"enum", std::move(perm_enum)}, {"description", "Optional non-interactive permission mode override."}}},
             {"run_in_background", {{"type", "boolean"}, {"description", "Run asynchronously as a background job and return job_id."}}},
         }},
         {"required", nlohmann::json::array({"description", "prompt"})}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  int64_t defaultTimeoutMs() const noexcept override { return 600'000; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    const std::string label = (kind_ == CliProductKind::Codex) ? "Codex 子智能体" : "Claude Code 子智能体";
    const std::string desc = args.value("description", args.value("prompt", std::string{}));
    return {"generic", label, utf::truncateUtf8Safe(desc, 80, "…"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string prompt = args.value("prompt", std::string{});
    if (prompt.empty()) return {"Missing required 'prompt' argument", true};
    const std::string desc = args.value("description", std::string{
                                                          kind_ == CliProductKind::Codex ? "Codex task" : "Claude Code task"});

    std::shared_ptr<agent::IExecutionWorld> w = ctx.world;
    if (!w && worlds_ && !ctx.workspace_root.empty()) {
      w = worlds_->resolve(ctx.session_id, ctx.workspace_root);
    }
    if (!w) return {"Execution world is unavailable", true};

    std::string resolved_cwd;
    const std::string raw_cwd = args.value("cwd", std::string{});
    if (!raw_cwd.empty()) {
      auto checked = w->resolveWorldPath(raw_cwd, false);
      if (!checked) return {checked.error().message, true};
      resolved_cwd = checked.value();
    }
    const std::string effective_cwd = resolved_cwd.empty() ? w->workspaceRoot() : resolved_cwd;

    CliSubagentConfig cfg = cfg_ ? cfg_->get() : CliSubagentConfig{};
    if (cfg.permission_mode.empty()) {
      cfg.permission_mode = (kind_ == CliProductKind::Codex) ? "never" : "dontAsk";
    }
    if (args.contains("permission_mode") && !args["permission_mode"].is_null()) {
      if (!args["permission_mode"].is_string()) {
        return {"INVALID_ARGUMENTS: 'permission_mode' must be a string", true};
      }
      const std::string req_mode = args["permission_mode"].get<std::string>();
      if (!req_mode.empty()) {
        if (!isValidCliPermissionMode(kind_, req_mode)) {
          return {"INVALID_ARGUMENTS: Unsupported permission_mode '" + req_mode + "'", true};
        }
        cfg.permission_mode = req_mode;
      }
    }
    std::optional<std::filesystem::path> temp_prompt_file;
    struct TempFileGuard {
      std::optional<std::filesystem::path>& p;
      bool keep = false;
      ~TempFileGuard() {
        if (!keep && p.has_value()) {
          std::error_code ec;
          std::filesystem::remove(*p, ec);
        }
      }
    } temp_guard{temp_prompt_file, false};

    agent::ProcessRequest req;
    req.command = buildCliInvocationCommand(kind_, cfg, prompt, w->isRemote(), temp_prompt_file, ctx.dsh_home);
    req.cwd = resolved_cwd;
    req.timeout_ms = 600'000;

    auto spawned = w->spawnProcess(req, ctx.stop);
    if (!spawned) return {spawned.error().message, true};
    auto proc = spawned.value();

    const std::string product_id = (kind_ == CliProductKind::Codex) ? "codex" : "claude-code";
    if (args.value("run_in_background", false)) {
      temp_guard.keep = true;
      const std::string job_id = exec::BackgroundJobManager::shared().adoptProcess(
          ctx.session_id, product_id + ": " + desc, desc, effective_cwd, proc, 0, 0);
      if (ctx.emit_session_event) {
        const std::string label = desc.empty() ? product_id : desc;
        nlohmann::json ev = {
            {"jobId", job_id},
            {"owner", ctx.session_id},
            {"kind", product_id},
            {"label", label},
            {"startedAt", nowEpochMs()},
        };
        if (!ctx.call_id.empty()) {
          ev["toolCall"] = {{"callId", ctx.call_id}, {"rootCallId", ctx.call_id}};
        }
        ctx.emit_session_event("job/registered", std::move(ev));
      }
      return {"Started background " + product_id + " job `" + job_id + "` in " + effective_cwd +
                  ". Use `job_output` or `job_kill` to inspect or stop it.",
              false,
              nlohmann::json{{"kind", "background"}, {"jobId", job_id}, {"product", product_id}, {"cwd", effective_cwd}}};
    }

    const bool exited = proc->waitForExit(req.timeout_ms, ctx.stop);
    if (!exited) {
      proc->terminateTree();
      (void)proc->waitForExit(2000, {});
      if (ctx.stop.stop_requested()) {
        return {product_id + " subagent cancelled.", true};
      }
      return {product_id + " subagent timed out after " + std::to_string(req.timeout_ms) + " ms.", true};
    }

    const int code = proc->exitCode();
    const size_t cap_bytes = exec::shellRuntimeLimits().max_output_bytes;
    const std::string out_txt = utf8TailSafe(proc->stdoutBuffer().readAll(), cap_bytes);
    const std::string err_txt = utf8TailSafe(proc->stderrBuffer().readAll(), cap_bytes);

    if (code != 0) {
      std::string err_body = product_id + " subagent exited with code " + std::to_string(code) + ".";
      if (!out_txt.empty()) err_body += "\n" + out_txt;
      if (!err_txt.empty()) err_body += "\n[stderr]\n" + err_txt;
      return {std::move(err_body),
              true,
              nlohmann::json{{"product", product_id}, {"exitCode", code}, {"cwd", effective_cwd}}};
    }

    std::string answer = out_txt;
    if (answer.empty() && !err_txt.empty()) answer = err_txt;
    if (answer.empty()) answer = "(" + product_id + " completed with empty output)";
    return {std::move(answer),
            false,
            nlohmann::json{{"cardType", "subagent"},
                           {"product", product_id},
                           {"role", desc},
                           {"exitCode", code},
                           {"cwd", effective_cwd}}};
  }

private:
  CliProductKind kind_;
  std::shared_ptr<SharedCliSubagentConfig> cfg_;
  std::shared_ptr<exec::WorldRegistry> worlds_;
};

class CliSubagentBuiltinPlugin final : public IPlugin {
public:
  explicit CliSubagentBuiltinPlugin(CliProductKind kind) : kind_(kind) {}

  Result<void> activate(PluginContext& ctx) override {
    pruneStalePromptTempFiles(ctx.dshHome());
    cfg_holder_ = std::make_shared<SharedCliSubagentConfig>(parseCliSubagentConfig(ctx.config(), kind_));
    ctx.registerTool(std::make_shared<CliProductSubagentTool>(kind_, cfg_holder_, ctx.worldRegistryPtr()));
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
        {"tool", "subagent_codex", "Delegate one standalone task to Codex CLI", true, true,
         "将单个独立任务委派给本机 Codex CLI 执行"},
    };
    m.config_schema = {
        {"model", "指定模型（可选）", "Model override (optional)",
         "留空则沿用本机 Codex 自身的默认模型设置。",
         "Leave empty to use your native Codex default model configuration.",
         ConfigFieldKind::String, "", 0, 0, {}},
        {"permission_mode", "非交互权限策略", "Permission mode",
         "控制被委派的 Codex 子进程允许执行的操作范围。",
         "Control non-interactive approval and sandbox behavior for Codex runs.",
         ConfigFieldKind::Select, "never", 0, 0,
         {{"never", "工作区写入且不询问 (never)"},
          {"approve-for-me", "全自动模式 (approve-for-me)"},
          {"dangerously-bypass-approvals-and-sandbox", "跳过全部审批与沙箱 (dangerously-bypass-approvals-and-sandbox)"}},
         {{"never", "Workspace write without approval prompts (-a never -s workspace-write)"},
          {"approve-for-me", "Full-auto mode (--full-auto)"},
          {"dangerously-bypass-approvals-and-sandbox", "Bypass approvals and sandbox (--dangerously-bypass-approvals-and-sandbox)"}}},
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
    };
    mgr.registerBuiltin(std::move(m),
                        []() { return std::make_unique<CliSubagentBuiltinPlugin>(CliProductKind::ClaudeCode); });
  }
}

}  // namespace dsh::plugin
