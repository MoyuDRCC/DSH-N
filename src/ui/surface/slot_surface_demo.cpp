#include "ui/surface/slot_surface_demo.h"

#include <utility>

namespace dsh::ui {
namespace {

SlotEntry makeEntry(std::string id,
                    std::string key,
                    double priority,
                    double order,
                    std::string plugin_id,
                    nlohmann::json component) {
  SlotEntry entry;
  entry.id = std::move(id);
  entry.key = std::move(key);
  entry.priority = priority;
  entry.order = order;
  entry.plugin_id = std::move(plugin_id);
  entry.component = std::move(component);
  return entry;
}

}  // namespace

std::shared_ptr<SlotBroker> createSlotSurfaceDemoBroker() {
  auto broker = std::make_shared<SlotBroker>();

  // single：priority 0 的 expressive 条目遮蔽 priority 20 的 base 条目。
  broker->declareSlot("surface.demo.header", SlotKind::Single, "(built-in:surface-demo)");
  broker->registerEntry("surface.demo.header",
      makeEntry("", "", 20, 0, "dsh.base", {
          {"type", "card"},
          {"tone", "neutral"},
          {"title", "dsh.base 标题卡（被遮蔽）"},
          {"body", "当更高优先级的贡献注册后，此条目不再进入快照。"},
      }));
  broker->registerEntry("surface.demo.header",
      makeEntry("", "", 0, 0, "dsh.expressive", {
          {"type", "card"},
          {"tone", "accent"},
          {"badge", "React 19.3.1"},
          {"title", "离线 React Surface 已接通"},
          {"subtitle", "原生 SlotBroker 解析 → 可序列化快照 → WebView2 独立页面 → React 根渲染"},
          {"body", "本页不依赖 Node、不访问网络：React、ReactDOM 与 jsx-runtime 已预打包进同一份离线 HTML。"},
          {"children", nlohmann::json::array({
              {{"type", "row"}, {"gap", "sm"}, {"children", nlohmann::json::array({
                  {{"type", "badge"}, {"text", "single · priority 0 胜出"}, {"tone", "accent"}},
                  {{"type", "badge"}, {"text", "dsh.base 被遮蔽"}, {"tone", "neutral"}},
              })}},
          })},
          {"actions", nlohmann::json::array({
              {{"label", "重新推送快照"}, {"intent", "surface.refresh"}, {"style", "primary"}},
              {{"label", "查看意图载荷"}, {"intent", "surface.inspect"},
               {"payload", {{"slot", "surface.demo.header"}}}, {"style", "ghost"}},
          })},
      }));

  // list：id 去重 + priority 遮蔽，按 order 升序渲染。
  broker->declareSlot("surface.demo.stats", SlotKind::List, "(built-in:surface-demo)");
  broker->registerEntry("surface.demo.stats",
      makeEntry("react", "", 0, 10, "dsh.surface", {
          {"type", "stat"}, {"label", "预打包 React"}, {"value", "19.3.1"}, {"hint", "MIT · 离线资产"},
      }));
  broker->registerEntry("surface.demo.stats",
      makeEntry("slots", "", 0, 20, "dsh.surface", {
          {"type", "stat"}, {"label", "本切片槽位类型"}, {"value", "3"}, {"hint", "single / list / keyed"},
      }));
  broker->registerEntry("surface.demo.stats",
      makeEntry("runtime", "", 0, 30, "dsh.surface", {
          {"type", "stat"}, {"label", "第三方运行时"}, {"value", "0"}, {"hint", "零 Node 运行时"},
      }));

  broker->declareSlot("surface.demo.actions", SlotKind::List, "(built-in:surface-demo)");
  broker->registerEntry("surface.demo.actions",
      makeEntry("inspect", "", 0, 10, "slot-inspector", {
          {"type", "button"}, {"label", "检查槽位树"}, {"intent", "surface.inspect"},
          {"payload", {{"scope", "all"}}}, {"style", "ghost"},
      }));
  broker->registerEntry("surface.demo.actions",
      makeEntry("settings", "", 0, 20, "dsh.settings", {
          {"type", "button"}, {"label", "打开设置"}, {"intent", "surface.open-settings"},
          {"payload", {{"page", "plugins"}}}, {"style", "primary"},
      }));

  // keyed：每个 entryKey 独立选出一个胜者；由 owner 下发 entryKey 决定展示哪一个。
  broker->declareSlot("surface.demo.toolbar", SlotKind::Keyed, "(built-in:surface-demo)");
  broker->registerEntry("surface.demo.toolbar",
      makeEntry("", "session", 0, 0, "dsh.session", {
          {"type", "card"},
          {"title", "会话工具条"},
          {"subtitle", "keyed · entryKey = session"},
          {"children", nlohmann::json::array({
              {{"type", "text"},
               {"text", "同一 keyed 槽位按 owner 下发的 entryKey 选出一个胜者。"},
               {"tone", "neutral"}},
          })},
      }));
  broker->registerEntry("surface.demo.toolbar",
      makeEntry("", "settings", 0, 0, "dsh.settings", {
          {"type", "card"},
          {"title", "设置工具条"},
          {"subtitle", "keyed · entryKey = settings"},
          {"children", nlohmann::json::array({
              {{"type", "text"},
               {"text", "当前切片中由 Surface 测试页演示 entryKey 切换；owner 驱动将在后续接入。"},
               {"tone", "neutral"}},
          })},
      }));

  return broker;
}

std::shared_ptr<SlotSurface> createSlotSurfaceDemo(
    std::function<void(const nlohmann::json&)> on_intent) {
  auto surface = std::make_shared<SlotSurface>(createSlotSurfaceDemoBroker());
  surface->setTheme("dark");
  std::weak_ptr<SlotSurface> weak = surface;
  surface->setIntentHandler([weak, on_intent = std::move(on_intent)](const nlohmann::json& intent) {
    if (intent.value("intent", "") == "surface.refresh") {
      if (auto alive = weak.lock()) alive->pushSnapshot();
    }
    if (on_intent) on_intent(intent);
  });
  return surface;
}

void renderSlotSurfaceDemo(const std::shared_ptr<SlotSurface>& surface, el::Modifier mod) {
  if (!surface) return;
  // 视图 compose 阶段自动拿到当前窗口的 UI 投递令牌，保证后台线程 broker 变更也能安全进入 WebView2。
  surface->bindToCurrentWindow();

  el::ui::Column(
      mod.fillMaxSize().background(el::Tok::color(el::Tk::kColorBgPage)).padding(16.f).gapSize(10.f),
      [&]() {
        el::FontSpec title_fs = el::Tok::font(el::Tk::kFontBase);
        title_fs.size = 18.f;
        title_fs.weight = 600;
        el::ui::TextProps title{L"扩展 UI Surface · React 插槽切片", el::Tk::kFontBase, el::Tk::kColorTextPrimary};
        title.fontSpec = &title_fs;
        el::ui::Text(title);

        el::ui::TextProps subtitle{
            L"原生 SlotBroker（single / list / keyed）→ 可序列化快照 → 独立 WebView2 → React 19.3.1",
            el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        el::ui::Text(subtitle);

        el::ui::NativeWebViewProps wp;
        wp.controller = surface->controller();
        wp.visible = true;
        wp.showToolbar = false;
        wp.devTools = false;
        wp.airspaceAutoHide = true;
        el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().growWeight(1.f).radius(12.f));
      });
}

}  // namespace dsh::ui
