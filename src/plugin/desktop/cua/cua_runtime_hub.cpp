#include "plugin/desktop/cua/cua_runtime_hub.h"

#include "base/time_utils.h"
#include "compat/paths.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <algorithm>
#include <chrono>

namespace dsh::plugin::cua {

namespace {

std::filesystem::path currentExecutableDir() {
#ifdef _WIN32
  wchar_t buf[MAX_PATH]{};
  const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (n > 0 && n < MAX_PATH) return std::filesystem::path(buf).parent_path();
#endif
  return {};
}

}  // namespace

CuaRuntimeHub::CuaRuntimeHub(std::filesystem::path dsh_home)
    : dsh_home_(dsh_home.empty() ? compat::resolveDshHome() : std::move(dsh_home)),
      consent_(compat::nativeDataDir(dsh_home_)),
      yield_guard_(std::make_shared<CuaUserYieldGuard>()),
      local_backend_(yield_guard_) {
  const auto bin_dir = currentExecutableDir();
  remote_backend_.configure(CuaConfig{}, bin_dir);

  auto on_preview = [this](CuaPreviewFrame frame) {
    if (consent_.config().block_preview) return;
    {
      std::scoped_lock lk(preview_mu_);
      latest_preview_ = frame;
      // 多窗口实时预览槽位（最多保留最近 3 个活跃窗口）
      const std::string key = frame.window_id.empty() ? frame.target_title : frame.window_id;
      auto it = std::find_if(active_previews_.begin(), active_previews_.end(), [&](const CuaPreviewFrame& x) {
        const std::string xk = x.window_id.empty() ? x.target_title : x.window_id;
        return xk == key;
      });
      if (it != active_previews_.end()) {
        *it = std::move(frame);
      } else {
        active_previews_.push_back(std::move(frame));
      }
      std::sort(active_previews_.begin(), active_previews_.end(),
                [](const CuaPreviewFrame& a, const CuaPreviewFrame& b) { return a.seq > b.seq; });
      if (active_previews_.size() > 3u) active_previews_.resize(3u);
    }
    fireUiNotify();
  };
  local_backend_.setPreviewCallback(on_preview);
  local_backend_.setCastTargetCallback([this](CuaCastTarget target) {
    if (target.hwnd_val == 0) return;
    {
      std::scoped_lock lk(preview_mu_);
      if (target.last_active_ms == 0) {
        std::erase_if(local_cast_targets_, [&](const CuaCastTarget& t) { return t.hwnd_val == target.hwnd_val; });
      } else {
        if (consent_.config().block_preview) return;
        const std::string root_sid =
            target.session_id.empty() ? std::string{} : consent_.resolveRootSessionId(target.session_id);
        const std::string wid = !target.window_id.empty() ? target.window_id : formatHwndId(target.hwnd_val);
        target.session_id = root_sid;
        target.window_id = wid;
        if (target.expires_at_ms <= 0) target.expires_at_ms = target.last_active_ms + 60'000;
        // 用户在当前会话手动关闭过的窗口，在插件重启前不再自动重开投屏浮窗
        if (auto dit = dismissed_cast_windows_.find(root_sid);
            dit != dismissed_cast_windows_.end() && dit->second.contains(wid)) {
          return;
        }
        auto it = std::find_if(local_cast_targets_.begin(), local_cast_targets_.end(),
                               [&](const CuaCastTarget& t) {
                                 return t.session_id == root_sid && t.hwnd_val == target.hwnd_val;
                               });
        if (it != local_cast_targets_.end()) {
          *it = std::move(target);
        } else {
          local_cast_targets_.push_back(std::move(target));
        }
        std::sort(local_cast_targets_.begin(), local_cast_targets_.end(),
                  [](const CuaCastTarget& a, const CuaCastTarget& b) { return a.last_active_ms > b.last_active_ms; });
        // 每个会话最多保留最近 3 路实时投屏窗口（maxWindowsPerSession = 3）
        size_t per_session_count = 0;
        std::erase_if(local_cast_targets_, [&](const CuaCastTarget& t) {
          if (t.session_id != root_sid) return false;
          return (++per_session_count > 3u);
        });
      }
    }
    fireUiNotify();
  });
  remote_backend_.setPreviewCallback(on_preview);
  remote_backend_.setStatusCallback([this]() { fireUiNotify(); });
  yield_guard_->setStateChangedCallback([this]() { fireUiNotify(); });
  consent_.bindRevokeCallback([this](std::string_view sid) {
    if (sid.empty()) {
      local_backend_.releaseAllInputs();
      remote_backend_.releaseAllInputs();
      markAllAppsInactive();
    } else {
      local_backend_.clearSession(sid);
      remote_backend_.clearSession(sid);
      markSessionAppsInactive(sid);
    }
    fireUiNotify();
  });
}

CuaRuntimeHub::~CuaRuntimeHub() {
  shutdown();
}

void CuaRuntimeHub::shutdown() {
  yield_guard_->requestEmergencyStop();
  {
    std::scoped_lock lk(takeover_mu_);
    manual_takeover_ = false;
  }
  takeover_cv_.notify_all();
  local_backend_.releaseAllInputs();
  local_backend_.shutdownOverlays();
  remote_backend_.stop();
}

void CuaRuntimeHub::applyConfig(const CuaConfig& next) {
  const CuaConfig prev = consent_.config();
  const bool mode_changed = (prev.sandbox_enabled != next.sandbox_enabled) ||
                            (prev.sandbox_backend != next.sandbox_backend) ||
                            (prev.sandbox_workspace_mount != next.sandbox_workspace_mount);
  consent_.setConfig(next);
  local_backend_.setAnimationsReducedMotion(next.block_animations);
  remote_backend_.configure(next, currentExecutableDir());

  if (mode_changed) {
    // 模式切换时强制释放全部按键并清空旧会话句柄，杜绝跨环境句柄串用
    local_backend_.releaseAllInputs();
    remote_backend_.releaseAllInputs();
    consent_.clearAllHandles();
    {
      std::scoped_lock lk(takeover_mu_);
      manual_takeover_ = false;
    }
    takeover_cv_.notify_all();
    if (!next.sandbox_enabled) {
      remote_backend_.stop();
    }
  }
  if (next.block_preview) {
    std::scoped_lock lk(preview_mu_);
    active_previews_.clear();
    local_cast_targets_.clear();
    latest_preview_.reset();
  }
  fireUiNotify();
}

ICuaBackend& CuaRuntimeHub::activeBackend() {
  return consent_.config().sandbox_enabled ? static_cast<ICuaBackend&>(remote_backend_)
                                           : static_cast<ICuaBackend&>(local_backend_);
}

bool CuaRuntimeHub::ensureSandboxReady(std::string_view workspace_root, std::string& err_out, std::stop_token stop) {
  if (!consent_.config().sandbox_enabled) return true;
  if (remote_backend_.sandboxState() == CuaSandboxState::Connected) return true;
  return remote_backend_.start(workspace_root, &err_out, stop);
}

bool CuaRuntimeHub::waitWhileManualTakeover(std::stop_token stop) {
  std::stop_callback scb(stop, [this]() {
    {
      std::scoped_lock slk(takeover_mu_);
    }
    takeover_cv_.notify_all();
  });
  std::unique_lock lk(takeover_mu_);
  while (manual_takeover_ && !stop.stop_requested() && !yield_guard_->isEmergencyStopped()) {
    takeover_cv_.wait_for(lk, std::chrono::milliseconds(50));
  }
  return !stop.stop_requested() && !yield_guard_->isEmergencyStopped();
}

void CuaRuntimeHub::beginActionTrace(std::string_view action, std::string_view app_name, std::string_view win_title) {
  {
    std::scoped_lock lk(state_mu_);
    ++active_calls_;
    active_action_ = std::string(action);
    last_action_at_ms_ = nowEpochMs();
    if (!app_name.empty()) active_app_name_ = std::string(app_name);
    if (!win_title.empty()) active_window_title_ = std::string(win_title);
  }
  fireUiNotify();
}

void CuaRuntimeHub::endActionTrace() {
  {
    std::scoped_lock lk(state_mu_);
    if (active_calls_ > 0) --active_calls_;
    last_action_at_ms_ = nowEpochMs();
    if (active_calls_ == 0) active_action_.clear();
  }
  fireUiNotify();
}

void CuaRuntimeHub::recordSessionAppAccess(std::string_view session_id, const CuaAppInfo& app) {
  if (session_id.empty() || app.app_id.empty()) return;
  const std::string root_sid = consent_.resolveRootSessionId(session_id);
  const int64_t now_ms = nowEpochMs();
  std::string icon_path;
  if (!app.exe_path.empty()) {
    icon_path = extractCuaAppIconPng(app.exe_path, dsh_home_ / "cache" / "cua-icons");
  }
  {
    std::scoped_lock lk(apps_mu_);
    auto& list = session_apps_[root_sid];
    auto it = std::find_if(list.begin(), list.end(),
                           [&](const TrackedSessionAppEntry& e) { return e.app_id == app.app_id; });
    if (it != list.end()) {
      if (!app.display_name.empty()) it->display_name = app.display_name;
      if (!app.exe_path.empty()) it->exe_path = app.exe_path;
      if (!icon_path.empty()) it->icon_png_path = icon_path;
      it->has_handle = true;
      it->last_used_at_ms = now_ms;
    } else {
      list.push_back({app.app_id, app.display_name.empty() ? app.app_id : app.display_name,
                      app.exe_path, std::move(icon_path), true, now_ms});
    }
  }
  fireUiNotify();
}

void CuaRuntimeHub::recordActionMarker(double nx, double ny, std::string_view action) {
  if (nx < 0.0 || ny < 0.0) return;
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  {
    std::scoped_lock lk(state_mu_);
    last_marker_nx_ = nx;
    last_marker_ny_ = ny;
    last_marker_ms_ = now_ms;
    last_marker_action_ = std::string(action);
  }
  fireUiNotify();
}

std::vector<CuaWindowActivityNotice> CuaRuntimeHub::takeWindowActivityNotices(std::string_view session_id) {
  return local_backend_.takeWindowActivityNotices(session_id);
}

void CuaRuntimeHub::onTurnEnd(std::string_view sid) {
  if (sid.empty()) return;
  // 轮次结束：触发本会话边框与虚拟指针 1.0s 淡出，并将该会话投屏窗口剩余寿命收口至 10s（postTurnIdleMs）
  local_backend_.clearSessionVisuals(sid);
  const std::string root_sid = consent_.resolveRootSessionId(sid);
  const int64_t clamp_deadline = nowEpochMs() + 10'000;
  bool changed = false;
  {
    std::scoped_lock lk(preview_mu_);
    for (auto& t : local_cast_targets_) {
      if (t.session_id == root_sid && (t.expires_at_ms == 0 || t.expires_at_ms > clamp_deadline)) {
        t.expires_at_ms = clamp_deadline;
        changed = true;
      }
    }
  }
  if (changed) fireUiNotify();
}

void CuaRuntimeHub::clearSession(std::string_view sid) {
  if (sid.empty()) return;
  local_backend_.clearSession(sid);
  remote_backend_.clearSession(sid);
  consent_.clearSession(sid);
  markSessionAppsInactive(sid);
  {
    // 仅清理当前被销毁会话的投屏槽位与关闭记忆，避免子智能体会话结束误清父会话投屏状态
    std::scoped_lock lk(preview_mu_);
    std::erase_if(local_cast_targets_, [&](const CuaCastTarget& t) { return t.session_id == sid; });
    dismissed_cast_windows_.erase(std::string(sid));
  }
  fireUiNotify();
}

CuaEnvStatus CuaRuntimeHub::queryEnvStatus() const {
  CuaEnvStatus st = queryNativeEnvStatus();
  if (consent_.config().sandbox_enabled && remote_backend_.sandboxState() == CuaSandboxState::Connected) {
    auto r_st = const_cast<RemoteCuaBackend&>(remote_backend_).queryEnvStatus();
    r_st.sandbox_feature_available = st.sandbox_feature_available;
    return r_st;
  }
  return st;
}

std::vector<CuaAppDecisionRow> CuaRuntimeHub::listSavedAppDecisions() const {
  return consent_.listSavedAppDecisions();
}

void CuaRuntimeHub::resetSavedAppDecision(std::string_view app_id) {
  consent_.resetSavedAppDecision(app_id);
}

void CuaRuntimeHub::setUiNotify(std::function<void()> notify) {
  {
    std::scoped_lock lk(notify_mu_);
    ui_notify_ = notify;
  }
  consent_.setUiNotify(std::move(notify));
}

CuaLiveSnapshot CuaRuntimeHub::queryLiveSnapshot() const {
  const auto cfg = consent_.config();
  CuaLiveSnapshot snap;
  snap.sandbox_enabled = cfg.sandbox_enabled;
  snap.sandbox_available = isWindowsSandboxInstalled();
  snap.show_pip_enabled = cfg.show_floating_pip && !cfg.block_preview;
  snap.block_preview = cfg.block_preview;
  snap.block_animations = cfg.block_animations;
  snap.yield_enabled = cfg.yield_on_user_input;
  snap.sandbox_backend = cfg.sandbox_backend;
  snap.sandbox_workspace_mount = cfg.sandbox_workspace_mount;
  snap.mode = !cfg.sandbox_enabled
                  ? CuaExecutionMode::Local
                  : (cfg.sandbox_backend == "remote_agent" ? CuaExecutionMode::RemoteAgent
                                                           : CuaExecutionMode::WindowsSandbox);
  snap.sandbox_state = remote_backend_.sandboxState();
  snap.sandbox_status_msg = remote_backend_.statusMessage();
  snap.remote_peer_name = remote_backend_.peerName();
  snap.remote_pair_command = remote_backend_.pairCommand();

  {
    std::scoped_lock lk(state_mu_);
    snap.active_app_name = active_app_name_;
    snap.active_window_title = active_window_title_;
    snap.active_action = active_action_;
    snap.active_call_count = active_calls_;
    snap.last_action_at_ms = last_action_at_ms_;
    snap.last_marker_nx = last_marker_nx_;
    snap.last_marker_ny = last_marker_ny_;
    snap.last_marker_ms = last_marker_ms_;
    snap.last_marker_action = last_marker_action_;
  }

  bool takeover = false;
  {
    std::scoped_lock lk(takeover_mu_);
    takeover = manual_takeover_;
  }
  if (takeover) snap.run_state = CuaRunState::ManualTakeover;
  else if (yield_guard_->isPaused()) snap.run_state = CuaRunState::PausedByUser;
  else if (snap.active_call_count > 0) snap.run_state = CuaRunState::Running;
  else snap.run_state = CuaRunState::Idle;
  return snap;
}

std::optional<CuaPreviewFrame> CuaRuntimeHub::latestPreviewFrame(uint64_t after_seq) const {
  std::scoped_lock lk(preview_mu_);
  if (!latest_preview_.has_value() || latest_preview_->seq <= after_seq) return std::nullopt;
  return latest_preview_;
}

std::vector<CuaPreviewFrame> CuaRuntimeHub::listActivePreviewWindows() const {
  if (consent_.config().block_preview) return {};
  const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
  std::scoped_lock lk(preview_mu_);
  std::vector<CuaPreviewFrame> out;
  for (const auto& f : active_previews_) {
    if (f.captured_at_ms > 0 && (now_ms - f.captured_at_ms) > 60'000) continue;
    out.push_back(f);
  }
  return out;
}

std::vector<CuaCastTarget> CuaRuntimeHub::listLocalCastTargets(std::string_view session_id) const {
  const auto cfg = consent_.config();
  if (cfg.block_preview || cfg.sandbox_enabled) return {};
  // 无活跃投屏目标时 O(1) 短路返回，避免每帧触发跨层根会话解析
  {
    std::scoped_lock lk(preview_mu_);
    if (local_cast_targets_.empty()) return {};
  }
  const std::string filter_sid = session_id.empty() ? std::string{} : consent_.resolveRootSessionId(session_id);
  const int64_t now_ms = nowEpochMs();
  std::scoped_lock lk(preview_mu_);
  std::vector<CuaCastTarget> out;
  for (const auto& t : local_cast_targets_) {
    if (t.hwnd_val == 0) continue;
    if (!filter_sid.empty() && !t.session_id.empty() && t.session_id != filter_sid) continue;
    const int64_t exp_ms = (t.expires_at_ms > 0) ? t.expires_at_ms : (t.last_active_ms + 60'000);
    if (exp_ms > 0 && now_ms > exp_ms) continue;
    if (auto dit = dismissed_cast_windows_.find(t.session_id);
        dit != dismissed_cast_windows_.end() && dit->second.contains(t.window_id)) {
      continue;
    }
    out.push_back(t);
    if (out.size() >= 3u) break;
  }
  return out;
}

void CuaRuntimeHub::dismissLocalCastTarget(std::string_view session_id,
                                           std::string_view window_id,
                                           uintptr_t hwnd_val) {
  const std::string root_sid = session_id.empty() ? std::string{} : consent_.resolveRootSessionId(session_id);
  const std::string wid = !window_id.empty() ? std::string(window_id) : formatHwndId(hwnd_val);
  if (wid.empty() && hwnd_val == 0) return;
  {
    std::scoped_lock lk(preview_mu_);
    if (!wid.empty()) dismissed_cast_windows_[root_sid].insert(wid);
    std::erase_if(local_cast_targets_, [&](const CuaCastTarget& t) {
      if (!root_sid.empty() && t.session_id != root_sid) return false;
      return (hwnd_val != 0 && t.hwnd_val == hwnd_val) || (!wid.empty() && t.window_id == wid);
    });
  }
  fireUiNotify();
}

std::vector<CuaSessionAppRow> CuaRuntimeHub::listSessionApps(std::string_view session_id) const {
  if (session_id.empty()) return {};

  // 热路径 O(1) 短路：无记录时直接返回，非空时先按 session_id 直查（主会话零回溯）
  std::vector<TrackedSessionAppEntry> matched;
  {
    std::scoped_lock lk(apps_mu_);
    if (session_apps_.empty()) return {};
    if (auto it = session_apps_.find(std::string(session_id)); it != session_apps_.end()) {
      matched = it->second;
    }
  }
  if (matched.empty()) {
    // 子智能体会话场景：先释放 apps_mu_ 再解析根会话，避免持锁回调引发锁序反转
    const std::string root_sid = consent_.resolveRootSessionId(session_id);
    if (!root_sid.empty() && root_sid != session_id) {
      std::scoped_lock lk(apps_mu_);
      if (auto it = session_apps_.find(root_sid); it != session_apps_.end()) {
        matched = it->second;
      }
    }
  }
  if (matched.empty()) return {};

  const int64_t now_ms = nowEpochMs();
  constexpr int64_t kActiveWindowMs = 60'000;
  std::vector<CuaSessionAppRow> out;
  out.reserve(matched.size());
  for (const auto& e : matched) {
    CuaSessionAppRow row;
    row.app_id = e.app_id;
    row.display_name = e.display_name;
    row.exe_path = e.exe_path;
    row.icon_png_path = e.icon_png_path;
    row.last_used_at_ms = e.last_used_at_ms;
    if (!e.has_handle) {
      row.status = CuaSessionAppStatus::Inactive;
    } else if ((now_ms - e.last_used_at_ms) < kActiveWindowMs) {
      row.status = CuaSessionAppStatus::Running;
    } else {
      row.status = CuaSessionAppStatus::Done;
    }
    out.push_back(std::move(row));
  }
  std::sort(out.begin(), out.end(), [](const CuaSessionAppRow& a, const CuaSessionAppRow& b) {
    return a.last_used_at_ms > b.last_used_at_ms;
  });
  return out;
}

void CuaRuntimeHub::requestPause() {
  yield_guard_->requestPause();
}

void CuaRuntimeHub::requestResume() {
  {
    std::scoped_lock lk(takeover_mu_);
    manual_takeover_ = false;
  }
  takeover_cv_.notify_all();
  yield_guard_->requestResume();
  fireUiNotify();
}

void CuaRuntimeHub::requestEmergencyStop() {
  yield_guard_->requestEmergencyStop();
  {
    std::scoped_lock lk(takeover_mu_);
    manual_takeover_ = false;
  }
  takeover_cv_.notify_all();
  local_backend_.releaseAllInputs();
  remote_backend_.releaseAllInputs();
  fireUiNotify();
}

void CuaRuntimeHub::setManualTakeover(bool enabled) {
  {
    std::scoped_lock lk(takeover_mu_);
    manual_takeover_ = enabled;
  }
  takeover_cv_.notify_all();
  fireUiNotify();
}

bool CuaRuntimeHub::sendTakeoverEvent(const CuaTakeoverEvent& ev) {
  if (!consent_.config().sandbox_enabled) return false;
  return remote_backend_.sendTakeoverEvent(ev);
}

void CuaRuntimeHub::setPreviewStreamWanted(bool wanted) {
  remote_backend_.setPreviewStreaming(wanted, 8);
}

void CuaRuntimeHub::updatePipBounds(int left, int top, int right, int bottom, bool visible) {
  local_backend_.setPipAvoidBounds(left, top, right, bottom, visible);
}

void CuaRuntimeHub::setPipNudgeCallback(std::function<void()> on_nudge) {
  local_backend_.setPipNudgeCallback(std::move(on_nudge));
}

bool CuaRuntimeHub::startSandbox(std::string_view workspace_root, std::string* err_out) {
  const bool ok = remote_backend_.start(workspace_root, err_out);
  fireUiNotify();
  return ok;
}

void CuaRuntimeHub::stopSandbox() {
  remote_backend_.stop();
  fireUiNotify();
}

void CuaRuntimeHub::regenerateRemoteToken() {
  remote_backend_.regenerateToken();
  fireUiNotify();
}

void CuaRuntimeHub::showNativeSandboxWindow() {
  remote_backend_.showNativeSandboxWindow();
}

bool CuaRuntimeHub::pushHostClipboardToSandbox(std::string_view utf8_text, std::string* err_out) {
  if (!consent_.config().sandbox_enabled || remote_backend_.sandboxState() != CuaSandboxState::Connected) {
    if (err_out) *err_out = "隔离沙盒未连接";
    return false;
  }
  CuaBackendRequest req;
  req.session_id = "_clip";
  req.action = "_clipboard_set";
  req.args = {{"text", std::string(utf8_text)}};
  req.config = consent_.config();
  std::stop_source ss;
  const auto resp = remote_backend_.execute(req, ss.get_token());
  if (!resp.ok) {
    if (err_out) *err_out = resp.error_message.empty() ? resp.output : resp.error_message;
    return false;
  }
  return true;
}

bool CuaRuntimeHub::pullSandboxClipboardToHost(std::string& utf8_out, std::string* err_out) {
  utf8_out.clear();
  if (!consent_.config().sandbox_enabled || remote_backend_.sandboxState() != CuaSandboxState::Connected) {
    if (err_out) *err_out = "隔离沙盒未连接";
    return false;
  }
  CuaBackendRequest req;
  req.session_id = "_clip";
  req.action = "_clipboard_get";
  req.config = consent_.config();
  std::stop_source ss;
  const auto resp = remote_backend_.execute(req, ss.get_token());
  if (!resp.ok || !resp.program_value || !resp.program_value->is_object()) {
    if (err_out) *err_out = resp.error_message.empty() ? resp.output : resp.error_message;
    return false;
  }
  utf8_out = resp.program_value->value("text", std::string{});
  return true;
}

void CuaRuntimeHub::markSessionAppsInactive(std::string_view sid) {
  const std::string root_sid = consent_.resolveRootSessionId(sid);
  std::scoped_lock lk(apps_mu_);
  if (auto it = session_apps_.find(root_sid); it != session_apps_.end()) {
    for (auto& e : it->second) e.has_handle = false;
  }
}

void CuaRuntimeHub::markAllAppsInactive() {
  std::scoped_lock lk(apps_mu_);
  for (auto& [_, list] : session_apps_) {
    for (auto& e : list) e.has_handle = false;
  }
}

void CuaRuntimeHub::fireUiNotify() const {
  std::function<void()> cb;
  {
    std::scoped_lock lk(notify_mu_);
    cb = ui_notify_;
  }
  if (cb) cb();
}

}  // namespace dsh::plugin::cua
