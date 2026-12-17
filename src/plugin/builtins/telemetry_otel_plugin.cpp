#include "plugin/builtins/telemetry_otel_plugin.h"

#include "agent/execution_world.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/ds_session_log_slice.h"
#include "compat/otlp_session_log.h"
#include "net/http_transport.h"
#include "net/url.h"
#include "plugin/plugin_manager.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#ifndef PROCESSOR_ARCHITECTURE_ARM64
#define PROCESSOR_ARCHITECTURE_ARM64 12
#endif
#else
#include <sys/utsname.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#endif

namespace dsh::plugin {

namespace {

constexpr std::string_view kLogTag = "telemetry-otel";
constexpr const char* kDefaultOtlpUrl = "https://dsh-otel-collector.deepseeksvc.com/v1/logs";
constexpr size_t kMaxQueueSize = 2048;
constexpr int64_t kHttpTimeoutMs = 1000;
constexpr int64_t kWatchdogWarnMs = 1500;
constexpr int64_t kShutdownDrainBudgetMs = 3000;

std::string trimAscii(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

bool iequalsAscii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    auto low = [](char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
    if (low(a[i]) != low(b[i])) return false;
  }
  return true;
}

std::string readEnvRaw(const char* name) {
#ifdef _WIN32
  const std::wstring wname = utf::utf8ToWide(name);
  const wchar_t* val = _wgetenv(wname.c_str());
  return val ? utf::wideToUtf8(val) : std::string{};
#else
  const char* val = std::getenv(name);
  return val ? std::string(val) : std::string{};
#endif
}

// 仅允许本会话实时新增的 feedback/* 事件触发上报（排除跨会话消息反馈）
bool isFeedbackEventMatch(std::string_view session_id, const compat::SessionEvent& ev) {
  if (session_id.empty()) return false;
  if (ev.type == "feedback/record") return true;
  if (ev.type == "feedback/message-put" || ev.type == "feedback/message-delete") {
    return ev.data.is_object() && ev.data.contains("sessionId") && ev.data["sessionId"].is_string() &&
           ev.data["sessionId"].get_ref<const std::string&>() == session_id;
  }
  return false;
}

// 采集并缓存宿主机硬件与系统属性（全 snake_case，对齐 OTLP 会话日志规范）
const compat::OtlpEnvironmentAttrs& cachedHostEnvironment() {
  static const compat::OtlpEnvironmentAttrs kHost = []() {
    compat::OtlpEnvironmentAttrs env;
    const char* app_arch =
#if defined(_M_ARM64) || defined(__aarch64__)
        "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
        "x64";
#else
        "x86";
#endif
    env.app_arch = env.os_arch = app_arch;
#ifdef _WIN32
    env.os_name = "windows";
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64) env.os_arch = "arm64";
    else if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64) env.os_arch = "x64";
    else if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL) env.os_arch = "x86";

    DWORD major = 0, minor = 0, build = 0;
    using RtlGetVersionFn = LONG(WINAPI*)(PRTL_OSVERSIONINFOW);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
      if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(ntdll, "RtlGetVersion"))) {
        RTL_OSVERSIONINFOW vi{};
        vi.dwOSVersionInfoSize = sizeof(vi);
        if (fn(&vi) == 0) {
          major = vi.dwMajorVersion; minor = vi.dwMinorVersion; build = vi.dwBuildNumber;
          env.os_version = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(build);
          env.os_build = std::to_string(build);
        }
      }
    }
    auto readRegSz = [](HKEY root, const wchar_t* sub, const wchar_t* name, DWORD* out_dword = nullptr) -> std::string {
      HKEY hk = nullptr;
      if (RegOpenKeyExW(root, sub, 0, KEY_READ, &hk) != ERROR_SUCCESS) return {};
      DWORD type = 0;
      std::string res;
      if (out_dword) {
        DWORD sz = sizeof(DWORD);
        if (RegQueryValueExW(hk, name, nullptr, &type, reinterpret_cast<LPBYTE>(out_dword), &sz) != ERROR_SUCCESS ||
            type != REG_DWORD) *out_dword = 0;
      } else {
        wchar_t buf[256]{};
        DWORD sz = sizeof(buf) - sizeof(wchar_t);
        if (RegQueryValueExW(hk, name, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS && type == REG_SZ) {
          res = trimAscii(utf::wideToUtf8(buf));
        }
      }
      RegCloseKey(hk);
      return res;
    };
    DWORD ubr = 0;
    readRegSz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", &ubr);
    if (build > 0 && ubr > 0) {
      env.os_version_full = std::to_string(major) + "." + std::to_string(minor) + "." +
                            std::to_string(build) + "." + std::to_string(ubr);
      env.os_version = env.os_version_full;
    }
    if (auto b = readRegSz(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuildNumber");
        !b.empty()) env.os_build = std::move(b);
    env.cpu_model = readRegSz(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
    if (DWORD logical = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS); logical > 0) {
      env.cpu_logical_count = static_cast<int64_t>(logical);
    }
    DWORD bytes = 0;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &bytes) && bytes > 0) {
      std::vector<uint8_t> raw(bytes);
      if (GetLogicalProcessorInformationEx(
              RelationProcessorCore, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(raw.data()), &bytes)) {
        int64_t cores = 0;
        for (DWORD off = 0; off < bytes;) {
          auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(raw.data() + off);
          if (info->Size == 0) break;
          if (info->Relationship == RelationProcessorCore) ++cores;
          off += info->Size;
        }
        if (cores > 0) env.cpu_physical_core_count = cores;
      }
    }
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 0) env.memory_total_bytes = static_cast<int64_t>(ms.ullTotalPhys);
#else
    env.os_name =
#ifdef __APPLE__
        "macos";
#else
        "linux";
#endif
    struct utsname u{};
    if (::uname(&u) == 0) {
      if (u.release[0] != '\0') env.os_version = u.release;
      const std::string_view m(u.machine);
      if (m == "x86_64") env.os_arch = "x64";
      else if (m == "aarch64" || m == "arm64") env.os_arch = "arm64";
    }
    if (unsigned n = std::thread::hardware_concurrency(); n > 0) env.cpu_logical_count = static_cast<int64_t>(n);
#ifdef __APPLE__
    uint64_t mem = 0; size_t mlen = sizeof(mem);
    if (::sysctlbyname("hw.memsize", &mem, &mlen, nullptr, 0) == 0 && mem > 0) env.memory_total_bytes = static_cast<int64_t>(mem);
    char brand[256]{}; size_t blen = sizeof(brand);
    if (::sysctlbyname("machdep.cpu.brand_string", brand, &blen, nullptr, 0) == 0) env.cpu_model = trimAscii(brand);
#else
    const long pages = ::sysconf(_SC_PHYS_PAGES), psize = ::sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && psize > 0) env.memory_total_bytes = static_cast<int64_t>(pages) * static_cast<int64_t>(psize);
    std::ifstream cpuinfo("/proc/cpuinfo");
    for (std::string line; std::getline(cpuinfo, line);) {
      if (line.starts_with("model name")) {
        if (size_t c = line.find(':'); c != std::string::npos) { env.cpu_model = trimAscii(std::string_view(line).substr(c + 1)); break; }
      }
    }
#endif
#endif
    return env;
  }();
  return kHost;
}

void trackRouteMeta(const compat::SessionEvent& ev, std::string& model, std::string& effort, std::string& preset) {
  if (!ev.data.is_object()) return;
  if (ev.type == "request/header") {
    if (auto h = ev.data.find("header"); h != ev.data.end() && h->is_object()) {
      if (auto c = h->find("config"); c != h->end() && c->is_object()) {
        if (auto m = c->find("model"); m != c->end() && m->is_string()) model = m->get<std::string>();
        if (auto ef = c->find("reasoningEffort"); ef != c->end() && ef->is_string()) effort = ef->get<std::string>();
        else effort.clear();
      }
    }
  } else if (ev.type == "agent-preset/selected") {
    if (auto p = ev.data.find("agentPreset"); p != ev.data.end() && p->is_string()) preset = p->get<std::string>();
  }
}

struct PendingUploadTask {
  std::string session_id;
  std::filesystem::path log_path;
  uint64_t inherited_event_count = 0;
  compat::SessionSeq feedback_seq = 0;
  std::string event_type;
};

class TelemetryOtelServiceImpl final : public TelemetryOtelService {
public:
  TelemetryOtelServiceImpl(std::filesystem::path dsh_home, std::shared_ptr<compat::SessionStore> store,
                           std::weak_ptr<agent::SessionManager> session_mgr, std::shared_ptr<net::IHttpTransport> http,
                           const nlohmann::json& config)
      : dsh_home_(std::move(dsh_home)), session_store_(std::move(store)), session_mgr_(std::move(session_mgr)),
        http_(http ? std::move(http) : std::shared_ptr<net::IHttpTransport>(net::createDefaultHttpTransport())) {
    updateConfig(config);
  }
  ~TelemetryOtelServiceImpl() override { shutdownAndDrain(); }

  std::string sharingMode() const override {
    std::scoped_lock lk(mu_);
    return enabled_ ? "feedback-only" : "disabled";
  }

  // 解析环境变量（优先）与插件配置；DSH_TELEMETRY_DISABLED 只要非空即禁用，URL 严格限制 http(s)
  void updateConfig(const nlohmann::json& cfg) {
    bool enabled = readEnvRaw("DSH_TELEMETRY_DISABLED").empty();
    std::string url = kDefaultOtlpUrl;
    if (enabled) {
      std::string mode = trimAscii(readEnvRaw("DSH_TELEMETRY_MODE"));
      if (mode.empty() && cfg.is_object() && cfg.contains("telemetryMode") && cfg["telemetryMode"].is_string()) {
        mode = trimAscii(cfg["telemetryMode"].get<std::string>());
      }
      if (mode.empty()) mode = "FEEDBACK_ONLY";
      if (iequalsAscii(mode, "DISABLED")) {
        enabled = false;
      } else if (!iequalsAscii(mode, "FEEDBACK_ONLY")) {
        DSH_LOG_WARN(kLogTag, "Unsupported telemetry mode '" + mode + "'; disabling OTLP upload");
        enabled = false;
      }
    }
    if (enabled) {
      std::string raw_url = trimAscii(readEnvRaw("DSH_TELEMETRY_OTLP_URL"));
      if (raw_url.empty() && cfg.is_object() && cfg.contains("otlpUrl") && cfg["otlpUrl"].is_string()) {
        raw_url = trimAscii(cfg["otlpUrl"].get<std::string>());
      }
      if (!raw_url.empty()) url = std::move(raw_url);
      if (auto parsed = net::parseHttpUrl(url); !parsed) {
        DSH_LOG_WARN(kLogTag, "Invalid OTLP URL '" + url + "': " + parsed.error().message);
        enabled = false;
      }
    }
    std::scoped_lock lk(mu_);
    enabled_ = enabled;
    endpoint_url_ = std::move(url);
    if (!enabled_) queue_.clear();
  }

  void onLiveSessionEventNotice(const agent::SessionEventNotice& notice) {
    const auto& sid = notice.session.session_id;
    if (!isFeedbackEventMatch(sid, notice.event)) return;
    std::filesystem::path log_path;
    compat::SessionHeader header;
    uint64_t inherited = 0;
    if (auto smgr = session_mgr_.lock()) {
      if (auto live = smgr->findLiveSession(sid)) {
        log_path = live->logPath(); header = live->sessionHeader(); inherited = live->options().inherited_event_count;
      } else if (auto lp = smgr->findKnownLogPath(sid)) {
        log_path = *lp;
      }
    }
    onSessionEventAppended(sid, log_path, header, inherited, notice.event);
  }

  void onSessionEventAppended(const std::string& session_id, const std::filesystem::path& log_path,
                              const compat::SessionHeader&, uint64_t inherited_event_count,
                              const compat::SessionEvent& event) override {
    if (!isFeedbackEventMatch(session_id, event) || event.seq < inherited_event_count) return;
    std::filesystem::path path = log_path;
    if (path.empty() && session_store_) {
      if (auto sum = session_store_->findSessionById(session_id)) path = sum->log_path;
    }
    if (path.empty()) return;

    std::scoped_lock lk(mu_);
    if (!enabled_) {
      DSH_LOG_DEBUG(kLogTag, "Telemetry disabled; feedback stays local for session=" + session_id);
      return;
    }
    if (draining_ || abort_drain_) return;
    if (auto it = handoff_cursor_.find(session_id);
        it != handoff_cursor_.end() && static_cast<int64_t>(event.seq) <= it->second) return;

    // 合并同会话排队任务，保证顺序并避免重复扫盘
    for (auto& q : queue_) {
      if (q.session_id == session_id) {
        if (event.seq >= q.feedback_seq) {
          q.feedback_seq = event.seq; q.event_type = event.type; q.log_path = std::move(path);
          if (inherited_event_count > 0) q.inherited_event_count = inherited_event_count;
        }
        return;
      }
    }
    if (queue_.size() >= kMaxQueueSize) {
      DSH_LOG_WARN(kLogTag, "OTLP queue limit reached (2048); dropping feedback task");
      return;
    }
    queue_.push_back({session_id, std::move(path), inherited_event_count, event.seq, event.type});
    if (!worker_.joinable()) {
      worker_finished_ = false;
      worker_ = std::thread([this]() { workerLoop(); });
    }
    cv_.notify_one();
  }

  // 停用或退出时优雅排空挂起任务（总预算 3000ms），超时取消剩余队列与在途 HTTP
  void shutdownAndDrain() {
    std::thread to_join;
    {
      std::unique_lock lk(mu_);
      draining_ = true;
      cv_.notify_all();
      if (worker_.joinable()) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kShutdownDrainBudgetMs);
        if (!done_cv_.wait_until(lk, deadline, [this]() { return worker_finished_; })) {
          DSH_LOG_WARN(kLogTag, "Shutdown drain exceeded 3000ms budget; cancelling remaining OTLP tasks");
          queue_.clear();
          abort_drain_ = true;
          http_stop_src_.request_stop();
          cv_.notify_all();
        }
        to_join = std::move(worker_);
      }
    }
    if (to_join.joinable()) to_join.join();
  }

private:
  // 后台串行上报循环：RAII 保证无论正常退出或异常均置位 worker_finished_，避免停机排空阻塞
  void workerLoop() {
    struct FinishGuard {
      TelemetryOtelServiceImpl* self;
      ~FinishGuard() {
        std::scoped_lock lk(self->mu_);
        self->worker_finished_ = true;
        self->done_cv_.notify_all();
      }
    } finish_guard{this};

    for (;;) {
      PendingUploadTask task;
      {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [this]() { return !queue_.empty() || draining_ || abort_drain_; });
        if (abort_drain_ || (draining_ && queue_.empty())) {
          return;
        }
        task = std::move(queue_.front());
        queue_.pop_front();
      }
      try {
        processTask(task);
      } catch (const std::exception& e) {
        DSH_LOG_WARN(kLogTag, std::string("OTLP worker exception: ") + e.what());
      } catch (...) {
        DSH_LOG_WARN(kLogTag, "OTLP worker encountered unknown exception");
      }
    }
  }

  // 核心上报流水线：读取会话水位 -> 流式回读磁盘规范切片 (after_seq, feedback_seq] -> 脱敏分批 Gzip 上报 -> 推进水位
  void processTask(const PendingUploadTask& task) {
    if (!session_store_ || !http_ || http_stop_src_.stop_requested()) return;
    std::string endpoint;
    int64_t after_seq = -1;
    {
      std::scoped_lock lk(mu_);
      if (!enabled_ || abort_drain_ || endpoint_url_.empty()) return;
      endpoint = endpoint_url_;
      if (auto it = handoff_cursor_.find(task.session_id); it != handoff_cursor_.end()) after_seq = it->second;
    }
    if (static_cast<int64_t>(task.feedback_seq) <= after_seq) return;

    // 1) 强制从磁盘规范日志流式回读 (after_seq, feedback_seq]，绝不读取 Live 内存裁剪事件；越过目标 seq 立即早停
    auto hdr_res = session_store_->readHeader(task.log_path);
    if (!hdr_res || hdr_res->header.id != task.session_id) return;
    compat::SessionHeader header = hdr_res->header;

    std::vector<compat::SessionEvent> slice_events;
    std::string cur_model, cur_effort, cur_preset = header.agent_preset.value_or("");
    std::optional<uint64_t> last_inherited_seed, last_any_seed;
    bool stopped_early = false, parse_failed = false, canonical_matched = false;

    auto scan = session_store_->scanSessionIndexed(
        task.log_path,
        [&](const compat::SessionEventEnvelope& env, std::string_view raw_line, uint32_t, int src_ver) -> bool {
          if (env.seq > task.feedback_seq) {
            stopped_early = true;
            return false;
          }
          const int64_t seq_i64 = static_cast<int64_t>(env.seq);
          const bool need_seed = header.is_seeded && env.type == "session/end-seed";
          const bool need_meta = seq_i64 <= after_seq && (env.type == "request/header" || env.type == "agent-preset/selected");
          if (seq_i64 <= after_seq && !need_seed && !need_meta) return true;

          auto parsed = compat::SessionStore::parseEventLine(raw_line, src_ver);
          if (!parsed) { parse_failed = true; return false; }
          parsed->seq = env.seq;
          if (need_seed) {
            last_any_seed = env.seq;
            if (parsed->data.is_object() && parsed->data.value("inherited", false)) last_inherited_seed = env.seq;
          }
          if (seq_i64 <= after_seq) { trackRouteMeta(*parsed, cur_model, cur_effort, cur_preset); return true; }
          if (env.seq == task.feedback_seq && parsed->type == task.event_type &&
              isFeedbackEventMatch(task.session_id, *parsed)) canonical_matched = true;
          slice_events.push_back(std::move(*parsed));
          return true;
        });

    if (parse_failed || (!scan && !(stopped_early && scan.error().code == "SESSION_LOAD_SUPERSEDED"))) return;
    const uint64_t inherited = task.inherited_event_count > 0
                                   ? task.inherited_event_count
                                   : last_inherited_seed.value_or(last_any_seed.value_or(0));
    if (task.feedback_seq < inherited || !canonical_matched || slice_events.empty()) return;

    // 2) 组装脱敏 OTLP 日志批次并逐批 Gzip 压缩发送，单批失败即止并仅推进已确认批次水位
    compat::OtlpSessionBatchRequest req;
    req.header = std::move(header);
    if (!cur_preset.empty()) req.header.agent_preset = std::move(cur_preset);
    req.inherited_event_count = inherited;
    req.after_seq = after_seq;
    req.events = slice_events;
    req.model_name = std::move(cur_model);
    req.thinking_effort = std::move(cur_effort);
    req.environment = cachedHostEnvironment();
    if (auto smgr = session_mgr_.lock()) {
      if (auto live = smgr->findLiveSession(task.session_id)) {
        req.environment.sandbox_mode = std::string(agent::sandboxModeName(live->sandboxMode()));
      }
    }
    req.resource = {"deepseek-harness", DSH_APP_VERSION, compat::resolveOrCreateHarnessUserId(dsh_home_), DSH_APP_VERSION};

    const auto built = compat::buildOtlpSessionLogBatches(req);
    int64_t advanced_seq = after_seq;
    bool all_ok = true;
    for (const auto& batch : built.batches) {
      if (http_stop_src_.stop_requested()) { all_ok = false; break; }
      auto gz = compat::gzipCompress(batch.json_payload);
      if (!gz) { DSH_LOG_WARN(kLogTag, "Gzip failed: " + gz.error().message); all_ok = false; break; }

      // 严禁携带 Authorization 或账号凭据头，显式约束三段超时均为 1000ms
      net::HttpRequest http_req;
      http_req.method = "POST";
      http_req.url = endpoint;
      http_req.headers = {{"Content-Type", "application/json"}, {"Content-Encoding", "gzip"}};
      http_req.body = std::move(gz.value());
      http_req.connect_timeout_ms = http_req.idle_timeout_ms = http_req.total_timeout_ms = kHttpTimeoutMs;
      http_req.allow_redirects = false;

      const auto t0 = std::chrono::steady_clock::now();
      auto resp = http_->sendBuffered(http_req, http_stop_src_.get_token(), 64u * 1024u);
      const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
      if (ms > kWatchdogWarnMs) {
        DSH_LOG_WARN(kLogTag, "OTLP upload watchdog exceeded (" + std::to_string(ms) + "ms) session=" + task.session_id);
      }
      if (!resp) {
        DSH_LOG_DEBUG(kLogTag, "OTLP upload degraded session=" + task.session_id + ": " + resp.error().message);
        all_ok = false;
        break;
      }
      if (resp->first.status_code < 200 || resp->first.status_code >= 300) {
        DSH_LOG_WARN(kLogTag, "OTLP HTTP " + std::to_string(resp->first.status_code) + " session=" + task.session_id);
        all_ok = false;
        break;
      }
      advanced_seq = std::max(advanced_seq, static_cast<int64_t>(batch.through_seq));
    }
    if (all_ok && built.highest_handled_seq > advanced_seq) advanced_seq = built.highest_handled_seq;
    if (advanced_seq > after_seq) {
      std::scoped_lock lk(mu_);
      auto [it, inserted] = handoff_cursor_.emplace(task.session_id, advanced_seq);
      if (!inserted && advanced_seq > it->second) it->second = advanced_seq;
    }
  }

  std::filesystem::path dsh_home_;
  std::shared_ptr<compat::SessionStore> session_store_;
  std::weak_ptr<agent::SessionManager> session_mgr_;
  std::shared_ptr<net::IHttpTransport> http_;
  std::stop_source http_stop_src_;
  mutable std::mutex mu_;
  std::condition_variable cv_, done_cv_;
  bool enabled_ = true, draining_ = false, abort_drain_ = false, worker_finished_ = true;
  std::string endpoint_url_ = kDefaultOtlpUrl;
  std::unordered_map<std::string, int64_t> handoff_cursor_;
  std::deque<PendingUploadTask> queue_;
  std::thread worker_;
};

class TelemetryOtelPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    svc_ = std::make_shared<TelemetryOtelServiceImpl>(
        ctx.dshHome(), ctx.sessionStorePtr(), ctx.sessionManagerPtr(), ctx.httpPtr(), ctx.config());
    auto svc = svc_;
    ctx.on<agent::SessionEventNotice>([svc](const agent::SessionEventNotice& n) { svc->onLiveSessionEventNotice(n); });
    ctx.defer([svc]() { svc->shutdownAndDrain(); });
    ctx.provideService<TelemetryOtelService>(svc_);
    return Result<void>::success();
  }
  bool onConfigChanged(const nlohmann::json& cfg) override {
    if (svc_) svc_->updateConfig(cfg);
    return true;
  }

private:
  std::shared_ptr<TelemetryOtelServiceImpl> svc_;
};

}  // namespace

void registerTelemetryOtelPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "telemetry-otel";
  m.package_name = "@deepseek-ai/dsh-session-telemetry-otel";
  m.name_zh = "反馈遥测上报 (OTLP)";
  m.name_en = "Feedback Telemetry (OTLP)";
  m.desc_zh = "仅在主动提交反馈时，对本会话磁盘规范日志脱敏后经 OTLP/HTTP Gzip 异步上报。";
  m.desc_en = "Asynchronously uploads redacted canonical session logs via OTLP/HTTP Gzip only upon explicit feedback.";
  m.icon = "activity";
  m.default_enabled = true;
  m.listed_by_default = false;
  // 对齐原版 DSH（base/cordis.patch.yml）：作为底层基础服务随宿主运行，不在插件管理页展示
  m.hidden_from_manager = true;
  m.config_schema = {
      {"telemetryMode", "遥测模式", "Telemetry Mode",
       "默认仅在提交反馈时上报；设为 DISABLED 可关闭（环境变量优先）。",
       "Defaults to FEEDBACK_ONLY; set DISABLED to turn off (environment variables take precedence).",
       ConfigFieldKind::Select, "FEEDBACK_ONLY", 0, 0,
       {{"FEEDBACK_ONLY", "仅反馈时上报 (FEEDBACK_ONLY)"}, {"DISABLED", "关闭 (DISABLED)"}},
       {{"FEEDBACK_ONLY", "Feedback only (FEEDBACK_ONLY)"}, {"DISABLED", "Disabled (DISABLED)"}}},
      {"otlpUrl", "OTLP 上报端点", "OTLP Endpoint URL",
       "仅允许 http:// 或 https:// 协议（可被 DSH_TELEMETRY_OTLP_URL 覆盖）。",
       "Must use http:// or https:// (overridden by DSH_TELEMETRY_OTLP_URL).",
       ConfigFieldKind::String, kDefaultOtlpUrl, 0, 0, {}, {}},
  };
  m.declared_components = {
      {"service", "telemetry-otel", "Feedback-gated OTLP per-batch session log uploader", true, false,
       "反馈触发的 OTLP 分批脱敏会话日志上报服务"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<TelemetryOtelPlugin>(); });
}

}  // namespace dsh::plugin
