#include "plugin/desktop/cua/cua_backend.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "llm/types.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <dwmapi.h>
#endif

namespace dsh::plugin::cua {

namespace {

std::vector<std::string> jsonStringVec(const nlohmann::json& j, const char* key) {
  std::vector<std::string> out;
  if (!j.is_object() || !j.contains(key) || !j[key].is_array()) return out;
  for (const auto& item : j[key]) {
    if (item.is_string()) {
      const std::string s = trimAscii(item.get_ref<const std::string&>());
      if (!s.empty()) out.push_back(s);
    }
  }
  return out;
}

// 将按住输入记录整理为 getHeldInputs / releaseHeldInputs 的条目形状。
// appHandle 为按下时使用的句柄；windowId 为当时解析到的 DSH-N 窗口 ID；mode 区分后台窗口消息与系统输入。
nlohmann::json heldInputToUpstream(const CuaHeldInput& h) {
  nlohmann::json row = nlohmann::json::object();
  row["kind"] = h.is_mouse ? "mouse" : "key";
  if (h.is_mouse) row["button"] = h.mouse_button;
  else row["key"] = h.label;
  row["appHandle"] = h.app_handle;
  if (h.is_mouse || !h.window_id.empty()) row["windowId"] = h.window_id;
  row["mode"] = h.is_background ? "window" : "system";
  return row;
}

nlohmann::json heldInputsToUpstream(const std::vector<CuaHeldInput>& list) {
  nlohmann::json out = nlohmann::json::array();
  for (const auto& h : list) out.push_back(heldInputToUpstream(h));
  return out;
}

nlohmann::json windowToJson(const CuaWindowInfo& w) {
  return {{"window_id", w.window_id},
          {"title", w.title},
          {"exe_name", w.exe_name},
          {"pid", w.pid},
          {"bounds", {{"left", w.left}, {"top", w.top}, {"width", w.width}, {"height", w.height}}},
          {"dpi", w.dpi},
          {"minimized", w.minimized},
          {"foreground", w.foreground},
          {"elevated", w.elevated}};
}

bool isRoutedInputAction(std::string_view act) noexcept {
  return act == "mouse_move" || act == "click" || act == "toggle_mouse" || act == "drag" ||
         act == "type_text" || act == "paste" || act == "press_key" || act == "send_key_event";
}

// 宿主 native 控制面的只读/能力探测动作：不涉及输入注入，也不应启动急停监听或等待输入静默。
bool isNativeControlQuery(std::string_view act) noexcept {
  return act == "permission_status" || act == "application_icons" || act == "get_held_inputs" ||
         act == "request_permission" || act == "open_permission_settings";
}

bool readUseSystemInput(const nlohmann::json& args) noexcept {
  if (!args.is_object()) return false;
  if (auto it = args.find("use_system_input"); it != args.end() && it->is_boolean()) {
    return it->get<bool>();
  }
  if (auto it = args.find("useSystemInput"); it != args.end() && it->is_boolean()) {
    return it->get<bool>();
  }
  return false;
}

// 读取严格的有符号 32 位整数（moveBy 位移）：拒绝浮点数、布尔与越界整数
bool readInt32Exact(const nlohmann::json& args, const char* key, int& out) noexcept {
  if (!args.is_object()) return false;
  const auto it = args.find(key);
  if (it == args.end() || !it->is_number_integer()) return false;
  if (it->is_number_unsigned()) {
    const auto u = it->get<uint64_t>();
    if (u > 2147483647u) return false;
    out = static_cast<int>(u);
    return true;
  }
  const auto v = it->get<int64_t>();
  if (v < -2147483648LL || v > 2147483647LL) return false;
  out = static_cast<int>(v);
  return true;
}

uintptr_t sampleForegroundHwnd() noexcept {
#ifdef _WIN32
  return reinterpret_cast<uintptr_t>(GetForegroundWindow());
#else
  return 0;
#endif
}

void attachForegroundChanged(CuaBackendResponse& resp, uintptr_t fg_before) {
  if (!resp.ok || !resp.program_value || !resp.program_value->is_object()) return;
  const uintptr_t fg_after = sampleForegroundHwnd();
  (*resp.program_value)["foregroundChanged"] = (fg_before != fg_after);
  resp.output = resp.program_value->dump(2);
}

// 虚拟指针飞行后几何 TOCTOU 复核：重采样 DWMWA_EXTENDED_FRAME_BOUNDS 与 DPI，
// 窗口平移则实时补偿屏幕坐标，尺寸/DPI 变更或窗口最小化/销毁则返回 WINDOW_CHANGED
Result<void> refreshWindowAfterFlight(CuaWindowInfo& win,
                                      std::pair<int, int>& pt1,
                                      std::pair<int, int>* pt2 = nullptr) {
#ifdef _WIN32
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "Target window closed, hid, or minimized during pointer movement");
  }
  RECT rc{};
  if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
    if (!GetWindowRect(hwnd, &rc)) {
      return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED", "Failed to re-sample target window geometry");
    }
  }
  const int new_w = static_cast<int>(rc.right - rc.left);
  const int new_h = static_cast<int>(rc.bottom - rc.top);
  uint32_t new_dpi = GetDpiForWindow(hwnd);
  if (new_dpi == 0) new_dpi = 96;
  if (new_w != win.width || new_h != win.height || new_dpi != win.dpi) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "Target window resized or changed DPI during pointer movement; re-observe before clicking");
  }
  const int dx = static_cast<int>(rc.left) - win.left;
  const int dy = static_cast<int>(rc.top) - win.top;
  if (dx != 0 || dy != 0) {
    win.left = static_cast<int>(rc.left);
    win.top = static_cast<int>(rc.top);
    pt1.first += dx;
    pt1.second += dy;
    if (pt2) {
      pt2->first += dx;
      pt2->second += dy;
    }
  }
#else
  (void)win;
  (void)pt1;
  (void)pt2;
#endif
  return Result<void>::success();
}

CuaBackendResponse makeFail(const std::string& code, const std::string& msg) {
  CuaBackendResponse r;
  r.ok = false;
  r.error_code = code;
  r.error_message = msg;
  r.output = code + ": " + msg;
  return r;
}

CuaBackendResponse makeFail(const Error& err) {
  return makeFail(err.code, err.message);
}

CuaBackendResponse makeOkJson(const nlohmann::json& j, std::optional<nlohmann::json> meta = std::nullopt) {
  CuaBackendResponse r;
  r.ok = true;
  r.output = j.dump(2);
  r.program_value = j;
  r.meta = std::move(meta);
  return r;
}

}  // namespace

LocalCuaBackend::LocalCuaBackend(std::shared_ptr<CuaUserYieldGuard> yield_guard)
    : yield_(std::move(yield_guard)) {
  watcher_.setWindowEventCallback([this](uintptr_t hv, CuaTrackedWindowEvent ev) {
    if (ev == CuaTrackedWindowEvent::Closed) {
      input_.clearWindowState(hv);
      uia_.notifyWindowClosed(hv);
      capture_.releaseWindow(hv);
      border_.fadeOutIfTarget(hv);
      std::function<void(CuaCastTarget)> ccb;
      {
        std::scoped_lock lk(preview_mu_);
        ccb = cast_target_cb_;
      }
      if (ccb) {
        CuaCastTarget closed;
        closed.hwnd_val = hv;
        closed.last_active_ms = 0;  // last_active_ms == 0 表示该窗口已关闭
        ccb(std::move(closed));
      }
    }
  });
}

LocalCuaBackend::~LocalCuaBackend() {
  shutdownOverlays();
}

CuaEnvStatus LocalCuaBackend::queryEnvStatus() {
  return queryNativeEnvStatus();
}

void LocalCuaBackend::clearSessionState(std::string_view session_id) {
  if (session_id.empty()) {
    uia_.clearSession("");
    coords_.clearSession("");
    watcher_.clearSession("");
    capture_.releaseAll();
    border_.hideImmediate();
    pointer_.fadeOut();
    return;
  }
  uia_.clearSession(session_id);
  coords_.clearSession(session_id);
  watcher_.clearSession(session_id);
  clearSessionVisuals(session_id);
}

void LocalCuaBackend::clearSession(std::string_view session_id) {
  if (session_id.empty()) {
    input_.releaseAllSessions();
    clearSessionState("");
    return;
  }
  input_.releaseHeldInputs(session_id);
  clearSessionState(session_id);
}

void LocalCuaBackend::setAnimationsReducedMotion(bool reduced) {
  border_.setReducedMotion(reduced);
  pointer_.setReducedMotion(reduced);
}

CuaCastPointerSnapshot LocalCuaBackend::queryCastPointer(uintptr_t target_hwnd) const {
  return pointer_.queryCastPointer(target_hwnd);
}

void LocalCuaBackend::clearSessionVisuals(std::string_view session_id) {
  border_.clearSession(session_id);
  pointer_.clearSession(session_id);
}

void LocalCuaBackend::releaseAllInputs() {
  input_.releaseAllSessions();
  pointer_.fadeOut();
}

std::vector<CuaWindowActivityNotice> LocalCuaBackend::takeWindowActivityNotices(std::string_view session_id) {
  return watcher_.takeNotices(session_id);
}

void LocalCuaBackend::shutdownOverlays() {
  capture_.releaseAll();
  watcher_.shutdown();
  border_.shutdown();
  pointer_.shutdown();
}

void LocalCuaBackend::setCastTargetCallback(std::function<void(CuaCastTarget)> cb) {
  std::scoped_lock lk(preview_mu_);
  cast_target_cb_ = std::move(cb);
}

void LocalCuaBackend::setCastPreviewAvoidBounds(const std::vector<CuaPreviewAvoidRect>& rects) {
  std::scoped_lock lk(cast_preview_mu_);
  cast_preview_rects_ = rects;
}

void LocalCuaBackend::setCastPreviewNudgeCallback(std::function<void(const std::vector<uintptr_t>&, int, int)> cb) {
  std::scoped_lock lk(cast_preview_mu_);
  cast_preview_nudge_cb_ = std::move(cb);
}

CuaBackendResponse LocalCuaBackend::execute(const CuaBackendRequest& req, std::stop_token stop) {
  const std::string& act = req.action;
  const auto& args = req.args;
  const auto& cfg = req.config;
  const std::string& sid = req.session_id;

  // 内部只读解析：供宿主机 CuaConsentManager 先解析应用身份再做统一授权裁决
  if (act == "_resolve_app") {
    auto app = resolveDesktopApp(llm::jsonStrOr(args, "selector"));
    if (!app) return makeFail(app.error());
    return makeOkJson({{"app_id", app->app_id},
                       {"display_name", app->display_name},
                       {"exe_path", app->exe_path},
                       {"aumid", app->aumid},
                       {"running", app->running},
                       {"window_count", app->window_count}});
  }

  // 归一化方向与输入路由：默认走 Level 4 后台窗口消息，scroll 或显式 use_system_input=true 走 Level 1 系统键鼠
  const std::string dir_norm = toLowerAscii(trimAscii(llm::jsonStrOr(args, "direction")));
  const bool is_release_up =
      (act == "toggle_mouse" || act == "send_key_event") && dir_norm == "up";
  const bool is_routed_input = isRoutedInputAction(act);
  const bool is_input_action = is_routed_input || act == "scroll";
  const bool is_physical_input = is_input_action || act == "activate";
  const bool use_system_input = (act == "scroll") || (is_routed_input && readUseSystemInput(args));

  // 本机物理键鼠礼让守卫：仅对 Level 1 系统键鼠与前景激活挂载实时礼让作用域，避免用户正常操作误中断 Level 4 后台窗口消息
  struct YieldScope {
    CuaUserYieldGuard* g = nullptr;
    ~YieldScope() { if (g) g->endInputScope(); }
  } yscope;

  // 输入作用域守卫：作为异常安全兜底，未显式解除时在离开作用域前自动释放本会话按住的键鼠
  struct HeldInputGuard {
    CuaInputEngine* input = nullptr;
    std::string_view sid;
    bool active = false;
    bool disarm = false;
    ~HeldInputGuard() {
      if (active && !disarm && input) {
        (void)input->releaseHeldInputs(sid);
      }
    }
  } held_guard{&input_, sid, is_physical_input, false};

  // 将外层 stop_token 与急停/礼让守卫统一汇聚至 exec_stop，确保双击 Esc 或 UI 急停能立即中止任意动作并释放按住键
  const bool cancel_on_pause = (use_system_input || act == "activate");
  std::stop_source exec_stop_src;
  std::stop_callback forward_outer_stop(stop, [&]() { exec_stop_src.request_stop(); });
  const std::stop_token exec_stop = exec_stop_src.get_token();

  // 输入动作失败或任意动作被取消/急停早退时，显式释放按住键并把自动释放计数附带给模型；普通非输入失败保持按住态
  struct {
    CuaInputEngine& input;
    std::string_view sid;
    bool is_physical;
    std::stop_token stop;
    CuaUserYieldGuard* yield;
    HeldInputGuard& guard;
    CuaBackendResponse operator()(const std::string& code, const std::string& msg, int extra_released = 0) const {
      const bool emerg = (yield && yield->isEmergencyStopped());
      CuaBackendResponse r = makeFail(code, msg);
      int rel = extra_released;
      if (is_physical || stop.stop_requested() || emerg) {
        guard.disarm = true;
        rel += input.releaseHeldInputs(sid);
      }
      if (rel > 0) r.output += "\n(Auto-released " + std::to_string(rel) + " held input(s).)";
      return r;
    }
    CuaBackendResponse operator()(const Error& err, int extra_released = 0) const {
      if (err.domain == ErrorDomain::Cancelled && yield && yield->isEmergencyStopped()) {
        return (*this)("USER_INTERRUPTED", "User stopped Computer Use automation", extra_released);
      }
      return (*this)(err.code, err.message, extra_released);
    }
  } failPhysical{input_, sid, is_physical_input, exec_stop, yield_.get(), held_guard};

  // 所有活跃桌面动作统一在静默探针之前懒启动 Raw Input 监听，确保等待期及默认 Level 4 动作全程支持双击 Esc 急停
  const bool arm_emergency_link =
      (!is_release_up && !isNativeControlQuery(act) && yield_ && act != "get_capabilities" && act != "list_apps" &&
       act != "find_apps" && act != "get_action_schema" && act != "release_held_inputs");
  if (arm_emergency_link) {
    yield_->ensureMonitoringStarted();
  }

  // 记录暂停回调等前置阶段已自动释放的按键数量，确保最终回报总数完整
  int pre_released = 0;
  const bool is_uia_write = (act == "perform_action" || act == "invoke" || act == "set_value" || act == "select_text");
  // 所有桌面变更动作（含 UIA 写入与窗口显隐）均须遵守暂停等待门控；静默探针与物理礼让作用域仅覆盖键鼠/激活/启动
  const bool check_pause =
      (yield_ && !is_release_up && (is_input_action || is_uia_write || act == "activate" || act == "launch_app" || act == "show"));
  const bool check_yield =
      (yield_ && !is_release_up && (is_input_action || act == "activate" || act == "launch_app" || act == "show"));
  if (check_pause) {
    yield_->ensureMonitoringStarted();
    const auto pre_wait = yield_->waitIfPaused(stop, [&]() { pre_released += input_.releaseHeldInputs(sid); });
    if (pre_wait == CuaUserYieldGuard::PauseOutcome::EmergencyStopped) {
      return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation", pre_released);
    }
    if (pre_wait == CuaUserYieldGuard::PauseOutcome::Cancelled) {
      return failPhysical("CANCELLED", "Operation cancelled while paused", pre_released);
    }
    if (pre_wait == CuaUserYieldGuard::PauseOutcome::ResumedReobserve) {
      return failPhysical("USER_RESUMED_REOBSERVE",
                          "User paused and resumed automation; re-check window state via get_state or screenshot before acting",
                          pre_released);
    }
  }

  // 在静默探针前挂载急停链接，使 waitForUserInputGap() 期间双击 Esc 也能立即命中 active_links > 0 并触发急停
  CuaUserYieldGuard::ScopedStopLink yield_stop_link(
      arm_emergency_link ? yield_.get() : nullptr, &exec_stop_src, cancel_on_pause);

  if (check_yield) {
    // 静默探针策略来自 inputGap；show 可为 'off'，其余按事件集合选择键盘或全输入。
    const CuaInputGapPolicyConfig* gap_cfg = nullptr;
    if (act == "activate" || act == "launch_app") gap_cfg = &cfg.input_gap.activate;
    else if (act == "show") gap_cfg = &cfg.input_gap.show;
    else if (use_system_input || act == "type_text" || act == "paste") gap_cfg = &cfg.input_gap.use_system_input;
    if (gap_cfg != nullptr && gap_cfg->enabled) {
      CuaInputGapPolicy gap_pol;
      gap_pol.keyboard_only = gap_cfg->keyboard_only;
      gap_pol.quiet_for_ms = gap_cfg->quiet_for_ms;
      gap_pol.max_wait_ms = gap_cfg->max_wait_ms;
      const auto gap = waitForUserInputGap(gap_pol, yield_.get(), stop);
      if (gap == CuaInputGapOutcome::Cancelled) {
        return failPhysical("CANCELLED", "Operation cancelled while waiting for user input gap", pre_released);
      }
      if (gap == CuaInputGapOutcome::UserActive) {
        if (yield_->isEmergencyStopped()) {
          return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation", pre_released);
        }
        return failPhysical("USER_ACTIVE",
                            "User is actively using mouse or keyboard; pause and retry when the user is idle",
                            pre_released);
      }
      if (gap == CuaInputGapOutcome::InputGapTimeout) {
        return failPhysical("INPUT_GAP_TIMEOUT",
                            "Timed out waiting for a quiet user input gap before sending input",
                            pre_released);
      }
    }
    if ((use_system_input || act == "activate")) {
      yield_->beginInputScope(true);
      yscope.g = yield_.get();
    }
  }

  auto checkStopBeforeMutate = [&]() -> std::optional<CuaBackendResponse> {
    if (yield_ && yield_->isEmergencyStopped()) {
      return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation", pre_released);
    }
    if (exec_stop.stop_requested()) {
      return failPhysical("CANCELLED", "Operation cancelled", pre_released);
    }
    return std::nullopt;
  };
  auto handleFlight = [&](CuaPointerFlightOutcome fl, std::string_view label) -> std::optional<CuaBackendResponse> {
    if (fl == CuaPointerFlightOutcome::Arrived) return std::nullopt;
    if (fl == CuaPointerFlightOutcome::WindowChanged) {
      return failPhysical("WINDOW_CHANGED", "Target window lost focus or closed during " + std::string(label));
    }
    if (yield_ && yield_->isEmergencyStopped()) {
      return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation");
    }
    // Level 1 礼让触发 cancel_on_pause 时会先取消 exec_stop；只要外层未取消则准确归类为 USER_ACTIVE
    if (!stop.stop_requested() &&
        (fl == CuaPointerFlightOutcome::UserActive || (cancel_on_pause && yield_ && yield_->isPaused()))) {
      return failPhysical("USER_ACTIVE", "User input interrupted " + std::string(label));
    }
    return failPhysical("CANCELLED", std::string(label) + " cancelled");
  };
  auto makeExecFail = [&](const Error& err) -> CuaBackendResponse {
    if (err.domain == ErrorDomain::Cancelled && yield_) {
      if (yield_->isEmergencyStopped()) {
        return makeFail("USER_INTERRUPTED", "User stopped Computer Use automation");
      }
      if (!stop.stop_requested() && cancel_on_pause && yield_->isPaused()) {
        return makeFail("USER_ACTIVE", "User input interrupted Computer Use action");
      }
    }
    return makeFail(err);
  };

  auto resolveWin = [&]() -> Result<CuaWindowInfo> {
    if (!req.authorized_app) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED", "Authorized application required");
    }
    auto win = resolveAppWindow(req.authorized_app->app_id, llm::jsonStrOr(args, "window_id"));
    if (!win) return win.error();
    if (auto blk = checkNotBlockedWindow(*win); !blk) return blk.error();
    // 记录窗口外部活动监控并点亮目标窗口钴蓝边框（边框独立于 block_preview，由 block_animations 切换减动模式）
    if (cfg.recent_activity_window_ms > 0) {
      watcher_.observeWindow(sid, llm::jsonStrOr(args, "app_handle"), win->window_id, win->hwnd_val,
                             cfg.recent_activity_window_ms);
    }
    border_.showForWindow(win->hwnd_val, sid);
    if (!cfg.block_preview) {
      std::function<void(CuaCastTarget)> ccb;
      {
        std::scoped_lock lk(preview_mu_);
        ccb = cast_target_cb_;
      }
      if (ccb && win->hwnd_val != 0) {
        CuaCastTarget target;
        target.session_id = sid;
        target.window_id = win->window_id;
        target.hwnd_val = win->hwnd_val;
        target.app_name = req.authorized_app->display_name;
        target.title = win->title;
        target.width = win->width;
        target.height = win->height;
        target.last_active_ms = nowEpochMs();
        target.expires_at_ms = target.last_active_ms + 60'000;
        ccb(std::move(target));
      }
    }
    return win;
  };

  auto resolvePt = [&](const CuaWindowInfo& win) -> Result<std::pair<int, int>> {
    const std::string eid = trimAscii(llm::jsonStrOr(args, "element_id"));
    if (!eid.empty()) {
      auto pt = uia_.locateElementCenter(sid, llm::jsonStrOr(args, "snapshot_id"), eid, win.hwnd_val);
      if (!pt) return pt.error();
      return std::make_pair(pt->screen_x, pt->screen_y);
    }
    if (!args.contains("x") || !args.contains("y") || !args["x"].is_number() || !args["y"].is_number()) {
      return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                         "Provide either element_id (with snapshot_id) or numeric x and y coordinates");
    }
    return coords_.mapToDesktopPixel(sid, win, args["x"].get<double>(), args["y"].get<double>(),
                                     llm::jsonBoolOr(args, "relative", false));
  };

  auto maybeNudgePreview = [&](int sx, int sy) {
    std::function<void(const std::vector<uintptr_t>&, int, int)> cast_nudge;
    std::vector<uintptr_t> hit_cast_ids;
    {
      std::scoped_lock lk(cast_preview_mu_);
      cast_nudge = cast_preview_nudge_cb_;
      if (cast_nudge) {
        // 同一点可能同时压住多个自动投屏窗：全部交给 UI 挪开，避免挪走一层后仍命中下一层
        for (const auto& rect : cast_preview_rects_) {
          if (rect.id != 0 && sx >= rect.left && sx <= rect.right && sy >= rect.top && sy <= rect.bottom) {
            hit_cast_ids.push_back(rect.id);
          }
        }
      }
    }
    if (cast_nudge && !hit_cast_ids.empty()) {
      cast_nudge(hit_cast_ids, sx, sy);
      std::this_thread::sleep_for(std::chrono::milliseconds(45));
    }
  };

  CuaBackendResponse res;
  if (act == "permission_status") {
    // Windows DesktopSession.Status 的形状：会话锁屏状态可为 null，captureAvailable 为系统捕获能力探测。
    const auto env = queryNativeEnvStatus();
    nlohmann::json helper = nlohmann::json::object();
#ifdef _WIN32
    std::wstring exe_buf(32768, L'\0');
    const DWORD exe_len = GetModuleFileNameW(nullptr, exe_buf.data(), static_cast<DWORD>(exe_buf.size()));
    if (exe_len > 0 && exe_len < exe_buf.size()) {
      exe_buf.resize(exe_len);
      // Windows DesktopSession：helper 固定报告 dsh-cua-windows 名称（宿主 exe 路径仅作诊断）。
      helper["path"] = utf::wideToUtf8(exe_buf);
      helper["name"] = "dsh-cua-windows";
    }
#endif
    nlohmann::json out = nlohmann::json::object();
    out["platform"] = "windows";
    out["sessionLocked"] = env.desktop_status_known ? nlohmann::json(!env.desktop_interactive) : nlohmann::json(nullptr);
    out["captureAvailable"] = env.wgc_available;
    out["elevated"] = env.process_elevated;
    out["helper"] = std::move(helper);
    res = makeOkJson(std::move(out));
  } else if (act == "application_icons") {
    // applicationIcons：仅返回读到 artwork 的路径键；缺失目标跳过，不视为错误。
    if (!args.contains("paths") || !args["paths"].is_array()) {
      return makeFail("INVALID_ARGUMENT", "paths must be an array");
    }
    nlohmann::json icons = nlohmann::json::object();
    // ApplicationIcon = z.string().max(65536)，超限条目不得进入响应。
    constexpr size_t kApplicationIconMaxLength = 65536;
    for (const auto& item : args["paths"]) {
      // 遵循 native 请求的取消信号：长图标列表逐项检查，取消后立即停止读取与编码。
      if (stop.stop_requested()) return makeFail("CANCELLED", "Operation cancelled");
      if (!item.is_string() || item.get_ref<const std::string&>().empty()) {
        return makeFail("INVALID_ARGUMENT", "paths must contain nonempty strings");
      }
      const auto& path = item.get_ref<const std::string&>();
      std::string icon = readCuaAppIconDataUrl(path);
      if (stop.stop_requested()) return makeFail("CANCELLED", "Operation cancelled");
      if (!icon.empty() && icon.size() <= kApplicationIconMaxLength) icons[path] = std::move(icon);
    }
    res = makeOkJson(std::move(icons));
  } else if (act == "request_permission" || act == "open_permission_settings") {
    // Windows native 与 macOS 不同：没有可请求/可打开的系统权限开关，固定返回 UNSUPPORTED。
    return makeFail("UNSUPPORTED", "Windows desktop access has no macOS permission switches; inspect the Windows session status");
  } else if (act == "get_held_inputs") {
    res = makeOkJson(heldInputsToUpstream(input_.heldInputs(sid)));
  } else if (act == "get_capabilities") {
    const auto env = queryNativeEnvStatus();
    res = makeOkJson({{"platform", "windows"},
                      {"desktop_status_known", env.desktop_status_known},
                      {"desktop_interactive", env.desktop_interactive},
                      {"wgc_available", env.wgc_available},
                      {"uia_available", env.uia_available},
                      {"backgroundInput", true},
                      {"systemInput", !cfg.block_system_input},
                      {"process_elevated", env.process_elevated},
                      {"virtual_screen", {{"width", env.virtual_w}, {"height", env.virtual_h}, {"monitors", env.monitor_count}}},
                      {"coordinate_modes", {"screenshot-pixels", "relative-thousandths", "uia-element-id"}},
                      {"defaults", {{"max_elements", cfg.max_elements}, {"max_depth", cfg.max_depth}, {"max_click_hold_ms", cfg.max_click_hold_ms}}}});
  } else if (act == "list_apps") {
    auto apps = listDesktopApps();
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& a : apps) {
      arr.push_back({{"selector", !a.aumid.empty() ? a.aumid : a.exe_path},
                     {"app_id", a.app_id}, {"name", a.display_name}, {"exe_path", a.exe_path},
                     {"aumid", a.aumid}, {"running", a.running}, {"window_count", a.window_count}});
    }
    res = makeOkJson({{"count", arr.size()}, {"apps", std::move(arr)}});
  } else if (act == "find_apps") {
    const int max_m = static_cast<int>(std::clamp<int64_t>(llm::jsonInt64Or(args, "max_matches", 20), 1, 1000));
    auto found = findDesktopApps(llm::jsonStrOr(args, "query"), max_m);
    if (!found) return makeFail(found.error());
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& a : *found) {
      arr.push_back({{"selector", !a.aumid.empty() ? a.aumid : a.exe_path},
                     {"app_id", a.app_id}, {"name", a.display_name}, {"exe_path", a.exe_path},
                     {"aumid", a.aumid}, {"running", a.running}, {"window_count", a.window_count}});
    }
    res = makeOkJson({{"count", arr.size()}, {"apps", std::move(arr)}});
  } else if (act == "get_action_schema") {
    auto r = getUiaActionSchema(llm::jsonStrOr(args, "uia_action", llm::jsonStrOr(args, "action_name")));
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "launch_app") {
    if (!req.authorized_app) return makeFail("APP_ACCESS_DENIED", "Authorized application required");
    auto launched = launchDesktopApp(*req.authorized_app, cfg.timeout_ms, exec_stop);
    if (!launched) return failPhysical(launched.error());
    auto wins = listAppWindows(req.authorized_app->app_id);
    nlohmann::json warr = nlohmann::json::array();
    for (const auto& w : wins) {
      coords_.observeWindow(sid, w);
      warr.push_back(windowToJson(w));
    }
    // 启动等待超时未出现窗口时不能谎报 launched:true；由调用方决定是否提示稍后刷新窗口
    res = makeOkJson({{"launched", launched->running}, {"name", launched->display_name}, {"windows", std::move(warr)}});
  } else if (act == "list_windows") {
    if (!req.authorized_app) return makeFail("APP_ACCESS_DENIED", "Authorized application required");
    auto wins = listAppWindows(req.authorized_app->app_id);
    nlohmann::json warr = nlohmann::json::array();
    for (const auto& w : wins) {
      coords_.observeWindow(sid, w);
      warr.push_back(windowToJson(w));
    }
    res = makeOkJson({{"count", warr.size()}, {"windows", std::move(warr)}});
  } else if (act == "activate" || act == "show") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
    auto updated = (act == "activate") ? activateAppWindow(*win) : showAppWindow(*win);
    if (!updated) return failPhysical(updated.error());
    coords_.observeWindow(sid, *updated);
    res = makeOkJson(windowToJson(*updated));
  } else if (act == "get_state") {
    auto win = resolveWin();
    if (!win) return makeFail(win.error());
    const bool details = llm::jsonBoolOr(args, "details", false);
    const bool show_diff = llm::jsonBoolOr(args, "show_diff", llm::jsonBoolOr(args, "showDiff", false));
    const int max_el = static_cast<int>(std::clamp<int64_t>(llm::jsonInt64Or(args, "max_elements", cfg.max_elements), 1, 10000));
    const int max_d = static_cast<int>(std::clamp<int64_t>(llm::jsonInt64Or(args, "max_depth", cfg.max_depth), 1, 100));
    const bool include_menus = llm::jsonBoolOr(args, "include_menus", false);
    auto st = uia_.getState(sid, *win, details, max_el, max_d, cfg.timeout_ms, exec_stop, show_diff, include_menus);
    if (!st) return failPhysical(st.error());
    coords_.observeWindow(sid, st->window);
    std::ostringstream ss;
    ss << "Snapshot: " << st->snapshot_id << " | Window: " << st->window.window_id
       << " \"" << st->window.title << "\" (" << st->window.width << "x" << st->window.height
       << " @ " << st->window.dpi << "dpi) | Elements: " << st->element_count
       << (st->diff_applied ? " [diff]" : "")
       << (st->truncated ? " [truncated]" : "")
       << (st->has_unreadable_elements ? " [partial: unreadable elements]" : "") << "\n\n" << st->tree_text;
    res.ok = true;
    res.output = ss.str();
    nlohmann::json pv = {{"snapshot_id", st->snapshot_id}, {"window", windowToJson(st->window)},
                         {"element_count", st->element_count}, {"truncated", st->truncated},
                         {"hasUnreadableElements", st->has_unreadable_elements},
                         {"diff_applied", st->diff_applied}, {"tree", st->tree_text}};
    if (!st->diff_fallback_reason.empty()) pv["diff_fallback_reason"] = st->diff_fallback_reason;
    if (req.authorized_app) {
      nlohmann::json warr = nlohmann::json::array();
      for (const auto& aw : listAppWindows(req.authorized_app->app_id)) {
        coords_.observeWindow(sid, aw);
        warr.push_back(windowToJson(aw));
      }
      pv["windows"] = std::move(warr);
    }
    res.program_value = std::move(pv);
  } else if (act == "list_actions") {
    auto r = uia_.listActions(sid, llm::jsonStrOr(args, "snapshot_id"), llm::jsonStrOr(args, "element_id"));
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "perform_action") {
    const std::string snap_id = llm::jsonStrOr(args, "snapshot_id");
    const std::string eid = llm::jsonStrOr(args, "element_id");
    const uintptr_t hv = uia_.snapshotWindowHwnd(sid, snap_id);
    if (hv != 0) {
      if (auto blk = checkNotBlockedWindowHwnd(hv); !blk) return makeFail(blk.error());
      if (auto uipi = requireWindowControllable(hv); !uipi) return makeFail(uipi.error());
      border_.showForWindow(hv, sid);
    }
    std::optional<std::pair<int, int>> action_pt;
    uintptr_t action_hwnd = 0;
    if (!snap_id.empty() && !eid.empty()) {
      if (auto pt = uia_.locateElementCenter(sid, snap_id, eid, 0)) {
        action_hwnd = pt->hwnd_val;
        if (action_hwnd != 0) border_.showForWindow(action_hwnd, sid);
        const auto fl = pointer_.flyTo(sid, action_hwnd, false, pt->screen_x, pt->screen_y, 0, yield_.get(), exec_stop);
        if (auto fail = handleFlight(fl, "element action")) return *fail;
        action_pt = std::make_pair(pt->screen_x, pt->screen_y);
      }
    }
    if (auto stp = checkStopBeforeMutate()) return *stp;
    const uintptr_t fg_before = sampleForegroundHwnd();
    const nlohmann::json arg_val = args.contains("argument") ? args["argument"] : nlohmann::json{};
    auto r = uia_.performAction(sid, snap_id, eid, llm::jsonStrOr(args, "uia_action"), arg_val);
    if (r && action_pt.has_value()) pointer_.triggerClickRipple(sid, action_hwnd, action_pt->first, action_pt->second);
    res = r ? makeOkJson(*r) : makeFail(r.error());
    attachForegroundChanged(res, fg_before);
  } else if (act == "invoke") {
    const std::string snap_id = llm::jsonStrOr(args, "snapshot_id");
    const std::string eid = llm::jsonStrOr(args, "element_id");
    if (const uintptr_t hv = uia_.snapshotWindowHwnd(sid, snap_id); hv != 0) {
      if (auto blk = checkNotBlockedWindowHwnd(hv); !blk) return makeFail(blk.error());
      if (auto uipi = requireWindowControllable(hv); !uipi) return makeFail(uipi.error());
    }
    std::optional<std::pair<int, int>> invoke_pt;
    uintptr_t invoke_hwnd = 0;
    if (!snap_id.empty() && !eid.empty()) {
      if (auto pt = uia_.locateElementCenter(sid, snap_id, eid, 0)) {
        invoke_hwnd = pt->hwnd_val;
        if (invoke_hwnd != 0) border_.showForWindow(invoke_hwnd, sid);
        const auto fl = pointer_.flyTo(sid, invoke_hwnd, false, pt->screen_x, pt->screen_y, 0, yield_.get(), exec_stop);
        if (auto fail = handleFlight(fl, "element invoke")) return *fail;
        invoke_pt = std::make_pair(pt->screen_x, pt->screen_y);
      }
    }
    if (auto stp = checkStopBeforeMutate()) return *stp;
    const uintptr_t fg_before = sampleForegroundHwnd();
    auto r = uia_.invokeElement(sid, snap_id, eid);
    if (r && invoke_pt.has_value()) {
      pointer_.triggerClickRipple(sid, invoke_hwnd, invoke_pt->first, invoke_pt->second);
    }
    res = r ? makeOkJson(*r) : makeFail(r.error());
    attachForegroundChanged(res, fg_before);
  } else if (act == "set_value") {
    const std::string snap_id = llm::jsonStrOr(args, "snapshot_id");
    const std::string eid = llm::jsonStrOr(args, "element_id");
    const uintptr_t hv = uia_.snapshotWindowHwnd(sid, snap_id);
    if (hv != 0) {
      if (auto blk = checkNotBlockedWindowHwnd(hv); !blk) return makeFail(blk.error());
      if (auto uipi = requireWindowControllable(hv); !uipi) return makeFail(uipi.error());
      border_.showForWindow(hv, sid);
    }
    std::optional<std::pair<int, int>> value_pt;
    uintptr_t value_hwnd = 0;
    if (!snap_id.empty() && !eid.empty()) {
      if (auto pt = uia_.locateElementCenter(sid, snap_id, eid, 0)) {
        value_hwnd = pt->hwnd_val;
        if (value_hwnd != 0) border_.showForWindow(value_hwnd, sid);
        const auto fl = pointer_.flyTo(sid, value_hwnd, false, pt->screen_x, pt->screen_y, 0, yield_.get(), exec_stop);
        if (auto fail = handleFlight(fl, "element set_value")) return *fail;
        value_pt = std::make_pair(pt->screen_x, pt->screen_y);
      }
    }
    if (auto stp = checkStopBeforeMutate()) return *stp;
    const uintptr_t fg_before = sampleForegroundHwnd();
    auto r = uia_.setElementValue(sid, snap_id, eid, llm::jsonStrOr(args, "value", llm::jsonStrOr(args, "text")));
    if (r && value_pt.has_value()) pointer_.triggerClickRipple(sid, value_hwnd, value_pt->first, value_pt->second);
    res = r ? makeOkJson(*r) : makeFail(r.error());
    attachForegroundChanged(res, fg_before);
  } else if (act == "select_text") {
    const std::string snap_id = llm::jsonStrOr(args, "snapshot_id");
    const uintptr_t hv = uia_.snapshotWindowHwnd(sid, snap_id);
    if (hv != 0) {
      if (auto blk = checkNotBlockedWindowHwnd(hv); !blk) return makeFail(blk.error());
      if (auto uipi = requireWindowControllable(hv); !uipi) return makeFail(uipi.error());
      border_.showForWindow(hv, sid);
    }
    if (auto stp = checkStopBeforeMutate()) return *stp;
    const uintptr_t fg_before = sampleForegroundHwnd();
    auto r = uia_.selectElementText(sid, snap_id, llm::jsonStrOr(args, "element_id"),
                                    llm::jsonStrOr(args, "text"), llm::jsonStrOr(args, "selection_type", "text"),
                                    llm::jsonStrOr(args, "prefix"), llm::jsonStrOr(args, "suffix"));
    res = r ? makeOkJson(*r) : makeFail(r.error());
    attachForegroundChanged(res, fg_before);
  } else if (act == "screenshot") {
    if (!req.model_supports_images) {
      return makeFail("MODEL_DOES_NOT_SUPPORT_IMAGES",
                      "Active model does not support image input; use get_state (UI Automation) instead.");
    }
    auto win = resolveWin();
    if (!win) return makeFail(win.error());
    auto cap = capture_.captureWindow(*win, req.dsh_home, cfg.timeout_ms, exec_stop,
                                       cfg.screenshot_target ? &*cfg.screenshot_target : nullptr);
    if (!cap) return failPhysical(cap.error());
    coords_.recordScreenshot(sid, cap->window, cap->width, cap->height);

    res.ok = true;
    res.image_bytes = std::move(cap->bytes);
    res.image_media_type = std::move(cap->media_type);
    res.image_width = cap->width;
    res.image_height = cap->height;
    res.meta = {{"cardType", "computer_use_screenshot"},
                {"windowId", cap->window.window_id},
                {"title", cap->window.title},
                {"exe", cap->window.exe_name},
                {"width", cap->width},
                {"height", cap->height},
                {"captureMethod", cap->capture_method}};
    nlohmann::json out = {{"window_id", cap->window.window_id},
                          {"title", cap->window.title},
                          {"width", cap->width},
                          {"height", cap->height},
                          {"raw_width", cap->raw_width},
                          {"raw_height", cap->raw_height},
                          {"dpi", cap->window.dpi},
                          {"capture_method", cap->capture_method},
                          {"coordinate_space", "screenshot-pixels"}};
    out["bounds"] = {{"x", cap->window.left}, {"y", cap->window.top},
                      {"width", cap->window.width}, {"height", cap->window.height}};
    out["mime_type"] = cap->media_type;
    res.output = out.dump(2);
    res.program_value = std::move(out);
  } else if (act == "mouse_move") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
    if (llm::jsonBoolOr(args, "move_by", llm::jsonBoolOr(args, "moveBy", false))) {
      // moveBy：只接受窗口与有符号 32 位位移，与元素定位、relative 千分比坐标互斥
      if (!trimAscii(llm::jsonStrOr(args, "element_id")).empty()) {
        return failPhysical("INVALID_ARGUMENT", "mouseMove params: elementId is not supported with moveBy");
      }
      if (llm::jsonBoolOr(args, "relative", false)) {
        return failPhysical("INVALID_ARGUMENT", "Using moveBy and relative together is not supported");
      }
      int dx = 0;
      int dy = 0;
      if (!readInt32Exact(args, "x", dx) || !readInt32Exact(args, "y", dy)) {
        return failPhysical("INVALID_ARGUMENT", "moveBy requires signed 32-bit integer x and y displacements");
      }
      const uintptr_t fg_before = sampleForegroundHwnd();
      auto r = input_.mouseMoveRelative(sid, *win, dx, dy, use_system_input);
      res = r ? makeOkJson(*r) : makeFail(r.error());
      if (!use_system_input) attachForegroundChanged(res, fg_before);
    } else {
      auto pt = resolvePt(*win);
      if (!pt) return failPhysical(pt.error());
      if (use_system_input) maybeNudgePreview(pt->first, pt->second);
      const auto fl = pointer_.flyTo(sid, win->hwnd_val, use_system_input, pt->first, pt->second, 0, yield_.get(), exec_stop);
      if (auto fail = handleFlight(fl, "pointer movement")) return *fail;
      if (auto ref = refreshWindowAfterFlight(*win, *pt); !ref) return failPhysical(ref.error());
      if (yield_ && yield_->isEmergencyStopped()) {
        return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation");
      }
      if (use_system_input && yield_ && yield_->isPaused()) {
        return failPhysical("USER_ACTIVE", "User input interrupted pointer movement");
      }
      const uintptr_t fg_before = sampleForegroundHwnd();
      auto r = input_.mouseMove(sid, *win, pt->first, pt->second, use_system_input);
      res = r ? makeOkJson(*r) : makeFail(r.error());
      if (!use_system_input) attachForegroundChanged(res, fg_before);
    }
  } else if (act == "click") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
    auto pt = resolvePt(*win);
    if (!pt) return failPhysical(pt.error());
    if (use_system_input) maybeNudgePreview(pt->first, pt->second);
    const auto fl = pointer_.flyTo(sid, win->hwnd_val, use_system_input, pt->first, pt->second, 0, yield_.get(), exec_stop);
    if (auto fail = handleFlight(fl, "click")) return *fail;
    if (auto ref = refreshWindowAfterFlight(*win, *pt); !ref) return failPhysical(ref.error());
    if (yield_ && yield_->isEmergencyStopped()) {
      return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation");
    }
    if (use_system_input && yield_ && yield_->isPaused()) {
      return failPhysical("USER_ACTIVE", "User input interrupted click");
    }
    const std::string btn = llm::jsonStrOr(args, "button", "left");
    const int clicks = static_cast<int>(std::clamp<int64_t>(llm::jsonInt64Or(args, "clicks", 1), 1, 3));
    const int64_t raw_hold_ms = llm::jsonInt64Or(args, "hold_ms", 0);
    if (raw_hold_ms < 0 || raw_hold_ms > cfg.max_click_hold_ms) {
      return failPhysical("INVALID_ARGUMENT",
                          "hold_ms (" + std::to_string(raw_hold_ms) + ") exceeds max_click_hold_ms (" +
                              std::to_string(cfg.max_click_hold_ms) + ")");
    }
    const int hold_ms = static_cast<int>(raw_hold_ms);
    const uintptr_t fg_before = sampleForegroundHwnd();
    auto r = input_.click(sid, *win, pt->first, pt->second, btn, clicks, jsonStringVec(args, "modifiers"),
                          hold_ms, cfg.max_click_hold_ms, use_system_input, exec_stop);
    if (r) {
      pointer_.triggerClickRipple(sid, win->hwnd_val, pt->first, pt->second, clicks, std::max(0, hold_ms));
    }
    res = r ? makeOkJson(*r) : makeExecFail(r.error());
    if (!use_system_input) attachForegroundChanged(res, fg_before);
  } else if (act == "toggle_mouse") {
    if (is_release_up) {
      // 释放鼠标按键不依赖目标窗口存活或前景状态，且自动沿用按下时的 Level 1 / Level 4 通道
      auto r = input_.toggleMouse(sid, CuaWindowInfo{}, llm::jsonStrOr(args, "button", "left"), dir_norm, use_system_input);
      res = r ? makeOkJson(*r) : makeFail(r.error());
    } else {
      auto win = resolveWin();
      if (!win) return failPhysical(win.error());
      if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
      const uintptr_t fg_before = sampleForegroundHwnd();
      auto r = input_.toggleMouse(sid, *win, llm::jsonStrOr(args, "button", "left"), dir_norm, use_system_input,
                                  llm::jsonStrOr(args, "app_handle"));
      res = r ? makeOkJson(*r) : makeFail(r.error());
      if (!use_system_input) attachForegroundChanged(res, fg_before);
    }
  } else if (act == "drag") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
    const bool rel = llm::jsonBoolOr(args, "relative", false);
    if (!args.contains("from_x") || !args.contains("from_y") || !args.contains("to_x") || !args.contains("to_y") ||
        !args["from_x"].is_number() || !args["from_y"].is_number() || !args["to_x"].is_number() ||
        !args["to_y"].is_number()) {
      return failPhysical("INVALID_ARGUMENT", "drag requires numeric from_x, from_y, to_x, to_y");
    }
    auto p1 = coords_.mapToDesktopPixel(sid, *win, args["from_x"].get<double>(), args["from_y"].get<double>(), rel);
    if (!p1) return failPhysical(p1.error());
    auto p2 = coords_.mapToDesktopPixel(sid, *win, args["to_x"].get<double>(), args["to_y"].get<double>(), rel);
    if (!p2) return failPhysical(p2.error());
    if (use_system_input) {
      maybeNudgePreview(p1->first, p1->second);
      maybeNudgePreview(p2->first, p2->second);
    }
    const int drag_dur_ms = static_cast<int>(std::clamp<int64_t>(llm::jsonInt64Or(args, "duration_ms", cfg.drag_duration_ms), 20, 6000));
    const auto fl = pointer_.flyTo(sid, win->hwnd_val, use_system_input, p1->first, p1->second, 0, yield_.get(), exec_stop);
    if (auto fail = handleFlight(fl, "drag")) return *fail;
    if (auto ref = refreshWindowAfterFlight(*win, *p1, &(*p2)); !ref) return failPhysical(ref.error());
    if (yield_ && yield_->isEmergencyStopped()) {
      return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation");
    }
    if (use_system_input && yield_ && yield_->isPaused()) {
      return failPhysical("USER_ACTIVE", "User input interrupted drag");
    }
    // 拖拽起点进入长按持握态（持续 drag_dur_ms），拖动全程维持下压与呼吸光环，松手自然弹起
    pointer_.triggerClickRipple(sid, win->hwnd_val, p1->first, p1->second, 1, std::max(120, drag_dur_ms));
    const uintptr_t drag_hwnd = win->hwnd_val;
    std::function<void(int, int)> on_drag_step = [this, sid, drag_hwnd](int sx, int sy) {
      pointer_.snapPose(sid, drag_hwnd, sx, sy);
    };
    const uintptr_t fg_before = sampleForegroundHwnd();
    const int drag_steps = static_cast<int>(std::clamp<int64_t>(llm::jsonInt64Or(args, "steps", cfg.drag_steps), 4, 60));
    auto r = input_.drag(sid, *win, p1->first, p1->second, p2->first, p2->second,
                         llm::jsonStrOr(args, "button", "left"), jsonStringVec(args, "modifiers"),
                         drag_dur_ms, drag_steps,
                         use_system_input, exec_stop, std::move(on_drag_step));
    if (r) {
      pointer_.snapPose(sid, win->hwnd_val, p2->first, p2->second);
    }
    res = r ? makeOkJson(*r) : makeExecFail(r.error());
    if (!use_system_input) attachForegroundChanged(res, fg_before);
  } else if (act == "scroll") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
    auto pt = resolvePt(*win);
    if (!pt) return failPhysical(pt.error());
    maybeNudgePreview(pt->first, pt->second);
    const auto fl = pointer_.flyTo(sid, win->hwnd_val, true, pt->first, pt->second, 0, yield_.get(), exec_stop);
    if (auto fail = handleFlight(fl, "scroll")) return *fail;
    if (auto ref = refreshWindowAfterFlight(*win, *pt); !ref) return failPhysical(ref.error());
    if (yield_ && yield_->isEmergencyStopped()) {
      return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation");
    }
    if (yield_ && yield_->isPaused()) {
      return failPhysical("USER_ACTIVE", "User input interrupted scroll");
    }
    const double dx = args.contains("delta_x") && args["delta_x"].is_number() ? args["delta_x"].get<double>() : 0.0;
    const double dy = args.contains("delta_y") && args["delta_y"].is_number() ? args["delta_y"].get<double>() : -3.0;
    auto r = input_.scroll(sid, *win, pt->first, pt->second, dx, dy);
    if (r) {
      pointer_.triggerClickRipple(sid, win->hwnd_val, pt->first, pt->second);
    }
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "type_text") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
    const uintptr_t fg_before = sampleForegroundHwnd();
    auto r = input_.typeText(sid, *win, llm::jsonStrOr(args, "text"), use_system_input, exec_stop);
    res = r ? makeOkJson(*r) : makeExecFail(r.error());
    if (!use_system_input) attachForegroundChanged(res, fg_before);
  } else if (act == "paste") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
    const uintptr_t fg_before = sampleForegroundHwnd();
    auto r = input_.pasteText(sid, *win, llm::jsonStrOr(args, "text"), llm::jsonStrOr(args, "format", "text"),
                              use_system_input, exec_stop, true, cfg.max_clipboard_bytes);
    res = r ? makeOkJson(*r) : makeExecFail(r.error());
    if (!use_system_input) attachForegroundChanged(res, fg_before);
  } else if (act == "press_key") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
    const uintptr_t fg_before = sampleForegroundHwnd();
    auto r = input_.pressKey(sid, *win, llm::jsonStrOr(args, "key"), jsonStringVec(args, "modifiers"),
                             use_system_input, exec_stop);
    res = r ? makeOkJson(*r) : makeExecFail(r.error());
    if (!use_system_input) attachForegroundChanged(res, fg_before);
  } else if (act == "send_key_event") {
    if (is_release_up) {
      // 释放按键自动沿用按下时的 Level 1 / Level 4 通道，窗口缺失时不阻断释放
      CuaWindowInfo win_or_empty;
      if (req.authorized_app) {
        if (auto win = resolveAppWindow(req.authorized_app->app_id, llm::jsonStrOr(args, "window_id"))) {
          win_or_empty = *win;
        }
      }
      auto r = input_.sendKeyEvent(sid, win_or_empty, llm::jsonStrOr(args, "key"), dir_norm, use_system_input,
                                   llm::jsonStrOr(args, "app_handle"));
      res = r ? makeOkJson(*r) : makeFail(r.error());
    } else {
      auto win = resolveWin();
      if (!win) return failPhysical(win.error());
      if (auto uipi = requireWindowControllable(win->hwnd_val); !uipi) return failPhysical(uipi.error());
      const uintptr_t fg_before = sampleForegroundHwnd();
      auto r = input_.sendKeyEvent(sid, *win, llm::jsonStrOr(args, "key"), dir_norm, use_system_input,
                                   llm::jsonStrOr(args, "app_handle"));
      res = r ? makeOkJson(*r) : makeFail(r.error());
      if (!use_system_input) attachForegroundChanged(res, fg_before);
    }
  } else if (act == "release_held_inputs") {
    const auto released = input_.releaseHeldInputsDetailed(sid);
    res = makeOkJson({{"released", released.size()}, {"inputs", heldInputsToUpstream(released)}});
  } else {
    return makeFail("INVALID_ARGUMENT", "Unknown computer_use action '" + act + "'");
  }

  // 仅物理输入动作失败或收到取消信号时自动逆序释放按住键，避免非物理 UIA 动作失败误释放键鼠；其余情况携带按住键列表供跨轮提醒
  held_guard.disarm = true;
  if ((is_physical_input && !res.ok) || exec_stop.stop_requested()) {
    const int rel = pre_released + input_.releaseHeldInputs(sid);
    if (rel > 0) res.output += "\n(Auto-released " + std::to_string(rel) + " held input(s).)";
  } else {
    res.held_labels = input_.heldLabels(sid);
  }
  return res;
}

}  // namespace dsh::plugin::cua
