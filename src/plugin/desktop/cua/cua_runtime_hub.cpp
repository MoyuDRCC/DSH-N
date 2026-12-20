#include "plugin/desktop/cua/cua_runtime_hub.h"

#include "base/time_utils.h"
#include "compat/paths.h"

#include <algorithm>
#include <chrono>

namespace dsh::plugin::cua {

namespace {

nlohmann::json nativeOnlyRequest(const char* method, nlohmann::json params) {
  return nlohmann::json{{"method", method}, {"params", std::move(params)}};
}

// 把 native permissionStatus / requestPermission 结果转成 UI 侧 typed 状态。
CuaSystemPermissionState permissionStateFromReply(const CuaNativeControlReply& reply) {
  CuaSystemPermissionState out;
  out.ok = reply.ok;
  out.error_code = reply.error_code;
  out.error_message = reply.error_message;
  if (!reply.ok || !reply.result.is_object()) return out;
  const auto& r = reply.result;
  if (auto it = r.find("sessionLocked"); it != r.end() && it->is_boolean()) {
    out.session_locked_known = true;
    out.session_locked = it->get<bool>();
  }
  out.capture_available = r.value("captureAvailable", false);
  out.elevated = r.value("elevated", false);
  if (auto h = r.find("helper"); h != r.end() && h->is_object()) {
    out.helper_path = h->value("path", std::string{});
    out.helper_name = h->value("name", std::string{});
  }
  return out;
}

std::vector<CuaHeldInputRow> heldRowsFromJson(const nlohmann::json& rows) {
  std::vector<CuaHeldInputRow> out;
  if (!rows.is_array()) return out;
  out.reserve(rows.size());
  for (const auto& item : rows) {
    if (!item.is_object()) continue;
    CuaHeldInputRow row;
    row.kind = item.value("kind", std::string{});
    row.key = item.value("key", std::string{});
    row.button = item.value("button", std::string{});
    row.app_handle = item.value("appHandle", std::string{});
    row.window_id = item.value("windowId", std::string{});
    row.mode = item.value("mode", std::string{});
    out.push_back(std::move(row));
  }
  return out;
}

}  // namespace

CuaRuntimeHub::CuaRuntimeHub(std::filesystem::path dsh_home)
    : dsh_home_(dsh_home.empty() ? compat::resolveDshHome() : std::move(dsh_home)),
      consent_(compat::nativeDataDir(dsh_home_)),
      yield_guard_(std::make_shared<CuaUserYieldGuard>()),
      local_backend_(yield_guard_) {
  local_backend_.setCastTargetCallback([this](CuaCastTarget target) {
    if (target.hwnd_val == 0) return;
    // 在获取 preview_mu_ 前完成配置读取与根会话解析，严格保持锁序一致并避免持锁执行会话存储查找
    std::string root_sid;
    if (target.last_active_ms != 0) {
      if (consent_.config().block_preview) return;
      root_sid = target.session_id.empty() ? std::string{} : consent_.resolveRootSessionId(target.session_id);
    }
    bool target_closed = false;
    {
      std::scoped_lock lk(preview_mu_);
      if (target.last_active_ms == 0) {
        target_closed = true;
        std::erase_if(local_cast_targets_, [&](const CuaCastTarget& t) { return t.hwnd_val == target.hwnd_val; });
      } else {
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
    if (target_closed) wgc_streams_.releaseWindow(target.hwnd_val);
    fireUiNotify();
  });
  yield_guard_->setStateChangedCallback([this]() {
    // Raw Input 双击 Esc 触发急停时异步释放本机按住键，杜绝按键滞留卡死
    if (yield_guard_->isEmergencyStopped()) {
      enqueueAsyncCleanup({});
    }
    fireUiNotify();
  });
  consent_.bindRevokeCallback([this](std::string_view sid) {
    // 立即非阻塞清空本地快照与坐标状态，按住键释放交由后台队列防止 UI 阻塞
    local_backend_.clearSessionState(sid);
    enqueueAsyncCleanup(std::string(sid));
    if (sid.empty()) markAllAppsInactive();
    else markSessionAppsInactive(sid);
    fireUiNotify();
  });
}

void CuaRuntimeHub::enqueueAsyncCleanup(std::string sid) {
  std::scoped_lock lk(revoke_mu_);
  if (revoke_stopping_) return;
  if (!revoke_worker_.joinable()) {
    revoke_worker_ = std::thread([this]() {
      for (;;) {
        CleanupJob job;
        {
          std::unique_lock rlk(revoke_mu_);
          revoke_cv_.wait(rlk, [&]() { return revoke_stopping_ || !revoke_queue_.empty(); });
          if (revoke_stopping_ && revoke_queue_.empty()) break;
          job = std::move(revoke_queue_.front());
          revoke_queue_.pop_front();
        }
        try {
          if (job.sid.empty()) local_backend_.releaseAllInputs();
          else local_backend_.clearSession(job.sid);
        } catch (...) {
        }
      }
    });
  }
  revoke_queue_.push_back({std::move(sid)});
  revoke_cv_.notify_one();
}

void CuaRuntimeHub::stopRevokeWorker() {
  std::thread joining;
  {
    std::scoped_lock lk(revoke_mu_);
    revoke_stopping_ = true;
    revoke_queue_.clear();
    joining = std::move(revoke_worker_);
  }
  revoke_cv_.notify_all();
  if (joining.joinable()) joining.join();
}

void CuaRuntimeHub::stopIconWorker() const {
  std::thread joining;
  {
    std::scoped_lock lk(icon_mu_);
    icon_stopping_ = true;
    icon_queue_.clear();
    joining = std::move(icon_worker_);
  }
  icon_cv_.notify_all();
  if (joining.joinable()) joining.join();
}

void CuaRuntimeHub::iconWorkerLoop() const {
  const auto cache_dir = dsh_home_ / "cache" / "cua-icons";
  for (;;) {
    std::string exe_path;
    {
      std::unique_lock lk(icon_mu_);
      icon_cv_.wait(lk, [this]() { return icon_stopping_ || !icon_queue_.empty(); });
      if (icon_stopping_ && icon_queue_.empty()) return;
      exe_path = std::move(icon_queue_.front());
      icon_queue_.pop_front();
    }
    // 后台线程入口不允许异常逃逸；提取或通知失败都按“本路径无图标”负缓存并继续服务后续请求
    try {
      // 保存的应用图标经 native applicationIcons（data URL）取得，再落到 UI 仍读取的 PNG 缓存文件。
      const auto icons = applicationIcons(std::vector<std::string>{exe_path});
      std::string path;
      if (auto it = icons.find(exe_path); it != icons.end()) {
        path = writeCuaAppIconCachePng(exe_path, cache_dir, it->second);
      }
      bool stopping = false;
      {
        std::scoped_lock lk(icon_mu_);
        icon_paths_[exe_path] = std::move(path);
        stopping = icon_stopping_;
      }
      if (!stopping) fireUiNotify();
    } catch (...) {
      std::scoped_lock lk(icon_mu_);
      icon_paths_[exe_path].clear();
    }
  }
}

std::string CuaRuntimeHub::savedAppIcon(std::string_view exe_path) const {
  if (exe_path.empty()) return {};
  const std::string key(exe_path);
  std::scoped_lock lk(icon_mu_);
  if (auto it = icon_paths_.find(key); it != icon_paths_.end()) return it->second;
  if (icon_stopping_ || !icon_requested_.insert(key).second) return {};
  if (!icon_worker_.joinable()) icon_worker_ = std::thread([this]() { iconWorkerLoop(); });
  icon_queue_.push_back(key);
  icon_cv_.notify_one();
  return {};
}

CuaRuntimeHub::~CuaRuntimeHub() {
  shutdown();
}

void CuaRuntimeHub::shutdown() {
  // 图标补提取线程可能回推 UI，先停止并回收，再解绑通知
  stopIconWorker();
  // 1) 先解绑所有对外/内部回调，防止停机期触发急停或状态变更再次拉起 revoke_worker_ 或回推 UI
  yield_guard_->setStateChangedCallback(nullptr);
  consent_.bindRevokeCallback(nullptr);
  local_backend_.setCastTargetCallback(nullptr);

  // 2) 中断活跃输入与监控，再回收异步清理线程
  yield_guard_->requestEmergencyStop();
  yield_guard_->stopMonitoring();
  stopRevokeWorker();

  // 3) 所有后台线程已退出后安全回收本机输入、覆层与 WGC 硬件采集流
  local_backend_.releaseAllInputs();
  local_backend_.shutdownOverlays();
  wgc_streams_.shutdown();
}

void CuaRuntimeHub::applyConfig(const CuaConfig& next) {
  consent_.setConfig(next);
  local_backend_.setAnimationsReducedMotion(next.block_animations);

  if (next.block_preview) {
    wgc_streams_.releaseAll();
    std::scoped_lock lk(preview_mu_);
    local_cast_targets_.clear();
  }
  fireUiNotify();
}

void CuaRuntimeHub::markSessionUsedCua(std::string_view session_id) {
  if (session_id.empty()) return;
  const std::string root_sid = consent_.resolveRootSessionId(session_id);
  if (root_sid.empty()) return;
  std::scoped_lock lk(state_mu_);
  cua_active_root_sessions_.insert(root_sid);
}

void CuaRuntimeHub::beginActionTrace(std::string_view session_id) {
  const std::string root_sid = session_id.empty() ? std::string{} : consent_.resolveRootSessionId(session_id);
  std::scoped_lock lk(state_mu_);
  ++active_calls_;
  if (!root_sid.empty()) cua_active_root_sessions_.insert(root_sid);
}

void CuaRuntimeHub::endActionTrace() {
  std::scoped_lock lk(state_mu_);
  if (active_calls_ > 0) --active_calls_;
}

void CuaRuntimeHub::recordSessionAppAccess(std::string_view session_id, const CuaAppInfo& app) {
  if (session_id.empty() || app.app_id.empty()) return;
  const std::string root_sid = consent_.resolveRootSessionId(session_id);
  if (!root_sid.empty()) {
    std::scoped_lock slk(state_mu_);
    cua_active_root_sessions_.insert(root_sid);
  }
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

std::vector<CuaWindowActivityNotice> CuaRuntimeHub::takeWindowActivityNotices(std::string_view session_id) {
  return local_backend_.takeWindowActivityNotices(session_id);
}

void CuaRuntimeHub::onTurnEnd(std::string_view sid) {
  if (sid.empty()) return;
  const std::string root_sid = consent_.resolveRootSessionId(sid);
  const bool is_root_session = (root_sid == sid);
  local_backend_.clearSessionVisuals(sid);
  // 子智能体轮次结束不得缩减父会话投屏倒计时，亦不得复位全局急停/暂停标志
  if (!is_root_session) return;
  bool should_clear_yield = false;
  {
    std::scoped_lock lk(state_mu_);
    const bool was_cua = (cua_active_root_sessions_.erase(root_sid) > 0);
    // 仅当实际使用过 CUA 的最后一个根会话轮次结束且无在途调用时，才复位全局急停/暂停标志
    should_clear_yield = was_cua && cua_active_root_sessions_.empty() && (active_calls_ == 0);
  }
  if (should_clear_yield) {
    yield_guard_->clearStopFlag();
  }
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

std::vector<CuaHeldInputRow> CuaRuntimeHub::releaseProgram(std::string_view sid) {
  if (sid.empty()) return {};
  // 先经 native releaseHeldInputs 拿到本次释放的条目（上游在程序失败/取消后给出 released 通知），再清其余运行态。
  auto released = releaseHeldInputs(sid);
  local_backend_.clearSession(sid);
  return released;
}

void CuaRuntimeHub::clearSession(std::string_view sid) {
  if (sid.empty()) return;
  const std::string root_sid = consent_.resolveRootSessionId(sid);
  bool should_clear_yield = false;
  if (root_sid == sid) {
    std::scoped_lock lk(state_mu_);
    const bool was_cua = (cua_active_root_sessions_.erase(root_sid) > 0);
    should_clear_yield = was_cua && cua_active_root_sessions_.empty() && (active_calls_ == 0);
  }
  if (should_clear_yield) {
    yield_guard_->clearStopFlag();
  }
  local_backend_.clearSession(sid);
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
  return queryNativeEnvStatus();
}

CuaNativeControlReply CuaRuntimeHub::executeNativeControl(const nlohmann::json& request,
                                                         std::string_view session_id,
                                                         std::stop_token stop) {
  CuaNativeControlReply reply;
  std::string err;
  const auto parsed = parseCuaNativeOnlyRequest(request, err);
  if (!parsed) {
    reply.error_code = "INVALID_ARGUMENT";
    reply.error_message = err;
    return reply;
  }
  const auto legacy_args = cuaNativeOnlyRequestToLegacyArgs(*parsed, err);
  if (!legacy_args) {
    reply.error_code = "INVALID_ARGUMENT";
    reply.error_message = err;
    return reply;
  }
  // native 控制面不经过模型工具的应用/系统输入门控：这是宿主服务自身的通道。
  CuaBackendRequest backend_request;
  backend_request.session_id = std::string(session_id);
  backend_request.action = legacy_args->value("action", std::string{});
  backend_request.args = *legacy_args;
  backend_request.config = config();
  auto response = local_backend_.execute(backend_request, stop);
  if (!response.ok) {
    reply.error_code = response.error_code;
    reply.error_message = response.error_message;
    return reply;
  }
  if (!response.program_value) {
    reply.error_code = "INTERNAL_ERROR";
    reply.error_message = "CUA native operation returned no structured result";
    return reply;
  }
  auto converted = cuaNativeOnlyResultFromLegacy(*parsed, *response.program_value, err);
  if (!converted) {
    reply.error_code = "INTERNAL_ERROR";
    reply.error_message = err;
    return reply;
  }
  reply.ok = true;
  reply.result = std::move(*converted);
  return reply;
}

CuaSystemPermissionState CuaRuntimeHub::systemStatus() const {
  auto* self = const_cast<CuaRuntimeHub*>(this);
  return permissionStateFromReply(self->executeNativeControl(nativeOnlyRequest("permissionStatus", nlohmann::json::object()), {}, {}));
}

std::map<std::string, std::string> CuaRuntimeHub::applicationIcons(const std::vector<std::string>& paths) const {
  std::map<std::string, std::string> out;
  if (paths.empty()) return out;
  nlohmann::json list = nlohmann::json::array();
  for (const auto& path : paths) list.push_back(path);
  auto* self = const_cast<CuaRuntimeHub*>(this);
  const auto reply = self->executeNativeControl(
      nativeOnlyRequest("applicationIcons", nlohmann::json{{"paths", std::move(list)}}), {}, {});
  if (!reply.ok || !reply.result.is_object()) return out;
  for (auto it = reply.result.begin(); it != reply.result.end(); ++it) {
    if (it->is_string()) out[it.key()] = it->get<std::string>();
  }
  return out;
}

CuaSystemPermissionState CuaRuntimeHub::requestPermission(std::string_view permission) const {
  auto* self = const_cast<CuaRuntimeHub*>(this);
  return permissionStateFromReply(self->executeNativeControl(
      nativeOnlyRequest("requestPermission", nlohmann::json{{"permission", std::string(permission)}}), {}, {}));
}

CuaSystemPermissionState CuaRuntimeHub::openPermissionSettings(std::string_view permission) const {
  auto* self = const_cast<CuaRuntimeHub*>(this);
  return permissionStateFromReply(self->executeNativeControl(
      nativeOnlyRequest("openPermissionSettings", nlohmann::json{{"permission", std::string(permission)}}), {}, {}));
}

std::vector<CuaHeldInputRow> CuaRuntimeHub::heldInputs(std::string_view session_id) const {
  auto* self = const_cast<CuaRuntimeHub*>(this);
  const auto reply = self->executeNativeControl(nativeOnlyRequest("getHeldInputs", nlohmann::json::object()), session_id, {});
  return reply.ok ? heldRowsFromJson(reply.result) : std::vector<CuaHeldInputRow>{};
}

std::vector<CuaHeldInputRow> CuaRuntimeHub::releaseHeldInputs(std::string_view session_id) {
  const auto reply = executeNativeControl(nativeOnlyRequest("releaseHeldInputs", nlohmann::json::object()), session_id, {});
  return reply.ok ? heldRowsFromJson(reply.result) : std::vector<CuaHeldInputRow>{};
}

std::string renderCuaHeldInputsNotice(const std::vector<CuaHeldInputRow>& inputs, bool released) {
  if (inputs.empty()) return {};
  // 文本逐字对应上游 held-inputs.ts renderInputs：未释放提示继续按住，清理确认说明已不再按住。
  std::string text = "<system-reminder>\n";
  text += released ? "CUA inputs were released during cleanup:" : "CUA inputs are still held:";
  for (const auto& in : inputs) {
    if (in.kind == "key") {
      text += "\n- Key " + nlohmann::json(in.key).dump() + ", appHandle " + nlohmann::json(in.app_handle).dump();
      if (!in.window_id.empty()) text += ", windowId " + nlohmann::json(in.window_id).dump();
      text += " (" + in.mode + " input).";
    } else {
      text += "\n- Mouse " + in.button + ", appHandle " + nlohmann::json(in.app_handle).dump() +
              ", windowId " + nlohmann::json(in.window_id).dump() + " (" + in.mode + " input).";
    }
  }
  text += released ? "\nThese inputs are no longer held."
                   : "\nThey remain pressed across programs and turns. To release them, call sendKeyEvent or "
                     "toggleMouse on the same target with direction 'up' and the same input options as the down.";
  text += "\n</system-reminder>";
  return text;
}

std::vector<CuaAppDecisionRow> CuaRuntimeHub::listSavedAppDecisions() const {
  auto rows = consent_.listSavedAppDecisions();
  for (auto& row : rows) {
    if (!row.exe_path.empty()) {
      row.icon_png_path = savedAppIcon(row.exe_path);
    }
  }
  return rows;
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

bool CuaRuntimeHub::isPreviewBlocked() const {
  return consent_.config().block_preview;
}

std::vector<CuaCastTarget> CuaRuntimeHub::listLocalCastTargets(std::string_view session_id) const {
  const auto cfg = consent_.config();
  if (cfg.block_preview) return {};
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

bool CuaRuntimeHub::grabLocalCastFrameRgba(uintptr_t target_hwnd,
                                           int max_edge_px,
                                           uint64_t prev_hash,
                                           bool force_convert,
                                           CuaCastFrameRgba& out) {
  return wgc_streams_.grabFrameRgba(target_hwnd, max_edge_px, prev_hash, force_convert, out);
}

void CuaRuntimeHub::releaseLocalCastStream(uintptr_t target_hwnd) {
  wgc_streams_.releaseWindow(target_hwnd);
}

CuaCastPointerSnapshot CuaRuntimeHub::queryCastPointer(uintptr_t target_hwnd) const {
  const auto cfg = consent_.config();
  if (cfg.block_preview) return {};
  return local_backend_.queryCastPointer(target_hwnd);
}

void CuaRuntimeHub::dismissLocalCastTarget(std::string_view session_id,
                                           std::string_view window_id,
                                           uintptr_t hwnd_val) {
  const std::string root_sid = session_id.empty() ? std::string{} : consent_.resolveRootSessionId(session_id);
  const std::string wid = !window_id.empty() ? std::string(window_id) : formatHwndId(hwnd_val);
  if (wid.empty() && hwnd_val == 0) return;
  uintptr_t release_hwnd = hwnd_val;
  {
    std::scoped_lock lk(preview_mu_);
    if (!wid.empty()) dismissed_cast_windows_[root_sid].insert(wid);
    std::erase_if(local_cast_targets_, [&](const CuaCastTarget& t) {
      if (!root_sid.empty() && t.session_id != root_sid) return false;
      const bool match = (hwnd_val != 0 && t.hwnd_val == hwnd_val) || (!wid.empty() && t.window_id == wid);
      if (match && release_hwnd == 0) release_hwnd = t.hwnd_val;
      return match;
    });
  }
  if (release_hwnd != 0) wgc_streams_.releaseWindow(release_hwnd);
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

void CuaRuntimeHub::updateCastPreviewBounds(const std::vector<CuaPreviewAvoidRect>& rects) {
  local_backend_.setCastPreviewAvoidBounds(rects);
}

void CuaRuntimeHub::setCastPreviewNudgeCallback(std::function<void(const std::vector<uintptr_t>&, int, int)> on_nudge) {
  local_backend_.setCastPreviewNudgeCallback(std::move(on_nudge));
}

void CuaRuntimeHub::markSessionAppsInactive(std::string_view sid) {
  // session_apps_ 按根会话 ID 建键；直接按 sid 精确匹配，避免子智能体会话销毁误将父会话活跃应用置灰
  std::scoped_lock lk(apps_mu_);
  if (auto it = session_apps_.find(std::string(sid)); it != session_apps_.end()) {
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
