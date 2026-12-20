#include "plugin/builtins/builtin_registrars.h"

#include "agent/session_manager.h"
#include "base/utf.h"
#include "compat/session_store.h"
#include "exec/runtime/child_environment.h"
#include "exec/runtime/job_manager.h"
#include "llm/types.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <poll.h>
#  include <signal.h>
#  include <sys/wait.h>
#  include <unistd.h>
extern char** environ;
#endif

namespace dsh::plugin {

namespace {

std::string normalizeWorkspaceKey(std::string_view p) {
  std::string out(p);
  for (char& c : out) {
    if (c == '\\') c = '/';
#if defined(_WIN32)
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
#endif
  }
  while (out.size() > 1 && out.back() == '/') out.pop_back();
  return out;
}

bool isSafeToken(std::string_view s) {
  if (s.empty() || s.size() > 128) return false;
  for (unsigned char c : s) {
    if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/' || c == ':')) return false;
  }
  return true;
}

std::filesystem::path resolveDshCliExecutable() {
#if defined(_WIN32)
  wchar_t buf[MAX_PATH]{};
  const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (n > 0 && n < MAX_PATH) {
    auto sib = std::filesystem::path(buf).parent_path() / L"dsh_cli.exe";
    std::error_code ec;
    if (std::filesystem::is_regular_file(sib, ec)) return sib;
  }
  return std::filesystem::path(L"dsh_cli.exe");
#else
  char buf[4096]{};
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    auto sib = std::filesystem::path(buf).parent_path() / "dsh_cli";
    std::error_code ec;
    if (std::filesystem::is_regular_file(sib, ec)) return sib;
  }
  return std::filesystem::path("dsh_cli");
#endif
}

#if defined(_WIN32)
std::wstring quoteWinArg(std::wstring_view arg) {
  if (arg.empty()) return L"\"\"";
  const bool need = arg.find_first_of(L" \t\"") != std::wstring_view::npos;
  if (!need) return std::wstring(arg);
  std::wstring out(1, L'"');
  size_t bs = 0;
  for (wchar_t c : arg) {
    if (c == L'\\') {
      ++bs;
    } else if (c == L'"') {
      out.append(bs * 2 + 1, L'\\');
      out.push_back(L'"');
      bs = 0;
    } else {
      out.append(bs, L'\\');
      bs = 0;
      out.push_back(c);
    }
  }
  out.append(bs * 2, L'\\');
  out.push_back(L'"');
  return out;
}
#endif

// 无 Shell 注入的直接 argv 进程启动器（支持可选 stdin 字节流，超时/取消时终止整棵进程树）
struct DirectProcOut {
  int exit_code = -1;
  bool timed_out_or_cancelled = false;
  std::string stdout_text;
  std::string stderr_text;
};

DirectProcOut runDirectArgvProcess(const std::vector<std::string>& argv,
                                   const std::string& cwd_utf8,
                                   const std::string& stdin_bytes,
                                   int64_t timeout_ms,
                                   std::stop_token stop) {
  DirectProcOut out;
  if (argv.empty()) return out;
#if defined(_WIN32)
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
  if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0) ||
      !CreatePipe(&err_r, &err_w, &sa, 0)) {
    if (in_r) CloseHandle(in_r);
    if (in_w) CloseHandle(in_w);
    if (out_r) CloseHandle(out_r);
    if (out_w) CloseHandle(out_w);
    if (err_r) CloseHandle(err_r);
    if (err_w) CloseHandle(err_w);
    return out;
  }
  SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

  std::wstring cmdline;
  for (size_t i = 0; i < argv.size(); ++i) {
    if (i > 0) cmdline.push_back(L' ');
    cmdline += quoteWinArg(utf::utf8ToWide(argv[i]));
  }
  const std::wstring cwd_w = cwd_utf8.empty() ? std::wstring() : utf::utf8ToWide(cwd_utf8);

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
  si.wShowWindow = SW_HIDE;
  si.hStdInput = in_r;
  si.hStdOutput = out_w;
  si.hStdError = err_w;
  PROCESS_INFORMATION pi{};
  // 统一 ChildEnvironment：外部子代理进程不继承宿主敏感变量。
  std::vector<wchar_t> env_block = exec::buildChildEnvironmentBlock({});
  const BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE,
                                 CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT, env_block.data(),
                                 cwd_w.empty() ? nullptr : cwd_w.c_str(), &si, &pi);
  CloseHandle(in_r);
  CloseHandle(out_w);
  CloseHandle(err_w);
  if (!ok) {
    CloseHandle(in_w);
    CloseHandle(out_r);
    CloseHandle(err_r);
    if (job) CloseHandle(job);
    return out;
  }
  if (job) AssignProcessToJobObject(job, pi.hProcess);
  ResumeThread(pi.hThread);

  std::thread t_in([in_w, stdin_bytes]() {
    size_t off = 0;
    while (off < stdin_bytes.size()) {
      DWORD written = 0;
      const DWORD chunk = static_cast<DWORD>(std::min<size_t>(stdin_bytes.size() - off, 32768));
      if (!WriteFile(in_w, stdin_bytes.data() + off, chunk, &written, nullptr) || written == 0) break;
      off += written;
    }
    CloseHandle(in_w);
  });
  auto drain = [](HANDLE h, std::string& dst) {
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr) && got > 0) {
      if (dst.size() < 2u * 1024u * 1024u) dst.append(buf, got);
    }
    CloseHandle(h);
  };
  std::thread t_out(drain, out_r, std::ref(out.stdout_text));
  std::thread t_err(drain, err_r, std::ref(out.stderr_text));

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (WaitForSingleObject(pi.hProcess, 50) == WAIT_TIMEOUT) {
    if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
      out.timed_out_or_cancelled = true;
      if (job) TerminateJobObject(job, 1);
      else TerminateProcess(pi.hProcess, 1);
      WaitForSingleObject(pi.hProcess, 2000);
      break;
    }
  }
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  out.exit_code = static_cast<int>(code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if (job) CloseHandle(job);
  t_in.join();
  t_out.join();
  t_err.join();
#else
  int in_p[2]{-1, -1}, out_p[2]{-1, -1}, err_p[2]{-1, -1};
  if (pipe(in_p) != 0 || pipe(out_p) != 0 || pipe(err_p) != 0) return out;
  // 统一 ChildEnvironment：fork 前算好净化后的环境与需要移除的宿主变量名。
  const exec::ChildEnvEntries sanitized_env = exec::buildChildEnvironment({});
  std::vector<std::string> ambient_env_names;
  for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
    const std::string_view entry(*e);
    const size_t eq = entry.find('=');
    if (eq != std::string_view::npos && eq > 0) ambient_env_names.emplace_back(entry.substr(0, eq));
  }
  const pid_t pid = fork();
  if (pid == 0) {
    for (const auto& name : ambient_env_names) unsetenv(name.c_str());
    for (const auto& [k, v] : sanitized_env) setenv(k.c_str(), v.c_str(), 1);
    setpgid(0, 0);
    dup2(in_p[0], STDIN_FILENO);
    dup2(out_p[1], STDOUT_FILENO);
    dup2(err_p[1], STDERR_FILENO);
    close(in_p[0]); close(in_p[1]);
    close(out_p[0]); close(out_p[1]);
    close(err_p[0]); close(err_p[1]);
    if (!cwd_utf8.empty()) (void)chdir(cwd_utf8.c_str());
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
    cargv.push_back(nullptr);
    execvp(cargv[0], cargv.data());
    _exit(127);
  }
  close(in_p[0]); close(out_p[1]); close(err_p[1]);
  if (pid < 0) {
    close(in_p[1]); close(out_p[0]); close(err_p[0]);
    return out;
  }
  std::thread t_in([fd = in_p[1], stdin_bytes]() {
    size_t off = 0;
    while (off < stdin_bytes.size()) {
      const ssize_t w = write(fd, stdin_bytes.data() + off, stdin_bytes.size() - off);
      if (w <= 0) break;
      off += static_cast<size_t>(w);
    }
    close(fd);
  });
  auto drain = [](int fd, std::string& dst) {
    char buf[4096];
    ssize_t n = 0;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
      if (dst.size() < 2u * 1024u * 1024u) dst.append(buf, static_cast<size_t>(n));
    }
    close(fd);
  };
  std::thread t_out(drain, out_p[0], std::ref(out.stdout_text));
  std::thread t_err(drain, err_p[0], std::ref(out.stderr_text));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  int status = 0;
  while (waitpid(pid, &status, WNOHANG) == 0) {
    if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
      out.timed_out_or_cancelled = true;
      kill(-pid, SIGKILL);
      waitpid(pid, &status, 0);
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  out.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
  t_in.join();
  t_out.join();
  t_err.join();
#endif
  return out;
}

std::vector<std::string> splitCommandArgv(std::string_view raw) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < raw.size()) {
    while (i < raw.size() && std::isspace(static_cast<unsigned char>(raw[i]))) ++i;
    if (i >= raw.size()) break;
    std::string tok;
    char quote = 0;
    while (i < raw.size()) {
      const char c = raw[i++];
      if (quote == 0 && (c == '"' || c == '\'')) {
        quote = c;
      } else if (quote != 0 && c == quote) {
        quote = 0;
      } else if (quote == 0 && std::isspace(static_cast<unsigned char>(c))) {
        break;
      } else {
        tok.push_back(c);
      }
    }
    if (!tok.empty()) out.push_back(std::move(tok));
  }
  return out;
}

// ---- 1. list_workspace / list_session / session_send_message 跨会话协作工具 ----
class ListWorkspaceTool final : public agent::ITool {
public:
  explicit ListWorkspaceTool(std::shared_ptr<compat::SessionStore> store) : store_(std::move(store)) {}

  llm::ToolSchema schema() const override {
    return {"list_workspace",
            "List known workspaces discovered from persisted sessions.",
            {{"type", "object"}, {"properties", nlohmann::json::object()}}};
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  agent::ToolPresentation presentCall(const nlohmann::json&, std::string_view) const override {
    return {"read", "列举工作区", {}, {}};
  }
  agent::ToolResult execute(const nlohmann::json&, const agent::ToolExecutionContext& ctx) override {
    std::set<std::string> dirs;
    if (!ctx.workspace_root.empty()) dirs.insert(ctx.workspace_root);
    if (store_) {
      if (auto list = store_->listSessions(); list) {
        for (const auto& s : list.value()) {
          if (s.header.cwd.has_value() && !s.header.cwd->empty()) dirs.insert(*s.header.cwd);
        }
      }
    }
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& d : dirs) arr.push_back(d);
    return {arr.dump(2), false};
  }

private:
  std::shared_ptr<compat::SessionStore> store_;
};

class ListSessionTool final : public agent::ITool {
public:
  ListSessionTool(std::shared_ptr<compat::SessionStore> store,
                  std::shared_ptr<agent::SessionManager> smgr)
      : store_(std::move(store)), smgr_(std::move(smgr)) {}

  llm::ToolSchema schema() const override {
    return {"list_session",
            "List sessions in the current or specified workspace with live running status.",
            {{"type", "object"},
             {"properties", {
                 {"workspace", {{"type", "string"}, {"description", "Optional workspace filter (defaults to current workspace)."}}},
                 {"limit", {{"type", "integer"}, {"description", "Maximum sessions to return (default 30)."}}},
             }}}};
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }
  agent::ToolPresentation presentCall(const nlohmann::json&, std::string_view) const override {
    return {"read", "列举会话", {}, {}};
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!store_) return {"SessionStore unavailable", true};
    auto list = store_->listSessions();
    if (!list) return {list.error().message, true};
    // 强制工作区隔离并规范化路径比较（防止传入 workspace="" 跨工作区泄漏）
    const std::string req_ws = llm::jsonStrOr(args, "workspace");
    const std::string ws_filter = normalizeWorkspaceKey(req_ws.empty() ? ctx.workspace_root : req_ws);
    if (!ctx.workspace_root.empty() && ws_filter != normalizeWorkspaceKey(ctx.workspace_root)) {
      return {"Cross-workspace session listing is forbidden; omit 'workspace' or pass current workspace", true};
    }
    const int raw_lim = (args.contains("limit") && args["limit"].is_number_integer()) ? args["limit"].get<int>() : 30;
    const size_t limit = static_cast<size_t>(std::clamp(raw_lim, 1, 200));
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& s : list.value()) {
      if (arr.size() >= limit) break;
      if (!ws_filter.empty() && normalizeWorkspaceKey(s.header.cwd.value_or("")) != ws_filter) continue;
      auto live = smgr_ ? smgr_->findLiveSession(s.header.id) : nullptr;
      arr.push_back({
          {"id", s.header.id},
          {"title", s.title},
          {"cwd", s.header.cwd.value_or("")},
          {"createdAt", s.header.created_at_ms},
          {"updatedAt", s.modified_ms},
          {"live", live != nullptr},
      });
    }
    return {arr.dump(2), false};
  }

private:
  std::shared_ptr<compat::SessionStore> store_;
  std::shared_ptr<agent::SessionManager> smgr_;
};

class SessionSendMessageTool final : public agent::ITool {
public:
  explicit SessionSendMessageTool(std::shared_ptr<agent::SessionManager> smgr) : smgr_(std::move(smgr)) {}

  llm::ToolSchema schema() const override {
    return {"session_send_message",
            "Deliver a message to another live session in the same runtime.",
            {{"type", "object"},
             {"properties", {
                 {"session_id", {{"type", "string"}, {"description", "Target live session ID."}}},
                 {"message", {{"type", "string"}, {"description", "Message content to enqueue."}}},
                 {"steer", {{"type", "boolean"}, {"description", "Deliver as steering message if target is running."}}},
             }},
             {"required", nlohmann::json::array({"session_id", "message"})}}};
  }
  bool isMutating() const noexcept override { return true; }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"generic", "向会话发送消息", args.value("session_id", std::string{}), {}};
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!smgr_) return {"SessionManager unavailable", true};
    const std::string sid = llm::jsonStrOr(args, "session_id");
    const std::string msg = llm::jsonStrOr(args, "message");
    const bool steer = llm::jsonBoolOr(args, "steer", false);
    if (sid.empty() || msg.empty()) return {"'session_id' and 'message' are required", true};
    if (sid == ctx.session_id) return {"Cannot send message to current session itself", true};
    if (auto hdr = smgr_->findKnownHeader(sid); hdr.has_value() && !ctx.workspace_root.empty()) {
      if (normalizeWorkspaceKey(hdr->cwd.value_or("")) != normalizeWorkspaceKey(ctx.workspace_root)) {
        return {"Target session belongs to a different workspace", true};
      }
    }
    auto loop = smgr_->findLiveSession(sid);
    if (!loop) return {"Target session is not currently active in memory: " + sid, true};
    const std::string mid = loop->enqueueMessage(
        msg, steer ? agent::InboxTarget::Steering : agent::InboxTarget::NextTurn);
    return {"Delivered message (" + mid + ") to session " + sid, false};
  }

private:
  std::shared_ptr<agent::SessionManager> smgr_;
};

// ---- 2. subagent_acp / subagent_dsh_sdk 外部协议子代理桥接工具 ----
class ExternalProtocolSubagentTool final : public agent::ITool {
public:
  enum class Mode : uint8_t { Acp, DshSdk };
  explicit ExternalProtocolSubagentTool(Mode mode) : mode_(mode) {}

  llm::ToolSchema schema() const override {
    if (mode_ == Mode::Acp) {
      return {"subagent_acp",
              "Delegate a task to an external ACP-compatible agent executable via stdio.",
              {{"type", "object"},
               {"properties", {
                   {"command", {{"type", "string"}, {"description", "ACP agent command (e.g. 'dsh_cli --profile acp')."}}},
                   {"prompt", {{"type", "string"}, {"description", "Task prompt for the ACP agent."}}},
                   {"timeout_ms", {{"type", "integer"}}},
               }},
               {"required", nlohmann::json::array({"command", "prompt"})}}};
    }
    return {"subagent_dsh_sdk",
            "Delegate a task to an isolated DSH headless child process (dsh_cli --profile headless --json).",
            {{"type", "object"},
             {"properties", {
                 {"prompt", {{"type", "string"}, {"description", "Task prompt for the child DSH runtime."}}},
                 {"permission_mode", {{"type", "string"}}},
                 {"model", {{"type", "string"}}},
                 {"timeout_ms", {{"type", "integer"}}},
             }},
             {"required", nlohmann::json::array({"prompt"})}}};
  }

  bool isMutating() const noexcept override { return true; }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"generic", mode_ == Mode::Acp ? "ACP 外部子代理" : "DSH-SDK 隔离进程",
            utf::truncateUtf8Safe(args.value("prompt", std::string{}), 80, "…"), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string prompt = llm::jsonStrOr(args, "prompt");
    if (prompt.empty()) return {"'prompt' is required", true};
    const int64_t raw_to =
        (args.contains("timeout_ms") && args["timeout_ms"].is_number_integer()) ? args["timeout_ms"].get<int64_t>() : 300'000;
    const int64_t timeout_ms = std::clamp<int64_t>(raw_to, 5'000, 1'800'000);

    std::vector<std::string> argv;
    std::string stdin_payload;
    if (mode_ == Mode::Acp) {
      const std::string raw_cmd = llm::jsonStrOr(args, "command");
      argv = splitCommandArgv(raw_cmd);
      if (argv.empty()) return {"'command' is required for subagent_acp", true};
      // 按 ACP 双向 stdio JSON-RPC 2.0 协议发送 initialize -> session/new -> session/prompt
      const nlohmann::json req_init = {
          {"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
          {"params", {{"protocolVersion", 1}, {"clientInfo", {{"name", "dsh-native"}, {"version", DSH_APP_VERSION}}}}},
      };
      const nlohmann::json req_new = {
          {"jsonrpc", "2.0"}, {"id", 2}, {"method", "session/new"},
          {"params", {{"cwd", ctx.workspace_root}}},
      };
      const nlohmann::json req_prompt = {
          {"jsonrpc", "2.0"}, {"id", 3}, {"method", "session/prompt"},
          {"params", {{"prompt", nlohmann::json::array({{{"type", "text"}, {"text", prompt}}})}}},
      };
      stdin_payload = req_init.dump() + "\n" + req_new.dump() + "\n" + req_prompt.dump() + "\n";
    } else {
      const agent::SandboxMode parent_sandbox =
          ctx.world ? ctx.world->sandboxMode() : agent::SandboxMode::WorkspaceWrite;
      std::string pmode = llm::jsonStrOr(args, "permission_mode", std::string(agent::sandboxModeName(parent_sandbox)));
      if (pmode != "read-only" && pmode != "workspace-write" && pmode != "danger-full-access" && pmode != "auto") {
        return {"Invalid permission_mode: " + pmode, true};
      }
      // 严禁子进程越权高于父会话沙箱等级（避免 workspace-write/read-only 会话经 subagent_dsh_sdk 提权至 danger-full-access）
      const agent::SandboxMode req_sandbox = agent::sandboxModeForPermissionPreset(pmode);
      if (agent::sandboxModeRank(req_sandbox) > agent::sandboxModeRank(parent_sandbox)) {
        return {"SANDBOX_ESCALATION_DENIED: subagent_dsh_sdk permission_mode '" + pmode +
                    "' exceeds current session sandbox '" + std::string(agent::sandboxModeName(parent_sandbox)) + "'",
                true};
      }
      const std::string model = llm::jsonStrOr(args, "model");
      if (!model.empty() && !isSafeToken(model)) return {"Invalid model identifier", true};

      argv.push_back(utf::wideToUtf8(resolveDshCliExecutable().wstring()));
      argv.push_back("--profile");
      argv.push_back("headless");
      argv.push_back("--json");
      argv.push_back("--permission-mode");
      argv.push_back(pmode);
      if (!model.empty()) {
        argv.push_back("--model");
        argv.push_back(model);
      }
      argv.push_back("--");
      argv.push_back(prompt);
    }

    auto proc = runDirectArgvProcess(argv, ctx.workspace_root, stdin_payload, timeout_ms, ctx.stop);
    if (proc.timed_out_or_cancelled) {
      return {"External subagent timed out or was cancelled", true};
    }
    if (proc.exit_code != 0) {
      return {proc.stdout_text.empty() ? proc.stderr_text : (proc.stdout_text + "\n[stderr]\n" + proc.stderr_text), true};
    }
    return {proc.stdout_text.empty() ? "(no output)" : proc.stdout_text, false};
  }

private:
  Mode mode_;
};

class SessionMessagingPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    ctx.registerTool(std::make_shared<ListWorkspaceTool>(ctx.sessionStorePtr()));
    ctx.registerTool(std::make_shared<ListSessionTool>(ctx.sessionStorePtr(), ctx.sessionManagerPtr()));
    ctx.registerTool(std::make_shared<SessionSendMessageTool>(ctx.sessionManagerPtr()));
    ctx.registerTool(std::make_shared<ExternalProtocolSubagentTool>(ExternalProtocolSubagentTool::Mode::Acp));
    ctx.registerTool(std::make_shared<ExternalProtocolSubagentTool>(ExternalProtocolSubagentTool::Mode::DshSdk));
    return Result<void>::success();
  }
};

}  // namespace

void registerSessionMessagingPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "session-messaging";
  m.name_zh = "跨会话协作与外部子代理";
  m.name_en = "Session Messaging & External Subagents";
  m.desc_zh = "提供 list_workspace / list_session / session_send_message 与 subagent_acp / subagent_dsh_sdk 桥接工具";
  m.desc_en = "Provides cross-session discovery/messaging tools and ACP / DSH-SDK subagent bridges";
  m.default_enabled = true;
  m.listed_by_default = false;
  m.hidden_from_manager = true;
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SessionMessagingPlugin>(); });
}

}  // namespace dsh::plugin
