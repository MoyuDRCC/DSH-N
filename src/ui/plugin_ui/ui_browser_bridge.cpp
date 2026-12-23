#include "ui/plugin_ui/ui_browser_bridge_internal.h"

namespace dsh::ui {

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

}  // namespace dsh::ui
