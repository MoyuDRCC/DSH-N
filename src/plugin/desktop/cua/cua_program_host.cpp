#include "plugin/desktop/cua/cua_program_host.h"

#include "agent/ptc_executor.h"
#include "exec/ptc/ptc_js_runtime.h"
#include "plugin/desktop/cua/cua_ptc_bridge.h"
#include "llm/types.h"

#include <algorithm>
#include <utility>

namespace dsh::plugin::cua {

namespace {

agent::PtcExecutorConfig standaloneExecutorConfig(const CuaStandaloneRunCodeConfig& src) {
  agent::PtcExecutorConfig cfg;
  cfg.default_timeout_ms = src.default_timeout_ms;
  cfg.max_timeout_ms = src.max_timeout_ms;
  cfg.max_sub_calls_per_minute = src.max_sub_calls_per_minute;
  cfg.max_parallel_sub_calls = src.max_parallel_sub_calls;
  cfg.max_output_bytes = src.max_output_bytes;
  return cfg;
}

llm::Message stateLostReminder() {
  llm::Message rem;
  rem.role = llm::Message::Role::User;
  llm::ContentBlock blk;
  blk.type = llm::ContentBlock::Type::Text;
  blk.text = "<system-reminder>This session has a fresh persistent TypeScript environment for `cua_run_code`. "
             "Recreate variables, functions, and object handles before using them.</system-reminder>";
  rem.content.push_back(std::move(blk));
  return rem;
}

}  // namespace

CuaProgramHost::CuaProgramHost(std::shared_ptr<CuaRuntimeHub> hub)
    : hub_(std::move(hub)), runtime_(dsh::exec::makeQuickJsPtcRuntime()) {}

CuaProgramHost::~CuaProgramHost() {
  alive_->store(false);
  shutdown();
}

std::shared_ptr<std::mutex> CuaProgramHost::lockForSession(std::string_view session_id) {
  std::scoped_lock lk(mu_);
  auto it = session_locks_.find(std::string(session_id));
  if (it != session_locks_.end()) {
    if (auto existing = it->second.lock()) return existing;
  }
  auto created = std::make_shared<std::mutex>();
  session_locks_[std::string(session_id)] = created;
  return created;
}

agent::ToolResult CuaProgramHost::run(const agent::ToolExecutionContext& ctx, const nlohmann::json& args) {
  if (!ctx.batch_env) return {"CUA_RUNTIME_UNAVAILABLE: cua_run_code requires an active execution batch", true};
  if (ctx.session_id.empty()) return {"INVALID_ARGS: session_id is required", true};
  if (ctx.stop.stop_requested()) return {"ABORTED: tool call aborted", true};

  auto session_lock = lockForSession(ctx.session_id);
  std::unique_lock<std::mutex> serial(*session_lock);
  if (ctx.stop.stop_requested()) return {"ABORTED: tool call aborted", true};

  auto run_stop = std::make_shared<std::stop_source>();
  std::shared_ptr<agent::IPtcRuntime> runtime;
  std::vector<std::string> extension_tools;
  std::vector<std::string> extension_initializers;
  {
    std::scoped_lock lk(mu_);
    if (shut_down_) return {"CUA_RUNTIME_UNAVAILABLE: CUA program host is shutting down", true};
    // 扩展变更后在下一次执行前重建运行时（活动程序持有旧 runtime，不受影响）
    if (runtime_dirty_ && !swapRuntimeLocked()) {
      return {"CUA_PROGRAM_EXTENSION_FAILED: " + extension_error_, true};
    }
    runtime = runtime_;
    if (!runtime) return {"CUA_RUNTIME_UNAVAILABLE: CUA program runtime is not mounted", true};
    collectExtensionsLocked(extension_tools, extension_initializers);
    runs_[ctx.session_id] = RunState{run_stop};
    known_sessions_.insert(ctx.session_id);
    ++active_runs_;
  }
  // 运行期间持有 runtime 的共享所有权；shutdown 必须等待 active_runs_ 归零后才 dispose/reset
  struct ActiveRunGuard {
    CuaProgramHost* host;
    ~ActiveRunGuard() {
      {
        std::scoped_lock lk(host->mu_);
        --host->active_runs_;
      }
      host->runs_cv_.notify_all();
    }
  } active_guard{this};
  std::stop_callback cancel_forward(ctx.stop, [run_stop]() { run_stop->request_stop(); });

  // 在隔离副本中使用独立 runtime，并把内部工具集收窄为 cua（cua_run_code 不递归暴露自身）
  agent::BatchExecutionEnv env = *ctx.batch_env;
  env.execution_mode = agent::ToolExecutionMode::Ptc;
  env.ptc_runtime = runtime.get();
  env.tool_filter.allow_only = {"cua"};
  for (const auto& name : extension_tools) {
    if (!name.empty()) env.tool_filter.allow_only.insert(name);
  }
  env.tool_filter.deny.clear();

  auto cfg = standaloneExecutorConfig(hub_->config().standalone_run_code);
  // 对象 API 初始化脚本由 PTC 宿主按会话环境首次运行前安装，不拼入用户源码，避免错误行号整体偏移
  cfg.facade_bootstraps.emplace_back("cua", buildCuaProgramInitializerJs(extension_initializers));
  agent::ToolResult out;
  try {
    out = agent::PtcToolExecutor::executeRunCode(ctx.call_id, args, env, run_stop->get_token(), cfg, "cua_run_code");
  } catch (const std::exception& ex) {
    out.is_error = true;
    out.output = std::string("CUA_PROGRAM_EXCEPTION: ") + ex.what();
  }

  const bool stop_requested = run_stop->stop_requested() || ctx.stop.stop_requested();
  const bool timed_out = out.is_error && out.output.rfind("CODE_RUN_TIMEOUT", 0) == 0;
  // 任何 is_error（JS 异常、悬空 Promise、配额熔断等）都可能留下半执行状态或仍按住的输入，统一释放
  const bool release_needed = stop_requested || timed_out || out.is_error;
  {
    std::scoped_lock lk(mu_);
    auto it = runs_.find(ctx.session_id);
    if (it != runs_.end() && it->second.stop == run_stop) runs_.erase(it);
  }

  if (release_needed) {
    runtime->disposeSession(ctx.session_id);
    // releaseProgram 经 native releaseHeldInputs 释放并返回条目；在清理发生时告知本次已松开的输入。
    const std::string released_notice = renderCuaHeldInputsNotice(hub_->releaseProgram(ctx.session_id), true);
    if (!released_notice.empty()) {
      llm::Message rem;
      rem.role = llm::Message::Role::User;
      llm::ContentBlock blk;
      blk.type = llm::ContentBlock::Type::Text;
      blk.text = released_notice;
      rem.content.push_back(std::move(blk));
      out.deferred_messages.push_back(std::move(rem));
    }
    std::scoped_lock lk(mu_);
    known_sessions_.erase(ctx.session_id);
  }
  const bool runtime_state_lost = runtime->consumeStateLost(ctx.session_id);
  bool rebuild_state_lost = false;
  {
    std::scoped_lock lk(mu_);
    rebuild_state_lost = state_lost_sessions_.erase(ctx.session_id) > 0;
  }
  if (runtime_state_lost || rebuild_state_lost) out.deferred_messages.push_back(stateLostReminder());
  return out;
}

void CuaProgramHost::requestRelease(std::string_view session_id) {
  if (session_id.empty()) return;
  const std::string sid(session_id);
  std::shared_ptr<std::stop_source> stop;
  std::shared_ptr<agent::IPtcRuntime> runtime;
  {
    std::scoped_lock lk(mu_);
    if (auto it = runs_.find(sid); it != runs_.end()) stop = it->second.stop;
    runtime = runtime_;
  }
  if (stop) stop->request_stop();
  if (runtime) runtime->disposeSession(session_id);
  if (hub_) hub_->releaseProgram(session_id);
  {
    std::scoped_lock lk(mu_);
    // 运行中的会话由 run() 收尾负责清理登记，这里不能提前移除
    if (runs_.find(sid) == runs_.end()) known_sessions_.erase(sid);
  }
}

void CuaProgramHost::requestReleaseAll() {
  std::vector<std::string> sessions;
  {
    std::scoped_lock lk(mu_);
    sessions.assign(known_sessions_.begin(), known_sessions_.end());
    for (const auto& [sid, state] : runs_) {
      if (state.stop) state.stop->request_stop();
    }
  }
  for (const auto& sid : sessions) requestRelease(sid);
}

void CuaProgramHost::shutdown() {
  std::vector<std::pair<std::string, std::shared_ptr<std::stop_source>>> active;
  std::vector<std::string> known;
  std::shared_ptr<agent::IPtcRuntime> runtime;
  {
    std::unique_lock lk(mu_);
    if (shut_down_) return;
    shut_down_ = true;
    active.reserve(runs_.size());
    for (const auto& [sid, state] : runs_) active.emplace_back(sid, state.stop);
    known.assign(known_sessions_.begin(), known_sessions_.end());
    runs_.clear();
  }
  for (const auto& [sid, stop] : active) {
    (void)sid;
    if (stop) stop->request_stop();
  }
  // 等待所有 run() 完全退出后再释放 runtime，避免 env.ptc_runtime 裸指针悬空
  {
    std::unique_lock lk(mu_);
    runs_cv_.wait(lk, [this] { return active_runs_ == 0; });
    runtime = runtime_;
    runtime_.reset();
  }
  for (const auto& sid : known) {
    if (runtime) runtime->disposeSession(sid);
    if (hub_) hub_->releaseProgram(sid);
  }
  {
    std::scoped_lock lk(mu_);
    known_sessions_.clear();
    state_lost_sessions_.clear();
  }
}

size_t CuaProgramHost::knownSessionCount() const {
  std::scoped_lock lk(mu_);
  return known_sessions_.size();
}

bool CuaProgramHost::swapRuntimeLocked() {
  std::shared_ptr<agent::IPtcRuntime> fresh;
  try {
    fresh = dsh::exec::makeQuickJsPtcRuntime();
  } catch (const std::exception& ex) {
    extension_error_ = ex.what();
    return false;
  } catch (...) {
    extension_error_ = "CUA program runtime creation failed";
    return false;
  }
  if (!fresh) {
    extension_error_ = "CUA program runtime is not available";
    return false;
  }
  if (runtime_) {
    // 运行时替换后所有会话的持久环境都会丢失；活动程序结束前仍持有旧 runtime
    state_lost_sessions_.insert(known_sessions_.begin(), known_sessions_.end());
    // 仅为不在运行中的会话丢弃旧环境；活动程序结束时仍使用其持有的旧 runtime
    std::vector<std::string> dispose_ids;
    for (const auto& sid : known_sessions_) {
      if (runs_.find(sid) == runs_.end()) dispose_ids.push_back(sid);
    }
    for (const auto& sid : dispose_ids) {
      runtime_->disposeSession(sid);
      // 丢弃旧环境的同时释放该程序仍按住的输入，避免重建后遗留粘滞键
      known_sessions_.erase(sid);
      if (hub_) hub_->releaseProgram(sid);
    }
  }
  runtime_ = std::move(fresh);
  runtime_dirty_ = false;
  extension_error_.clear();
  return true;
}

void CuaProgramHost::collectExtensionsLocked(std::vector<std::string>& tool_names,
                                             std::vector<std::string>& initializers) const {
  for (const auto& entry : extensions_) {
    if (!entry.extension.tool_name.empty()) tool_names.push_back(entry.extension.tool_name);
    initializers.push_back(entry.extension.initializer);
  }
}

std::function<void()> CuaProgramHost::registerExtension(CuaProgramExtension extension) {
  auto alive = alive_;
  if (extension.initializer.empty()) {
    std::scoped_lock lk(mu_);
    extension_error_ = "initializer is required for a CUA program extension";
    return []() {};
  }
  const std::string key = extension.tool_name + "\n" + extension.initializer;
  auto disposed = std::make_shared<std::atomic<bool>>(false);
  {
    std::scoped_lock lk(mu_);
    if (shut_down_) return []() {};
    auto it = std::find_if(extensions_.begin(), extensions_.end(),
                           [&](const ExtensionEntry& e) { return e.key == key; });
    if (it == extensions_.end()) {
      extensions_.push_back(ExtensionEntry{key, std::move(extension), 1});
      ++extension_generation_;
      runtime_dirty_ = true;
      if (active_runs_ == 0) (void)swapRuntimeLocked();
    } else {
      ++it->count;
    }
  }
  return [this, alive, key, disposed]() {
    if (!alive->load() || disposed->exchange(true)) return;
    std::scoped_lock lk(mu_);
    if (shut_down_) return;
    auto it = std::find_if(extensions_.begin(), extensions_.end(),
                           [&](const ExtensionEntry& e) { return e.key == key; });
    if (it == extensions_.end()) return;
    if (--it->count > 0) return;
    extensions_.erase(it);
    ++extension_generation_;
    runtime_dirty_ = true;
    if (active_runs_ == 0) (void)swapRuntimeLocked();
  };
}

std::string CuaProgramHost::extensionError() const {
  std::scoped_lock lk(mu_);
  return extension_error_;
}

uint64_t CuaProgramHost::extensionGeneration() const {
  std::scoped_lock lk(mu_);
  return extension_generation_;
}

}  // namespace dsh::plugin::cua
