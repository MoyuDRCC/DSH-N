#pragma once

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

#include "ui/plugin_ui/ui_browser_bridge_internal_inline.h"
};

}  // namespace
}  // namespace dsh::ui
