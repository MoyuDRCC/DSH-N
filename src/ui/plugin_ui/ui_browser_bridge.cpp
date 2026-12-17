#include "plugin/services/browser_service.h"

#include "base/utf.h"
#include "ui/plugin_ui/ui_plugin_host.h"
#include "ui/state/app_controller.h"
#include "ui/views/shell/browser_visual_overlay.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

namespace {

plugin::DockBrowserTabInfo makeTabInfo(const BrowserTabState& b, bool active) {
  plugin::DockBrowserTabInfo info;
  info.tab_id = utf::wideToUtf8(b.tab_key);
  info.url = utf::wideToUtf8(b.url);
  info.title = utf::wideToUtf8(b.title);
  info.active = active;
  info.loading = b.loading;
  info.can_go_back = b.can_go_back;
  info.can_go_forward = b.can_go_forward;
  info.viewport = b.viewport;
  return info;
}

bool ensureHostReadyOnUi(AppController& ctrl, BrowserTabState& b) {
  ensureBrowserPersistentCallbacks(ctrl, b);
  el::WebViewConfig cfg;
  cfg.devTools = true;
  // 透传主窗口 DirectComposition 合成表面，避免预创建宿主退化为传统 HWND 子窗模式（确保弹窗与视觉特效无 Airspace 叠绘）
  cfg.surface = el::currentSurfaceOrNull();
  cfg.preferComposition = true;
  return b.controller && b.controller->ensureHost(el::currentWindow(), cfg, el::currentWindowPostToken()) != nullptr;
}

// 跨线程安全桥接右侧内置 WebView2 浏览器：按会话隔离持久化 WebViewController，
// 收起右侧栏或切换会话时底层 ICoreWebView2 仍在离屏 1280x800 视口中稳定运行
class DockBrowserBridgeImpl final : public plugin::DockBrowserBridgeService,
                                    public std::enable_shared_from_this<DockBrowserBridgeImpl> {
public:
  DockBrowserBridgeImpl(std::shared_ptr<std::atomic<bool>> host_alive, std::thread::id ui_tid)
      : host_alive_(std::move(host_alive)), ui_thread_id_(ui_tid) {}

  void setController(const std::shared_ptr<AppController>& ctrl) {
    std::scoped_lock lk(ctrl_mu_);
    ctrl_ = ctrl;
  }

  void beginShutdown() {
    shutdown_stop_.request_stop();
    std::vector<std::shared_ptr<std::stop_source>> to_stop;
    {
      std::scoped_lock lk(control_mu_);
      for (auto& [_, sc] : controls_) {
        sc.paused = false;
        sc.manual_takeover = false;
        sc.emergency_stopped = true;
        if (sc.stop_src) to_stop.push_back(sc.stop_src);
      }
    }
    for (auto& ss : to_stop) ss->request_stop();
    control_cv_.notify_all();
  }

  Result<std::vector<plugin::DockBrowserTabInfo>> listTabs(std::string_view session_id,
                                                           std::stop_token stop) override {
    std::optional<Result<std::vector<plugin::DockBrowserTabInfo>>> out;
    const std::string sid(session_id);
    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          std::vector<plugin::DockBrowserTabInfo> list;
          for (const auto& ref : ctrl.dockState().listSessionBrowsers(sid)) {
            if (ref.state) list.push_back(makeTabInfo(*ref.state, ref.active));
          }
          out = std::move(list);
        })) {
      return Error::make(ErrorDomain::Internal, "BROWSER_HOST_UNAVAILABLE", "Desktop UI host is unavailable");
    }
    return out.value_or(Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "Cancelled"));
  }

  Result<plugin::DockBrowserTabInfo> ensureTab(std::string_view session_id,
                                               std::string_view tab_id,
                                               bool create_new,
                                               bool auto_open_dock,
                                               std::stop_token stop) override {
    std::optional<Result<plugin::DockBrowserTabInfo>> out;
    const std::string sid(session_id);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          bool newly_opened = false;
          BrowserTabState* b =
              prepareSessionBrowserOnUi(ctrl, sid, tid_w, create_new, {}, auto_open_dock, &newly_opened);
          if (!b) {
            out = Error::make(ErrorDomain::Internal, "BROWSER_OPEN_FAILED",
                              "Failed to create or locate session browser tab");
            return;
          }
          out = makeTabInfo(*b, true);
        })) {
      return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "Browser operation cancelled");
    }
    return out.value_or(Error::make(ErrorDomain::Internal, "BROWSER_OPEN_FAILED", "Failed to ensure browser tab"));
  }

  Result<plugin::DockBrowserNavResult> navigate(
      std::string_view session_id,
      std::string_view tab_id,
      std::string_view url,
      bool auto_open_dock,
      int64_t timeout_ms,
      std::stop_token stop,
      const std::optional<plugin::BrowserViewportSpec>& viewport = std::nullopt,
      const std::optional<plugin::BrowserViewportSpec>& default_viewport_for_new_tab = std::nullopt) override {
    const std::string sid(session_id);
    const std::string url_s(url);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    const std::wstring url_w = utf::utf8ToWide(url);

    // 同一会话内统一按 session 串行化，避免空 tab_id 与显式 tab_id 并发操作同一页签；跨会话完全并行
    auto lock = acquireSessionLock(sid);
    std::scoped_lock op_lk(*lock);

    struct NavWait {
      std::mutex mu;
      std::condition_variable cv;
      bool nav_started = false;
      bool done = false;
      bool cancelled = false;
      bool ok = false;
      int err_code = 0;
      std::wstring err_text;
      std::wstring final_url;
    };
    auto waiter = std::make_shared<NavWait>();
    std::weak_ptr<el::ui::WebViewController> weak_wv;
    std::string resolved_tab_id;
    bool newly_opened = false;
    uint64_t listener_id = 0;
    std::optional<Error> init_err;

    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          BrowserTabState* b = prepareSessionBrowserOnUi(ctrl, sid, tid_w, false, {}, auto_open_dock, &newly_opened);
          if (!b || !b->controller) {
            init_err = Error::make(ErrorDomain::Internal, "BROWSER_OPEN_FAILED",
                                   "Failed to prepare built-in browser tab");
            return;
          }
          resolved_tab_id = utf::wideToUtf8(b->tab_key);
          weak_wv = b->controller;

          std::weak_ptr<NavWait> weak_w = waiter;
          listener_id = b->controller->addNavigationListener(
              [weak_w](const std::wstring& u, bool ok, int code, const std::wstring& err) {
                if (auto w = weak_w.lock()) {
                  std::scoped_lock lk(w->mu);
                  // 忽略异步 CDP 飞行期间旧页面触发的过期 NavigationCompleted，仅在本次导航发起后结算
                  if (!w->nav_started || w->done) return;
                  w->done = true;
                  w->ok = ok;
                  w->err_code = code;
                  w->err_text = err;
                  w->final_url = u;
                  w->cv.notify_all();
                }
              });

          // 优先级：显式传入 viewport > 新建页签默认视口 > 跨重启未同步 CDP 的移动端页签 > 保留页签已有视口
          std::optional<plugin::BrowserViewportSpec> target_vp;
          if (viewport.has_value()) {
            target_vp = *viewport;
          } else if (newly_opened && default_viewport_for_new_tab.has_value() && default_viewport_for_new_tab->active()) {
            target_vp = *default_viewport_for_new_tab;
          } else if (b->viewport.active() && b->viewport.mobile &&
                     b->viewport_cdp_mode == ViewportCdpUaMode::None) {
            target_vp = b->viewport;
          }

          if (target_vp.has_value()) {
            const std::wstring tab_key = b->tab_key;
            std::weak_ptr<AppController> weak_c = ctrl.shared_from_this();
            std::weak_ptr<NavWait> weak_nav = waiter;
            // 必须在首次 HTTP 请求前完成移动端 UA / 触摸 / Metrics 下发，避免站点先重定向到错误端
            applyBrowserViewportOnUi(ctrl, *b, *target_vp, false, [weak_c, weak_nav, tab_key, url_w](bool) {
              auto w = weak_nav.lock();
              if (!w) return;
              {
                std::scoped_lock lk(w->mu);
                if (w->cancelled || w->done) return;
                w->nav_started = true;
              }
              if (auto c = weak_c.lock(); c && c->dockState().findBrowser(tab_key) != nullptr) {
                c->dockState().navigateBrowser(tab_key, url_w);
                el::requestCompose();
              } else {
                std::scoped_lock lk(w->mu);
                if (!w->done) {
                  w->done = true;
                  w->ok = false;
                  w->err_text = L"Browser tab was closed before navigation started";
                  w->cv.notify_all();
                }
              }
            });
          } else {
            {
              std::scoped_lock lk(waiter->mu);
              waiter->nav_started = true;
            }
            ctrl.dockState().navigateBrowser(b->tab_key, url_w);
            el::requestCompose();
          }
        })) {
      return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "Navigation cancelled");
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

    if (user_stopped) {
      return Error::make(ErrorDomain::Cancelled, "USER_INTERRUPTED", "User stopped browser automation");
    }
    if (cancelled) {
      return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "Navigation cancelled");
    }
    if (timed_out) {
      return Error::make(ErrorDomain::Network, "BROWSER_NAV_TIMEOUT",
                         "Timed out waiting for page navigation: " + url_s, true);
    }

    bool nav_ok = true;
    int nav_err_code = 0;
    std::string nav_err_msg;
    std::string nav_final_url;
    {
      std::scoped_lock lk(waiter->mu);
      nav_ok = waiter->ok;
      nav_err_code = waiter->err_code;
      nav_err_msg = utf::wideToUtf8(waiter->err_text);
      nav_final_url = utf::wideToUtf8(waiter->final_url);
    }
    if (!nav_ok) {
      return Error::make(ErrorDomain::Network, "BROWSER_NAV_FAILED",
                         nav_err_msg.empty()
                             ? ("Navigation failed (code " + std::to_string(nav_err_code) + ")")
                             : nav_err_msg);
    }

    plugin::DockBrowserNavResult res;
    res.tab_id = resolved_tab_id;
    res.newly_opened = newly_opened;
    (void)runOnUiSync(stop, [&](AppController& ctrl) {
      if (const auto* b = ctrl.dockState().findBrowser(resolved_w)) {
        res.url = utf::wideToUtf8(b->url);
        res.title = utf::wideToUtf8(b->title);
        res.viewport = b->viewport;
      }
    });
    if (res.url.empty()) res.url = nav_final_url.empty() ? url_s : nav_final_url;
    return res;
  }

  Result<plugin::DockBrowserTabInfo> setViewport(std::string_view session_id,
                                                 std::string_view tab_id,
                                                 const plugin::BrowserViewportSpec& spec,
                                                 bool reload_on_mode_change,
                                                 std::stop_token stop) override {
    const std::string sid(session_id);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    auto lock = acquireSessionLock(sid);
    std::scoped_lock op_lk(*lock);

    struct VpWait {
      std::mutex mu;
      std::condition_variable cv;
      bool cdp_done = false;
      bool reload_armed = false;
      bool nav_done = false;
      bool cancelled = false;
    };
    auto waiter = std::make_shared<VpWait>();
    std::weak_ptr<el::ui::WebViewController> weak_wv;
    uint64_t nav_listener_id = 0;
    bool expecting_reload = false;
    std::wstring resolved_tab_w;
    bool resolved_active = false;
    std::optional<Error> init_err;
    std::optional<plugin::DockBrowserTabInfo> info;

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
          for (const auto& ref : ctrl.dockState().listSessionBrowsers(sid)) {
            if (ref.state == b) {
              resolved_active = ref.active;
              break;
            }
          }
          resolved_tab_w = b->tab_key;
          weak_wv = b->controller;

          const plugin::BrowserViewportSpec norm = plugin::normalizeBrowserViewportSpec(spec);
          const ViewportCdpUaMode next_mode = resolveViewportCdpMode(norm);
          expecting_reload =
              reload_on_mode_change && (b->viewport_cdp_mode != next_mode) && !b->url.empty() && !b->needs_restore;

          std::weak_ptr<VpWait> weak_w = waiter;
          if (expecting_reload) {
            nav_listener_id = b->controller->addNavigationListener(
                [weak_w](const std::wstring&, bool, int, const std::wstring&) {
                  if (auto w = weak_w.lock()) {
                    std::scoped_lock lk(w->mu);
                    // 仅在 CDP 落盘并真正触发 reload() 后才接受重载完成事件，屏蔽旧页面误唤醒
                    if (!w->reload_armed) return;
                    w->nav_done = true;
                    w->cv.notify_all();
                  }
                });
          }

          // 由 on_cdp_done 校验 cancelled 与代际后再触发 reload()，杜绝急停/取消返回后异步 CDP 完成误重载页面
          const uint64_t expected_gen = b->viewport_apply_gen + 1;
          const std::weak_ptr<AppController> weak_c = ctrl.shared_from_this();
          const std::wstring tab_key = b->tab_key;
          applyBrowserViewportOnUi(
              ctrl, *b, norm, /*reload_on_mode_change=*/false,
              [weak_w, weak_c, weak_wv, tab_key, expected_gen, expecting_reload](bool) {
                auto w = weak_w.lock();
                if (!w) return;
                bool still_latest = false;
                if (expecting_reload) {
                  if (auto c = weak_c.lock()) {
                    if (const auto* cur = c->dockState().findBrowser(tab_key)) {
                      still_latest = (cur->viewport_apply_gen == expected_gen);
                    }
                  }
                }
                auto wv = weak_wv.lock();
                bool should_reload_now = false;
                {
                  std::scoped_lock lk(w->mu);
                  w->cdp_done = true;
                  if (!w->cancelled && expecting_reload && still_latest && wv && wv->isAvailable()) {
                    w->reload_armed = true;
                    should_reload_now = true;
                  } else {
                    w->nav_done = true;
                  }
                  w->cv.notify_all();
                }
                if (should_reload_now && wv) wv->reload();
              });
          info = makeTabInfo(*b, resolved_active);
        })) {
      return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "Cancelled");
    }
    if (init_err) return *init_err;

    // 等待 CDP Emulation 落盘，并在触发跨端 reload 时等待重载完成，确保后续 snapshot/screenshot 看到新页面；支持急停即刻中断
    const std::stop_token ctrl_stop = sessionControlStopToken(sid);
    {
      auto wake = [waiter]() {
        std::scoped_lock lk(waiter->mu);
        waiter->cv.notify_all();
      };
      std::stop_callback scb(stop, wake);
      std::stop_callback shut_cb(shutdown_stop_.get_token(), wake);
      std::stop_callback ctrl_cb(ctrl_stop, wake);
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::seconds(expecting_reload ? 10 : 5);
      std::unique_lock lk(waiter->mu);
      while (!(waiter->cdp_done && (!expecting_reload || waiter->nav_done))) {
        const bool user_stopped = ctrl_stop.stop_requested();
        if (user_stopped || stop.stop_requested() || !isAlive()) {
          waiter->cancelled = true;
          if (nav_listener_id != 0 || expecting_reload) {
            postUiFireAndForget([weak_wv, nav_listener_id, stop_reload = expecting_reload]() {
              if (auto wv = weak_wv.lock()) {
                if (nav_listener_id != 0) wv->removeNavigationListener(nav_listener_id);
                if (stop_reload) wv->stop();
              }
            });
          }
          if (user_stopped) {
            return Error::make(ErrorDomain::Cancelled, "USER_INTERRUPTED", "User stopped browser automation");
          }
          return Error::make(ErrorDomain::Cancelled, "BROWSER_CANCELLED", "Cancelled");
        }
        if (waiter->cv.wait_until(lk, deadline) == std::cv_status::timeout) {
          waiter->cancelled = true;
          break;
        }
      }
    }
    if (nav_listener_id != 0) {
      postUiFireAndForget([weak_wv, nav_listener_id]() {
        if (auto wv = weak_wv.lock()) wv->removeNavigationListener(nav_listener_id);
      });
    }
    if (expecting_reload) {
      (void)runOnUiSync(stop, [&](AppController& ctrl) {
        if (const auto* b = ctrl.dockState().findBrowser(resolved_tab_w)) {
          info = makeTabInfo(*b, resolved_active);
        }
      });
    }
    if (info) return *info;
    return Error::make(ErrorDomain::Tool, "BROWSER_NO_TAB", "No active browser tab in this session");
  }

  Result<plugin::DockBrowserTabInfo> selectTab(std::string_view session_id,
                                               std::string_view tab_id,
                                               std::stop_token stop) override {
    std::optional<Result<plugin::DockBrowserTabInfo>> out;
    const std::string sid(session_id);
    const std::wstring tid_w = utf::utf8ToWide(tab_id);
    if (!runOnUiSync(stop, [&](AppController& ctrl) {
          BrowserTabState* b = ctrl.dockState().selectSessionBrowser(sid, tid_w);
          if (!b) {
            out = Error::make(ErrorDomain::Tool, "BROWSER_TAB_NOT_FOUND",
                              "Browser tab not found in this session: " + std::string(tab_id));
            return;
          }
          el::requestCompose();
          out = makeTabInfo(*b, true);
        })) {
      return Error::make(ErrorDomain::Internal, "BROWSER_HOST_UNAVAILABLE", "Desktop UI host is unavailable");
    }
    return out.value_or(Error::make(ErrorDomain::Tool, "BROWSER_TAB_NOT_FOUND", "Tab not found"));
  }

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
};

}  // namespace

void applyBrowserViewportOnUi(AppController& ctrl,
                              BrowserTabState& b,
                              const plugin::BrowserViewportSpec& raw_spec,
                              bool reload_on_mobile_change,
                              std::function<void(bool will_reload)> on_cdp_done) {
  const plugin::BrowserViewportSpec spec = plugin::normalizeBrowserViewportSpec(raw_spec);
  const bool prev_active = b.viewport.active();
  const bool dim_changed =
      (b.viewport.active() != spec.active()) || (b.viewport.width != spec.width) || (b.viewport.height != spec.height);
  const ViewportCdpUaMode prev_mode = b.viewport_cdp_mode;
  const ViewportCdpUaMode next_mode = resolveViewportCdpMode(spec);
  const bool ua_mode_changed = (prev_mode != next_mode);
  const bool should_reload = reload_on_mobile_change && ua_mode_changed && !b.url.empty() && !b.needs_restore;
  const uint64_t apply_gen = ++b.viewport_apply_gen;

  b.viewport = spec;
  b.viewport_cdp_mode = next_mode;
  // 视口尺寸变更后清除在飞元素框选，避免重排前旧矩形短暂错位
  if (dim_changed && b.visual_state) {
    b.visual_state->spotlight.start_ms = 0;
  }

  if (!b.controller) b.controller = el::ui::WebViewController::create();
  b.controller->setVirtualViewport(toElVirtualViewport(spec));
  ctrl.dockState().persistSessionLayout(b.owner_session_id);
  el::requestCompose();

  // DComp 模式下非移动端切换仅需 GPU 舞台缩放，零 CDP 开销；HWND 回退模式则通过 CDP Metrics 维持桌面逻辑视口
  const bool hwnd_fallback = b.controller->isAvailable() && !b.controller->isCompositionMode();
  const bool need_hwnd_metrics = hwnd_fallback && (spec.active() || prev_active);
  if (next_mode == ViewportCdpUaMode::None && prev_mode == ViewportCdpUaMode::None && !need_hwnd_metrics) {
    if (on_cdp_done) on_cdp_done(false);
    return;
  }

  // 宿主不可用时回滚已写入的 CDP 模式并立即回调，避免调用方或加载态永久挂起
  if (!ensureHostReadyOnUi(ctrl, b)) {
    b.viewport_cdp_mode = prev_mode;
    if (on_cdp_done) on_cdp_done(false);
    return;
  }

  std::vector<std::pair<std::wstring, std::wstring>> cmds;
  if (next_mode != ViewportCdpUaMode::None) {
    const std::string ua =
        (next_mode == ViewportCdpUaMode::Tablet)
            ? "Mozilla/5.0 (Linux; Android 14; Pixel Tablet) AppleWebKit/537.36 (KHTML, like Gecko) "
              "Chrome/131.0.0.0 Safari/537.36"
            : "Mozilla/5.0 (Linux; Android 14; Pixel 8) AppleWebKit/537.36 (KHTML, like Gecko) "
              "Chrome/131.0.0.0 Mobile Safari/537.36";
    nlohmann::json metrics = {
        {"width", spec.width},
        {"height", spec.height},
        {"deviceScaleFactor", 0},
        {"mobile", true},
        {"screenWidth", spec.width},
        {"screenHeight", spec.height},
    };
    nlohmann::json touch = {{"enabled", true}, {"maxTouchPoints", 5}};
    nlohmann::json ua_j = {{"userAgent", ua}};
    cmds.emplace_back(L"Emulation.setDeviceMetricsOverride", utf::utf8ToWide(metrics.dump()));
    cmds.emplace_back(L"Emulation.setTouchEmulationEnabled", utf::utf8ToWide(touch.dump()));
    cmds.emplace_back(L"Emulation.setUserAgentOverride", utf::utf8ToWide(ua_j.dump()));
  } else {
    if (need_hwnd_metrics && spec.active()) {
      nlohmann::json metrics = {
          {"width", spec.width},
          {"height", spec.height},
          {"deviceScaleFactor", 0},
          {"mobile", false},
          {"screenWidth", spec.width},
          {"screenHeight", spec.height},
      };
      cmds.emplace_back(L"Emulation.setDeviceMetricsOverride", utf::utf8ToWide(metrics.dump()));
    } else {
      cmds.emplace_back(L"Emulation.clearDeviceMetricsOverride", L"{}");
    }
    if (prev_mode != ViewportCdpUaMode::None) {
      cmds.emplace_back(L"Emulation.setTouchEmulationEnabled", L"{\"enabled\":false}");
      cmds.emplace_back(L"Emulation.setUserAgentOverride", L"{\"userAgent\":\"\"}");
    }
  }

  struct BatchDone {
    std::atomic<int> remaining{0};
    std::weak_ptr<AppController> weak_ctrl;
    std::wstring tab_key;
    uint64_t gen = 0;
    std::weak_ptr<el::ui::WebViewController> weak_wv;
    bool reload = false;
    std::function<void(bool)> cb;
  };
  auto batch = std::make_shared<BatchDone>();
  batch->remaining.store(static_cast<int>(cmds.size()), std::memory_order_relaxed);
  batch->weak_ctrl = ctrl.shared_from_this();
  batch->tab_key = b.tab_key;
  batch->gen = apply_gen;
  batch->weak_wv = b.controller;
  batch->reload = should_reload;
  batch->cb = std::move(on_cdp_done);

  for (const auto& [method, params] : cmds) {
    b.controller->callDevToolsProtocol(method, params, [batch](bool, const std::wstring&) {
      if (batch->remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        // 校验视口变更代数，屏蔽快速连切预设时的过期 reload 回流；先通知回调武装重载监听再触发 reload()
        bool still_latest = false;
        if (auto c = batch->weak_ctrl.lock()) {
          if (const auto* cur = c->dockState().findBrowser(batch->tab_key)) {
            still_latest = (cur->viewport_apply_gen == batch->gen);
          }
        }
        auto wv = batch->weak_wv.lock();
        const bool will_reload = still_latest && batch->reload && wv && wv->isAvailable();
        if (batch->cb) batch->cb(will_reload);
        if (will_reload) wv->reload();
      }
    });
  }
}

void ensureBrowserPersistentCallbacks(AppController& ctrl, BrowserTabState& b) {
  if (!b.controller) b.controller = el::ui::WebViewController::create();
  if (b.persistent_callbacks_bound) return;
  b.persistent_callbacks_bound = true;

  const std::wstring cid = b.tab_key;
  std::weak_ptr<AppController> weak_ctrl = ctrl.shared_from_this();

  el::WebViewCallbacks cbs;
  cbs.onUrlChanged = [weak_ctrl, cid](const std::wstring& u) {
    if (auto c = weak_ctrl.lock()) {
      static_cast<IUiHostBridge&>(*c).postUi([weak_ctrl, cid, u]() {
        if (auto live = weak_ctrl.lock()) {
          live->updateBrowserMeta(cid, &u, nullptr, nullptr, nullptr, nullptr);
        }
      });
    }
  };
  cbs.onTitleChanged = [weak_ctrl, cid](const std::wstring& t) {
    if (auto c = weak_ctrl.lock()) {
      static_cast<IUiHostBridge&>(*c).postUi([weak_ctrl, cid, t]() {
        if (auto live = weak_ctrl.lock()) {
          live->updateBrowserMeta(cid, nullptr, &t, nullptr, nullptr, nullptr);
        }
      });
    }
  };
  cbs.onNavStateChanged = [weak_ctrl, cid](bool back, bool fwd, bool loading) {
    if (auto c = weak_ctrl.lock()) {
      static_cast<IUiHostBridge&>(*c).postUi([weak_ctrl, cid, back, fwd, loading]() {
        if (auto live = weak_ctrl.lock()) {
          if (loading) {
            if (auto* mb = live->dockState().findBrowser(cid)) mb->load_error.clear();
          }
          live->updateBrowserMeta(cid, nullptr, nullptr, &back, &fwd, &loading);
        }
      });
    }
  };
  cbs.onNavigationFailed = [weak_ctrl, cid](const std::wstring&, int code, const std::wstring& msg) {
    if (auto c = weak_ctrl.lock()) {
      static_cast<IUiHostBridge&>(*c).postUi([weak_ctrl, cid, code, msg]() {
        if (auto live = weak_ctrl.lock()) {
          if (auto* mb = live->dockState().findBrowser(cid)) {
            const std::wstring fallback =
                (live->isEnglish() ? L"Navigation failed (" : L"页面加载失败 (") + std::to_wstring(code) + L")";
            mb->load_error = msg.empty() ? fallback : msg;
            mb->loading = false;
            el::requestCompose();
          }
        }
      });
    }
  };
  // 完整接管网页内新标签/弹窗请求（target="_blank"、中键、Ctrl+点击、window.open、POST 表单与 OAuth 弹窗）：
  // 通过 WebView2 deferral + put_NewWindow 绑定新建标签页控制器，保留 opener 与请求上下文
  cbs.onNewWindowRequest = [weak_ctrl, cid](el::WebViewNewWindowRequest req) {
    if (auto c = weak_ctrl.lock()) {
      static_cast<IUiHostBridge&>(*c).postUi([weak_ctrl, cid, req = std::move(req)]() {
        auto live = weak_ctrl.lock();
        if (!live) {
          req.reject();
          return;
        }
        std::string owner_sid = live->dockState().currentSessionKey();
        if (const auto* src = live->dockState().findBrowser(cid); src && !src->owner_session_id.empty()) {
          owner_sid = src->owner_session_id;
        }
        BrowserTabState* popup = live->dockState().openPopupSessionBrowser(owner_sid, cid, req.url());
        if (!popup || !popup->controller) {
          req.reject();
          return;
        }
        const std::wstring popup_cid = popup->tab_key;
        ensureBrowserPersistentCallbacks(*live, *popup);
        el::WebViewConfig cfg;
        cfg.devTools = true;
        cfg.surface = el::currentSurfaceOrNull();
        cfg.preferComposition = true;
        if (!popup->controller->acceptNewWindow(req, el::currentWindow(), cfg, el::currentWindowPostToken())) {
          req.reject();
          live->dockState().closeSessionBrowser(owner_sid, popup_cid);
          live->requestRecompose();
          return;
        }
        // 用户在当前会话（含浮窗浏览器）主动打开新标签时确保停靠区展开可见；非用户触发或后台会话不抢占界面
        if (req.isUserInitiated() && owner_sid == live->dockState().currentSessionKey() &&
            live->activePage() == MainPage::Chat) {
          live->dockState().setExpanded(true);
        }
        live->requestRecompose();
      });
    } else {
      req.reject();
    }
  };
  // 支持页面调用 window.close() 自动关闭对应浏览器页签（如 OAuth 登录弹窗完成回调后自关闭）
  cbs.onWindowCloseRequested = [weak_ctrl, cid]() {
    if (auto c = weak_ctrl.lock()) {
      static_cast<IUiHostBridge&>(*c).postUi([weak_ctrl, cid]() {
        if (auto live = weak_ctrl.lock()) {
          std::string owner_sid = live->dockState().currentSessionKey();
          if (const auto* cur = live->dockState().findBrowser(cid); cur && !cur->owner_session_id.empty()) {
            owner_sid = cur->owner_session_id;
          }
          if (live->dockState().closeSessionBrowser(owner_sid, cid)) {
            live->requestRecompose();
          }
        }
      });
    }
  };
  b.controller->setPersistentCallbacks(std::move(cbs));
}

std::shared_ptr<plugin::DockBrowserBridgeService> createDockBrowserBridge(
    std::shared_ptr<std::atomic<bool>> host_alive,
    std::thread::id ui_tid) {
  return std::make_shared<DockBrowserBridgeImpl>(std::move(host_alive), ui_tid);
}

void bindDockBrowserBridgeController(const std::shared_ptr<plugin::DockBrowserBridgeService>& svc,
                                     const std::shared_ptr<AppController>& ctrl) {
  if (auto impl = std::dynamic_pointer_cast<DockBrowserBridgeImpl>(svc)) {
    impl->setController(ctrl);
  }
}

void shutdownDockBrowserBridge(const std::shared_ptr<plugin::DockBrowserBridgeService>& svc) {
  if (auto impl = std::dynamic_pointer_cast<DockBrowserBridgeImpl>(svc)) {
    impl->beginShutdown();
  }
}

}  // namespace dsh::ui
