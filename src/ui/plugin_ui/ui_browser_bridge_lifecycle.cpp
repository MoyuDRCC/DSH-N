#include "ui/plugin_ui/ui_browser_bridge_internal.h"

namespace dsh::ui {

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
                std::wstring(I18nCatalog::shared().translate(L"页面加载失败 (", L"Navigation failed (")) +
                std::to_wstring(code) + L")";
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
