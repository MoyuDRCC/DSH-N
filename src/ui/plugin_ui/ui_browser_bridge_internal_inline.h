#pragma once

// 由 ui_browser_bridge_internal.h 在 DockBrowserBridgeImpl 类体内包含的成员实现片段
  Result<plugin::DockBrowserNavResult> goBack(std::string_view session_id,
                                              std::string_view tab_id,
                                              int64_t timeout_ms,
                                              std::stop_token stop) override {
    return runHistoryAction(session_id, tab_id, HistoryAction::Back, timeout_ms, stop);
  }

  Result<plugin::DockBrowserNavResult> goForward(std::string_view session_id,
                                                 std::string_view tab_id,
                                                 int64_t timeout_ms,
                                                 std::stop_token stop) override {
    return runHistoryAction(session_id, tab_id, HistoryAction::Forward, timeout_ms, stop);
  }

  Result<plugin::DockBrowserNavResult> reload(std::string_view session_id,
                                              std::string_view tab_id,
                                              int64_t timeout_ms,
                                              std::stop_token stop) override {
    return runHistoryAction(session_id, tab_id, HistoryAction::Reload, timeout_ms, stop);
  }

  Result<void> closeTab(std::string_view session_id, std::string_view tab_id, std::stop_token stop) override {
    const std::string sid(session_id);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    bool closed = false;
    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          if (tid_w.empty()) {
            auto list = ctrl.dockState().listSessionBrowsers(sid);
            for (const auto& ref : list) {
              if (ref.active) {
                closed = ctrl.dockState().closeSessionBrowser(sid, ref.content_id);
                break;
              }
            }
            if (!closed && !list.empty()) {
              closed = ctrl.dockState().closeSessionBrowser(sid, list.back().content_id);
            }
          } else {
            closed = ctrl.dockState().closeSessionBrowser(sid, tid_w);
          }
          if (closed) el::requestCompose();
        })) {
      return Error::make(ErrorDomain::Internal, "BROWSER_HOST_UNAVAILABLE", "Desktop UI host is unavailable");
    }
    if (!closed) {
      return Error::make(ErrorDomain::Tool, "BROWSER_TAB_NOT_FOUND", "No matching browser tab to close");
    }
    return Result<void>::success();
  }

  void disposeSession(std::string_view session_id) override {
    if (session_id.empty()) return;
    const std::string sid(session_id);
    std::shared_ptr<std::stop_source> ss;
    {
      std::scoped_lock lk(control_mu_);
      if (auto it = controls_.find(normalizeSessionKey(sid)); it != controls_.end()) {
        ss = it->second.stop_src;
        controls_.erase(it);
      }
    }
    if (ss) ss->request_stop();
    control_cv_.notify_all();
    {
      std::scoped_lock lk(session_locks_mu_);
      session_locks_.erase(sid);
    }
    postUiFireAndForget([weak_c = weakController(), sid]() {
      if (auto ctrl = weak_c.lock()) {
        ctrl->dockState().disposeSessionBrowsers(sid);
        el::requestCompose();
      }
    });
  }

  Result<std::string> evalJs(std::string_view session_id,
                             std::string_view tab_id,
                             std::string_view script,
                             int64_t timeout_ms,
                             std::stop_token stop) override {
    const std::string sid(session_id);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    const std::wstring script_w = utf::utf8ToWide(script);

    auto lock = acquireSessionLock(sid);
    std::scoped_lock op_lk(*lock);

    struct JsWait {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
      std::wstring result;
    };
    auto waiter = std::make_shared<JsWait>();
    std::optional<Error> init_err;

    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          BrowserTabState* b = resolveExistingSessionBrowserOnUi(ctrl, sid, tid_w);
          if (!b || !b->controller) {
            init_err = Error::make(ErrorDomain::Tool, "BROWSER_NO_TAB",
                                   "No active browser tab in this session. Call browser_navigate first.");
            return;
          }
          if (!ensureHostReadyOnUi(ctrl, *b)) {
            init_err = Error::make(ErrorDomain::Internal, "BROWSER_HOST_UNAVAILABLE",
                                   "Unable to attach built-in WebView host to desktop window");
            return;
          }
          std::weak_ptr<JsWait> weak_w = waiter;
          b->controller->evalJs(script_w, [weak_w](const std::wstring& json_res) {
            if (auto w = weak_w.lock()) {
              std::scoped_lock lk(w->mu);
              if (!w->done) {
                w->done = true;
                w->result = json_res;
                w->cv.notify_all();
              }
            }
          });
        })) {
      return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "evalJs cancelled");
    }
    if (init_err) return *init_err;

    const int64_t eff_timeout = std::clamp<int64_t>(timeout_ms, 1000, 120'000);
    const std::stop_token ctrl_stop = sessionControlStopToken(sid);
    auto wake = [waiter]() {
      std::scoped_lock lk(waiter->mu);
      waiter->cv.notify_all();
    };
    std::stop_callback scb(stop, wake);
    std::stop_callback shut_cb(shutdown_stop_.get_token(), wake);
    std::stop_callback ctrl_cb(ctrl_stop, wake);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout);
    std::unique_lock lk(waiter->mu);
    while (!waiter->done) {
      if (ctrl_stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "USER_INTERRUPTED", "User stopped browser automation");
      }
      if (stop.stop_requested() || !isAlive()) {
        return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "evalJs cancelled");
      }
      if (waiter->cv.wait_until(lk, deadline) == std::cv_status::timeout) {
        if (!waiter->done) {
          return Error::make(ErrorDomain::Tool, "BROWSER_JS_TIMEOUT", "JavaScript evaluation timed out", true);
        }
        break;
      }
    }
    return utf::wideToUtf8(waiter->result);
  }

  Result<std::string> callCdp(std::string_view session_id,
                              std::string_view tab_id,
                              std::string_view method,
                              std::string_view params_json,
                              int64_t timeout_ms,
                              std::stop_token stop) override {
    const std::string sid(session_id);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    const std::wstring method_w = utf::utf8ToWide(method);
    const std::wstring params_w = utf::utf8ToWide(params_json.empty() ? "{}" : params_json);

    auto lock = acquireSessionLock(sid);
    std::scoped_lock op_lk(*lock);

    struct CdpWait {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
      bool ok = false;
      std::wstring payload;
    };
    auto waiter = std::make_shared<CdpWait>();
    std::optional<Error> init_err;

    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          BrowserTabState* b = resolveExistingSessionBrowserOnUi(ctrl, sid, tid_w);
          if (!b || !b->controller) {
            init_err = Error::make(ErrorDomain::Tool, "BROWSER_NO_TAB",
                                   "No active browser tab in this session. Call browser_navigate first.");
            return;
          }
          if (!ensureHostReadyOnUi(ctrl, *b)) {
            init_err = Error::make(ErrorDomain::Internal, "BROWSER_HOST_UNAVAILABLE",
                                   "Unable to attach built-in WebView host to desktop window");
            return;
          }
          std::weak_ptr<CdpWait> weak_w = waiter;
          b->controller->callDevToolsProtocol(method_w, params_w, [weak_w](bool ok, const std::wstring& res) {
            if (auto w = weak_w.lock()) {
              std::scoped_lock lk(w->mu);
              if (!w->done) {
                w->done = true;
                w->ok = ok;
                w->payload = res;
                w->cv.notify_all();
              }
            }
          });
        })) {
      return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "CDP call cancelled");
    }
    if (init_err) return *init_err;

    const int64_t eff_timeout = std::clamp<int64_t>(timeout_ms, 1000, 120'000);
    const std::stop_token ctrl_stop = sessionControlStopToken(sid);
    auto wake = [waiter]() {
      std::scoped_lock lk(waiter->mu);
      waiter->cv.notify_all();
    };
    std::stop_callback scb(stop, wake);
    std::stop_callback shut_cb(shutdown_stop_.get_token(), wake);
    std::stop_callback ctrl_cb(ctrl_stop, wake);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout);
    std::unique_lock lk(waiter->mu);
    while (!waiter->done) {
      if (ctrl_stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "USER_INTERRUPTED", "User stopped browser automation");
      }
      if (stop.stop_requested() || !isAlive()) {
        return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "CDP call cancelled");
      }
      if (waiter->cv.wait_until(lk, deadline) == std::cv_status::timeout) {
        if (!waiter->done) {
          return Error::make(ErrorDomain::Tool, "BROWSER_CDP_TIMEOUT",
                             "CDP method timed out: " + std::string(method), true);
        }
        break;
      }
    }
    if (!waiter->ok) {
      return Error::make(ErrorDomain::Tool, "BROWSER_CDP_FAILED", utf::wideToUtf8(waiter->payload));
    }
    return utf::wideToUtf8(waiter->payload);
  }

  void reportVisualCue(std::string_view session_id,
                       std::string_view tab_id,
                       const plugin::BrowserVisualCue& cue,
                       std::stop_token stop) override {
    if (stop.stop_requested() || !isAlive()) return;
    const std::string sid(session_id);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    int64_t wait_ms = 0;

    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          BrowserTabState* b = resolveExistingSessionBrowserOnUi(ctrl, sid, tid_w);
          if (!b) return;
          if (!b->visual_state) b->visual_state = std::make_shared<BrowserVisualState>();
          bool is_active_tab = false;
          for (const auto& ref : ctrl.dockState().listSessionBrowsers(sid)) {
            if (ref.state == b) {
              is_active_tab = ref.active;
              break;
            }
          }
          const bool dcomp = b->controller && b->controller->isCompositionMode();
          const bool dock_visible = ctrl.isDockVisibleOnCurrentPage() || ctrl.hasDockFloatingPanes();
          const bool viewport_visible =
              dcomp && is_active_tab && isCurrentSessionOnUi(ctrl, sid) && dock_visible &&
              !b->url.empty() && !b->needs_restore;
          const double zoom = b->controller ? b->controller->zoomFactor() : 1.0;
          wait_ms = applyBrowserVisualCue(*b->visual_state, sid, cue, zoom, viewport_visible, el::isReducedMotion());
          el::requestCompose();
        })) {
      return;
    }

    // 仅前台可见且非减动时短暂等待指针飞抵按压触底瞬间，收起/后台任务零等待；急停或暂停时即刻退出等待
    if (wait_ms > 0) {
      const std::stop_token ctrl_stop = sessionControlStopToken(sid);
      const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min<int64_t>(wait_ms, 500));
      while (std::chrono::steady_clock::now() < end) {
        if (stop.stop_requested() || ctrl_stop.stop_requested() || !isAlive()) break;
        const auto cs = queryControlState(sid);
        if (cs.paused || cs.manual_takeover || cs.emergency_stopped) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
      }
    }
  }

  void clearVisualSession(std::string_view session_id) override {
    const std::string sid(session_id);
    postUiFireAndForget([weak_c = weakController(), sid]() {
      if (auto ctrl = weak_c.lock()) {
        bool changed = false;
        if (sid.empty()) {
          // 空 session_id 表示关闭全局视觉开关：温和淡出当前会话可见浏览器特效
          for (const auto& ref : ctrl->dockState().listSessionBrowsers(ctrl->dockState().currentSessionKey())) {
            if (ref.state && ref.state->visual_state) {
              ref.state->visual_state->border_presence.releaseAll();
              ref.state->visual_state->pointer_presence.releaseAll();
              changed = true;
            }
          }
        } else {
          for (const auto& ref : ctrl->dockState().listSessionBrowsers(sid)) {
            if (ref.state && ref.state->visual_state) {
              clearBrowserVisualSession(*ref.state->visual_state, sid);
              changed = true;
            }
          }
        }
        if (changed) el::requestCompose();
      }
    });
  }

  // 每会话人机协同门控：支持暂停/人工接管挂起、恢复后强制先重新观察、急停即时拦截
  plugin::BrowserControlGateOutcome waitForControlGate(std::string_view session_id,
                                                       plugin::BrowserGateAccess access,
                                                       std::stop_token stop) override {
    const std::string key = normalizeSessionKey(session_id);
    auto wake = [this]() {
      std::scoped_lock lk(control_mu_);
      control_cv_.notify_all();
    };
    std::stop_callback scb(stop, wake);
    std::stop_callback shut_cb(shutdown_stop_.get_token(), wake);

    std::unique_lock lk(control_mu_);
    if (!isAlive() || stop.stop_requested()) return plugin::BrowserControlGateOutcome::Cancelled;
    auto& init_sc = controls_[key];
    if (init_sc.emergency_stopped) return plugin::BrowserControlGateOutcome::EmergencyStopped;

    bool waited_paused = false;
    while (true) {
      auto it = controls_.find(key);
      if (it == controls_.end() || !isAlive() || stop.stop_requested()) {
        return plugin::BrowserControlGateOutcome::Cancelled;
      }
      if (it->second.emergency_stopped) {
        return plugin::BrowserControlGateOutcome::EmergencyStopped;
      }
      if (!it->second.paused && !it->second.manual_takeover) {
        if (access == plugin::BrowserGateAccess::Observe) {
          it->second.need_reobserve = false;
          return plugin::BrowserControlGateOutcome::Clear;
        }
        if (access == plugin::BrowserGateAccess::Mutating && (waited_paused || it->second.need_reobserve)) {
          it->second.need_reobserve = true;
          return plugin::BrowserControlGateOutcome::ResumedReobserve;
        }
        return plugin::BrowserControlGateOutcome::Clear;
      }
      waited_paused = true;
      control_cv_.wait(lk);
    }
  }

  std::stop_token sessionControlStopToken(std::string_view session_id) override {
    const std::string key = normalizeSessionKey(session_id);
    std::scoped_lock lk(control_mu_);
    auto& sc = controls_[key];
    if (!sc.stop_src) sc.stop_src = std::make_shared<std::stop_source>();
    return sc.stop_src->get_token();
  }

  void onTurnEndControl(std::string_view session_id) override {
    const std::string key = normalizeSessionKey(session_id);
    bool changed = false;
    {
      std::scoped_lock lk(control_mu_);
      if (auto it = controls_.find(key); it != controls_.end()) {
        auto& sc = it->second;
        changed = sc.paused || sc.manual_takeover || sc.emergency_stopped || sc.need_reobserve;
        sc.paused = false;
        sc.manual_takeover = false;
        sc.emergency_stopped = false;
        sc.need_reobserve = false;
        sc.stop_src = std::make_shared<std::stop_source>();
      }
    }
    if (changed) {
      control_cv_.notify_all();
      postUiFireAndForget([]() { el::requestCompose(); });
    }
  }

  plugin::BrowserControlState queryControlState(std::string_view session_id) const override {
    const std::string key = normalizeSessionKey(session_id);
    std::scoped_lock lk(control_mu_);
    if (auto it = controls_.find(key); it != controls_.end()) {
      return {it->second.paused, it->second.manual_takeover, it->second.emergency_stopped};
    }
    return {};
  }

  void setSessionPaused(std::string_view session_id, bool paused) override {
    const std::string key = normalizeSessionKey(session_id);
    {
      std::scoped_lock lk(control_mu_);
      auto& sc = controls_[key];
      if (paused) {
        if (!sc.emergency_stopped) {
          sc.paused = true;
          sc.need_reobserve = true;
        }
      } else {
        sc.paused = false;
        sc.manual_takeover = false;
        if (sc.emergency_stopped) {
          sc.emergency_stopped = false;
          sc.stop_src = std::make_shared<std::stop_source>();
        }
      }
    }
    control_cv_.notify_all();
    postUiFireAndForget([]() { el::requestCompose(); });
  }

  void setSessionTakeover(std::string_view session_id, bool takeover) override {
    const std::string key = normalizeSessionKey(session_id);
    {
      std::scoped_lock lk(control_mu_);
      auto& sc = controls_[key];
      if (takeover) {
        sc.manual_takeover = true;
        sc.paused = false;
        if (sc.emergency_stopped) {
          sc.emergency_stopped = false;
          sc.stop_src = std::make_shared<std::stop_source>();
        }
        sc.need_reobserve = true;
      } else {
        sc.manual_takeover = false;
        sc.paused = false;
        if (sc.emergency_stopped) {
          sc.emergency_stopped = false;
          sc.stop_src = std::make_shared<std::stop_source>();
        }
      }
    }
    control_cv_.notify_all();
    postUiFireAndForget([]() { el::requestCompose(); });
  }

  void requestSessionStop(std::string_view session_id) override {
    const std::string key = normalizeSessionKey(session_id);
    std::shared_ptr<std::stop_source> ss;
    {
      std::scoped_lock lk(control_mu_);
      auto& sc = controls_[key];
      sc.emergency_stopped = true;
      sc.paused = false;
      sc.manual_takeover = false;
      sc.need_reobserve = false;
      if (!sc.stop_src) sc.stop_src = std::make_shared<std::stop_source>();
      ss = sc.stop_src;
    }
    if (ss) ss->request_stop();
    control_cv_.notify_all();
    clearVisualSession(session_id);
    postUiFireAndForget([]() { el::requestCompose(); });
  }

private:
  enum class HistoryAction : uint8_t { Back, Forward, Reload };

  Result<plugin::DockBrowserNavResult> runHistoryAction(std::string_view session_id,
                                                        std::string_view tab_id,
                                                        HistoryAction action,
                                                        int64_t timeout_ms,
                                                        std::stop_token stop) {
    const std::string sid(session_id);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    auto lock = acquireSessionLock(sid);
    std::scoped_lock op_lk(*lock);

    struct NavWait {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
      bool cancelled = false;
      bool ok = false;
      std::wstring err_text;
      std::wstring final_url;
    };
    auto waiter = std::make_shared<NavWait>();
    std::weak_ptr<el::ui::WebViewController> weak_wv;
    std::string resolved_tab_id;
    uint64_t listener_id = 0;
    std::optional<Error> init_err;

    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          BrowserTabState* b = resolveExistingSessionBrowserOnUi(ctrl, sid, tid_w);
          if (!b || !b->controller) {
            init_err = Error::make(ErrorDomain::Tool, "BROWSER_NO_TAB",
                                   "No active browser tab in this session. Call browser_navigate first.");
            return;
          }
          if (!ensureHostReadyOnUi(ctrl, *b)) {
            init_err = Error::make(ErrorDomain::Internal, "BROWSER_HOST_UNAVAILABLE",
                                   "Unable to attach built-in WebView host to desktop window");
            return;
          }
          if (action == HistoryAction::Back && !b->controller->canGoBack()) {
            init_err = Error::make(ErrorDomain::Tool, "BROWSER_NO_HISTORY", "Cannot go back: no previous page");
            return;
          }
          if (action == HistoryAction::Forward && !b->controller->canGoForward()) {
            init_err = Error::make(ErrorDomain::Tool, "BROWSER_NO_HISTORY", "Cannot go forward: no next page");
            return;
          }
          resolved_tab_id = utf::wideToUtf8(b->tab_key);
          weak_wv = b->controller;
          std::weak_ptr<NavWait> weak_w = waiter;
          listener_id = b->controller->addNavigationListener(
              [weak_w](const std::wstring& u, bool ok, int, const std::wstring& err) {
                if (auto w = weak_w.lock()) {
                  std::scoped_lock lk(w->mu);
                  if (!w->done) {
                    w->done = true;
                    w->ok = ok;
                    w->err_text = err;
                    w->final_url = u;
                    w->cv.notify_all();
                  }
                }
              });
          b->load_error.clear();
          b->loading = true;
          if (action == HistoryAction::Back) b->controller->goBack();
          else if (action == HistoryAction::Forward) b->controller->goForward();
          else b->controller->reload();
          el::requestCompose();
        })) {
      return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "History navigation cancelled");
    }
    if (init_err) return *init_err;

    const int64_t eff_timeout = std::clamp<int64_t>(timeout_ms, 1000, 120'000);
    const std::stop_token ctrl_stop = sessionControlStopToken(sid);
    bool timed_out = false;
    bool cancelled = false;
    bool user_stopped = false;
    {
      auto wake = [waiter]() {
        std::scoped_lock lk(waiter->mu);
        waiter->cv.notify_all();
      };
      std::stop_callback scb(stop, wake);
      std::stop_callback shut_cb(shutdown_stop_.get_token(), wake);
      std::stop_callback ctrl_cb(ctrl_stop, wake);
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_timeout);
      std::unique_lock lk(waiter->mu);
      while (!waiter->done) {
        if (ctrl_stop.stop_requested()) {
          cancelled = true;
          user_stopped = true;
          waiter->cancelled = true;
          break;
        }
        if (stop.stop_requested() || !isAlive()) {
          cancelled = true;
          waiter->cancelled = true;
          break;
        }
        if (waiter->cv.wait_until(lk, deadline) == std::cv_status::timeout) {
          timed_out = !waiter->done;
          if (timed_out) waiter->cancelled = true;
          break;
        }
      }
    }

    const std::wstring resolved_w = utf::utf8ToWide(resolved_tab_id);
    if (listener_id != 0 || cancelled || timed_out) {
      const bool stop_nav = cancelled || timed_out;
      postUiFireAndForget([weak_wv, weak_c = weakController(), listener_id, resolved_w, stop_nav]() {
        if (auto wv = weak_wv.lock()) {
          if (listener_id != 0) wv->removeNavigationListener(listener_id);
          if (stop_nav) wv->stop();
        }
        if (stop_nav) {
          if (auto c = weak_c.lock()) {
            if (auto* b = c->dockState().findBrowser(resolved_w)) {
              b->loading = false;
              el::requestCompose();
            }
          }
        }
      });
    }
    if (user_stopped) return Error::make(ErrorDomain::Cancelled, "USER_INTERRUPTED", "User stopped browser automation");
    if (cancelled) return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "Cancelled");
    if (timed_out) return Error::make(ErrorDomain::Network, "BROWSER_NAV_TIMEOUT", "History navigation timed out", true);

    {
      std::scoped_lock lk(waiter->mu);
      if (!waiter->ok) {
        return Error::make(ErrorDomain::Network, "BROWSER_NAV_FAILED",
                           waiter->err_text.empty() ? "Navigation failed" : utf::wideToUtf8(waiter->err_text));
      }
    }
    plugin::DockBrowserNavResult res;
    res.tab_id = resolved_tab_id;
    (void)runOnUiSync(stop, [&](AppController& ctrl) {
      if (const auto* b = ctrl.dockState().findBrowser(resolved_w)) {
        res.url = utf::wideToUtf8(b->url);
        res.title = utf::wideToUtf8(b->title);
        res.viewport = b->viewport;
      }
    });
    return res;
  }

  bool isAlive() const noexcept {
    return host_alive_ && host_alive_->load(std::memory_order_acquire) && !shutdown_stop_.stop_requested();
  }

  std::weak_ptr<AppController> weakController() const {
    std::scoped_lock lk(ctrl_mu_);
    return ctrl_;
  }

  std::shared_ptr<std::mutex> acquireSessionLock(const std::string& sid) {
    std::scoped_lock lk(session_locks_mu_);
    auto& ptr = session_locks_[sid];
    if (!ptr) ptr = std::make_shared<std::mutex>();
    return ptr;
  }

  static std::string normalizeSessionKey(std::string_view sid) {
    return sid.empty() ? std::string("__draft__") : std::string(sid);
  }

  static bool isCurrentSessionOnUi(AppController& ctrl, std::string_view sid) {
    return ctrl.dockState().currentSessionKey() == normalizeSessionKey(sid);
  }

  BrowserTabState* resolveExistingSessionBrowserOnUi(AppController& ctrl,
                                                     std::string_view session_id,
                                                     std::wstring_view preferred_cid) {
    auto list = ctrl.dockState().listSessionBrowsers(session_id);
    if (!preferred_cid.empty()) {
      for (const auto& ref : list) {
        if (ref.content_id == preferred_cid && ref.state) return ref.state;
      }
      return nullptr;
    }
    for (const auto& ref : list) {
      if (ref.active && ref.state) return ref.state;
    }
    return list.empty() ? nullptr : list.back().state;
  }

  BrowserTabState* prepareSessionBrowserOnUi(AppController& ctrl,
                                             std::string_view session_id,
                                             std::wstring_view preferred_cid,
                                             bool create_new,
                                             std::wstring initial_url,
                                             bool auto_open_dock,
                                             bool* out_newly_opened) {
    const bool had_browser_before = !ctrl.dockState().listSessionBrowsers(session_id).empty();
    bool newly_opened = false;
    BrowserTabState* b = ctrl.dockState().ensureSessionBrowser(
        session_id, preferred_cid, create_new, std::move(initial_url), &newly_opened);
    if (!b || !ensureHostReadyOnUi(ctrl, *b)) return nullptr;
    // 仅在当前用户正在查看该会话且首次创建浏览器页签时自动展开右侧栏；手动收起后再开新页签不反复弹窗打扰
    if (!had_browser_before && newly_opened && auto_open_dock && isCurrentSessionOnUi(ctrl, session_id) &&
        !ctrl.isDockOpen()) {
      ctrl.setDockOpen(true);
    }
    if (out_newly_opened) *out_newly_opened = newly_opened;
    el::requestCompose();
    return b;
  }

  void postUiFireAndForget(std::function<void()> fn) const {
    auto ctrl = weakController().lock();
    if (!ctrl || !isAlive()) return;
    if (std::this_thread::get_id() == ui_thread_id_) {
      fn();
      return;
    }
    static_cast<IUiHostBridge&>(*ctrl).postUi(std::move(fn));
  }

  // 带 abandoned/running 屏障的同步切 UI 线程：调用方取消返回前确保正在运行的 lambda 退出，彻底杜绝栈帧 UAF
  bool runOnUiSync(std::stop_token stop, const std::function<void(AppController&)>& fn) const {
    auto ctrl = weakController().lock();
    if (!ctrl || !isAlive() || stop.stop_requested()) return false;
    if (std::this_thread::get_id() == ui_thread_id_) {
      fn(*ctrl);
      return true;
    }
    struct WaitState {
      std::mutex mu;
      std::condition_variable cv;
      bool done = false;
      bool running = false;
      bool abandoned = false;
    };
    auto st = std::make_shared<WaitState>();
    static_cast<IUiHostBridge&>(*ctrl).postUi([st, weak_c = std::weak_ptr<AppController>(ctrl), fn]() {
      {
        std::scoped_lock lk(st->mu);
        if (st->abandoned) return;
        st->running = true;
      }
      if (auto c = weak_c.lock()) fn(*c);
      std::scoped_lock lk(st->mu);
      st->running = false;
      st->done = true;
      st->cv.notify_all();
    });
    auto wake = [st]() {
      std::scoped_lock lk(st->mu);
      st->cv.notify_all();
    };
    std::stop_callback scb(stop, wake);
    std::stop_callback shut_cb(shutdown_stop_.get_token(), wake);
    std::unique_lock lk(st->mu);
    while (!st->done) {
      if (stop.stop_requested() || !isAlive()) {
        st->abandoned = true;
        st->cv.wait(lk, [&]() { return !st->running; });
        return false;
      }
      st->cv.wait_for(lk, std::chrono::milliseconds(50));
    }
    return true;
  }

  struct SessionControl {
    bool paused = false;
    bool manual_takeover = false;
    bool emergency_stopped = false;
    bool need_reobserve = false;
    std::shared_ptr<std::stop_source> stop_src = std::make_shared<std::stop_source>();
  };

  mutable std::mutex ctrl_mu_;
  std::weak_ptr<AppController> ctrl_;
  std::shared_ptr<std::atomic<bool>> host_alive_;
  std::thread::id ui_thread_id_;
  std::stop_source shutdown_stop_;

  mutable std::mutex control_mu_;
  std::condition_variable control_cv_;
  std::unordered_map<std::string, SessionControl> controls_;

  std::mutex session_locks_mu_;
  std::unordered_map<std::string, std::shared_ptr<std::mutex>> session_locks_;

