#include "exec/ptc/ptc_js_runtime.h"

#include "base/utf.h"
#include "exec/ptc/ptc_ipc_protocol.h"
#include "exec/ptc/ptc_worker_client.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace dsh::exec {

namespace {

constexpr size_t kMaxSessionEnvs = 16;
constexpr size_t kMaxTotalWorkers = 32;
constexpr int kCancelGraceMs = 500;
constexpr size_t kMaxRetainedIdleToEvictScan = 64;

std::atomic<uint64_t> g_live_worker_vm_bytes{0};

// 全局活跃 worker 配额令牌：随 WorkerEntry 最后引用销毁自动释放名额并唤醒等待者
struct WorkerBudgetState {
  std::mutex mu;
  std::condition_variable cv;
  size_t active = 0;
};

struct WorkerLease {
  explicit WorkerLease(std::shared_ptr<WorkerBudgetState> b) : budget(std::move(b)) {}
  ~WorkerLease() {
    {
      std::scoped_lock lk(budget->mu);
      if (budget->active > 0) --budget->active;
    }
    budget->cv.notify_all();
  }
  std::shared_ptr<WorkerBudgetState> budget;
};

void updateEntryHeapBytesDelta(uint64_t old_bytes, uint64_t new_bytes) {
  if (old_bytes == new_bytes) return;
  if (new_bytes > old_bytes) {
    g_live_worker_vm_bytes.fetch_add(new_bytes - old_bytes, std::memory_order_relaxed);
    return;
  }
  uint64_t cur = g_live_worker_vm_bytes.load(std::memory_order_relaxed);
  const uint64_t diff = old_bytes - new_bytes;
  while (!g_live_worker_vm_bytes.compare_exchange_weak(
      cur, cur > diff ? cur - diff : 0, std::memory_order_relaxed)) {}
}

struct WorkerEntry {
  ~WorkerEntry() { updateEntryHeapBytesDelta(vm_heap_bytes, 0); }
  std::shared_ptr<PtcWorkerClient> client;
  std::shared_ptr<WorkerLease> lease;
  std::string session_id;
  std::string owner_key;
  uint64_t lru_tick = 0;
  bool busy = false;
  bool has_state = false;
  uint64_t vm_heap_bytes = 0;
};

bool isRegularFile(const std::filesystem::path& p) {
  std::error_code ec;
  return std::filesystem::is_regular_file(p, ec);
}

#ifdef _WIN32
std::filesystem::path readEnvPath(const wchar_t* name) {
  wchar_t buf[32768] = {};
  const DWORD n = GetEnvironmentVariableW(name, buf, 32768);
  if (n == 0 || n >= 32768) return {};
  return std::filesystem::path(std::wstring(buf, n));
}

std::filesystem::path currentExeDir() {
  std::vector<wchar_t> buf(32768, 0);
  const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
  if (n == 0 || n >= buf.size()) return {};
  return std::filesystem::path(std::wstring(buf.data(), n)).parent_path();
}

std::string findWorkerExecutableUtf8() {
  const auto override_path = readEnvPath(L"DSH_PTC_WORKER_EXE");
  if (!override_path.empty() && isRegularFile(override_path)) {
    return utf::wideToUtf8(override_path.lexically_normal().wstring());
  }
  const auto dir = currentExeDir();
  if (dir.empty()) return {};
  const auto c1 = dir / L"dsh_ptc_worker.exe";
  const auto c2 = (dir / L".." / L"src" / L"exec" / L"dsh_ptc_worker.exe").lexically_normal();
  const auto c3 = (dir / L".." / L"exec" / L"dsh_ptc_worker.exe").lexically_normal();
  for (const auto& candidate : {c1, c2, c3}) {
    if (isRegularFile(candidate)) return utf::wideToUtf8(candidate.wstring());
  }
  return {};
}
#else
std::string findWorkerExecutableUtf8() {
  if (const char* env = std::getenv("DSH_PTC_WORKER_EXE"); env && *env && isRegularFile(env)) {
    return std::filesystem::path(env).lexically_normal().string();
  }
  char buf[4096] = {};
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return {};
  const auto dir = std::filesystem::path(std::string(buf, static_cast<size_t>(n))).parent_path();
  const auto c1 = dir / "dsh_ptc_worker";
  const auto c2 = (dir / ".." / "src" / "exec" / "dsh_ptc_worker").lexically_normal();
  const auto c3 = (dir / ".." / "exec" / "dsh_ptc_worker").lexically_normal();
  for (const auto& candidate : {c1, c2, c3}) {
    if (isRegularFile(candidate)) return candidate.string();
  }
  return {};
}
#endif

std::string abortCodeOf(std::string_view text) {
  if (text.starts_with("CODE_RUN_TIMEOUT")) return "CODE_RUN_TIMEOUT";
  if (text.starts_with("ABORTED")) return "ABORTED";
  if (text.starts_with("CODE_RUN_FAILED")) return "CODE_RUN_FAILED";
  return "ABORTED";
}

std::shared_ptr<PtcWorkerClient> makeAndLaunchClient(const std::string& exe_utf8,
                                                     const std::string& session_id,
                                                     const std::string& owner_key,
                                                     bool ephemeral,
                                                     std::string& err) {
  auto client = std::make_shared<PtcWorkerClient>();
  PtcWorkerLaunchConfig cfg;
  cfg.executable_utf8 = exe_utf8;
  cfg.session_id = session_id;
  cfg.owner_key = owner_key;
  cfg.ephemeral = ephemeral;
  if (!client->launch(cfg, err)) return nullptr;
  return client;
}

class WorkerPtcRuntime final : public agent::IPtcRuntime {
public:
  ~WorkerPtcRuntime() override {
    std::unordered_map<std::string, std::shared_ptr<WorkerEntry>> snapshot;
    {
      std::scoped_lock lk(mu_);
      snapshot.swap(sessions_);
    }
    for (auto& [_, entry] : snapshot) {
      if (entry && entry->client) entry->client->terminate();
    }
    snapshot.clear();
  }

  std::string_view language() const noexcept override { return "typescript"; }

  void setStateLostCallback(std::function<void(std::string_view session_id)> cb) override {
    std::scoped_lock lk(state_lost_mu_);
    on_state_lost_ = std::move(cb);
  }

  bool consumeStateLost(std::string_view session_id) override {
    if (session_id.empty()) return false;
    std::scoped_lock lk(state_lost_mu_);
    return state_lost_sessions_.erase(std::string(session_id)) > 0;
  }

  void disposeSession(std::string_view session_id) override {
    std::vector<std::shared_ptr<WorkerEntry>> to_close;
    {
      std::scoped_lock lk(mu_);
      for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (it->second && it->second->session_id == session_id) {
          if (it->second->has_state) markStateLostLocked(it->second->session_id);
          to_close.push_back(std::move(it->second));
          it = sessions_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (auto& entry : to_close) {
      if (entry && entry->client) entry->client->terminate();
    }
    flushStateLostCallbacks();
  }

  void releaseOwner(std::string_view owner) override {
    if (owner.empty()) return;
    std::shared_ptr<WorkerEntry> closed;
    {
      std::scoped_lock lk(mu_);
      const auto it = sessions_.find(std::string(owner));
      if (it != sessions_.end()) {
        closed = std::move(it->second);
        sessions_.erase(it);
        if (closed && closed->has_state) markStateLostLocked(closed->session_id);
      }
    }
    if (closed && closed->client) closed->client->terminate();
    flushStateLostCallbacks();
  }

  agent::PtcProgramResult runProgram(const agent::PtcProgramRequest& req,
                                     agent::IPtcHostBridge& bridge,
                                     std::stop_token stop) override {
    const std::string owner_key = req.state_owner.empty() ? req.session_id : req.state_owner;
    if (req.reset_session_state && !owner_key.empty()) disposeOwnerSilent(owner_key);

    struct FlushOnExit {
      WorkerPtcRuntime* self;
      ~FlushOnExit() { self->flushStateLostCallbacks(); }
    } flush_guard{this};

    bool ephemeral = req.session_id.empty() || owner_key.empty() || req.ephemeral;
    std::shared_ptr<WorkerEntry> entry;
    std::shared_ptr<WorkerLease> lease;
    std::shared_ptr<WorkerEntry> stale_entry;

    // 1) 优先查找常驻 owner 环境；busy（同会话重入）或超限时回退一次性临时环境
    {
      std::scoped_lock lk(mu_);
      if (!ephemeral) {
        auto it = sessions_.find(owner_key);
        if (it != sessions_.end()) {
          if (!it->second || !it->second->client->isProcessAlive()) {
            stale_entry = std::move(it->second);
            if (stale_entry && stale_entry->has_state) markStateLostLocked(stale_entry->session_id);
            sessions_.erase(it);
          } else if (it->second->busy) {
            ephemeral = true;
          } else {
            entry = it->second;
            entry->busy = true;
            entry->lru_tick = ++lru_clock_;
            entry->session_id = req.session_id;
          }
        }
      }
      if (!entry && !ephemeral) {
        evictIdleForPoolLocked();
        if (sessions_.size() >= kMaxSessionEnvs) ephemeral = true;
      }
    }
    if (stale_entry && stale_entry->client) stale_entry->client->terminate();

    stale_entry.reset();
    const std::string worker_exe = entry ? std::string{} : findWorkerExecutableUtf8();
    if (!entry && worker_exe.empty()) {
      return {false, "CODE_RUN_UNAVAILABLE",
              "CODE_RUN_UNAVAILABLE: PTC worker executable (dsh_ptc_worker.exe) not found"};
    }

    // 配额令牌：全局 worker 数不超过 32；获取失败时短暂等待其它运行释放
    auto budget = budget_;
    if (!entry) {
      std::unique_lock blk(budget->mu);
      if (budget->active >= kMaxTotalWorkers) {
        budget->cv.wait_for(blk, std::chrono::milliseconds(3000), [&]() {
          return budget->active < kMaxTotalWorkers;
        });
      }
      if (budget->active >= kMaxTotalWorkers) {
        return {false, "CODE_RUN_BUSY",
                "CODE_RUN_FAILED: PTC worker concurrency limit reached (32 workers active)"};
      }
      lease = std::make_shared<WorkerLease>(budget);
      // 在检查配额的同一把锁下登记新进程，复用时沿用原令牌。
      ++budget->active;
    }

    if (!entry) {
      std::string launch_err;
      auto client = makeAndLaunchClient(worker_exe, req.session_id, owner_key, ephemeral, launch_err);
      if (!client) {
        return {false, "CODE_RUN_UNAVAILABLE",
                "CODE_RUN_UNAVAILABLE: failed to launch PTC worker: " + launch_err};
      }
      auto fresh = std::make_shared<WorkerEntry>();
      fresh->client = std::move(client);
      fresh->lease = lease;
      fresh->session_id = req.session_id;
      fresh->owner_key = owner_key;
      fresh->busy = true;

      if (!ephemeral) {
        std::shared_ptr<WorkerEntry> reused;
        {
          std::scoped_lock lk(mu_);
          const auto it = sessions_.find(owner_key);
          if (it == sessions_.end()) {
            fresh->lru_tick = ++lru_clock_;
            sessions_.emplace(owner_key, fresh);
            entry = fresh;
          } else if (!it->second->busy) {
            reused = it->second;
            reused->busy = true;
            reused->lru_tick = ++lru_clock_;
          } else {
            ephemeral = true;
            entry = fresh;
          }
        }
        if (reused) {
          // 另一个并发线程已建好同 owner 环境：丢弃刚拉起的 fresh worker，复用现有条目
          entry = reused;
        }
      } else {
        entry = fresh;
      }
    }

    // 2) 驱动跨进程 IPC 循环：转发 inspect/print、调用宿主桥执行工具波次、响应取消/超时
    PtcProgramResultHolder holder;
    runOneOnEntry(*entry, run_id_for(entry.get()), req, bridge, stop, ephemeral, holder);

    // 3) 收尾：更新池条目忙状态/堆指标，必要时摘除失效 worker 并触发临时 worker 回收
    bool session_still_has_state = false;
    {
      std::scoped_lock lk(mu_);
      const auto it = sessions_.find(owner_key);
      const bool still_registered = !ephemeral && it != sessions_.end() && it->second == entry;
      if (holder.remove_from_pool && still_registered) {
        sessions_.erase(it);
      }
      entry->busy = false;
      entry->lru_tick = ++lru_clock_;
      session_still_has_state = !ephemeral && entry->has_state && !holder.remove_from_pool;
    }
    if (ephemeral || holder.remove_from_pool) {
      entry->client->terminate();
      if (ephemeral) entry->client->dispose(300);
    }
    (void)session_still_has_state;
    flushStateLostCallbacks();

    agent::PtcProgramResult out = std::move(holder.result);
    out.ephemeral = ephemeral;
    return out;
  }

private:
  struct PtcProgramResultHolder {
    agent::PtcProgramResult result;
    bool remove_from_pool = false;
  };

  std::string run_id_for(WorkerEntry*) {
    return "run-" + std::to_string(next_run_seq_.fetch_add(1, std::memory_order_relaxed));
  }

  // 以下方法在 mu_ 已持有时调用，只记录到待通知列表，回调在锁外统一触发
  void markStateLostLocked(const std::string& sid) {
    if (sid.empty()) return;
    bool newly_inserted = false;
    {
      std::scoped_lock lk(state_lost_mu_);
      newly_inserted = state_lost_sessions_.insert(sid).second;
    }
    if (newly_inserted) pending_state_lost_notifications_.push_back(sid);
  }

  void flushStateLostCallbacks() {
    std::vector<std::string> to_notify;
    std::function<void(std::string_view)> cb;
    {
      std::scoped_lock lk(state_lost_mu_);
      to_notify.swap(pending_state_lost_notifications_);
      cb = on_state_lost_;
    }
    if (cb) {
      for (const auto& sid : to_notify) cb(sid);
    }
  }

  void evictIdleForPoolLocked() {
    size_t guard = 0;
    while (sessions_.size() >= kMaxSessionEnvs && guard++ < kMaxRetainedIdleToEvictScan) {
      auto oldest = sessions_.end();
      for (auto it = sessions_.begin(); it != sessions_.end(); ++it) {
        if (!it->second || it->second->busy) continue;
        if (oldest == sessions_.end() || it->second->lru_tick < oldest->second->lru_tick) oldest = it;
      }
      if (oldest == sessions_.end()) break;
      auto evicted = std::move(oldest->second);
      sessions_.erase(oldest);
      if (evicted->has_state) markStateLostLocked(evicted->session_id);
      // 先 terminate 再释放引用，使后台销毁无需等待 grace
      if (evicted->client) evicted->client->terminate();
    }
  }

  void disposeOwnerSilent(const std::string& owner_key) {
    std::shared_ptr<WorkerEntry> closed;
    {
      std::scoped_lock lk(mu_);
      const auto it = sessions_.find(owner_key);
      if (it != sessions_.end()) {
        closed = std::move(it->second);
        sessions_.erase(it);
      }
    }
    if (closed && closed->client) closed->client->terminate();
  }

  // 单轮程序执行主循环：任何未触发 worker 回包的路径均带停止/进程退出检查，保证看门狗准时生效
  void runOneOnEntry(WorkerEntry& entry,
                     const std::string& run_id,
                     const agent::PtcProgramRequest& req,
                     agent::IPtcHostBridge& bridge,
                     std::stop_token stop,
                     bool ephemeral,
                     PtcProgramResultHolder& holder) {
    auto res = &holder.result;
    res->ephemeral = ephemeral;
    if (stop.stop_requested() || !bridge.abortReason().empty()) {
      const std::string ab = bridge.abortReason();
      res->ok = false;
      res->error_code = ab.empty() ? "ABORTED" : abortCodeOf(ab);
      res->error_detail = ab.empty() ? "ABORTED: tool call aborted" : ab;
      holder.remove_from_pool = !ephemeral;
      return;
    }
    if (!entry.client->send(ptcwire::makeRunMessage(run_id, req))) {
      res->ok = false;
      res->error_code = "CODE_RUN_FAILED";
      res->error_detail = "CODE_RUN_FAILED: failed to send program to PTC worker";
      holder.remove_from_pool = true;
      return;
    }

    bool cancel_sent = false;
    std::string cancel_code, cancel_detail;
    std::chrono::steady_clock::time_point cancel_at;

    auto sendCancel = [&](std::string detail_text) {
      if (cancel_sent) return;
      if (detail_text.empty()) detail_text = "ABORTED: tool call aborted";
      cancel_code = abortCodeOf(detail_text);
      cancel_detail = detail_text;
      cancel_at = std::chrono::steady_clock::now();
      cancel_sent = true;
      (void)entry.client->send(ptcwire::makeCancelMessage(run_id, cancel_code, cancel_detail));
    };

    for (;;) {
      std::string ab = bridge.abortReason();
      if (ab.empty() && stop.stop_requested()) ab = "ABORTED: tool call aborted";
      if (!ab.empty()) sendCancel(ab);

      auto msg = entry.client->popMessage(std::chrono::milliseconds(50));
      if (!msg.has_value()) {
        if (cancel_sent && std::chrono::steady_clock::now() - cancel_at >=
                                std::chrono::milliseconds(kCancelGraceMs)) {
          entry.client->terminate();
          holder.remove_from_pool = true;
          res->ok = false;
          res->error_code = cancel_code;
          res->error_detail = cancel_detail;
          return;
        }
        if (entry.client->readerClosed() || !entry.client->isProcessAlive()) {
          holder.remove_from_pool = true;
          const std::string late_ab = bridge.abortReason();
          res->ok = false;
          if (cancel_sent || !late_ab.empty()) {
            const std::string text = !late_ab.empty() ? late_ab : cancel_detail;
            res->error_code = abortCodeOf(text);
            res->error_detail = text;
          } else {
            res->error_code = "CODE_RUN_FAILED";
            res->error_detail = "CODE_RUN_FAILED: PTC worker process exited unexpectedly";
            if (entry.has_state) {
              std::scoped_lock lk(mu_);
              markStateLostLocked(entry.session_id);
            }
          }
          return;
        }
        continue;
      }

      const std::string type = ptcwire::strOr(*msg, "type");
      if (type == "event") {
        const std::string kind = ptcwire::strOr(*msg, "kind");
        if (kind == "inspectText") bridge.recordInspectText(ptcwire::strOr(*msg, "text"));
        else if (kind == "print") bridge.recordPrintOutput(ptcwire::strOr(*msg, "text"));
        else if (kind == "inspectImage") {
          bridge.recordInspectImage(ptcwire::strOr(*msg, "hash"),
                                    ptcwire::strOr(*msg, "mediaType", "image/png"));
        } else {
          entry.client->terminate();
          holder.remove_from_pool = true;
          res->ok = false;
          res->error_code = "CODE_RUN_FAILED";
          res->error_detail = "CODE_RUN_FAILED: unknown PTC worker event kind: " + kind;
          return;
        }
      } else if (type == "toolBatch") {
        std::vector<agent::PtcSubCallSpec> specs;
        const uint64_t call_id = ptcwire::uintOr(*msg, "callId");
        if (call_id == 0 || !msg->contains("specs") ||
            !ptcwire::specsFromJson((*msg)["specs"], specs)) {
          entry.client->terminate();
          holder.remove_from_pool = true;
          res->ok = false;
          res->error_code = "CODE_RUN_FAILED";
          res->error_detail = "CODE_RUN_FAILED: malformed PTC worker toolBatch frame";
          return;
        }
        const std::string pre_ab = bridge.abortReason();
        if (!pre_ab.empty()) {
          sendCancel(pre_ab);
          continue;
        }
        // 工具波次在宿主桥内完成预检、审批、权限剥离与 IExecutionWorld 路由
        auto outcomes = bridge.invokeParallel(specs);
        const std::string post_ab = bridge.abortReason();
        if (!post_ab.empty()) {
          // 配额熔断/超时/取消不可通过 toolResult 恢复 JS catch，直接发 cancel 硬中止 worker
          sendCancel(post_ab);
        } else if (!entry.client->send(ptcwire::makeToolResultMessage(run_id, call_id, outcomes))) {
          holder.remove_from_pool = true;
          res->ok = false;
          res->error_code = "CODE_RUN_FAILED";
          res->error_detail = "CODE_RUN_FAILED: lost IPC connection to PTC worker";
          return;
        }
      } else if (type == "runResult") {
        if (ptcwire::strOr(*msg, "runId") != run_id) {
          entry.client->terminate();
          holder.remove_from_pool = true;
          res->ok = false;
          res->error_code = "CODE_RUN_FAILED";
          res->error_detail = "CODE_RUN_FAILED: mismatched runId from PTC worker";
          return;
        }
        {
          std::scoped_lock lk(mu_);
          entry.has_state = ptcwire::boolOr(*msg, "hasState");
          const uint64_t new_heap = ptcwire::uintOr(*msg, "vmHeapBytes");
          updateEntryHeapBytesDelta(entry.vm_heap_bytes, new_heap);
          entry.vm_heap_bytes = new_heap;
          if (ptcwire::boolOr(*msg, "stateInvalidated")) {
            markStateLostLocked(entry.session_id);
          } else {
            std::scoped_lock lk2(state_lost_mu_);
            state_lost_sessions_.erase(entry.session_id);
          }
        }
        res->ok = ptcwire::boolOr(*msg, "ok");
        res->error_code = ptcwire::strOr(*msg, "errorCode");
        res->error_detail = ptcwire::strOr(*msg, "errorDetail");
        return;
      } else {
        entry.client->terminate();
        holder.remove_from_pool = true;
        res->ok = false;
        res->error_code = "CODE_RUN_FAILED";
        res->error_detail = "CODE_RUN_FAILED: unexpected PTC worker frame type: " + type;
        return;
      }
    }
  }

  mutable std::mutex mu_;
  uint64_t lru_clock_ = 0;
  std::unordered_map<std::string, std::shared_ptr<WorkerEntry>> sessions_;
  std::shared_ptr<WorkerBudgetState> budget_ = std::make_shared<WorkerBudgetState>();
  std::atomic<uint64_t> next_run_seq_{1};

  std::mutex state_lost_mu_;
  std::unordered_set<std::string> state_lost_sessions_;
  std::vector<std::string> pending_state_lost_notifications_;
  std::function<void(std::string_view)> on_state_lost_;
};

}  // namespace

std::shared_ptr<agent::IPtcRuntime> makeQuickJsPtcRuntime() {
  return std::make_shared<WorkerPtcRuntime>();
}

size_t quickJsPtcTotalMemoryBytes() {
  // 汇总所有仍存活的 WorkerPtcRuntime 常驻会话最近一次上报的 VM 堆字节数（供压测核对无泄漏）
  const uint64_t total = g_live_worker_vm_bytes.load(std::memory_order_relaxed);
  return static_cast<size_t>(std::min<uint64_t>(total, std::numeric_limits<size_t>::max()));
}

}  // namespace dsh::exec
