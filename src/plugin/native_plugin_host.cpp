#include "plugin/native_plugin_host.h"

#include "base/pipe_io.h"
#include "base/utf.h"
#include "compat/session_store.h"
#include "plugin/host_api_dispatcher.h"
#include "proto/mcp_client.h"
#include "proto/rpc/jsonrpc_peer.h"
#include "proto/rpc/stdio_frame_channel.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace dsh::plugin {

namespace {

constexpr size_t kStderrRingLimit = 8192u;
constexpr size_t kMaxPendingSessionEvents = 512u;

#ifdef _WIN32
std::wstring quoteWinArg(std::wstring_view arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring_view::npos) {
    return std::wstring(arg);
  }
  std::wstring out;
  out.push_back(L'"');
  for (size_t i = 0; i < arg.size(); ++i) {
    size_t backslashes = 0;
    while (i < arg.size() && arg[i] == L'\\') {
      ++backslashes;
      ++i;
    }
    if (i == arg.size()) {
      out.append(backslashes * 2, L'\\');
      break;
    } else if (arg[i] == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
    } else {
      out.append(backslashes, L'\\');
      out.push_back(arg[i]);
    }
  }
  out.push_back(L'"');
  return out;
}
#endif

// 适配原生插件暴露的 MCP 工具至宿主 ToolRegistry
class NativePluginToolAdapter final : public agent::ITool {
public:
  NativePluginToolAdapter(std::weak_ptr<NativePluginClient> client,
                          std::string qualified_name,
                          std::string remote_name,
                          std::string description,
                          nlohmann::json input_schema,
                          bool read_only)
      : client_(std::move(client)),
        remote_name_(std::move(remote_name)),
        read_only_(read_only),
        schema_{std::move(qualified_name), std::move(description), std::move(input_schema)} {}

  llm::ToolSchema schema() const override { return schema_; }
  bool isMutating() const noexcept override { return !read_only_; }
  int64_t defaultTimeoutMs() const noexcept override { return 75'000; }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto cli = client_.lock();
    if (!cli) {
      return {"Plugin process is no longer active", true, std::nullopt};
    }
    auto res = cli->callTool(remote_name_, args, ctx.stop);
    if (!res) return {res.error().message, true, std::nullopt};
    return {res.value(), false, std::nullopt};
  }

private:
  std::weak_ptr<NativePluginClient> client_;
  std::string remote_name_;
  bool read_only_ = false;
  llm::ToolSchema schema_;
};

}  // namespace

struct NativePluginClient::ProcessHandles {
  std::mutex stdin_mu;
  std::atomic<bool> write_aborted{false};
  std::atomic<bool> stopped{false};
  std::atomic<bool> proc_terminated{false};
#ifdef _WIN32
  HANDLE process = nullptr;
  HANDLE job = nullptr;
  HANDLE stdin_write = nullptr;
  HANDLE stdout_read = nullptr;
  HANDLE stderr_read = nullptr;
#else
  pid_t pid = -1;
  int stdin_fd = -1;
  int stdout_fd = -1;
  int stderr_fd = -1;
#endif

  ~ProcessHandles() {
#ifdef _WIN32
    if (stdin_write) CloseHandle(stdin_write);
    if (stdout_read) CloseHandle(stdout_read);
    if (stderr_read) CloseHandle(stderr_read);
    if (process) CloseHandle(process);
    if (job) CloseHandle(job);
#else
    if (stdin_fd >= 0) ::close(stdin_fd);
    if (stdout_fd >= 0) ::close(stdout_fd);
    if (stderr_fd >= 0) ::close(stderr_fd);
#endif
  }
};

NativePluginClient::NativePluginClient(LaunchSpec spec, HostDeps deps)
    : spec_(std::move(spec)), deps_(std::move(deps)) {}

NativePluginClient::~NativePluginClient() {
  shutdown();
}

bool NativePluginClient::hasCapability(std::string_view cap) const noexcept {
  return spec_.capabilities.contains(std::string(cap));
}

void NativePluginClient::appendStderrChunk(std::string_view chunk) {
  if (chunk.empty()) return;
  std::scoped_lock lk(stderr_mu_);
  stderr_ring_.append(chunk);
  if (stderr_ring_.size() > kStderrRingLimit) {
    stderr_ring_.erase(0, stderr_ring_.size() - kStderrRingLimit);
  }
}

std::string NativePluginClient::recentStderr() const {
  std::scoped_lock lk(stderr_mu_);
  return stderr_ring_;
}

Result<void> NativePluginClient::spawnProcessLocked() {
  auto proc = std::make_shared<ProcessHandles>();

  // 组装插件运行环境变量（DSH_HOME、数据目录、主题语言与配置透传）
  std::vector<std::pair<std::string, std::string>> env = spec_.env;
  env.emplace_back("DSH_HOME", utf::wideToUtf8(spec_.dsh_home.wstring()));
  env.emplace_back("DSH_PLUGIN_ID", spec_.plugin_id);
  env.emplace_back("DSH_PLUGIN_DIR", utf::wideToUtf8(spec_.bundle_dir.wstring()));
  env.emplace_back("DSH_PLUGIN_DATA_DIR", utf::wideToUtf8(spec_.data_dir.wstring()));
  env.emplace_back("DSH_PLUGIN_THEME", spec_.dark_theme ? "dark" : "light");
  env.emplace_back("DSH_PLUGIN_LANG", spec_.english ? "en" : "zh");
  if (spec_.initial_config.is_object()) {
    for (auto it = spec_.initial_config.begin(); it != spec_.initial_config.end(); ++it) {
      if (it.key().starts_with("__")) continue;
      std::string key = "DSH_PLUGIN_CFG_" + it.key();
      for (char& ch : key) {
        ch = (ch == '-' || ch == '.') ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
      }
      env.emplace_back(std::move(key),
                       it.value().is_string() ? it.value().get<std::string>() : it.value().dump());
    }
  }

#ifdef _WIN32
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE child_stdin_r = nullptr, child_stdin_w = nullptr;
  HANDLE child_stdout_r = nullptr, child_stdout_w = nullptr;
  HANDLE child_stderr_r = nullptr, child_stderr_w = nullptr;

  if (!pipe_io::createWinOverlappedStdinPipe(&child_stdin_r, &child_stdin_w, "nplug_in") ||
      !CreatePipe(&child_stdout_r, &child_stdout_w, &sa, 0) ||
      !CreatePipe(&child_stderr_r, &child_stderr_w, &sa, 0)) {
    if (child_stdin_r) CloseHandle(child_stdin_r);
    if (child_stdin_w) CloseHandle(child_stdin_w);
    if (child_stdout_r) CloseHandle(child_stdout_r);
    if (child_stdout_w) CloseHandle(child_stdout_w);
    if (child_stderr_r) CloseHandle(child_stderr_r);
    if (child_stderr_w) CloseHandle(child_stderr_w);
    return Error::make(ErrorDomain::Io, "PLUGIN_PIPE_FAILED", "CreatePipe failed for native plugin");
  }
  SetHandleInformation(child_stdout_r, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(child_stderr_r, HANDLE_FLAG_INHERIT, 0);

  std::wstring cmdline = quoteWinArg(spec_.binary_path.wstring());
  for (const auto& a : spec_.args) {
    cmdline.push_back(L' ');
    cmdline.append(quoteWinArg(utf::utf8ToWide(a)));
  }

  auto upperKeyW = [](std::wstring_view k) {
    std::wstring u(k);
    for (wchar_t& ch : u) {
      if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
    }
    return u;
  };
  std::vector<std::pair<std::wstring, std::wstring>> merged_env;
  if (LPWCH cur = GetEnvironmentStringsW()) {
    const wchar_t* p = cur;
    while (*p != L'\0') {
      std::wstring entry(p);
      p += entry.size() + 1;
      if (const size_t eq = entry.find(L'=', 1); eq != std::wstring::npos) {
        merged_env.emplace_back(entry.substr(0, eq), entry.substr(eq + 1));
      }
    }
    FreeEnvironmentStringsW(cur);
  }
  for (const auto& [k, v] : env) {
    const std::wstring wk = utf::utf8ToWide(k);
    const std::wstring wv = utf::utf8ToWide(v);
    const std::wstring uk = upperKeyW(wk);
    bool replaced = false;
    for (auto& [ek, ev_val] : merged_env) {
      if (upperKeyW(ek) == uk) {
        ek = wk;
        ev_val = wv;
        replaced = true;
        break;
      }
    }
    if (!replaced) merged_env.emplace_back(wk, wv);
  }
  std::sort(merged_env.begin(), merged_env.end(),
            [&](const auto& a, const auto& b) { return upperKeyW(a.first) < upperKeyW(b.first); });
  std::wstring env_block;
  for (const auto& [ek, ev_val] : merged_env) {
    env_block.append(ek);
    env_block.push_back(L'=');
    env_block.append(ev_val);
    env_block.push_back(L'\0');
  }
  env_block.push_back(L'\0');

  STARTUPINFOEXW siex{};
  siex.StartupInfo.cb = sizeof(siex);
  siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  siex.StartupInfo.hStdInput = child_stdin_r;
  siex.StartupInfo.hStdOutput = child_stdout_w;
  siex.StartupInfo.hStdError = child_stderr_w;

  HANDLE inherit_handles[3] = {child_stdin_r, child_stdout_w, child_stderr_w};
  SIZE_T attr_size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
  std::vector<unsigned char> attr_buf(attr_size);
  DWORD flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT;
  bool attr_ok = false;
  if (!attr_buf.empty()) {
    siex.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (InitializeProcThreadAttributeList(siex.lpAttributeList, 1, 0, &attr_size)) {
      attr_ok = true;
      if (UpdateProcThreadAttribute(siex.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                    inherit_handles, sizeof(inherit_handles), nullptr, nullptr)) {
        flags |= EXTENDED_STARTUPINFO_PRESENT;
      }
    }
  }
  if ((flags & EXTENDED_STARTUPINFO_PRESENT) == 0) siex.StartupInfo.cb = sizeof(STARTUPINFOW);

  PROCESS_INFORMATION pi{};
  std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
  cmd_buf.push_back(L'\0');
  const std::wstring cwd_w = spec_.bundle_dir.wstring();
  BOOL ok = CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, TRUE, flags,
                           env_block.data(), cwd_w.empty() ? nullptr : cwd_w.c_str(),
                           &siex.StartupInfo, &pi);
  const DWORD err_code = ok ? 0 : GetLastError();
  if (attr_ok) DeleteProcThreadAttributeList(siex.lpAttributeList);
  CloseHandle(child_stdin_r);
  CloseHandle(child_stdout_w);
  CloseHandle(child_stderr_w);

  if (!ok) {
    CloseHandle(child_stdin_w);
    CloseHandle(child_stdout_r);
    CloseHandle(child_stderr_r);
    return Error::make(ErrorDomain::Io, "PLUGIN_SPAWN_FAILED",
                       "Failed to launch native plugin '" + spec_.plugin_id + "' (Win32 error " +
                           std::to_string(err_code) + ")");
  }

  CloseHandle(pi.hThread);
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
    AssignProcessToJobObject(job, pi.hProcess);
  }
  proc->process = pi.hProcess;
  proc->job = job;
  proc->stdin_write = child_stdin_w;
  proc->stdout_read = child_stdout_r;
  proc->stderr_read = child_stderr_r;
#else
  int in_p[2]{-1, -1}, out_p[2]{-1, -1}, err_p[2]{-1, -1};
  if (::pipe(in_p) != 0 || ::pipe(out_p) != 0 || ::pipe(err_p) != 0) {
    return Error::make(ErrorDomain::Io, "PLUGIN_PIPE_FAILED", "pipe() failed for native plugin");
  }
  pid_t pid = ::fork();
  if (pid < 0) {
    ::close(in_p[0]); ::close(in_p[1]);
    ::close(out_p[0]); ::close(out_p[1]);
    ::close(err_p[0]); ::close(err_p[1]);
    return Error::make(ErrorDomain::Io, "PLUGIN_SPAWN_FAILED", "fork() failed for native plugin");
  }
  if (pid == 0) {
    (void)::setpgid(0, 0);
    ::dup2(in_p[0], STDIN_FILENO);
    ::dup2(out_p[1], STDOUT_FILENO);
    ::dup2(err_p[1], STDERR_FILENO);
    ::close(in_p[0]); ::close(in_p[1]);
    ::close(out_p[0]); ::close(out_p[1]);
    ::close(err_p[0]); ::close(err_p[1]);
    if (!spec_.bundle_dir.empty()) (void)::chdir(spec_.bundle_dir.c_str());
    for (const auto& [k, v] : env) ::setenv(k.c_str(), v.c_str(), 1);
    const std::string bin_u8 = spec_.binary_path.string();
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(bin_u8.c_str()));
    for (const auto& a : spec_.args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    ::execvp(bin_u8.c_str(), argv.data());
    ::_exit(127);
  }
  ::close(in_p[0]);
  ::close(out_p[1]);
  ::close(err_p[1]);
  const int in_flags = ::fcntl(in_p[1], F_GETFL, 0);
  if (in_flags >= 0) (void)::fcntl(in_p[1], F_SETFL, in_flags | O_NONBLOCK);
  proc->pid = pid;
  proc->stdin_fd = in_p[1];
  proc->stdout_fd = out_p[0];
  proc->stderr_fd = err_p[0];
#endif

  proc_ = std::move(proc);
  return Result<void>::success();
}

Result<void> NativePluginClient::ensureStarted(std::stop_token stop) {
  std::unique_lock lk(start_mu_);
  if (started_ && !crashed_.load(std::memory_order_acquire)) {
    return Result<void>::success();
  }
  if (stopping_.load(std::memory_order_acquire)) {
    return Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPING", "Plugin is shutting down");
  }

  // 插件异常退出后自动重启前，先排空并回收旧实例线程与句柄，避免覆写 joinable 线程触发 std::terminate
  if (started_ || proc_ || reader_thread_.joinable() || stderr_thread_.joinable() || event_thread_.joinable()) {
    teardownInstanceLocked(lk, /*graceful_rpc=*/false);
    if (stopping_.load(std::memory_order_acquire)) {
      return Error::make(ErrorDomain::Cancelled, "PLUGIN_STOPPING", "Plugin is shutting down");
    }
    if (started_ && !crashed_.load(std::memory_order_acquire)) {
      return Result<void>::success();
    }
  }
  crashed_.store(false, std::memory_order_release);

  auto sp = spawnProcessLocked();
  if (!sp) return sp.error();

  if (!deps_.pool) {
    owned_pool_ = std::make_unique<ThreadPool>(2);
  }
  ThreadPool& active_pool = deps_.pool ? *deps_.pool : *owned_pool_;

  auto proc = proc_;
  // 独立线程排空 stderr 管道，保留末尾诊断日志（持有 proc 共享所有权保证读句柄存活）
  stderr_thread_ = std::thread([this, proc]() {
    char buf[2048];
    for (;;) {
#ifdef _WIN32
      if (!proc->stderr_read) break;
      DWORD got = 0;
      if (!ReadFile(proc->stderr_read, buf, sizeof(buf), &got, nullptr) || got == 0) break;
      appendStderrChunk(std::string_view(buf, got));
#else
      if (proc->stderr_fd < 0) break;
      const ssize_t n = ::read(proc->stderr_fd, buf, sizeof(buf));
      if (n <= 0) break;
      appendStderrChunk(std::string_view(buf, static_cast<size_t>(n)));
#endif
    }
  });

  // 注入子进程管道到既有 StdioFrameChannel，直接复用 JsonRpcPeer 全双工引擎
  channel_ = std::make_shared<proto::rpc::StdioFrameChannel>(
      [proc]() -> std::string {
        char buf[4096];
#ifdef _WIN32
        if (!proc->stdout_read) return {};
        DWORD got = 0;
        if (!ReadFile(proc->stdout_read, buf, sizeof(buf), &got, nullptr) || got == 0) return {};
        return std::string(buf, got);
#else
        if (proc->stdout_fd < 0) return {};
        const ssize_t n = ::read(proc->stdout_fd, buf, sizeof(buf));
        if (n <= 0) return {};
        return std::string(buf, static_cast<size_t>(n));
#endif
      },
      [this, proc](std::string_view chunk) -> bool {
        // 持 stdin_mu 保护写句柄与关闭操作严格互斥；write_aborted 置位时有界写将在 <=50ms 内取消并放锁
        std::scoped_lock wlk(proc->stdin_mu);
        if (proc->write_aborted.load(std::memory_order_acquire)) return false;
        const int64_t write_budget_ms = stopping_.load(std::memory_order_acquire) ? 500 : 5'000;
#ifdef _WIN32
        if (!proc->stdin_write) return false;
        return pipe_io::writeWinPipeBounded(
                   proc->stdin_write, chunk, write_budget_ms, {}, &proc->write_aborted) ==
               pipe_io::PipeWriteStatus::Ok;
#else
        if (proc->stdin_fd < 0) return false;
        return pipe_io::writePosixPipeBounded(
                   proc->stdin_fd, chunk, write_budget_ms, {}, &proc->write_aborted) ==
               pipe_io::PipeWriteStatus::Ok;
#endif
      },
      [proc]() { closeProcessHandles(proc, false); });

  peer_ = std::make_shared<proto::rpc::JsonRpcPeer>(channel_, active_pool);
  std::weak_ptr<NativePluginClient> weak_self = shared_from_this();
  peer_->setRequestHandler([weak_self](std::string_view method, const nlohmann::json& params, std::stop_token st) {
    if (auto self = weak_self.lock()) return self->handleInboundRequest(method, params, st);
    throw proto::rpc::JsonRpcErrorException::internalError("Plugin host released");
  });
  peer_->setNotificationHandler([weak_self](std::string_view method, const nlohmann::json& params) {
    if (auto self = weak_self.lock()) self->handleInboundNotification(method, params);
  });

  reader_thread_ = std::thread([weak_self, peer = peer_, proc]() {
    peer->runReadLoop();
    if (auto self = weak_self.lock()) {
      bool is_current = false;
      if (!self->stopping_.load(std::memory_order_acquire)) {
        std::scoped_lock slk(self->start_mu_);
        is_current = (self->proc_ == proc);
      }
      {
        std::scoped_lock elk(self->event_mu_);
        proc->stopped.store(true, std::memory_order_release);
        if (is_current) self->crashed_.store(true, std::memory_order_release);
      }
      self->event_cv_.notify_all();
      if (is_current && !self->stopping_.load(std::memory_order_acquire)) {
        self->unregisterMountedTools();
        std::string err = "Native plugin process exited unexpectedly";
        const std::string tail = self->recentStderr();
        if (!tail.empty()) err += ": " + tail.substr(tail.size() > 360 ? tail.size() - 360 : 0);
        if (self->deps_.on_runtime_error) self->deps_.on_runtime_error(std::move(err));
      }
    } else {
      proc->stopped.store(true, std::memory_order_release);
    }
  });

  // 独立异步事件泵：绑定当次 proc 生命周期，统一串行派发 session_event / slot_action / host_event 通知
  event_thread_ = std::thread([this, peer = peer_, proc]() {
    for (;;) {
      QueuedNotice item;
      {
        std::unique_lock elk(event_mu_);
        event_cv_.wait(elk, [this, &proc]() {
          return stopping_.load(std::memory_order_acquire) ||
                 proc->stopped.load(std::memory_order_acquire) ||
                 !event_queue_.empty();
        });
        if (stopping_.load(std::memory_order_acquire) ||
            proc->stopped.load(std::memory_order_acquire)) {
          break;
        }
        item = std::move(event_queue_.front());
        event_queue_.pop_front();
      }
      (void)peer->notifyClient(item.method, item.payload);
    }
  });

  started_ = true;
  auto peer_copy = peer_;
  lk.unlock();

  // 1) 标准 MCP + DSH 能力握手（限制 15s 握手超时，防止坏插件永久卡死拉起流程）
  nlohmann::json init_params = {
      {"protocolVersion", "2024-11-05"},
      {"capabilities", {{"dshNative", true}, {"reverseRpc", true}}},
      {"clientInfo", {{"name", "dsh-native"}, {"version", DSH_APP_VERSION}}},
      {"dsh",
       {{"pluginId", spec_.plugin_id},
        {"config", spec_.initial_config},
        {"uiContext", {{"theme", spec_.dark_theme ? "dark" : "light"}, {"lang", spec_.english ? "en" : "zh"}}}}},
  };
  auto init_res = peer_copy->callClient("initialize", std::move(init_params), stop, 15'000);
  if (!init_res) {
    std::string msg = init_res.error().message;
    const std::string tail = recentStderr();
    if (!tail.empty()) msg += " | stderr: " + tail.substr(tail.size() > 320 ? tail.size() - 320 : 0);
    shutdown();
    return Error::make(ErrorDomain::Mcp, "NATIVE_PLUGIN_INIT_FAILED", std::move(msg));
  }
  (void)peer_copy->notifyClient("notifications/initialized", nlohmann::json::object());

  // 2) 发现并挂载工具至 ToolRegistry，同时登记到插件详情页组件列表
  auto tools_res = peer_copy->callClient("tools/list", nlohmann::json::object(), stop, 15'000);
  if (tools_res && tools_res.value().is_object() && tools_res.value().contains("tools") &&
      tools_res.value()["tools"].is_array()) {
    std::vector<std::string> names;
    for (const auto& t : tools_res.value()["tools"]) {
      if (!t.is_object() || !t.contains("name") || !t["name"].is_string()) continue;
      const std::string rname = t["name"].get<std::string>();
      const std::string desc = t.value("description", std::string{});
      const nlohmann::json schema = (t.contains("inputSchema") && t["inputSchema"].is_object())
                                        ? t["inputSchema"]
                                        : nlohmann::json::object();
      const bool ro = t.contains("annotations") && t["annotations"].is_object() &&
                      t["annotations"].value("readOnlyHint", false);
      const std::string qname = proto::McpClient::formatQualifiedToolName(spec_.plugin_id, rname);
      const bool disabled = spec_.disabled_tools.contains(qname);
      if (deps_.record_component) {
        deps_.record_component({"tool", qname, desc, !disabled, true});
      }
      if (!disabled && deps_.tools) {
        deps_.tools->registerTool(std::make_shared<NativePluginToolAdapter>(
            shared_from_this(), qname, rname, desc, schema, ro));
        names.push_back(qname);
      }
    }
    {
      std::scoped_lock tlk(tools_mu_);
      mounted_tool_names_ = std::move(names);
    }
    if (deps_.bus) {
      deps_.bus->publish(PluginStateChangedEvent{spec_.plugin_id, PluginState::Active});
    }
  }
  // 握手完成后，立即为已订阅的宿主状态主题补发一次权威初始快照，保证热启用/热重载首刻同步
  emitSubscribedInitialSnapshots();
  return Result<void>::success();
}

void NativePluginClient::emitSubscribedInitialSnapshots() {
  auto host_actions = deps_.services ? deps_.services->get<ExternalPluginHostActions>() : nullptr;
  if (!host_actions || spec_.subscribe_events.empty()) return;
  const bool allow_all = spec_.subscribe_events.contains("*");
  for (std::string_view topic : {"workspaces_changed", "active_session_changed", "active_page_changed", "session_lifecycle"}) {
    if (!allow_all && !spec_.subscribe_events.contains(std::string(topic))) continue;
    if (auto snap = host_actions->getHostEventSnapshot(topic); snap.has_value()) {
      notifyHostEvent(topic, *snap);
    }
  }
}

nlohmann::json NativePluginClient::handleInboundRequest(std::string_view method,
                                                        const nlohmann::json& params,
                                                        std::stop_token stop) {
  HostApiDispatcher::Context dctx{
      spec_.plugin_id,
      spec_.data_dir,
      spec_.capabilities,
      deps_.bus,
      deps_.services,
      deps_.session_mgr,
  };
  return HostApiDispatcher::dispatchRequest(dctx, method, params, stop);
}

void NativePluginClient::handleInboundNotification(std::string_view method, const nlohmann::json& params) {
  HostApiDispatcher::Context dctx{
      spec_.plugin_id,
      spec_.data_dir,
      spec_.capabilities,
      deps_.bus,
      deps_.services,
      deps_.session_mgr,
  };
  HostApiDispatcher::dispatchNotification(dctx, method, params);
}

Result<nlohmann::json> NativePluginClient::invokeUiMethod(std::string_view method,
                                                          const nlohmann::json& params,
                                                          std::stop_token stop) {
  auto st = ensureStarted(stop);
  if (!st) return st.error();
  std::shared_ptr<proto::rpc::JsonRpcPeer> peer_copy;
  {
    std::scoped_lock lk(start_mu_);
    peer_copy = peer_;
  }
  if (!peer_copy) return Error::make(ErrorDomain::Mcp, "PLUGIN_OFFLINE", "Native plugin is offline");
  return peer_copy->callClient("dsh/ui/call",
                               {{"method", std::string(method)},
                                {"params", params.is_null() ? nlohmann::json::object() : params}},
                               stop);
}

void NativePluginClient::notifyUiContext(bool dark_theme, bool english) {
  std::shared_ptr<proto::rpc::JsonRpcPeer> peer_copy;
  {
    std::scoped_lock lk(start_mu_);
    spec_.dark_theme = dark_theme;
    spec_.english = english;
    if (!started_ || stopping_.load(std::memory_order_acquire)) return;
    peer_copy = peer_;
  }
  if (peer_copy) {
    (void)peer_copy->notifyClient("notifications/dsh/ui_context",
                                  {{"theme", dark_theme ? "dark" : "light"}, {"lang", english ? "en" : "zh"}});
  }
}

void NativePluginClient::enqueueNotice(std::string method, nlohmann::json payload, bool droppable) {
  if (stopping_.load(std::memory_order_acquire) || crashed_.load(std::memory_order_acquire)) return;
  {
    std::scoped_lock lk(start_mu_);
    if (!started_ || !peer_) return;
  }
  {
    std::scoped_lock elk(event_mu_);
    // 队列满时仅淘汰最旧的可丢弃高频会话事件，确保 slot_action / host_event 控制通知不丢失
    if (event_queue_.size() >= kMaxPendingSessionEvents) {
      auto dit = std::find_if(event_queue_.begin(), event_queue_.end(),
                              [](const QueuedNotice& q) { return q.droppable; });
      if (dit != event_queue_.end()) {
        event_queue_.erase(dit);
      } else if (droppable) {
        return;
      }
    }
    event_queue_.push_back({std::move(method), std::move(payload), droppable});
  }
  event_cv_.notify_one();
}

void NativePluginClient::notifySlotAction(std::string_view slot,
                                          std::string_view action,
                                          const nlohmann::json& payload) {
  enqueueNotice("notifications/dsh/slot_action",
                {{"slot", std::string(slot)},
                 {"action", std::string(action)},
                 {"payload", payload.is_null() ? nlohmann::json::object() : payload}},
                /*droppable=*/false);
}

void NativePluginClient::notifyHostEvent(std::string_view topic, const nlohmann::json& payload) {
  enqueueNotice("notifications/dsh/host_event",
                {{"topic", std::string(topic)},
                 {"payload", payload.is_null() ? nlohmann::json::object() : payload}},
                /*droppable=*/false);
}

void NativePluginClient::notifySessionEvent(const std::string& session_id,
                                            const std::string& cwd,
                                            const compat::SessionEvent& ev) {
  nlohmann::json payload = {
      {"sessionId", session_id},
      {"cwd", cwd},
      {"event", compat::SessionStore::serializeEvent(ev)},
  };
  enqueueNotice("notifications/dsh/session_event", std::move(payload), /*droppable=*/true);
}

Result<nlohmann::json> NativePluginClient::invokeHook(std::string_view hook_name,
                                                      const nlohmann::json& payload,
                                                      std::stop_token stop,
                                                      int64_t timeout_ms) {
  if (!hasCapability("agent_hooks")) {
    return Error::make(ErrorDomain::Sandbox, "MISSING_CAPABILITY", "Plugin lacks agent_hooks capability");
  }
  auto st = ensureStarted(stop);
  if (!st) return st.error();
  std::shared_ptr<proto::rpc::JsonRpcPeer> peer_copy;
  {
    std::scoped_lock lk(start_mu_);
    peer_copy = peer_;
  }
  if (!peer_copy) return Error::make(ErrorDomain::Mcp, "PLUGIN_OFFLINE", "Native plugin is offline");
  return peer_copy->callClient("dsh/hook/invoke",
                               {{"hook", std::string(hook_name)},
                                {"payload", payload.is_null() ? nlohmann::json::object() : payload}},
                               stop, timeout_ms > 0 ? timeout_ms : 3'000);
}

Result<nlohmann::json> NativePluginClient::invokeCommand(std::string_view command_name,
                                                         const nlohmann::json& args_payload,
                                                         std::stop_token stop) {
  if (!hasCapability("commands_dynamic")) {
    return Error::make(ErrorDomain::Sandbox, "MISSING_CAPABILITY", "Plugin lacks commands_dynamic capability");
  }
  auto st = ensureStarted(stop);
  if (!st) return st.error();
  std::shared_ptr<proto::rpc::JsonRpcPeer> peer_copy;
  {
    std::scoped_lock lk(start_mu_);
    peer_copy = peer_;
  }
  if (!peer_copy) return Error::make(ErrorDomain::Mcp, "PLUGIN_OFFLINE", "Native plugin is offline");
  return peer_copy->callClient("dsh/command/invoke",
                               {{"command", std::string(command_name)},
                                {"payload", args_payload.is_null() ? nlohmann::json::object() : args_payload}},
                               stop, 30'000);
}

bool NativePluginClient::notifyConfigChanged(const nlohmann::json& new_config) {
  std::shared_ptr<proto::rpc::JsonRpcPeer> peer_copy;
  {
    std::scoped_lock lk(start_mu_);
    spec_.initial_config = new_config;
    if (!started_ || stopping_.load(std::memory_order_acquire)) return true;
    peer_copy = peer_;
  }
  if (peer_copy) {
    (void)peer_copy->notifyClient("notifications/dsh/config_changed", {{"config", new_config}});
  }
  return true;
}

Result<std::string> NativePluginClient::callTool(std::string_view tool_name,
                                                 const nlohmann::json& arguments,
                                                 std::stop_token stop) {
  auto st = ensureStarted(stop);
  if (!st) return st.error();
  std::shared_ptr<proto::rpc::JsonRpcPeer> peer_copy;
  {
    std::scoped_lock lk(start_mu_);
    peer_copy = peer_;
  }
  if (!peer_copy) return Error::make(ErrorDomain::Mcp, "PLUGIN_OFFLINE", "Native plugin is offline");
  auto res = peer_copy->callClient("tools/call",
                                   {{"name", std::string(tool_name)},
                                    {"arguments", arguments.is_object() ? arguments : nlohmann::json::object()}},
                                   stop);
  if (!res) return res.error();

  std::string out;
  if (res.value().is_object() && res.value().contains("content") && res.value()["content"].is_array()) {
    for (const auto& c : res.value()["content"]) {
      if (c.is_object() && c.contains("text") && c["text"].is_string()) {
        if (!out.empty()) out.push_back('\n');
        out.append(c["text"].get<std::string>());
      }
    }
  }
  if (out.empty()) out = res.value().dump();
  return out;
}

void NativePluginClient::unregisterMountedTools() {
  std::vector<std::string> names;
  {
    std::scoped_lock lk(tools_mu_);
    names.swap(mounted_tool_names_);
  }
  if (deps_.tools) {
    for (const auto& n : names) deps_.tools->unregisterTool(n);
  }
}

void NativePluginClient::closeProcessHandles(const std::shared_ptr<ProcessHandles>& proc, bool force_kill) {
  if (!proc) return;
  // 先置写中止标记唤醒在途有界写，再持 stdin_mu 排他关闭写句柄，杜绝并发 CloseHandle / CancelIoEx 竞态
  proc->write_aborted.store(true, std::memory_order_release);
  {
    std::scoped_lock wlk(proc->stdin_mu);
#ifdef _WIN32
    if (proc->stdin_write) {
      CloseHandle(proc->stdin_write);
      proc->stdin_write = nullptr;
    }
#else
    if (proc->stdin_fd >= 0) {
      ::close(proc->stdin_fd);
      proc->stdin_fd = -1;
    }
#endif
  }

  if (proc->proc_terminated.exchange(true, std::memory_order_acq_rel)) return;
#ifdef _WIN32
  if (proc->process) {
    if (WaitForSingleObject(proc->process, force_kill ? 100 : 300) == WAIT_TIMEOUT) {
      TerminateProcess(proc->process, 1);
      WaitForSingleObject(proc->process, 300);
    }
    CloseHandle(proc->process);
    proc->process = nullptr;
  }
  // 关闭带 KILL_ON_JOB_CLOSE 的 Job Object 回收整棵子进程树，使 stdout/stderr 读端自然收到 EOF 后由析构释放
  if (proc->job) {
    CloseHandle(proc->job);
    proc->job = nullptr;
  }
#else
  if (proc->pid > 0) {
    int status = 0;
    bool exited = false;
    for (int i = 0; i < 10; ++i) {
      if (::waitpid(proc->pid, &status, WNOHANG) > 0) { exited = true; break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (!exited) {
      const int sig = force_kill ? SIGKILL : SIGTERM;
      if (::kill(-proc->pid, sig) != 0) (void)::kill(proc->pid, sig);
      for (int i = 0; i < 20; ++i) {
        if (::waitpid(proc->pid, &status, WNOHANG) > 0) { exited = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    }
    if (!exited) {
      if (::kill(-proc->pid, SIGKILL) != 0) (void)::kill(proc->pid, SIGKILL);
      ::waitpid(proc->pid, &status, 0);
    }
    proc->pid = -1;
  }
#endif
}

void NativePluginClient::teardownInstanceLocked(std::unique_lock<std::mutex>& lk, bool graceful_rpc) {
  auto old_peer = std::move(peer_);
  auto old_chan = std::move(channel_);
  auto old_proc = std::move(proc_);
  std::thread old_event = std::move(event_thread_);
  std::thread old_reader = std::move(reader_thread_);
  std::thread old_stderr = std::move(stderr_thread_);
  started_ = false;
  {
    std::scoped_lock elk(event_mu_);
    if (old_proc) old_proc->stopped.store(true, std::memory_order_release);
    event_queue_.clear();
  }
  lk.unlock();

  if (graceful_rpc && old_peer && !crashed_.load(std::memory_order_acquire)) {
    (void)old_peer->callClient("dsh/shutdown", nlohmann::json::object(), {}, 350);
  }
  if (old_peer) old_peer->close();
  event_cv_.notify_all();
  if (old_chan) old_chan->close();
  closeProcessHandles(old_proc, true);

  const auto self_tid = std::this_thread::get_id();
  if (old_event.joinable() && old_event.get_id() != self_tid) old_event.join();
  if (old_reader.joinable() && old_reader.get_id() != self_tid) old_reader.join();
  if (old_stderr.joinable() && old_stderr.get_id() != self_tid) old_stderr.join();

  old_peer.reset();
  old_chan.reset();
  old_proc.reset();

  lk.lock();
}

void NativePluginClient::shutdown() {
  if (stopping_.exchange(true, std::memory_order_acq_rel)) return;
  runtime_stop_src_.request_stop();
  unregisterMountedTools();

  std::unique_lock lk(start_mu_);
  teardownInstanceLocked(lk, /*graceful_rpc=*/true);
  owned_pool_.reset();
}

}  // namespace dsh::plugin
