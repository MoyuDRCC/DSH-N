#include "ui/plugin_ui/ui_plugin_host.h"

#include "base/utf.h"
#include "plugin/host_api_dispatcher.h"
#include "plugin/services/external_plugin_service.h"
#include "ui/plugin_ui/plugin_ui_gateway.h"
#include "ui/theme/dsh_icons.h"
#include "ui/widgets/view_common.h"

#include <utility>

namespace dsh::ui {
namespace {

constexpr const char* kSurfacePluginPageSlot = "surface.plugin.page";

}  // namespace

// React Slot Surface 宿主页：只创建一次 SlotBroker/SlotSurface；插件贡献每次从 HostApiDispatcher 全量同步。
bool UiPluginHost::ensureSurfaceHost() {
  std::unique_lock lk(surface_mu_);
  if (surface_ready_) return true;
  if (!ui_gateway_) return false;
  auto started = ui_gateway_->ensureStarted();
  if (!started) return false;

  auto broker = std::make_shared<SlotBroker>();
  broker->declareSlot(kSurfacePluginPageSlot, SlotKind::List, "(built-in:surface)");
  broker->setLocale(bridge_.isEnglish() ? "en" : "zh");
  auto surface = std::make_shared<SlotSurface>(broker);
  surface->setTheme(bridge_.isDarkTheme() ? "dark" : "light");
  surface->setModuleBase(started.value());

  auto guard = alive_guard_;
  surface->setIntentHandler([this, guard](const nlohmann::json& intent) {
    if (!guard) return;
    {
      std::scoped_lock glk(guard->mu);
      if (!guard->alive.load(std::memory_order_acquire)) return;
    }
    const std::string plugin_id = intent.value("pluginId", "");
    const std::string slot = intent.value("slot", "");
    const std::string action = intent.value("intent", "");
    if (plugin_id.empty() || action.empty()) return;
    // rc.4 组件回传的意图等价于原生槽位的 slot_action，直接投递给脚本插件的 dsh.slots.onAction。
    nlohmann::json payload = nlohmann::json::object();
    if (intent.contains("payload") && !intent["payload"].is_null()) payload = intent["payload"];
    dispatchSlotAction(plugin_id, slot, action, payload);
  });

  surface_broker_ = broker;
  surface_ = std::move(surface);
  surface_ready_ = true;
  lk.unlock();
  refreshSurfaceSlots();
  return true;
}

void UiPluginHost::refreshSurfaceSlots() {
  std::scoped_lock refresh_lk(surface_refresh_mu_);
  std::shared_ptr<SlotBroker> broker;
  {
    std::scoped_lock lk(surface_mu_);
    if (!surface_ready_) return;
    broker = surface_broker_;
  }
  if (!broker || !ui_gateway_) return;
  auto started = ui_gateway_->ensureStarted();
  if (!started) return;

  std::vector<uint64_t> old;
  {
    std::scoped_lock lk(surface_mu_);
    old.swap(surface_registrations_);
  }
  for (uint64_t id : old) broker->unregisterEntry(id);

  const nlohmann::json entries = plugin::HostApiDispatcher::surfaceSlotEntries();
  std::vector<uint64_t> next;
  if (entries.is_array()) {
    for (const auto& e : entries) {
      if (!e.is_object()) continue;
      const std::string slot = e.value("slot", "");
      const std::string plugin_id = e.value("pluginId", "");
      const auto fields_it = e.find("fields");
      if (slot.empty() || plugin_id.empty() || fields_it == e.end() || !fields_it->is_object()) continue;
      const auto& fields = *fields_it;
      const auto component_it = fields.find("component");
      if (component_it == fields.end() || !component_it->is_string()) continue;
      const std::string module_rel = component_it->get<std::string>();
      if (module_rel.empty()) continue;
      const std::string module_url = ui_gateway_->pageUrl(plugin_id, module_rel);
      if (module_url.empty()) continue;

      SlotEntry entry;
      entry.id = e.value("id", "");
      entry.key = e.value("key", "");
      entry.priority = e.value("priority", 0.0);
      entry.order = e.value("order", 0.0);
      entry.plugin_id = plugin_id;
      entry.locale = fields.value("locale", "");
      nlohmann::json props = nlohmann::json::object();
      if (const auto pit = fields.find("props"); pit != fields.end() && pit->is_object()) props = *pit;
      entry.component = {{"type", "react"},
                         {"module", module_url},
                         {"export", fields.value("export", "default")},
                         {"props", std::move(props)}};
      next.push_back(broker->registerEntry(slot, std::move(entry)));
    }
  }
  std::scoped_lock lk(surface_mu_);
  surface_registrations_ = std::move(next);
}

void UiPluginHost::renderSurfacePage(const DshPalette& pal) {
  const bool en = bridge_.isEnglish();
  auto drawHeader = [&](std::wstring_view title, bool with_back, bool with_refresh) {
    el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(40.f).padding(16.f, 0.f).gapSize(8.f)
                    .alignItems(el::Align::Center).background(pal.bg_canvas),
                [&]() {
                  if (with_back) {
                    renderSmallIconBtn(28.f,
                                       [&]() { renderDshIcon(DshIcon::ChevronLeft, 18.f, pal.text_secondary); },
                                       [this]() { bridge_.navigateMainPage(MainPage::Plugins, {}); }, false, 8.f);
                  }
                  el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                  tf.size = 13.5f;
                  tf.weight = 500;
                  el::ui::TextProps tp{title, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                  tp.fontSpec = &tf;
                  tp.maxLines = 1;
                  tp.ellipsis = true;
                  el::ui::Text(tp, el::Mod().growWeight(1.f));
                  if (with_refresh) {
                    renderSmallIconBtn(26.f,
                                       [&]() { renderDshIcon(DshIcon::Refresh, 14.f, pal.text_secondary); },
                                       [this]() {
                                         refreshSurfaceSlots();
                                         std::shared_ptr<SlotSurface> s;
                                         {
                                           std::scoped_lock lk(surface_mu_);
                                           s = surface_;
                                         }
                                         if (s) s->pushSnapshot();
                                       },
                                       false, 6.f);
                  }
                });
  };

  if (!ensureSurfaceHost()) {
    drawHeader(en ? L"Slots" : L"插槽", true, false);
    el::ui::TextProps err{en ? L"Plugin UI gateway unavailable" : L"插件界面网关不可用",
                          el::Tk::kFontBase, el::Tk::kColorTextSecondary};
    el::ui::Text(err, el::Mod().padding(24.f));
    return;
  }
  std::shared_ptr<SlotSurface> surface;
  {
    std::scoped_lock lk(surface_mu_);
    surface = surface_;
  }
  el::ui::Column(
      el::Mod().fillMaxHeight().growWeight(1.f).background(pal.bg_canvas).clipContent(),
      [&]() {
        drawHeader(en ? L"Slots" : L"插槽", true, true);
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
        if (!surface) return;
        // 视图 compose 时绑定当前窗口 UI 投递令牌，后台 broker 变更可安全进入 WebView2。
        surface->bindToCurrentWindow();
        el::ui::Key(0x53555246u, [&]() {
          el::ui::NativeWebViewProps wp;
          wp.controller = surface->controller();
          wp.visible = !bridge_.isModalObscuringWebView();
          wp.showToolbar = false;
          wp.devTools = true;
          wp.airspaceAutoHide = true;
          el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().growWeight(1.f));
        });
      });
}

}  // namespace dsh::ui
