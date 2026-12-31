#include "ui/plugin_ui/ui_plugin_host.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/browser_service.h"
#include "plugin/services/cua_service.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/forge_service.h"
#include "plugin/services/observability_services.h"
#include "plugin/services/read_aloud_service.h"
#include "plugin/services/session_auto_resume_service.h"
#include "plugin/services/session_ext_services.h"
#include "plugin/services/voice_input_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/plugin_ui/plugin_modal_host.h"
#include "ui/plugin_ui/plugin_ui_gateway.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/inspect/timeline_views.h"
#include "ui/views/settings/chat_import_modal.h"
#include "ui/views/shell/shell_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <sstream>
#include <unordered_set>

namespace dsh::ui {
namespace {

constexpr uint64_t fnv1a64(std::string_view s) noexcept {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

std::wstring_view trW(bool /*en*/, std::wstring_view zh, std::wstring_view en_s) {
  return I18nCatalog::shared().translate(zh.data(), en_s.data());
}

void emitTxt(std::wstring_view text, el::TokenId font = el::Tk::kFontBase, el::TokenId col = el::Tk::kColorTextPrimary,
             float sz = 0.f, int weight = 400, bool selectable = false, int max_lines = 0, el::Modifier mod = {}) {
  el::FontSpec fs = el::Tok::font(font);
  if (sz > 0.f) { fs.size = sz; fs.weight = weight; fs.lineHeight = 0.f; }
  el::ui::TextProps tp{text, font, col};
  if (sz > 0.f) tp.fontSpec = &fs;
  tp.selectable = selectable;
  if (max_lines > 0) { tp.maxLines = max_lines; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void emitBtn(std::wstring_view label, std::function<void()> onClick,
             el::ui::ButtonType type = el::ui::ButtonType::Default, bool disabled = false) {
  el::ui::ButtonProps b;
  b.label = label; b.size = el::ControlSize::Sm; b.type = type; b.disabled = disabled; b.onClick = std::move(onClick);
  el::ui::Button(b);
}

void emitInput(std::wstring_view val, std::wstring_view ph, std::function<void(std::wstring)> onChange, el::Modifier mod = {}) {
  el::ui::InputProps in;
  in.value = val; in.placeholder = ph; in.size = el::ControlSize::Sm; in.onChange = std::move(onChange);
  el::ui::Input(in, std::move(mod));
}

void emitSelect(const std::vector<el::ui::SelectOption>* opts, std::wstring_view val,
                std::function<void(std::wstring)> onChange, bool disabled = false, el::Modifier mod = {}) {
  el::ui::SelectProps sp;
  sp.options = opts; sp.value = val; sp.size = el::ControlSize::Sm; sp.disabled = disabled; sp.onChange = std::move(onChange);
  el::ui::Select(sp, std::move(mod));
}

template <typename Fn>
auto onTap(Fn&& fn) {
  return [f = std::forward<Fn>(fn)](el::Event& ev) mutable -> bool {
    if (ev.type != el::EventType::PointerDown || ev.button != 0) return false;
    f();
    return true;
  };
}

void renderSectionHeader(std::wstring_view title) {
  emitTxt(title, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 14.f, 600);
}

bool containsCaseInsensitive(std::string_view hay, std::string_view needle) {
  if (needle.empty()) return true;
  return std::search(hay.begin(), hay.end(), needle.begin(), needle.end(), [](unsigned char a, unsigned char b) {
           return std::tolower(a) == std::tolower(b);
         }) != hay.end();
}

// 会话诊断详情区的 JSON 折叠树缓存状态（按选中事件缓存 DOM 与展开/折叠路径）
struct InspectorJsonTreeState {
  int64_t parsed_seq = -1;
  std::string parsed_raw;
  nlohmann::json doc;
  bool valid = false;
  std::unordered_set<std::string> toggled_paths;
};

void renderJsonTreeNode(const nlohmann::json& val, const std::string& key_lbl, const std::string& path,
                        int depth, const std::shared_ptr<InspectorJsonTreeState>& st,
                        const std::function<void()>& bump, int& budget) {
  if (budget <= 0) return;
  --budget;
  const float indent = static_cast<float>(depth) * 14.f;
  if (val.is_object() || val.is_array()) {
    const bool empty = val.empty(), def_open = (depth < 2);
    const bool open = !empty && (st->toggled_paths.contains(path) ? !def_open : def_open);
    const std::wstring summary = val.is_object()
        ? (empty ? L"{}" : (open ? L"{" : (L"{ " + std::to_wstring(val.size()) + L" }")))
        : (empty ? L"[]" : (open ? L"[" : (L"[ " + std::to_wstring(val.size()) + L" ]")));
    el::ui::Key(fnv1a64(path), [&]() {
      el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(indent, 1.5f, 0.f, 1.5f).gapSize(4.f).alignItems(el::Align::Center)
                .cursorShape(empty ? el::CursorShape::Arrow : el::CursorShape::Hand),
            empty ? el::EventFn{} : el::EventFn(onTap([st, path, bump]() {
              if (!st->toggled_paths.erase(path)) st->toggled_paths.insert(path);
              bump();
            })),
            [&]() {
              emitTxt(empty ? L"·" : (open ? L"▾" : L"▸"), el::Tk::kFontMono, el::Tk::kColorTextPlaceholder, 11.f);
              if (!key_lbl.empty()) emitTxt(utf::utf8ToWide(key_lbl) + L":", el::Tk::kFontMono, el::Tk::kColorPrimary, 11.5f, 500);
              emitTxt(summary, el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f);
            });
        if (!open) return;
        if (val.is_object()) {
          for (auto it = val.begin(); it != val.end() && budget > 0; ++it)
            renderJsonTreeNode(it.value(), it.key(), path + "." + it.key(), depth + 1, st, bump, budget);
        } else {
          for (size_t i = 0; i < val.size() && budget > 0; ++i) {
            const std::string idx_k = "[" + std::to_string(i) + "]";
            renderJsonTreeNode(val[i], idx_k, path + idx_k, depth + 1, st, bump, budget);
          }
        }
      });
    });
    return;
  }

  std::string vstr;
  el::TokenId vcol = el::Tk::kColorPrimary;
  if (val.is_string()) { vstr = "\"" + utf::truncateUtf8Safe(val.get_ref<const std::string&>(), 220, "…") + "\""; vcol = el::Tk::kColorSuccess; }
  else if (val.is_boolean()) { vstr = val.get<bool>() ? "true" : "false"; vcol = el::Tk::kColorWarning; }
  else if (val.is_null()) { vstr = "null"; vcol = el::Tk::kColorTextPlaceholder; }
  else { vstr = val.dump(); }
  el::ui::Key(fnv1a64(path), [&]() {
    el::ui::Row(el::Mod().fillMaxWidth().padding(indent + 11.f, 1.5f, 0.f, 1.5f).gapSize(4.f).alignItems(el::Align::Start), [&]() {
      if (!key_lbl.empty()) emitTxt(utf::utf8ToWide(key_lbl) + L":", el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f, 500);
      emitTxt(utf::utf8ToWide(vstr), el::Tk::kFontMono, vcol, 11.5f, 400, true, 0, el::Mod().growWeight(1.f));
    });
  });
}

// 跨线程安全读取用户右侧工作台终端快照，UI 线程内调用时直接内联执行以避免自锁
class UserTerminalInspectorImpl final : public plugin::UserTerminalInspectorService {
public:
  UserTerminalInspectorImpl(std::shared_ptr<std::atomic<bool>> host_alive, std::thread::id ui_tid)
      : host_alive_(std::move(host_alive)), ui_thread_id_(ui_tid) {}

  void setController(const std::shared_ptr<AppController>& ctrl) {
    std::scoped_lock lk(mu_);
    ctrl_ = ctrl;
  }

  // 向 UI 线程异步投递 Dock 终端更新（callback_only 为 true 时仅执行回调与局部重绘，不触发整窗重建）
  void postUiAsync(std::function<void(AppController&)> fn, bool callback_only = false) const {
    std::shared_ptr<AppController> ctrl;
    { std::scoped_lock lk(mu_); ctrl = ctrl_.lock(); }
    if (!ctrl || !host_alive_ || !host_alive_->load(std::memory_order_acquire)) return;
    if (std::this_thread::get_id() == ui_thread_id_) { fn(*ctrl); return; }
    auto wrapped = [alive = host_alive_, weak_c = std::weak_ptr<AppController>(ctrl), fn = std::move(fn)]() {
      if (alive && alive->load(std::memory_order_acquire)) {
        if (auto c = weak_c.lock()) fn(*c);
      }
    };
    auto& bridge = static_cast<IUiHostBridge&>(*ctrl);
    if (callback_only) bridge.postUiCallbackOnly(std::move(wrapped));
    else bridge.postUi(std::move(wrapped));
  }

  std::vector<plugin::UserTerminalSnapshot> listUserTerminals(
      std::stop_token stop, std::string_view session_id) const override {
    std::vector<plugin::UserTerminalSnapshot> res;
    const std::string sid(session_id);
    runOnUiSync(stop, [&](AppController& ctrl) {
      auto dm = ctrl.dockState().findSessionDockModel(sid);
      if (!dm) return;
      for (const auto& tid : dm->allTabsOrdered()) {
        const auto* tab = dm->findTab(tid);
        if (!tab || tab->kind != L"terminal") continue;
        const auto* st = ctrl.findTerminal(tab->contentId);
        // 仍由 Agent 控制的终端不属于用户终端列表；用户接管或已释放给用户后纳入列表
        if (st && !st->agent_term_id.empty() && !st->agent_user_controlled && !st->agent_released) continue;
        res.push_back({utf::wideToUtf8(tab->contentId), utf::wideToUtf8(tab->title),
                       st ? utf::wideToUtf8(st->working_dir) : std::string{},
                       !st ? "unknown" : ((st->started && !st->exited) ? "yes" : "no")});
      }
    });
    return res;
  }

  Result<plugin::UserTerminalScreenPage> readUserTerminal(std::string_view term_id, int lines,
                                                          std::stop_token stop, std::string_view session_id) const override {
    std::optional<Result<plugin::UserTerminalScreenPage>> out;
    const std::string tid_u8(term_id), sid(session_id);
    const std::wstring target_w = utf::utf8ToWide(term_id);
    const int want_lines = std::clamp(lines, 1, 2000);
    runOnUiSync(stop, [&](AppController& ctrl) {
      auto dm = ctrl.dockState().findSessionDockModel(sid);
      if (!dm) { out = Error::make(ErrorDomain::Internal, "NO_DOCK", "Dock model unavailable"); return; }
      TerminalTabState* found = nullptr;
      for (const auto& tid : dm->allTabsOrdered()) {
        const auto* tab = dm->findTab(tid);
        if (!tab || tab->kind != L"terminal") continue;
        TerminalTabState* st = ctrl.findTerminal(tab->contentId);
        if (tab->contentId == target_w || std::to_wstring(tid.v) == target_w ||
            (st && !st->agent_term_id.empty() && st->agent_term_id == tid_u8)) { found = st; break; }
      }
      if (!found || !found->model ||
          (!found->agent_term_id.empty() && !found->agent_user_controlled && !found->agent_released)) {
        out = Error::make(ErrorDomain::Format, "TERMINAL_NOT_FOUND",
                          "No user terminal has id " + tid_u8 + "; call user_terminal_list for current ids.");
        return;
      }
      found->model->flushAllSync();
      const std::string full = found->model->serialize(true, false);
      std::vector<std::string_view> all_lines;
      for (size_t p = 0; p <= full.size();) {
        const size_t nl = full.find('\n', p);
        std::string_view sv = (nl == std::string::npos) ? std::string_view(full).substr(p)
                                                        : std::string_view(full).substr(p, nl - p);
        if (!sv.empty() && sv.back() == '\r') sv.remove_suffix(1);
        all_lines.push_back(sv);
        if (nl == std::string::npos) break;
        p = nl + 1;
      }
      while (!all_lines.empty() && all_lines.back().empty()) all_lines.pop_back();
      const int total = static_cast<int>(all_lines.size()), begin_idx = std::max(0, total - want_lines);
      std::string joined;
      for (int i = begin_idx; i < total; ++i) {
        if (i > begin_idx) joined.push_back('\n');
        joined.append(all_lines[static_cast<size_t>(i)]);
      }
      // 与 sliceNewestLines 保持一致：总字节上限 256 KiB，超限时保留末尾最新内容并按 UTF-8 边界截断
      constexpr size_t kMaxUserTerminalBytes = 256u * 1024u;
      bool truncated = begin_idx > 0;
      if (joined.size() > kMaxUserTerminalBytes) {
        truncated = true;
        size_t drop = joined.size() - kMaxUserTerminalBytes;
        while (drop < joined.size() && (static_cast<unsigned char>(joined[drop]) & 0xC0u) == 0x80u) ++drop;
        joined.erase(0, drop);
      }
      out = plugin::UserTerminalScreenPage{std::move(joined), total, total == 0 ? 0 : (begin_idx + 1), total, truncated};
    });
    return out.value_or(Error::make(ErrorDomain::Internal, "INSPECT_CANCELLED", "Terminal inspection cancelled"));
  }

private:
  void runOnUiSync(std::stop_token stop, const std::function<void(AppController&)>& fn) const {
    std::shared_ptr<AppController> ctrl;
    { std::scoped_lock lk(mu_); ctrl = ctrl_.lock(); }
    if (!ctrl || !host_alive_ || !host_alive_->load(std::memory_order_acquire)) return;
    if (std::this_thread::get_id() == ui_thread_id_) { fn(*ctrl); return; }
    struct WaitState { std::mutex mu; std::condition_variable cv; bool done = false, running = false, abandoned = false; };
    auto st = std::make_shared<WaitState>();
    static_cast<IUiHostBridge&>(*ctrl).postUiCallbackOnly([st, weak_c = std::weak_ptr<AppController>(ctrl), fn]() {
      { std::scoped_lock lk(st->mu); if (st->abandoned) return; st->running = true; }
      if (auto c = weak_c.lock()) fn(*c);
      std::scoped_lock lk(st->mu);
      st->running = false; st->done = true; st->cv.notify_all();
    });
    std::unique_lock lk(st->mu);
    while (!st->done && !stop.stop_requested() && host_alive_->load(std::memory_order_acquire)) {
      st->cv.wait_for(lk, std::chrono::milliseconds(50));
    }
    if (!st->done) { st->abandoned = true; st->cv.wait(lk, [&]() { return !st->running; }); }
  }

  mutable std::mutex mu_;
  std::weak_ptr<AppController> ctrl_;
  std::shared_ptr<std::atomic<bool>> host_alive_;
  std::thread::id ui_thread_id_;
};

void applyNotifyToAllServices(plugin::ServiceRegistry& svcs, const std::function<void()>& notify_ui,
                              const std::shared_ptr<plugin::UserTerminalInspectorService>& insp,
                              const std::function<void()>& notify_cua = nullptr,
                              const std::function<void()>& notify_chat_plugin = nullptr) {
  const auto& chat_cb = notify_chat_plugin ? notify_chat_plugin : notify_ui;
  if (auto s = svcs.get<plugin::WorktreeService>()) s->setUiNotify(notify_ui);
  if (auto s = svcs.get<plugin::TimelineService>()) {
    s->setUiNotify(notify_ui);
    if (!notify_ui) { s->setFirstTreeNotify(nullptr); s->setSessionDisposedNotify(nullptr); }
  }
  if (auto s = svcs.get<plugin::CotTranslationService>()) s->setUiNotify(chat_cb);
  if (auto s = svcs.get<plugin::PluginMarketService>()) s->setUiNotify(notify_ui);
  if (auto s = svcs.get<plugin::PersistentTerminalService>()) {
    s->setUiNotify(notify_ui);
    s->setUserTerminalInspector(insp);
    auto impl = std::dynamic_pointer_cast<UserTerminalInspectorImpl>(insp);
    if (notify_ui && impl) {
      std::weak_ptr<plugin::PersistentTerminalService> weak_svc = s;
      plugin::TerminalDockCallbacks cbs;
      cbs.on_opened = [impl, weak_svc](const plugin::ManagedTerminalInfo& info) {
        impl->postUiAsync([info, weak_svc](AppController& ctrl) {
          bool newly = false;
          auto on_in = [weak_svc, tid = info.term_id](std::string_view bytes) {
            if (auto sv = weak_svc.lock()) (void)sv->sendUserInput(tid, bytes, false);
          };
          ctrl.dockState().openAgentTerminalTab(info.session_id, info.term_id,
                                                utf::utf8ToWide(info.name.empty() ? info.term_id : info.name),
                                                utf::utf8ToWide(info.cwd), std::move(on_in), &newly);
          if (newly && (info.session_id.empty() || ctrl.dockState().currentSessionKey() == info.session_id) &&
              !ctrl.isDockOpen()) ctrl.setDockOpen(true);
          el::requestCompose();
        });
      };
      cbs.on_output = [impl](std::string_view tid, std::string_view chunk) {
        impl->postUiAsync(
            [t = std::string(tid), d = std::string(chunk)](AppController& c) {
              c.dockState().appendAgentTerminalOutput(t, d);
            },
            /*callback_only=*/true);
      };
      cbs.on_state_changed = [impl](std::string_view tid, bool uc, bool alive, int ec) {
        impl->postUiAsync([t = std::string(tid), uc, alive, ec](AppController& c) { c.dockState().updateAgentTerminalState(t, uc, alive, ec); });
      };
      cbs.on_released = [impl](std::string_view tid) {
        impl->postUiAsync([t = std::string(tid)](AppController& c) { c.dockState().markAgentTerminalReleased(t); });
      };
      cbs.on_closed = [impl](std::string_view tid) {
        impl->postUiAsync([t = std::string(tid)](AppController& c) { c.dockState().closeAgentTerminalTab(t); });
      };
      s->setDockCallbacks(std::move(cbs));
    } else {
      s->setDockCallbacks({});
    }
  }
  if (auto s = svcs.get<plugin::VoiceInputService>()) s->setUiNotify(notify_ui);
  if (auto s = svcs.get<plugin::ReadAloudService>()) s->setUiNotify(chat_cb);
  if (auto s = svcs.get<plugin::CuaAccessService>()) s->setUiNotify(notify_cua ? notify_cua : notify_ui);
  if (auto s = svcs.get<plugin::ActionCardsService>()) s->setUiNotify(chat_cb);
  if (auto s = svcs.get<plugin::ForgeService>()) s->setUiNotify(notify_ui);
  if (auto s = svcs.get<plugin::SessionAutoResumeService>()) s->setUiNotify(notify_ui);
}

}  // namespace

std::string currentUiLanguageCode() {
  const std::string raw = I18nCatalog::shared().activeLangCopy();
  std::string out;
  for (char c : raw) {
    if (c == '-' || c == '_') break;
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  return out.empty() ? std::string("zh") : out;
}

UiPluginHost::UiPluginHost(std::shared_ptr<plugin::PluginManager> plugin_mgr, IUiHostBridge& bridge)
    : mgr_(std::move(plugin_mgr)), bridge_(bridge), alive_guard_(std::make_shared<AliveGuard>()),
      timeline_clock_gen_(std::make_shared<std::atomic<uint64_t>>(0)),
      chat_plugin_gen_(std::make_shared<std::atomic<uint64_t>>(0)),
      import_modal_(std::make_shared<ChatImportModalState>()) {
  alive_guard_->bridge = &bridge_;
  auto alive_flag = std::shared_ptr<std::atomic<bool>>(alive_guard_, &alive_guard_->alive);
  user_term_inspector_ = std::make_shared<UserTerminalInspectorImpl>(alive_flag, ui_thread_id_);
  dock_browser_bridge_ = createDockBrowserBridge(alive_flag, ui_thread_id_);
  if (mgr_) {
    mgr_->services().put<plugin::UserTerminalInspectorService>(user_term_inspector_);
    mgr_->services().put<plugin::DockBrowserBridgeService>(dock_browser_bridge_);
    initExternalPluginSupport();
    if (mgr_->hostServices().bus) {
      auto& bus = *mgr_->hostServices().bus;
      auto guard = alive_guard_;
      will_disable_sub_ = bus.subscribe<plugin::PluginWillDisableEvent>([this, guard](const plugin::PluginWillDisableEvent& ev) {
        releaseExternalWebViewsForPlugin(ev.plugin_id);
        if (modal_host_) modal_host_->cancelForPlugin(ev.plugin_id);
        std::scoped_lock lk(guard->mu);
        if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
        const std::string disabled_id = ev.plugin_id;
        auto mgr_copy = mgr_;
        guard->bridge->postUi([guard, disabled_id, mgr_copy]() {
          std::scoped_lock ulk(guard->mu);
          if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
          if (guard->bridge->currentMainPage() == MainPage::PluginPage) {
            const std::string cur_pid = guard->bridge->currentPluginPageId();
            bool match = (cur_pid == disabled_id);
            if (!match && mgr_copy) {
              if (auto reg = mgr_copy->services().get<plugin::ExternalPluginUiRegistry>()) {
                if (auto entry = reg->findByNavPage(cur_pid); entry && entry->plugin_id == disabled_id) {
                  match = true;
                }
              }
            }
            if (match) guard->bridge->navigateMainPage(MainPage::Plugins, {});
          }
        });
      });
      state_changed_sub_ = bus.subscribe<plugin::PluginStateChangedEvent>([this, guard](const plugin::PluginStateChangedEvent& ev) {
        if (chat_plugin_gen_) chat_plugin_gen_->fetch_add(1, std::memory_order_acq_rel);
        if (ev.state == plugin::PluginState::Failed || ev.state == plugin::PluginState::Disabled) {
          releaseExternalWebViewsForPlugin(ev.plugin_id);
          if (modal_host_) modal_host_->cancelForPlugin(ev.plugin_id);
        }
        if (ev.state == plugin::PluginState::Active || ev.plugin_id == "timeline") {
          bindServiceNotifications();
        }
        std::scoped_lock lk(guard->mu);
        if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
        if (ev.plugin_id == "computer-use") {
          // 无论何种路径启停/故障卸下 computer-use，统一同步本地投屏窗口生命周期
          guard->bridge->onCuaStateChanged();
        }
        guard->bridge->requestRecompose();
      });
      contrib_changed_sub_ = bus.subscribe<plugin::PluginContributionChangedEvent>(
          [this, guard](const plugin::PluginContributionChangedEvent&) {
            std::scoped_lock lk(guard->mu);
            if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
            refreshSurfaceSlots();
            guard->bridge->requestRecompose();
          });
      // 在所有前置中间件收敛后采集审批拦截原因，供审批席位展示
      pre_exec_sub_ = bus.intercept<agent::ToolPreExecuteContext>([this](agent::ToolPreExecuteContext& ctx, const std::function<void()>& next) {
        next();
        if (!ctx.call_id.empty() && !ctx.block_reason.empty()) {
          std::scoped_lock lk(approval_reasons_mu_);
          if (approval_reasons_.size() > 256) approval_reasons_.clear();
          approval_reasons_[ctx.call_id] = ctx.block_reason;
        }
      });
    }
  }
  bindServiceNotifications();
}

void UiPluginHost::beginShutdown() {
  if (timeline_clock_gen_) timeline_clock_gen_->fetch_add(1, std::memory_order_acq_rel);
  if (alive_guard_) {
    std::scoped_lock lk(alive_guard_->mu);
    alive_guard_->alive.store(false, std::memory_order_release);
    alive_guard_->bridge = nullptr;
  }
  shutdownExternalPluginSupport();
  shutdownDockBrowserBridge(dock_browser_bridge_);
}

UiPluginHost::~UiPluginHost() {
  beginShutdown();
  will_disable_sub_.reset();
  state_changed_sub_.reset();
  contrib_changed_sub_.reset();
  pre_exec_sub_.reset();
  if (mgr_) {
    applyNotifyToAllServices(mgr_->services(), nullptr, nullptr);
    mgr_->services().remove<plugin::UserTerminalInspectorService>();
    mgr_->services().remove<plugin::DockBrowserBridgeService>();
    mgr_->services().remove<plugin::ExternalPluginHostActions>();
  }
}

// 统一委托核心层 resolveOfficialPluginSpec，消除官方插件与连接器包名映射重复逻辑
std::string UiPluginHost::resolveOfficialPluginId(const plugin::PluginManager& mgr, std::string_view raw_name) {
  return plugin::resolveOfficialPluginSpec(raw_name, &mgr);
}

void UiPluginHost::bindHostController(const std::shared_ptr<AppController>& ctrl) {
  host_ctrl_ = ctrl;
  if (auto impl = std::dynamic_pointer_cast<UserTerminalInspectorImpl>(user_term_inspector_)) {
    impl->setController(ctrl);
  }
  bindDockBrowserBridgeController(dock_browser_bridge_, ctrl);
  if (ctrl) ctrl->syncHeroWorktreeBinding();
}

void UiPluginHost::ensureTimelineMinuteClock() {
  if (!timeline_clock_gen_ || !alive_guard_) return;
  const uint64_t my_gen = timeline_clock_gen_->fetch_add(1, std::memory_order_acq_rel) + 1;
  if (!mgr_ || !mgr_->isActive("timeline")) return;

  // 按整分钟边界节拍唤醒 UI 重绘（刷新已用时间/ETA、2 分钟控制锁与 Schedule 锚点）
  auto guard = alive_guard_;
  auto weak_mgr = std::weak_ptr<plugin::PluginManager>(mgr_);
  auto clock_gen = timeline_clock_gen_;
  auto arm_next = std::make_shared<std::function<void()>>();
  std::weak_ptr<std::function<void()>> weak_arm = arm_next;
  *arm_next = [guard, weak_mgr, clock_gen, my_gen, weak_arm]() {
    if (!guard->alive.load(std::memory_order_acquire) ||
        clock_gen->load(std::memory_order_acquire) != my_gen) {
      return;
    }
    auto self = weak_arm.lock();
    if (!self) return;
    const int64_t now_ms = nowEpochMs();
    const int64_t rem_ms = 60000 - (now_ms % 60000) + 50;
    const double delay_s = std::clamp(static_cast<double>(rem_ms) / 1000.0, 0.25, 61.0);
    el::postDelayed(delay_s, [guard, weak_mgr, clock_gen, my_gen, arm = std::move(self)]() {
      if (!guard->alive.load(std::memory_order_acquire) ||
          clock_gen->load(std::memory_order_acquire) != my_gen) {
        return;
      }
      auto m = weak_mgr.lock();
      if (!m || !m->isActive("timeline")) return;
      {
        std::scoped_lock lk(guard->mu);
        if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
        guard->bridge->requestRecompose();
      }
      (*arm)();
    });
  };

  std::scoped_lock lk(guard->mu);
  if (guard->alive.load(std::memory_order_acquire) && guard->bridge) {
    guard->bridge->postUi([arm_next]() { (*arm_next)(); });
  }
}

void UiPluginHost::bindServiceNotifications() {
  if (!mgr_ || !alive_guard_) return;
  auto notify = [guard = alive_guard_]() {
    std::scoped_lock lk(guard->mu);
    if (guard->alive.load(std::memory_order_acquire) && guard->bridge) guard->bridge->requestRecompose();
  };
  auto notify_cua = [guard = alive_guard_]() {
    std::scoped_lock lk(guard->mu);
    if (guard->alive.load(std::memory_order_acquire) && guard->bridge) {
      guard->bridge->requestRecompose();
      guard->bridge->onCuaStateChanged();
    }
  };
  auto notify_chat_plugin = [guard = alive_guard_, gen = chat_plugin_gen_]() {
    if (gen) gen->fetch_add(1, std::memory_order_acq_rel);
    std::scoped_lock lk(guard->mu);
    if (guard->alive.load(std::memory_order_acquire) && guard->bridge) guard->bridge->requestRecompose();
  };
  applyNotifyToAllServices(mgr_->services(), notify, user_term_inspector_, notify_cua, notify_chat_plugin);

  // 事件驱动的时间线首树自动展开（脱离渲染路径，严格检查 false→true 跃迁与窗口 > 768px 阈值）
  if (auto tl = mgr_->services().get<plugin::TimelineService>()) {
    auto guard = alive_guard_;
    auto weak_mgr = std::weak_ptr<plugin::PluginManager>(mgr_);
    tl->setFirstTreeNotify([guard, weak_mgr](std::string created_sid) {
      std::scoped_lock lk(guard->mu);
      if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
      guard->bridge->postUi([guard, weak_mgr, created_sid = std::move(created_sid)]() {
        auto m = weak_mgr.lock();
        if (!m || !m->isActive("timeline")) return;
        auto svc = m->services().get<plugin::TimelineService>();
        if (!svc || !svc->snapshot()->auto_open_sidebar) return;
        std::scoped_lock ulk(guard->mu);
        if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
        if (guard->bridge->activeSessionId() != created_sid) return;
        if (guard->bridge->windowWidth() <= 768.f) return;
        if (guard->bridge->isDockTabVisible(L"timeline")) return;
        resetTimelineSessionToActiveRoot(created_sid);
        guard->bridge->openDockTab(L"timeline", trW(guard->bridge->isEnglish(), L"时间线", L"Timeline"));
      });
    });
    tl->setSessionDisposedNotify([guard](std::string disposed_sid) {
      std::scoped_lock lk(guard->mu);
      if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
      guard->bridge->postUi([guard, disposed_sid = std::move(disposed_sid)]() {
        if (!guard->alive.load(std::memory_order_acquire)) return;
        disposeTimelineSessionUiState(disposed_sid);
      });
    });
  }
  ensureTimelineMinuteClock();
}

std::wstring UiPluginHost::approvalReasonForCall(std::string_view call_id) const {
  if (call_id.empty()) return {};
  std::scoped_lock lk(approval_reasons_mu_);
  auto it = approval_reasons_.find(std::string(call_id));
  return (it != approval_reasons_.end()) ? utf::utf8ToWide(it->second) : std::wstring{};
}

std::vector<PluginDockTabDescriptor> UiPluginHost::activeDockTabs() const {
  std::vector<PluginDockTabDescriptor> tabs;
  if (!mgr_) return tabs;
  if (mgr_->isActive("forge")) {
    tabs.push_back({L"forge", L"变更请求与工作树", L"Forge & Worktree",
                    L"管理代码评审与隔离工作树", L"Manage reviews and worktrees", DshIcon::GitFork});
  } else if (mgr_->isActive("worktree")) {
    tabs.push_back({L"worktree", L"工作树与 PR", L"Worktrees & PR",
                    L"隔离分支工作树与变更管理", L"Isolated branch worktrees", DshIcon::GitFork});
  }
  if (mgr_->isActive("timeline")) {
    tabs.push_back({L"timeline", L"时间线", L"Timeline",
                    L"任务树与定时报告", L"Task trees and scheduled reports", DshIcon::Timeline});
  }
  if (mgr_->isActive("session-inspector")) {
    tabs.push_back({L"inspector", L"会话数据诊断", L"Session log",
                    L"查看原始会话事件与投影", L"Inspect raw session events", DshIcon::BrowseDoc});
  }
  appendExternalDockTabs(tabs);
  return tabs;
}

bool UiPluginHost::renderDockTab(std::wstring_view tab_kind, const DshPalette& pal) {
  if (!mgr_) return false;
  const bool en = bridge_.isEnglish();

  if (tab_kind == L"forge") {
    auto svc = mgr_->services().get<plugin::ForgeService>();
    if (!svc) return false;
    el::ui::Key(fnv1a64("dock_tab:forge"), [&]() { renderForgeDockTab(bridge_, svc, pal); });
    return true;
  }

  if (tab_kind == L"worktree") {
    auto svc = mgr_->services().get<plugin::WorktreeService>();
    if (!svc) return false;
    el::ui::Key(fnv1a64("dock_tab:worktree"), [&]() {
      const auto snap = svc->snapshot();
      const std::string sid = bridge_.activeSessionId();
      auto new_wt_name = el::ui::UseState(std::wstring{});
      auto handleWtRes = [guard = alive_guard_](Result<plugin::WorktreeBindingInfo> r, bool is_exit) {
        std::scoped_lock lk(guard->mu);
        if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
        guard->bridge->postUi([guard, r = std::move(r), is_exit]() {
          std::scoped_lock ulk(guard->mu);
          if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
          if (!r) guard->bridge->showBanner(utf::utf8ToWide(r.error().message));
          else guard->bridge->onWorktreeRootChanged(is_exit ? r.value().repo_root : r.value().worktree_path);
        });
      };

      el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().fillMaxSize().background(pal.bg_sidebar), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().padding(14.f).gapSize(10.f), [&]() {
          renderSectionHeader(trW(en, L"Git 隔离工作树", L"Git Worktrees"));
          auto it = snap->by_session.find(sid);
          if (it != snap->by_session.end()) {
            const auto& cur = it->second;
            el::ui::Key(fnv1a64("wt:bound"), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(10.f).padding(12.f).gapSize(4.f), [&]() {
                emitTxt(std::wstring(trW(en, L"当前分支: ", L"Current branch: ")) + utf::utf8ToWide(cur.branch), el::Tk::kFontMono, el::Tk::kColorPrimary);
                emitTxt(utf::utf8ToWide(cur.worktree_path), el::Tk::kFontMono, el::Tk::kColorTextSecondary);
                if (!cur.pr_summary.empty()) emitTxt(L"PR: " + utf::utf8ToWide(cur.pr_summary));
                emitBtn(trW(en, L"退出工作树并回到主检出", L"Exit Worktree"),
                        [svc, sid, handleWtRes]() { svc->exitWorktreeAsync(sid, [handleWtRes](auto r) { handleWtRes(std::move(r), true); }); },
                        el::ui::ButtonType::Default, snap->busy);
              });
            });
          }

          el::ui::Key(fnv1a64("wt:create_row"), [&]() {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
              emitInput(new_wt_name.get(), trW(en, L"新建工作树分支名 (如 feat-plugin)", L"Branch slug (e.g. feat-plugin)"),
                        [new_wt_name](std::wstring v) mutable { new_wt_name.set(std::move(v)); }, el::Mod().growWeight(1.f));
              const std::string cur_ws = bridge_.activeWorkspaceUtf8();
              emitBtn(snap->busy ? trW(en, L"处理中…", L"Working…") : trW(en, L"进入", L"Enter"),
                      [svc, sid, cur_ws, new_wt_name, handleWtRes]() mutable {
                        const std::string slug = utf::wideToUtf8(new_wt_name.peek());
                        new_wt_name.set(L"");
                        svc->enterWorktreeAsync(sid, cur_ws, slug, {}, [handleWtRes](auto r) { handleWtRes(std::move(r), false); });
                      }, el::ui::ButtonType::Primary, snap->busy);
            });
          });

          if (!snap->recent_worktrees.empty()) {
            el::ui::Key(fnv1a64("wt:recent"), [&]() {
              el::ui::Column(el::Mod().fillMaxWidth().gapSize(6.f), [&]() {
                renderSectionHeader(trW(en, L"最近使用的工作树", L"Recent Worktrees"));
                for (const auto& wt : snap->recent_worktrees) {
                  el::ui::Key(fnv1a64("wt_row:" + wt.worktree_path), [&]() {
                    const bool is_cur = (it != snap->by_session.end() && it->second.worktree_path == wt.worktree_path);
                    el::ui::Row(el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 1.f).radius(8.f).padding(10.f, 8.f).gapSize(8.f).alignItems(el::Align::Center), [&]() {
                      el::ui::Column(el::Mod().growWeight(1.f).gapSize(2.f), [&]() {
                        emitTxt(L"⎇ " + utf::utf8ToWide(wt.branch), el::Tk::kFontMono, el::Tk::kColorPrimary);
                        emitTxt(utf::utf8ToWide(wt.worktree_path), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 0.f, 400, false, 1);
                      });
                      if (!is_cur) {
                        el::ui::Key(fnv1a64("wt_sw:" + wt.worktree_path), [&]() {
                          emitBtn(trW(en, L"切换", L"Switch"), [svc, sid, repo = wt.repo_root, slug = wt.name, handleWtRes]() {
                            svc->enterWorktreeAsync(sid, repo, slug, {}, [handleWtRes](auto r) { handleWtRes(std::move(r), false); });
                          }, el::ui::ButtonType::Default, snap->busy);
                        });
                      }
                    });
                  });
                }
              });
            });
          }
        });
      });
    });
    return true;
  }

  if (tab_kind == L"timeline") {
    auto svc = mgr_->services().get<plugin::TimelineService>();
    if (!svc) return false;
    el::ui::Key(fnv1a64("dock_tab:timeline"), [&]() {
      renderTimelineDockPanel(bridge_, svc, pal);
    });
    return true;
  }

  if (tab_kind == L"inspector") {
    auto svc = mgr_->services().get<plugin::SessionInspectorService>();
    if (!svc) return false;
    el::ui::Key(fnv1a64("dock_tab:inspector"), [&]() {
      const std::string& sid = bridge_.activeSessionId();
      const uint64_t gen = bridge_.chatViewGeneration();
      std::shared_ptr<const std::vector<plugin::InspectorEventRow>> rows_ptr;
      bool loading = false;
      bool need_fetch = false;
      {
        std::scoped_lock lk(inspector_mu_);
        if (inspector_req_sid_ != sid || inspector_req_gen_ != gen) {
          inspector_req_sid_ = sid;
          inspector_req_gen_ = gen;
          inspector_loading_ = !sid.empty();
          need_fetch = true;
        }
        rows_ptr = inspector_cache_rows_;
        loading = inspector_loading_;
      }
      if (need_fetch) {
        if (sid.empty()) {
          auto empty = std::make_shared<const std::vector<plugin::InspectorEventRow>>();
          std::scoped_lock lk(inspector_mu_);
          inspector_cache_rows_ = empty;
          inspector_loading_ = false;
          rows_ptr = empty;
        } else {
          auto guard = alive_guard_;
          bridge_.loadActiveSessionEventsAsync(
              [this, guard, svc](std::string loaded_sid, uint64_t loaded_gen, std::vector<compat::SessionEvent> evs) {
                if (!guard->alive.load(std::memory_order_acquire)) return;
                auto built = std::make_shared<const std::vector<plugin::InspectorEventRow>>(svc->inspectEvents(evs));
                std::scoped_lock glk(guard->mu);
                if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
                {
                  std::scoped_lock ilk(inspector_mu_);
                  if (inspector_req_sid_ == loaded_sid && inspector_req_gen_ == loaded_gen) {
                    inspector_cache_rows_ = std::move(built);
                    inspector_loading_ = false;
                  }
                }
                guard->bridge->postUi([guard]() {
                  std::scoped_lock ulk(guard->mu);
                  if (guard->alive.load(std::memory_order_acquire) && guard->bridge) {
                    guard->bridge->requestRecompose();
                  }
                });
              });
        }
      }

      static const std::vector<plugin::InspectorEventRow> kEmptyRows;
      const auto& rows = rows_ptr ? *rows_ptr : kEmptyRows;
      auto surface_only = el::ui::UseState(false);
      auto type_filter = el::ui::UseState(std::wstring{L"all"});
      auto search_q = el::ui::UseState(std::wstring{});
      auto selected_seq = el::ui::UseState<int64_t>(-1);

      std::vector<el::ui::SelectOption> type_opts = {{std::wstring(trW(en, L"全部类型", L"All types")), L"all"}};
      std::vector<std::string> seen_types;
      for (const auto& r : rows) {
        if (std::find(seen_types.begin(), seen_types.end(), r.type) == seen_types.end()) {
          seen_types.push_back(r.type);
          const std::wstring wt = utf::utf8ToWide(r.type);
          type_opts.push_back({wt, wt});
        }
      }

      const std::string q_u8 = utf::wideToUtf8(search_q.get()), tf_u8 = utf::wideToUtf8(type_filter.get());
      std::vector<const plugin::InspectorEventRow*> filtered;
      filtered.reserve(rows.size());
      const plugin::InspectorEventRow* sel_row = nullptr;
      for (const auto& r : rows) {
        if ((surface_only.get() && !r.on_active_surface) || (tf_u8 != "all" && !tf_u8.empty() && r.type != tf_u8)) continue;
        if (!q_u8.empty() && !containsCaseInsensitive(r.type, q_u8) && !containsCaseInsensitive(r.summary, q_u8) &&
            !containsCaseInsensitive(r.raw_json, q_u8)) {
          continue;
        }
        filtered.push_back(&r);
        if (static_cast<int64_t>(r.seq) == selected_seq.get()) sel_row = &r;
      }

      el::ui::Column(el::Mod().fillMaxSize().background(pal.bg_sidebar), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth().padding(12.f, 10.f, 12.f, 8.f).gapSize(6.f), [&]() {
          const std::wstring hdr = loading
              ? std::wstring(trW(en, L"会话数据诊断 (加载中…)", L"Session log (Loading…)"))
              : (std::wstring(trW(en, L"会话数据诊断", L"Session log")) + L" (" +
                 std::to_wstring(filtered.size()) + L"/" + std::to_wstring(rows.size()) + L")");
          renderSectionHeader(hdr);
          el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Center), [&]() {
            emitBtn(surface_only.get() ? trW(en, L"仅当前 Surface", L"Active Surface") : trW(en, L"全部事件", L"All Events"),
                    [surface_only]() mutable { surface_only.set(!surface_only.peek()); },
                    surface_only.get() ? el::ui::ButtonType::Primary : el::ui::ButtonType::Default);
            el::ui::Key(fnv1a64("inspector:type_select"), [&]() {
              emitSelect(&type_opts, type_filter.get(),
                         [type_filter](std::wstring v) mutable { type_filter.set(std::move(v)); },
                         false, el::Mod().growWeight(1.f));
            });
          });
          el::ui::Key(fnv1a64("inspector:search"), [&]() {
            emitInput(search_q.get(), trW(en, L"搜索事件类型、摘要或 JSON 字段…", L"Search event type, summary, or JSON…"),
                      [search_q](std::wstring v) mutable { search_q.set(std::move(v)); }, el::Mod().fillMaxWidth());
          });
        });

        el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().growWeight(1.f).fillMaxWidth(), [&]() {
          el::ui::Column(el::Mod().fillMaxWidth().padding(12.f, 2.f, 12.f, 10.f).gapSize(5.f), [&]() {
            for (const auto* rp : filtered) {
              const auto& r = *rp;
              const bool is_sel = (static_cast<int64_t>(r.seq) == selected_seq.get());
              el::ui::Key(r.seq, [&]() {
                el::ui::Column(
                    el::Mod().fillMaxWidth().background(is_sel ? pal.accent_soft : pal.bg_surface).border(is_sel ? pal.accent : pal.border_hairline, 1.f).radius(8.f).padding(10.f, 6.f).gapSize(2.f).cursorShape(el::CursorShape::Hand),
                    onTap([selected_seq, seq = static_cast<int64_t>(r.seq)]() mutable { selected_seq.set(selected_seq.peek() == seq ? -1 : seq); }),
                    [&]() {
                      std::wstring tag = L"#" + std::to_wstring(r.seq) + L"  " + utf::utf8ToWide(r.type);
                      if (r.turn > 0) tag += L"  T" + std::to_wstring(r.turn) + L":S" + std::to_wstring(r.step);
                      if (r.on_active_surface) tag += L"  [Surface]";
                      emitTxt(tag, el::Tk::kFontMono, r.on_active_surface ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary, 11.5f);
                      emitTxt(utf::utf8ToWide(r.summary), el::Tk::kFontMono, el::Tk::kColorTextSecondary, 11.5f, 400, false, 2);
                    });
              });
            }
          });
        });

        if (sel_row != nullptr) {
          el::ui::Key(fnv1a64("inspector:detail_pane"), [&]() {
            auto tree_mode = el::ui::UseState(true);
            auto tree_st = el::ui::UseState(std::make_shared<InspectorJsonTreeState>());
            auto tree_rev = el::ui::UseState<uint64_t>(0u);
            (void)tree_rev.get();
            auto jst = tree_st.peek();
            if (jst->parsed_seq != static_cast<int64_t>(sel_row->seq) || jst->parsed_raw != sel_row->raw_json) {
              jst->parsed_seq = static_cast<int64_t>(sel_row->seq);
              jst->parsed_raw = sel_row->raw_json;
              jst->doc = nlohmann::json::parse(sel_row->raw_json, nullptr, false);
              jst->valid = !jst->doc.is_discarded();
              jst->toggled_paths.clear();
            }
            const bool show_tree = tree_mode.get() && jst->valid;
            auto bump_tree = [tree_rev]() mutable { tree_rev.set(tree_rev.peek() + 1u); };

            el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
              el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_card));
              el::ui::Column(el::Mod().fillMaxWidth().fixedHeight(250.f).background(pal.bg_surface), [&]() {
                el::ui::Row(el::Mod().fillMaxWidth().padding(12.f, 6.f).gapSize(6.f).alignItems(el::Align::Center).background(pal.bg_subtle), [&]() {
                  emitTxt(L"#" + std::to_wstring(sel_row->seq) + L" · " + utf::utf8ToWide(sel_row->type),
                          el::Tk::kFontMono, el::Tk::kColorPrimary, 12.f, 600, false, 1, el::Mod().growWeight(1.f));
                  if (jst->valid) {
                    el::ui::Key(fnv1a64("inspector:tree_toggle"), [&]() {
                      emitBtn(show_tree ? trW(en, L"原始文本", L"Raw") : trW(en, L"JSON 树", L"Tree"),
                              [tree_mode]() mutable { tree_mode.set(!tree_mode.peek()); });
                    });
                  }
                  emitBtn(trW(en, L"复制 JSON", L"Copy JSON"), [raw = sel_row->raw_json]() { el::platform().setClipboardText(utf::utf8ToWide(raw)); });
                  emitBtn(trW(en, L"收起", L"Close"), [selected_seq]() mutable { selected_seq.set(-1); }, el::ui::ButtonType::Text);
                });
                el::ui::Scroll(el::ui::ScrollProps{}, el::Mod().growWeight(1.f).fillMaxWidth(), [&]() {
                  el::ui::Column(el::Mod().fillMaxWidth().padding(12.f, 8.f), [&]() {
                    if (show_tree) {
                      int budget = 600;
                      renderJsonTreeNode(jst->doc, {}, "$", 0, jst, bump_tree, budget);
                      if (budget <= 0) {
                        emitTxt(trW(en, L"… 节点过多，请切换「原始文本」查看完整内容", L"… Too many nodes, switch to Raw for full JSON"),
                                el::Tk::kFontBase, el::Tk::kColorTextPlaceholder, 11.f);
                      }
                    } else {
                      emitTxt(utf::utf8ToWide(sel_row->raw_json), el::Tk::kFontMono, el::Tk::kColorTextPrimary, 11.5f, 400, true);
                    }
                  });
                });
              });
            });
          });
        }
      });
    });
    return true;
  }
  return renderExternalDockTab(tab_kind, pal);
}

bool UiPluginHost::ensureCotHydratedAsync(const std::string& sid, uint64_t /*gen*/) {
  auto svc = mgr_ ? mgr_->services().get<plugin::CotTranslationService>() : nullptr;
  if (!svc) {
    cot_svc_ = nullptr;
    return false;
  }
  if (cot_svc_ != svc.get()) {
    cot_svc_ = svc.get();
    cot_requested_sid_.clear();
    cot_ready_sid_.clear();
  }
  // 每个会话仅在首次打开或切换会话时从磁盘回放一次历史翻译记录，后续实时事件由 EventBus 直接投递
  if (sid.empty()) return true;
  if (cot_ready_sid_ == sid) {
    cot_requested_sid_ = sid;
    return true;
  }
  if (cot_requested_sid_ == sid) return false;
  cot_requested_sid_ = sid;
  auto guard = alive_guard_;
  bridge_.loadActiveSessionEventsAsync(
      [this, guard, svc](std::string loaded_sid, uint64_t /*loaded_gen*/, std::vector<compat::SessionEvent> evs) {
        if (!guard->alive.load(std::memory_order_acquire) || loaded_sid.empty()) return;
        svc->hydrateSessionEvents(loaded_sid, evs);
        std::scoped_lock lk(guard->mu);
        if (guard->alive.load(std::memory_order_acquire) && guard->bridge) {
          guard->bridge->postUi([this, guard, loaded_sid = std::move(loaded_sid)]() {
            std::scoped_lock ulk(guard->mu);
            if (!guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
            if (cot_requested_sid_ == loaded_sid) {
              cot_ready_sid_ = loaded_sid;
              if (chat_plugin_gen_) {
                chat_plugin_gen_->fetch_add(1, std::memory_order_acq_rel);
              }
            }
            guard->bridge->requestRecompose();
          });
        }
      });
  return false;
}

void UiPluginHost::renderSchemaConfigForm(const plugin::PluginRuntimeInfo& info, const DshPalette& pal) {
  if (info.manifest.config_schema.empty()) return;
  const bool en = bridge_.isEnglish();

  el::ui::Column(el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_card, 1.f).radius(12.f), [&]() {
    const size_t total = info.manifest.config_schema.size();
    for (size_t idx = 0; idx < total; ++idx) {
      const auto& field = info.manifest.config_schema[idx];
      const std::wstring title = translateUtf8Pair(field.title_zh, field.title_en);
      const std::wstring desc = translateUtf8Pair(field.desc_zh, field.desc_en);
      const nlohmann::json cur_val = info.current_config.contains(field.key) ? info.current_config[field.key] : field.default_value;

      el::ui::Key(fnv1a64("host_sf:" + info.manifest.id + ":" + field.key), [&]() {
        el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
          el::ui::Row(el::Mod().fillMaxWidth().padding(16.f, 13.f).gapSize(16.f).alignItems(el::Align::Center), [&]() {
            el::ui::Column(el::Mod().growWeight(1.f).gapSize(3.f), [&]() {
              emitTxt(title, el::Tk::kFontBase, el::Tk::kColorTextPrimary, 13.5f, 500);
              if (!desc.empty()) emitTxt(desc, el::Tk::kFontBase, el::Tk::kColorTextSecondary, 12.f);
            });

            if (field.kind == plugin::ConfigFieldKind::Bool) {
              el::ui::SwitchProps sw;
              sw.checked = cur_val.is_boolean() ? cur_val.get<bool>() : false;
              sw.onChange = [alive = std::weak_ptr<AliveGuard>(alive_guard_), pid = info.manifest.id, key = field.key](bool next_v) {
                if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) g->bridge->savePluginConfig(pid, {{key, next_v}});
              };
              el::ui::Switch(sw);
            } else if (field.kind == plugin::ConfigFieldKind::Select && !field.options.empty()) {
              std::vector<el::ui::SelectOption> opts;
              opts.reserve(field.options.size());
              for (const auto& [ov, ol] : field.options) {
                std::string en_label = ol;
                for (const auto& [ev, el_lbl] : field.options_en) {
                  if (ev == ov) { en_label = el_lbl; break; }
                }
                opts.push_back({translateUtf8Pair(ol, en_label), utf::utf8ToWide(ov)});
              }
              emitSelect(&opts, utf::utf8ToWide(cur_val.is_string() ? cur_val.get<std::string>() : std::string{}),
                         [alive = std::weak_ptr<AliveGuard>(alive_guard_), pid = info.manifest.id, key = field.key](std::wstring v) {
                           if (auto g = alive.lock(); g && g->alive.load(std::memory_order_acquire) && g->bridge) g->bridge->savePluginConfig(pid, {{key, utf::wideToUtf8(v)}});
                         }, false, el::Mod().fixedWidth(220.f));
            } else {
              std::wstring init_str;
              if (cur_val.is_string()) init_str = utf::utf8ToWide(cur_val.get<std::string>());
              else if (cur_val.is_number_integer()) init_str = std::to_wstring(cur_val.get<int64_t>());
              else if (cur_val.is_array()) {
                std::string joined;
                for (const auto& elem : cur_val) if (elem.is_string()) joined += (joined.empty() ? "" : ", ") + elem.get<std::string>();
                init_str = utf::utf8ToWide(joined);
              }
              auto last_committed = el::ui::UseState(init_str), draft = el::ui::UseState(init_str);
              if (init_str != last_committed.peek()) { last_committed.mutate() = init_str; draft.mutate() = init_str; }

              el::ui::Row(el::Mod().gapSize(6.f).alignItems(el::Align::Center), [&]() {
                if (field.kind == plugin::ConfigFieldKind::SecretRef && !draft.get().empty()) {
                  const bool ok_ref = bridge_.hasCredentialRef(utf::wideToUtf8(draft.get()));
                  el::ui::Key(fnv1a64("host_sf_sec"), [&]() {
                    el::ui::Box(el::Mod().background(ok_ref ? pal.bg_module_platform : pal.bg_hover).radius(4.f).padding(6.f, 2.f), [&]() {
                      emitTxt(ok_ref ? trW(en, L"✓ 已就绪", L"✓ Ready") : trW(en, L"未配置", L"Unset"),
                              el::Tk::kFontBase, ok_ref ? el::Tk::kColorPrimary : el::Tk::kColorTextSecondary, 11.5f);
                    });
                  });
                }
                emitInput(draft.get(), {}, [draft](std::wstring v) mutable { draft.set(std::move(v)); },
                          el::Mod().fixedWidth(field.kind == plugin::ConfigFieldKind::Int ? 96.f : 220.f));
                emitBtn(trW(en, L"应用", L"Apply"), [alive = std::weak_ptr<AliveGuard>(alive_guard_), pid = info.manifest.id, key = field.key, kind = field.kind, min_v = field.min_int, max_v = field.max_int, draft]() mutable {
                  auto guard = alive.lock();
                  if (!guard || !guard->alive.load(std::memory_order_acquire) || !guard->bridge) return;
                  const std::string utf8_v = utf::wideToUtf8(draft.peek());
                  if (kind == plugin::ConfigFieldKind::Int) {
                    int64_t parsed = std::atoll(utf8_v.c_str());
                    if (max_v > min_v) parsed = std::clamp(parsed, min_v, max_v);
                    draft.set(std::to_wstring(parsed));
                    guard->bridge->savePluginConfig(pid, {{key, parsed}});
                  } else if (kind == plugin::ConfigFieldKind::StringList) {
                    nlohmann::json arr = nlohmann::json::array();
                    for (std::stringstream ss(utf8_v);;) {
                      std::string tok;
                      if (!std::getline(ss, tok, ',')) break;
                      while (!tok.empty() && tok.front() == ' ') tok.erase(tok.begin());
                      while (!tok.empty() && tok.back() == ' ') tok.pop_back();
                      if (!tok.empty()) arr.push_back(tok);
                    }
                    guard->bridge->savePluginConfig(pid, {{key, std::move(arr)}});
                  } else {
                    guard->bridge->savePluginConfig(pid, {{key, utf8_v}});
                  }
                });
              });
            }
          });
          if (idx + 1 < total) el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(1.f).background(pal.border_hairline));
        });
      });
    }
  });
}

}  // namespace dsh::ui
