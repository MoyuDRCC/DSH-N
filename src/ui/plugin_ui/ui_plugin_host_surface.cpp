#include "ui/plugin_ui/ui_plugin_host.h"

#include "base/utf.h"
#include "plugin/host_api_dispatcher.h"
#include "plugin/services/external_plugin_service.h"
#include "ui/plugin_ui/plugin_ui_gateway.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/i18n_catalog.h"
#include "ui/widgets/view_common.h"

#include <cctype>
#include <unordered_set>
#include <utility>

namespace dsh::ui {
namespace {

constexpr const char* kSurfacePluginPageSlot = "surface.plugin.page";
constexpr const char* kSettingsSectionSlot = "settings.section";
constexpr const char* kDirectoryFlowSlot = "workspace.dialogs.directoryFlow";
constexpr std::string_view kOwnerIntentPrefix = "$owner:";

// 插件可控 JSON 字段的类型校验：nlohmann::json::value() 在类型不匹配时会抛异常，
// 贡献事件/UI 线程不得被恶意或损坏的插件字段打崩，因此统一走 is_* 检查。
std::string jsonString(const nlohmann::json& obj, const char* key, std::string def = {}) {
  if (!obj.is_object()) return def;
  const auto it = obj.find(key);
  return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::move(def);
}

bool jsonNumber(const nlohmann::json& obj, const char* key, double& out) {
  if (!obj.is_object()) return false;
  const auto it = obj.find(key);
  if (it == obj.end() || !it->is_number()) return false;
  out = it->get<double>();
  return true;
}

nlohmann::json jsonField(const nlohmann::json& obj, const char* key) {
  if (!obj.is_object()) return nullptr;
  const auto it = obj.find(key);
  return it == obj.end() ? nlohmann::json(nullptr) : *it;
}

std::string urlEncodeComponent(std::string_view in) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  for (const unsigned char c : in) {
    if (std::isalnum(c) || c == '.' || c == '-' || c == '_' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 15]);
    }
  }
  return out;
}

// 模块 URL 带插件版本与注册代次：浏览器 module cache 按 URL 缓存，插件更新/重启后必须换 URL。
std::string appendModuleQuery(std::string url, std::string_view version, uint64_t generation) {
  if (url.empty()) return url;
  url.push_back(url.find('?') == std::string::npos ? '?' : '&');
  url += "dshv=" + urlEncodeComponent(version);
  url += "&dshr=" + std::to_string(generation);
  return url;
}

std::string surfaceEntryKey(std::string_view slot, std::string_view plugin_id, std::string_view id) {
  std::string key(slot);
  key.push_back('\x1f');
  key.append(plugin_id);
  key.push_back('\x1f');
  key.append(id);
  return key;
}

// 提取设置分区条目的导航标题：优先双语字段（经统一词典解析六语种），其次通用 label。
std::string surfaceEntryTitle(const nlohmann::json& item, bool /*en*/) {
  std::string zh = jsonString(item, "titleZh");
  std::string en = jsonString(item, "titleEn");
  if (zh.empty() && en.empty()) {
    zh = jsonString(item, "labelZh");
    en = jsonString(item, "labelEn");
  }
  if (!zh.empty() || !en.empty()) return utf::wideToUtf8(translateUtf8Pair(zh, en));
  if (std::string v = jsonString(item, "title"); !v.empty()) return v;
  return jsonString(item, "label");
}

// $owner: 回调白名单：只有声明过的 owner 槽位及其回调名允许外部插件回传。
bool ownerCallbackAllowed(std::string_view slot, std::string_view callback) {
  if (slot != kDirectoryFlowSlot) return false;
  return callback == "onPicked" || callback == "onCancel" || callback == "onError";
}

// 读取合法 registration（正整数），用于校验 $owner: 发送方确实是该槽位当前条目。
bool positiveRegistration(const nlohmann::json& obj, uint64_t& out) {
  const auto it = obj.find("registration");
  if (it == obj.end() || !it->is_number_integer()) return false;
  const int64_t value = it->get<int64_t>();
  if (value <= 0) return false;
  out = static_cast<uint64_t>(value);
  return true;
}

}  // namespace

// React Slot Surface 宿主页：只创建一次 SlotBroker/SlotSurface；插件贡献每次从 HostApiDispatcher 增量对账同步。
bool UiPluginHost::ensureSurfaceHost() {
  std::unique_lock lk(surface_mu_);
  if (surface_ready_) return true;
  if (!ui_gateway_) return false;
  auto started = ui_gateway_->ensureStarted();
  if (!started) return false;

  auto broker = std::make_shared<SlotBroker>();
  broker->declareSlot(kSurfacePluginPageSlot, SlotKind::List, "(built-in:surface)");
  broker->declareSlot(kSettingsSectionSlot, SlotKind::List, "(built-in:settings)");
  // HostApiDispatcher 声明的其余槽位（含原生槽位别名）也要在 SlotBroker 里声明，
  // 否则 registerEntry 找不到槽位直接返回 0，React 组件不会渲染。
  for (const auto& s : plugin::HostApiDispatcher::listDeclaredSlots().value("slots", nlohmann::json::array())) {
    const std::string name = s.value("name", std::string{});
    if (name.empty() || name == kSurfacePluginPageSlot || name == kSettingsSectionSlot) continue;
    const std::string kind = s.value("kind", std::string("list"));
    const SlotKind sk = kind == "keyed" ? SlotKind::Keyed : kind == "single" ? SlotKind::Single :
                        kind == "hoc" ? SlotKind::Hoc : kind == "chain" ? SlotKind::Chain : SlotKind::List;
    broker->declareSlot(name, sk, "(rc4:slot)");
  }
  broker->setLocale(currentUiLanguageCode());
  auto surface = std::make_shared<SlotSurface>(broker);
  surface->setTheme(bridge_.isDarkTheme() ? "dark" : "light");
  surface->setModuleBase(started.value());

  auto guard = alive_guard_;
  auto intent_handler = [this, guard](const nlohmann::json& intent) {
    try {
      if (!guard) return;
      {
        std::scoped_lock glk(guard->mu);
        if (!guard->alive.load(std::memory_order_acquire)) return;
      }
      const std::string type = jsonString(intent, "type");
      if (type == "dsh.surface.storeAction") {
        const std::string store = jsonString(intent, "store");
        const std::string action = jsonString(intent, "action");
        if (store.empty() || action.empty()) return;
        const size_t sep = store.rfind(':');
        if (sep == std::string::npos || sep + 1 >= store.size()) return;
        const std::string plugin_id = store.substr(0, sep);
        const std::string seat = store.substr(sep + 1);
        auto reg = mgr_ ? mgr_->services().get<plugin::ExternalPluginUiRegistry>() : nullptr;
        if (!reg) return;
        auto entry = reg->find(plugin_id);
        if (!entry || !entry->endpoint) return;
        const nlohmann::json payload = jsonField(intent, "payload");
        (void)entry->endpoint->dispatchStoreAction(
            seat, action, payload.is_null() ? nlohmann::json::object() : payload,
            entry->endpoint->runtimeStopToken());
        return;
      }
      const std::string action = jsonString(intent, "intent");
      if (action.starts_with(kOwnerIntentPrefix)) {
        // owner 回调通道：$owner: 前缀由宿主校验白名单与来源条目后分发，绝不落入插件 onAction。
        (void)handleOwnerIntent(intent);
        return;
      }
      const std::string plugin_id = jsonString(intent, "pluginId");
      const std::string slot = jsonString(intent, "slot");
      if (plugin_id.empty() || action.empty()) return;
      // 组件回传的意图走 slot_action 通道，直接投递给脚本插件的 dsh.slots.onAction。
      nlohmann::json payload = jsonField(intent, "payload");
      dispatchSlotAction(plugin_id, slot, action,
                         payload.is_null() ? nlohmann::json::object() : payload);
    } catch (...) {
      // 插件可控 intent 字段异常不得穿过 SlotSurface 消息回调打崩 UI 线程
    }
  };
  surface_intent_handler_ = intent_handler;
  surface->setIntentHandler(intent_handler);
  // 设置页分区视图共用同一 SlotBroker，只渲染 settings.section 的 React 条目。
  auto settings_surface = std::make_shared<SlotSurface>(broker);
  settings_surface->setTheme(bridge_.isDarkTheme() ? "dark" : "light");
  settings_surface->setModuleBase(started.value());
  settings_surface->setView(kSettingsSectionSlot);
  settings_surface->setIntentHandler(std::move(intent_handler));

  surface_broker_ = broker;
  surface_ = std::move(surface);
  settings_surface_ = std::move(settings_surface);
  surface_ready_ = true;
  {
    std::scoped_lock olk(owner_mu_);
    directory_flow_owner_signature_.clear();
    directory_flow_owner_signature_valid_ = false;
  }
  lk.unlock();
  refreshSurfaceSlots();
  return true;
}

bool UiPluginHost::seatHasEntries(std::string_view slot_key) {
  if (!ensureSurfaceHost()) return false;
  std::shared_ptr<SlotBroker> broker;
  {
    std::scoped_lock lk(surface_mu_);
    broker = surface_broker_;
  }
  if (!broker) return false;
  const uint64_t rev = broker->revision();
  std::scoped_lock clk(seat_cache_mu_);
  if (seat_cache_rev_ != rev) {
    seat_nonempty_.clear();
    seat_entry_counts_.clear();
    const nlohmann::json snap = broker->snapshot();
    for (const auto& sl : snap.value("slots", nlohmann::json::array())) {
      const auto& es = sl.value("entries", nlohmann::json::array());
      if (es.is_array() && !es.empty()) {
        const std::string key = sl.value("key", std::string{});
        seat_nonempty_.insert(key);
        seat_entry_counts_[key] = static_cast<uint32_t>(es.size());
      }
    }
    seat_cache_rev_ = rev;
  }
  return seat_nonempty_.contains(std::string(slot_key));
}

void UiPluginHost::setDirectoryFlowCallbacks(DirectoryFlowCallbacks callbacks) {
  std::scoped_lock lk(owner_mu_);
  directory_flow_callbacks_ = std::move(callbacks);
}

void UiPluginHost::publishDirectoryFlowOwner(bool open, bool busy) {
  if (!ensureSurfaceHost()) return;
  // on* 键以 true 占位：Surface 将其还原为回调函数并经 $owner:<name> intent 回传。
  const nlohmann::json props = {{"open", open}, {"busy", busy}, {"onPicked", true}, {"onCancel", true}, {"onError", true}};
  const std::string signature = props.dump();
  {
    std::scoped_lock lk(owner_mu_);
    if (directory_flow_owner_signature_valid_ && directory_flow_owner_signature_ == signature) return;
    directory_flow_owner_signature_ = signature;
    directory_flow_owner_signature_valid_ = true;
  }
  std::shared_ptr<SlotBroker> broker;
  {
    std::scoped_lock lk(surface_mu_);
    broker = surface_broker_;
  }
  if (broker) broker->setSlotOwner(kDirectoryFlowSlot, nlohmann::json{{"props", props}});
}

bool UiPluginHost::handleOwnerIntent(const nlohmann::json& intent) {
  const std::string action = jsonString(intent, "intent");
  if (!action.starts_with(kOwnerIntentPrefix)) return false;
  const std::string slot = jsonString(intent, "slot");
  const std::string plugin_id = jsonString(intent, "pluginId");
  const std::string callback = action.substr(kOwnerIntentPrefix.size());
  // 白名单之外的槽位/回调名直接拒收，也不转发给插件 dsh.slots.onAction。
  if (!ownerCallbackAllowed(slot, callback)) return true;
  if (plugin_id.empty()) return true;
  uint64_t registration = 0;
  if (!positiveRegistration(intent, registration)) return true;
  // 发送方必须是该槽位当前注册条目（registration 与 pluginId 一致），防止插件伪造 owner 回调。
  std::shared_ptr<SlotBroker> broker;
  {
    std::scoped_lock lk(surface_mu_);
    broker = surface_broker_;
  }
  if (!broker) return true;
  const nlohmann::json snap = broker->snapshot();
  bool sender_ok = false;
  const auto slots_it = snap.find("slots");
  if (slots_it != snap.end() && slots_it->is_array()) {
    for (const auto& sl : *slots_it) {
      if (!sl.is_object() || jsonString(sl, "key") != slot) continue;
      const auto entries_it = sl.find("entries");
      if (entries_it != sl.end() && entries_it->is_array()) {
        for (const auto& entry : *entries_it) {
          uint64_t entry_registration = 0;
          if (!entry.is_object() || !positiveRegistration(entry, entry_registration)) continue;
          if (entry_registration == registration && jsonString(entry, "pluginId") == plugin_id) {
            sender_ok = true;
            break;
          }
        }
      }
      break;
    }
  }
  if (!sender_ok) return true;
  const nlohmann::json payload = jsonField(intent, "payload");
  DirectoryFlowCallbacks callbacks;
  {
    std::scoped_lock lk(owner_mu_);
    callbacks = directory_flow_callbacks_;
  }
  if (callback == "onPicked") {
    if (callbacks.on_picked && payload.is_string()) {
      const std::string path = payload.get<std::string>();
      if (!path.empty()) callbacks.on_picked(path);
    }
  } else if (callback == "onCancel") {
    if (callbacks.on_cancel && payload.is_null()) callbacks.on_cancel();
  } else if (callback == "onError") {
    if (callbacks.on_error && payload.is_string()) callbacks.on_error(payload.get<std::string>());
  }
  return true;
}

// 设置导航的数据源：settings.section 槽位的顶层条目（按 id 去重，标题按当前语言取 titleZh/titleEn/label/title）。
std::vector<UiPluginHost::SettingsNavEntry> UiPluginHost::settingsSectionEntries() {
  std::vector<SettingsNavEntry> out;
  // 导航是 settings.section 账本的投影，只读注册表，不依赖 WebView 网关启动。
  const bool en = bridge_.isEnglish();
  const nlohmann::json entries = plugin::HostApiDispatcher::surfaceSlotEntries();
  if (!entries.is_array()) return out;
  std::unordered_set<std::string> seen;
  for (const auto& e : entries) {
    if (jsonString(e, "slot") != kSettingsSectionSlot) continue;
    const std::string id = jsonString(e, "id");
    if (id.empty() || !seen.insert(id).second) continue;
    const auto it = e.find("item");
    const nlohmann::json item = (it != e.end() && it->is_object()) ? *it : nlohmann::json::object();
    std::string title = surfaceEntryTitle(item, en);
    if (title.empty()) title = id;
    out.push_back({id, utf::utf8ToWide(title)});
  }
  return out;
}

// 渲染一组槽位（逗号分隔）的 React 座位：一个 WebView 渲染该组；组内所有槽位都无条目时不占位。
bool UiPluginHost::renderSeat(const DshPalette& pal, std::string_view slot_keys, float height, float width) {
  (void)pal;
  if (slot_keys.empty()) return false;
  // 拆出槽位列表；每个槽位先经 seatHasEntries 刷新按 revision 缓存，再累加可见条目数。
  std::vector<std::string_view> keys;
  size_t start = 0;
  while (start <= slot_keys.size()) {
    const size_t comma = slot_keys.find(',', start);
    const std::string_view key = slot_keys.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
    if (!key.empty()) keys.push_back(key);
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  for (const auto key : keys) (void)seatHasEntries(key);
  // 条目在座位内的布局与 surface.css 一致：同一槽位条目间距 8px，槽位之间 14px（.surface.seat .slot-body / .slot-list gap）。
  // 总高度 = Σ(条目数×单条高度 + (条目数-1)×8) + (非空槽位数-1)×14，保证多条不裁剪。
  float total_height = 0.f;
  uint32_t non_empty_slots = 0;
  {
    std::scoped_lock clk(seat_cache_mu_);
    for (const auto key : keys) {
      const auto it = seat_entry_counts_.find(std::string(key));
      if (it == seat_entry_counts_.end() || it->second == 0) continue;
      const float n = static_cast<float>(it->second);
      total_height += n * height + (n - 1.f) * 8.f;
      ++non_empty_slots;
    }
  }
  if (non_empty_slots == 0) return false;
  if (non_empty_slots > 1) total_height += static_cast<float>(non_empty_slots - 1) * 14.f;
  auto seat = seatSurface(slot_keys);
  if (!seat) return false;
  seat->bindToCurrentWindow();
  uint64_t key_hash = 14695981039346656037ULL;
  for (unsigned char ch : slot_keys) { key_hash ^= ch; key_hash *= 1099511628211ULL; }
  el::ui::Key(key_hash, [seat, total_height, width]() {
    el::ui::NativeWebViewProps wp;
    wp.controller = seat->controller();
    wp.visible = true;
    wp.showToolbar = false;
    wp.devTools = true;
    wp.airspaceAutoHide = true;
    el::Modifier mod = el::Mod().fixedHeight(total_height);
    if (width > 0.f) mod.fixedWidth(width);
    else mod.fillMaxWidth();
    el::ui::NativeWebView(wp, std::move(mod));
  });
  return true;
}

// React 座位视图：按槽位名懒建独立 SlotSurface（共享同一 SlotBroker 与意图处理），供主 UI 具体座位嵌入。
std::shared_ptr<SlotSurface> UiPluginHost::seatSurface(std::string_view slot_key) {
  if (slot_key.empty()) return nullptr;
  if (!ensureSurfaceHost()) return nullptr;
  std::scoped_lock lk(surface_mu_);
  auto it = seat_surfaces_.find(std::string(slot_key));
  if (it != seat_surfaces_.end()) return it->second;
  if (!surface_broker_ || !surface_intent_handler_) return nullptr;
  auto seat = std::make_shared<SlotSurface>(surface_broker_);
  seat->setTheme(bridge_.isDarkTheme() ? "dark" : "light");
  if (ui_gateway_) {
    if (auto started = ui_gateway_->ensureStarted()) seat->setModuleBase(started.value());
  }
  seat->setIntentHandler(surface_intent_handler_);
  seat->setView(slot_key);
  seat_surfaces_.emplace(std::string(slot_key), seat);
  return seat;
}

void UiPluginHost::refreshSurfaceSlots() {
  std::scoped_lock refresh_lk(surface_refresh_mu_);
  std::shared_ptr<SlotBroker> broker;
  std::unordered_map<std::string, uint64_t> old_regs;
  std::unordered_map<std::string, std::string> old_sigs;
  {
    std::scoped_lock lk(surface_mu_);
    if (!surface_ready_) return;
    broker = surface_broker_;
    old_regs = surface_registrations_;
    old_sigs = surface_signatures_;
  }
  if (!broker || !ui_gateway_) return;
  auto started = ui_gateway_->ensureStarted();
  if (!started) return;

  const nlohmann::json entries = plugin::HostApiDispatcher::surfaceSlotEntries();
  std::unordered_map<std::string, uint64_t> next_regs;
  std::unordered_map<std::string, std::string> next_sigs;
  std::unordered_set<std::string> used;
  if (entries.is_array()) {
    for (const auto& e : entries) {
      if (!e.is_object()) continue;
      const std::string slot = jsonString(e, "slot");
      const std::string plugin_id = jsonString(e, "pluginId");
      const std::string id = jsonString(e, "id");
      const std::string key = jsonString(e, "key");
      const auto fields_it = e.find("fields");
      if (slot.empty() || plugin_id.empty() || fields_it == e.end() || !fields_it->is_object()) continue;
      const auto& fields = *fields_it;
      // Store state 是任意插件数据，不能覆盖 component/locale/export/props 等描述符元数据。
      const auto item_it = e.find("item");
      const auto& item = (item_it != e.end() && item_it->is_object()) ? *item_it : fields;
      const std::string module_rel = jsonString(item, "component");
      if (module_rel.empty()) continue;
      std::string module_url = ui_gateway_->pageUrl(plugin_id, module_rel);
      if (module_url.empty()) continue;

      std::string version;
      if (mgr_) {
        if (auto info = mgr_->getPluginInfo(plugin_id)) version = info->manifest.version;
      }
      double seq_num = 0;
      (void)jsonNumber(e, "seq", seq_num);
      module_url = appendModuleQuery(std::move(module_url), version, static_cast<uint64_t>(seq_num));

      SlotEntry entry;
      entry.id = id;
      entry.key = key;
      entry.priority = 0;
      entry.order = 0;
      (void)jsonNumber(e, "priority", entry.priority);
      (void)jsonNumber(e, "order", entry.order);
      entry.plugin_id = plugin_id;
      entry.locale = jsonString(item, "locale");
      entry.title = surfaceEntryTitle(item, bridge_.isEnglish());
      if (const auto selit = item.find("select"); selit != item.end()) entry.select = *selit;

      nlohmann::json props = nlohmann::json::object();
      if (const auto pit = item.find("props"); pit != item.end() && pit->is_object()) props = *pit;
      std::string export_name = jsonString(item, "export", "default");
      if (export_name.empty()) export_name = "default";

      // Store seat：同一声明座位映射为 SlotBroker 的具名 store（状态/动作来自 HostApiDispatcher SeatPin）
      std::string store_name;
      if (const auto sit = e.find("store"); sit != e.end() && sit->is_object()) {
        store_name = jsonString(*sit, "name");
        if (!store_name.empty()) {
          nlohmann::json state = nlohmann::json::object();
          if (const auto stit = sit->find("state"); stit != sit->end() && stit->is_object()) state = *stit;
          std::vector<std::string> actions;
          if (const auto ait = sit->find("actions"); ait != sit->end() && ait->is_array()) {
            for (const auto& action : *ait) {
              if (action.is_string()) actions.push_back(action.get<std::string>());
            }
          }
          if (!broker->declareStore(store_name, state, actions)) broker->setStoreState(store_name, state);
        }
      }
      entry.store = store_name;
      entry.component = {{"type", "react"},
                         {"module", module_url},
                         {"export", export_name},
                         {"props", std::move(props)}};

      // 增量对账稳定键：同 (slot, plugin, id) 且内容未变则沿用 SlotBroker registration，
      // 只有新增/内容变化/被移除的条目才注册或注销，避免每次贡献变更把全部 React 组件重挂。
      // 同一 (slot, plugin, id) 可以存在多个 priority 的候选（自遮蔽）；priority 进入对账键避免互相覆盖。
      // seq 也进入对账键：single/chain 允许 (id, priority) 相同的多候选，只靠 id@priority 会互相覆盖。
      const std::string map_key = surfaceEntryKey(slot, plugin_id,
                                                  (id.empty() ? key : id) + "@" + std::to_string(entry.priority) +
                                                      "@" + std::to_string(static_cast<uint64_t>(seq_num)));
      const nlohmann::json sig = {{"id", entry.id},
                                  {"key", entry.key},
                                  {"title", entry.title},
                                  {"priority", entry.priority},
                                  {"order", entry.order},
                                  {"pluginId", entry.plugin_id},
                                  {"locale", entry.locale},
                                  {"store", entry.store},
                                  {"select", entry.select},
                                  {"component", entry.component}};
      const std::string signature = sig.dump();
      used.insert(map_key);
      const auto oit = old_regs.find(map_key);
      const auto sit = old_sigs.find(map_key);
      if (oit != old_regs.end() && sit != old_sigs.end() && sit->second == signature) {
        next_regs[map_key] = oit->second;
        next_sigs[map_key] = signature;
      } else {
        if (oit != old_regs.end()) broker->unregisterEntry(oit->second);
        next_regs[map_key] = broker->registerEntry(slot, std::move(entry));
        next_sigs[map_key] = signature;
      }
    }
  }
  for (const auto& [map_key, registration] : old_regs) {
    if (!used.contains(map_key)) broker->unregisterEntry(registration);
  }
  std::scoped_lock lk(surface_mu_);
  // 对账可能来自插件总线线程：期间若 shutdown/重建换了 broker，旧的 registration 不能写回。
  if (!surface_ready_ || surface_broker_ != broker) return;
  surface_registrations_ = std::move(next_regs);
  surface_signatures_ = std::move(next_sigs);
}

void UiPluginHost::renderSurfacePage(const DshPalette& pal) {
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
                                         std::shared_ptr<SlotSurface> settings;
                                         {
                                           std::scoped_lock lk(surface_mu_);
                                           settings = settings_surface_;
                                         }
                                         if (settings) settings->pushSnapshot();
                                       },
                                       false, 6.f);
                  }
                });
  };

  if (!ensureSurfaceHost()) {
    drawHeader(I18nCatalog::shared().translate(L"插槽", L"Slots"), true, false);
    el::ui::TextProps err{I18nCatalog::shared().translate(L"插件界面网关不可用", L"Plugin UI gateway unavailable"),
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
        drawHeader(I18nCatalog::shared().translate(L"插槽", L"Slots"), true, true);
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

// 设置页「插件设置」分区：独立 SlotSurface 视图，只渲染 settings.section 的 React 条目。
void UiPluginHost::renderSettingsSurfaceSection(const DshPalette& pal, std::function<void()> onBack, std::string_view section_id) {
  // 只渲染选中的 settings.section 条目（无选中时回退为全部）。
  const std::string view = section_id.empty() ? std::string(kSettingsSectionSlot) : (std::string(kSettingsSectionSlot) + "#" + std::string(section_id));
  std::wstring heading = std::wstring(I18nCatalog::shared().translate(L"插件设置", L"Plugin settings"));
  if (!section_id.empty()) {
    for (const auto& nav : settingsSectionEntries()) { if (nav.id == section_id) { heading = nav.title; break; } }
  }
  el::ui::Column(
      el::Mod().fillMaxWidth().fillMaxHeight(),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().fixedHeight(40.f).gapSize(8.f).alignItems(el::Align::Center),
                    [&]() {
                      renderSmallIconBtn(28.f,
                                         [&]() { renderDshIcon(DshIcon::ChevronLeft, 18.f, pal.text_secondary); },
                                         [onBack = std::move(onBack)]() { onBack(); }, false, 8.f);
                      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                      tf.size = 14.f;
                      tf.weight = 500;
                      el::ui::TextProps tp{heading, el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &tf;
                      tp.maxLines = 1;
                      tp.ellipsis = true;
                      el::ui::Text(tp, el::Mod().growWeight(1.f));
                      renderSmallIconBtn(26.f,
                                         [&]() { renderDshIcon(DshIcon::Refresh, 14.f, pal.text_secondary); },
                                         [this]() {
                                           refreshSurfaceSlots();
                                           std::shared_ptr<SlotSurface> s;
                                           {
                                             std::scoped_lock lk(surface_mu_);
                                             s = settings_surface_;
                                           }
                                           if (s) s->pushSnapshot();
                                         }, false, 6.f);
                    });
        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
        if (!ensureSurfaceHost()) return;
        std::shared_ptr<SlotSurface> surface;
        {
          std::scoped_lock lk(surface_mu_);
          surface = settings_surface_;
        }
        if (!surface) return;
        surface->setView(view);
        // 视图 compose 时绑定当前窗口 UI 投递令牌，后台 broker 变更可安全进入 WebView2。
        surface->bindToCurrentWindow();
        el::ui::Key(0x53555247u, [&]() {
          el::ui::NativeWebViewProps wp;
          wp.controller = surface->controller();
          // 设置弹窗本身就是模态层，分区内的 Surface 必须保持可见。
          wp.visible = true;
          wp.showToolbar = false;
          wp.devTools = true;
          wp.airspaceAutoHide = true;
          el::ui::NativeWebView(wp, el::Mod().fillMaxWidth().growWeight(1.f));
        });
      });
}

}  // namespace dsh::ui
