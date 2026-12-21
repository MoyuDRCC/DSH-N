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

  // chain：全部候选按 priority 升序尝试选择器，首个命中者当选并接收 matched；全部未命中回退 fallback。
  broker->declareSlot("surface.demo.chain", SlotKind::Chain, "(built-in:surface-demo)", {
      {"props", {{"mode", "settings"}, {"plan", false}}},
      {"fallback", {{"type", "card"}, {"title", "检查槽位树"}, {"body", "该槽位当前没有已声明的贡献"}}},
  });
  {
    SlotEntry plan;
    plan.id = "plan";
    plan.plugin_id = "dsh.plan";
    plan.priority = 0;
    plan.select = {{"prop", {"mode"}}, {"equals", "plan"}};
    plan.component = {{"type", "card"}, {"tone", "accent"}, {"title", "离线 React Surface 已接通"},
                      {"subtitle", "chain · priority 0 · ${matched}"},
                      {"children", nlohmann::json::array({{{"type", "text"}, {"text", "该槽位当前没有已声明的贡献"}}})}};
    broker->registerEntry("surface.demo.chain", std::move(plan));
  }
  {
    SlotEntry settings;
    settings.id = "settings";
    settings.plugin_id = "dsh.settings";
    settings.priority = 10;
    settings.select = {{"prop", "mode"}, {"equals", "settings"}};
    settings.component = {{"type", "card"}, {"tone", "accent"}, {"title", "会话工具条"},
                          {"subtitle", "chain · priority 10 · ${matched}"},
                          {"children", nlohmann::json::array({{{"type", "text"}, {"text", "原生 SlotBroker → WebView2 → React"}}})}};
    broker->registerEntry("surface.demo.chain", std::move(settings));
  }
  {
    SlotEntry fallback_candidate;
    fallback_candidate.id = "default";
    fallback_candidate.plugin_id = "dsh.base";
    fallback_candidate.priority = 20;
    fallback_candidate.select = true;
    fallback_candidate.component = {{"type", "card"}, {"title", "设置工具条"},
                                    {"subtitle", "chain · priority 20 · ${matched}"}};
    broker->registerEntry("surface.demo.chain", std::move(fallback_candidate));
  }

  // hoc：同 (key, id) 只留最高优先级层；精确键层替换同 id 通配层；order 越小越靠外。
  broker->declareSlot("surface.demo.hoc", SlotKind::Hoc, "(built-in:surface-demo)", {
      {"entryKey", "settings"},
      {"props", {{"surface", "demo"}}},
      {"content", {{"type", "text"}, {"text", "本页不依赖 Node、不访问网络：React、ReactDOM 与 jsx-runtime 已预打包进同一份离线 HTML。"}}},
  });
  {
    SlotEntry outer;
    outer.id = "outer";
    outer.plugin_id = "dsh.base";
    outer.order = 10;
    outer.component = {{"type", "card"}, {"title", "检查槽位树"},
                       {"subtitle", "hoc · wildcard · order 10"},
                       {"children", nlohmann::json::array({{{"type", "children"}}})}};
    broker->registerEntry("surface.demo.hoc", std::move(outer));
  }
  {
    SlotEntry inner;
    inner.id = "inner";
    inner.plugin_id = "dsh.settings";
    inner.order = 20;
    inner.component = {{"type", "card"}, {"title", "打开设置"},
                       {"subtitle", "hoc · wildcard · order 20"},
                       {"children", nlohmann::json::array({{{"type", "children"}}})}};
    broker->registerEntry("surface.demo.hoc", std::move(inner));
  }
  {
    SlotEntry exact;
    exact.id = "inner";
    exact.key = "settings";
    exact.plugin_id = "dsh.expressive";
    exact.order = 20;
    exact.component = {{"type", "card"}, {"tone", "accent"}, {"title", "会话工具条"},
                       {"subtitle", "hoc · entryKey=settings 替换同 id 通配层"},
                       {"children", nlohmann::json::array({{{"type", "children"}}})}};
    broker->registerEntry("surface.demo.hoc", std::move(exact));
  }
  {
    SlotEntry shadowed;
    shadowed.id = "inner";
    shadowed.plugin_id = "dsh.base";
    shadowed.priority = 20;
    shadowed.order = 20;
    shadowed.component = {{"type", "card"}, {"title", "设置工具条"},
                          {"subtitle", "被同 id 高优先级层遮蔽"},
                          {"children", nlohmann::json::array({{{"type", "children"}}})}};
    broker->registerEntry("surface.demo.hoc", std::move(shadowed));
  }

  // Store seat + Component Factory：状态与 action 由原生台账持有，Surface 按工厂描述符渲染并投影。
  broker->declareStore("surface.demo.counter", {{"count", 2}}, {"increment", "decrement"});
  {
    FactoryDef panel;
    panel.name = "surface.demo.panel";
    panel.plugin_id = "dsh.surface";
    panel.store = "surface.demo.counter";
    panel.component = {
        {"type", "card"}, {"tone", "accent"},
        {"title", "${t.slotInspector.title}"},
        {"subtitle", "${t.slotInspector.description}"},
        {"children", nlohmann::json::array({
            {{"type", "stat"}, {"label", "${t.slots.title}"}, {"value", "${store.count}"}, {"hint", "store seat"}},
            {{"type", "row"}, {"gap", "sm"}, {"children", nlohmann::json::array({
                {{"type", "button"}, {"label", "+1"}, {"storeAction", "increment"}, {"style", "primary"}},
                {{"type", "button"}, {"label", "−1"}, {"storeAction", "decrement"}, {"style", "ghost"}},
            })}},
        })},
    };
    broker->registerFactory(std::move(panel));
  }
  broker->declareSlot("surface.demo.factory", SlotKind::List, "(built-in:surface-demo)");
  {
    SlotEntry panel_entry;
    panel_entry.id = "panel";
    panel_entry.plugin_id = "dsh.surface";
    panel_entry.order = 10;
    panel_entry.store = "surface.demo.counter";
    panel_entry.component = {{"type", "factory"}, {"name", "surface.demo.panel"}, {"props", {{"surface", "demo"}}}};
    broker->registerEntry("surface.demo.factory", std::move(panel_entry));
  }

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
    if (intent.value("type", "") == "dsh.surface.storeAction" &&
        intent.value("store", "") == "surface.demo.counter") {
      if (auto alive = weak.lock()) {
        auto broker = alive->broker();
        auto state = broker->snapshot();
        for (const auto& store : state.value("stores", nlohmann::json::array())) {
          if (store.value("name", "") != "surface.demo.counter") continue;
          auto next = store.value("state", nlohmann::json::object());
          const std::string action = intent.value("action", "");
          if (action == "increment") next["count"] = next.value("count", 0) + 1;
          if (action == "decrement") next["count"] = next.value("count", 0) - 1;
          broker->setStoreState("surface.demo.counter", std::move(next));
          break;
        }
      }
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
            L"原生 SlotBroker（single / list / keyed / chain / hoc + Factory / Store seat）→ 可序列化快照 → 独立 WebView2 → React 19.3.1",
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