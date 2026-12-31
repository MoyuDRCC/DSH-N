#include "ui/state/connectors_controller.h"

#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/session_store.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "plugin/services/action_cards_service.h"
#include "ui/state/app_controller.h"
#include "ui/widgets/localized_text.h"

#include <chrono>
#include <utility>

namespace dsh::ui {

namespace {

constexpr size_t kMaxInstallDetailLines = 200;

std::string makeCardFlightKey(std::string_view sid, std::string_view cid) {
  return std::string(sid) + '\x1f' + std::string(cid);
}

std::string resolveConnectorId(const std::shared_ptr<AppController>& ctrl, std::string raw) {
  std::string resolved = plugin::resolveOfficialPluginSpec(raw, &ctrl->pluginManager());
  return resolved.empty() ? std::move(raw) : std::move(resolved);
}

std::wstring connectorDisplayName(const std::shared_ptr<AppController>& ctrl, std::string_view id) {
  if (auto info = ctrl->pluginManager().getPluginInfo(id)) {
    std::wstring n = translateUtf8Pair(info->manifest.name_zh, info->manifest.name_en);
    if (!n.empty()) return n;
  }
  if (const auto* spec = plugin::findOfficialConnectorById(id)) {
    std::wstring n = translateUtf8Pair(spec->title_zh, spec->title_en);
    if (!n.empty()) return n;
  }
  return utf::utf8ToWide(id);
}

bool isPendingStage(ConnectorInstallStage st) noexcept {
  return st == ConnectorInstallStage::Starting || st == ConnectorInstallStage::Running ||
         st == ConnectorInstallStage::Applying || st == ConnectorInstallStage::Cancelling;
}

Error makeNoConnectorsServiceErr() {
  return Error::make(ErrorDomain::Internal, "NO_CONNECTORS_SERVICE", "ConnectorsService is unavailable");
}

void showConnectorToast(const std::shared_ptr<AppController>& ctrl, const std::wstring& msg, ToastTone tone) {
  if (!msg.empty()) ctrl->showSidebarToast(msg, tone, {}, false, AppController::computeToastHoldMs(msg.size()));
}

nlohmann::json filterCardWireData(const nlohmann::json& raw) {
  nlohmann::json out = nlohmann::json::object();
  if (!raw.is_object()) return out;
  for (const char* k : {"application", "errorCode", "pendingBuilds"}) {
    if (raw.contains(k) && !raw[k].is_null()) out[k] = raw[k];
  }
  return out;
}

std::pair<std::string, nlohmann::json> runOfficialCardInstallSync(plugin::PluginManager* pm,
                                                                  const std::string& resolved_id,
                                                                  const std::stop_token& stop_tok) {
  // ① 若「连接器」标签页插件未启用，先尝试自动启用（失败仅记录不阻断）
  if (!pm->isActive("connectors")) {
    if (auto r = pm->setPluginEnabled("connectors", true); !r) {
      DSH_LOG_WARN("connectors", "Auto-enable connectors tab failed before card install: " + r.error().message);
    }
  }
  // ② 检查并执行官方连接器安装与启用
  std::string phase = "failed";
  nlohmann::json wire_data = nlohmann::json::object();
  const auto info = pm->getPluginInfo(resolved_id);
  if (!info.has_value()) {
    wire_data["errorCode"] = "unavailable";
  } else if (info->installed && pm->isActive(resolved_id)) {
    phase = "already-enabled";
  } else {
    bool install_ok = info->installed;
    if (!install_ok) {
      auto ins = pm->installOfficialConnector(resolved_id, {}, stop_tok);
      if (ins) install_ok = true;
      else if (ins.error().domain != ErrorDomain::Cancelled && !ins.error().code.empty()) {
        wire_data["errorCode"] = ins.error().code;
      }
    }
    if (install_ok && !stop_tok.stop_requested()) {
      auto en = pm->setPluginEnabled(resolved_id, true);
      if (en && pm->isActive(resolved_id)) phase = "enabled";
      else if (!en && !en.error().code.empty()) wire_data["errorCode"] = en.error().code;
    }
  }
  return {std::move(phase), std::move(wire_data)};
}

}  // namespace

ConnectorsController::ConnectorsController(std::weak_ptr<AppController> app) : app_(std::move(app)) {}
void ConnectorsController::setPersistPluginStatesCallback(PersistPluginStatesFn fn) { persist_plugin_states_fn_ = std::move(fn); }

ConnectorsController::FileStamp ConnectorsController::readFileStamp(const std::filesystem::path& path) {
  FileStamp stamp;
  std::error_code ec;
  if (path.empty() || !std::filesystem::exists(path, ec) || ec) return stamp;
  stamp.exists = true;
  if (const auto sz = std::filesystem::file_size(path, ec); !ec) stamp.file_size = sz;
  ec.clear();
  if (const auto ft = std::filesystem::last_write_time(path, ec); !ec) {
    stamp.mtime_ms = std::chrono::duration_cast<std::chrono::milliseconds>(ft.time_since_epoch()).count();
  }
  return stamp;
}

bool ConnectorsController::persistUnconfirmedCardDecisionSync(const std::shared_ptr<compat::SessionStore>& store,
                                                              const InFlightCardRecord& rec) {
  if (!store || rec.log_path.empty() || rec.card_id.empty()) return false;
  auto wh = store->openForWrite(rec.log_path);
  if (!wh) return false;
  compat::SessionEvent ev;
  ev.type = "action-cards/decision";
  ev.seq = wh.value().nextSeq();
  ev.time_ms = nowEpochMs();
  ev.data = {{"cardId", rec.card_id}, {"action", rec.action}, {"phase", "unconfirmed"}};
  auto ar = wh.value().appendEvents({std::move(ev)});
  wh.value().close();
  return ar.ok();
}

void ConnectorsController::notifyUi() const {
  if (alive_.load(std::memory_order_acquire)) {
    if (auto ctrl = app_.lock()) ctrl->requestRecompose();
  }
}

void ConnectorsController::postUiSafe(
    std::function<void(const std::shared_ptr<ConnectorsController>&, const std::shared_ptr<AppController>&)> fn) {
  if (!alive_.load(std::memory_order_acquire) || !fn) return;
  auto ctrl = app_.lock();
  if (!ctrl) return;
  static_cast<IUiHostBridge&>(*ctrl).postUi([weak_self = weak_from_this(), weak_app = app_, cb = std::move(fn)]() mutable {
    auto s = weak_self.lock();
    auto a = weak_app.lock();
    if (s && a && s->alive_.load(std::memory_order_acquire)) cb(s, a);
  });
}

void ConnectorsController::persistPluginStatesUi(const std::shared_ptr<AppController>& ctrl) const {
  if (persist_plugin_states_fn_) persist_plugin_states_fn_();
  else if (ctrl) ctrl->requestRecompose();
}

void ConnectorsController::postConnectorIo(std::function<void()> task) const {
  if (!task || !alive_.load(std::memory_order_acquire)) return;
  if (auto ctrl = app_.lock()) {
    if (ThreadPool* pool = ctrl->pluginManager().connectorIoPool()) pool->post(std::move(task));
  }
}

// 统一后台 I/O -> 主线程回调包装（单点强守卫 weak_ptr + alive_）
template <typename IoFn, typename UiFn>
void ConnectorsController::postIoThenUi(IoFn io_work, UiFn on_ui) {
  postConnectorIo([weak_self = weak_from_this(), work = std::move(io_work), ui = std::move(on_ui)]() mutable {
    auto res = work();
    if (auto self = weak_self.lock(); self && self->alive_.load(std::memory_order_acquire)) {
      self->postUiSafe([res = std::move(res), ui = std::move(ui)](
                           const auto& s, const auto& a) mutable { ui(s, a, std::move(res)); });
    }
  });
}

bool ConnectorsController::tryBeginOfficialConnectorOp(std::string& id_io, plugin::PluginManager*& out_pm) {
  auto ctrl = app_.lock();
  if (!ctrl || !alive_.load(std::memory_order_acquire) || id_io.empty()) return false;
  id_io = resolveConnectorId(ctrl, std::move(id_io));
  if (id_io.empty() || !busy_connectors_.insert(id_io).second) return false;
  out_pm = &ctrl->pluginManager();
  return true;
}

void ConnectorsController::resetInstallWizardState() noexcept {
  install_wizard_open_ = false;
  install_stage_ = ConnectorInstallStage::Idle;
  install_target_id_.clear();
  install_detail_lines_.clear();
  install_error_.clear();
  install_was_cancelled_ = false;
  install_details_open_ = false;
  install_enabling_ = false;
}

template <typename Svc>
std::shared_ptr<Svc> ConnectorsController::service() const {
  auto ctrl = app_.lock();
  return ctrl ? ctrl->pluginManager().services().get<Svc>() : nullptr;
}

template <typename WorkFn, typename CbFn>
void ConnectorsController::runConnectorsCallAsync(WorkFn work, CbFn on_done) {
  auto cs = service<plugin::ConnectorsService>();
  if (!cs || !alive_.load(std::memory_order_acquire)) {
    if (on_done) on_done(makeNoConnectorsServiceErr());
    return;
  }
  postIoThenUi([cs, work = std::move(work)]() mutable { return work(cs); },
               [cb = std::move(on_done)](const auto&, const auto&, auto res) mutable {
                 if (cb) cb(std::move(res));
               });
}

void ConnectorsController::bindServices() {
  if (!alive_.load(std::memory_order_acquire)) return;
  auto ctrl = app_.lock();
  if (!ctrl) return;

  std::weak_ptr<ConnectorsController> weak_self = weak_from_this();
  auto ui_notify = [weak_self]() {
    if (auto s = weak_self.lock()) {
      s->postUiSafe([](const auto&, const std::shared_ptr<AppController>& a) { a->requestRecompose(); });
    }
  };
  if (auto acct = service<plugin::ConnectorAccountService>()) {
    // 账号进入 Connected / Unavailable 时在控制器层主动收敛激活引导目标，不依赖插件页挂载副作用
    acct->setUiNotify([weak_self]() {
      if (auto s = weak_self.lock()) {
        s->postUiSafe([](const std::shared_ptr<ConnectorsController>& self,
                         const std::shared_ptr<AppController>& a) {
          if (!self->activation_target_plugin_id_.empty()) {
            if (const auto entry = self->findAccountForPlugin(self->activation_target_plugin_id_);
                entry.has_value() &&
                (entry->display.phase == plugin::ConnectorAccountPhase::Connected ||
                 entry->display.phase == plugin::ConnectorAccountPhase::Unavailable)) {
              self->activation_target_plugin_id_.clear();
            }
          }
          a->requestRecompose();
        });
      }
    });
    acct->setToastCallback([weak_self](bool success, plugin::LocalizedText text) {
      if (auto s = weak_self.lock()) {
        s->postUiSafe([success, text = std::move(text)](const auto&, const std::shared_ptr<AppController>& a) {
          showConnectorToast(a, resolveLocalizedText(text), success ? ToastTone::Success : ToastTone::Warning);
        });
      }
    });
  }
  if (auto mcp = service<plugin::McpManagerService>()) mcp->setUiNotify(ui_notify);
  if (auto cs = service<plugin::ConnectorsService>()) cs->setUiNotify(ui_notify);

  // 缓存双层 cordis.patch.yml 初始签名，供外部热重载轻量轮询比对
  if (auto cfg_store = ctrl->pluginManager().hostServices().config_store) {
    std::scoped_lock lk(patch_stamp_mu_);
    last_home_patch_stamp_ = readFileStamp(cfg_store->homeCordisPatchPath());
    last_desktop_patch_stamp_ = readFileStamp(cfg_store->cordisPatchPath());
    patch_stamps_initialized_ = true;
  }
}

void ConnectorsController::syncLanguage(bool english) {
  (void)english;
}

void ConnectorsController::shutdown() {
  if (!alive_.exchange(false, std::memory_order_acq_rel)) return;

  // 1) 解绑全部服务回调并取消纯内存卡片 in_flight_
  std::shared_ptr<compat::SessionStore> session_store;
  if (auto ctrl = app_.lock()) {
    auto& svcs = ctrl->pluginManager().services();
    if (auto acct = svcs.get<plugin::ConnectorAccountService>()) {
      acct->setUiNotify(nullptr);
      acct->setToastCallback(nullptr);
    }
    if (auto mcp = svcs.get<plugin::McpManagerService>()) mcp->setUiNotify(nullptr);
    if (auto cs = svcs.get<plugin::ConnectorsService>()) cs->setUiNotify(nullptr);
    if (auto ac = svcs.get<plugin::ActionCardsService>()) ac->cancelAllInFlight();
    session_store = ctrl->pluginManager().hostServices().session_store;
  }

  // 2) 中止在途安装向导与全部自定义 MCP 探活
  install_stop_source_.request_stop();
  for (auto& [_, src] : probe_stops_) src.request_stop();
  probe_stops_.clear();

  // 3) 中止所有在途对话推荐卡片并同步落盘 phase="unconfirmed" 供重启重入对账
  std::vector<std::shared_ptr<InFlightCardRecord>> pending_cards;
  {
    std::scoped_lock lk(in_flight_cards_mu_);
    for (auto& [_, rec] : in_flight_cards_) {
      if (rec && !rec->settled) { rec->settled = true; pending_cards.push_back(rec); }
    }
    in_flight_cards_.clear();
  }
  for (const auto& rec : pending_cards) {
    if (rec->stop) rec->stop->request_stop();
    (void)persistUnconfirmedCardDecisionSync(session_store, *rec);
  }
}

void ConnectorsController::checkExternalPatchReload() {
  if (!alive_.load(std::memory_order_acquire)) return;
  if (patch_reload_in_flight_.exchange(true, std::memory_order_acq_rel)) return;
  auto ctrl = app_.lock();
  auto cfg_store = ctrl ? ctrl->pluginManager().hostServices().config_store : nullptr;
  auto cs = service<plugin::ConnectorsService>();
  if (!cfg_store || !cs) { patch_reload_in_flight_.store(false, std::memory_order_release); return; }

  postConnectorIo([weak_self = weak_from_this(), cfg_store, cs]() {
    auto self = weak_self.lock();
    if (!self) return;
    struct ResetGuard {
      std::atomic<bool>& flag;
      ~ResetGuard() { flag.store(false, std::memory_order_release); }
    } guard{self->patch_reload_in_flight_};
    if (!self->alive_.load(std::memory_order_acquire)) return;
    const FileStamp cur_home = readFileStamp(cfg_store->homeCordisPatchPath());
    const FileStamp cur_desktop = readFileStamp(cfg_store->cordisPatchPath());
    bool modified = false;
    {
      std::scoped_lock lk(self->patch_stamp_mu_);
      modified = !self->patch_stamps_initialized_ || cur_home != self->last_home_patch_stamp_ ||
                 cur_desktop != self->last_desktop_patch_stamp_;
      if (modified) {
        self->last_home_patch_stamp_ = cur_home;
        self->last_desktop_patch_stamp_ = cur_desktop;
        self->patch_stamps_initialized_ = true;
      }
    }
    // 仅双文件签名变化后加载快照，且 revision 不同才触发对账
    if (modified) {
      if (auto snap = cfg_store->loadMcpPatchSnapshot();
          snap && snap.value().revision != cs->cachedSnapshot().revision) {
        cs->onExternalPatchReloaded(snap.value());
      }
    }
  });
}

// ---- 官方连接器安装向导（四阶段即时安装） ----

bool ConnectorsController::isInstallPending() const noexcept { return isPendingStage(install_stage_); }

bool ConnectorsController::isOfficialConnectorBusy(std::string_view id) const {
  if (id.empty()) return false;
  return busy_connectors_.contains(std::string(id)) ||
         (isPendingStage(install_stage_) && install_target_id_ == id);
}

void ConnectorsController::setInstallDetailsOpen(bool open) {
  if (install_details_open_ != open) { install_details_open_ = open; notifyUi(); }
}

void ConnectorsController::startOfficialConnectorInstall(std::string connector_id) {
  auto ctrl = app_.lock();
  if (!ctrl || !alive_.load(std::memory_order_acquire)) return;
  const std::string resolved = resolveConnectorId(ctrl, std::move(connector_id));
  if (resolved.empty()) return;

  // 若已有在途安装任务，按单任务语义直接重新展示当前进度弹窗
  if (isPendingStage(install_stage_)) { install_wizard_open_ = true; notifyUi(); return; }

  const bool keep_details = install_details_open_;
  resetInstallWizardState();
  install_details_open_ = keep_details;
  install_wizard_open_ = true;
  install_target_id_ = resolved;
  install_stage_ = ConnectorInstallStage::Starting;
  install_stop_source_ = std::stop_source{};
  const uint64_t gen = ++install_gen_;
  notifyUi();

  auto* pm = &ctrl->pluginManager();
  postIoThenUi(
      [weak_self = weak_from_this(), pm, resolved, gen, stop_tok = install_stop_source_.get_token()]() {
        auto progress_cb = [weak_self, gen](std::string_view stage, std::string_view detail) {
          if (auto self = weak_self.lock(); self && self->alive_.load(std::memory_order_acquire)) {
            self->postUiSafe([gen, stage_s = std::string(stage), detail_s = std::string(detail)](
                                 const auto& s, const auto&) {
              if (s->install_gen_ != gen) return;
              if (s->install_stage_ != ConnectorInstallStage::Cancelling) {
                if (stage_s == "apply" || stage_s == "applying") s->install_stage_ = ConnectorInstallStage::Applying;
                else if (stage_s == "download" || stage_s == "extract" || stage_s == "running" || stage_s == "done") {
                  s->install_stage_ = ConnectorInstallStage::Running;
                }
              }
              if (!detail_s.empty()) {
                if (s->install_detail_lines_.size() >= kMaxInstallDetailLines) {
                  s->install_detail_lines_.erase(s->install_detail_lines_.begin());
                }
                s->install_detail_lines_.push_back(detail_s);
              }
            });
          }
        };
        return pm->installOfficialConnector(resolved, progress_cb, stop_tok);
      },
      [gen](const auto& s, const auto& a, Result<void> res) {
        if (s->install_gen_ != gen) return;
        if (res) {
          s->install_stage_ = ConnectorInstallStage::Done;
          s->install_error_.clear();
          s->install_was_cancelled_ = false;
          s->persistPluginStatesUi(a);
        } else if (res.error().domain == ErrorDomain::Cancelled ||
                   s->install_stage_ == ConnectorInstallStage::Cancelling) {
          s->install_was_cancelled_ = true;
          s->install_stage_ = ConnectorInstallStage::Confirmed;
          s->install_error_.clear();
        } else {
          s->install_stage_ = ConnectorInstallStage::Failed;
          s->install_error_ = res.error().message;
        }
      });
}

void ConnectorsController::retryOfficialConnectorInstall() {
  if (install_target_id_.empty() || isPendingStage(install_stage_)) return;
  const std::string target = install_target_id_;
  install_stage_ = ConnectorInstallStage::Idle;
  startOfficialConnectorInstall(target);
}

void ConnectorsController::cancelOfficialConnectorInstall() {
  if (install_stage_ == ConnectorInstallStage::Starting ||
      install_stage_ == ConnectorInstallStage::Running ||
      install_stage_ == ConnectorInstallStage::Applying) {
    install_stage_ = ConnectorInstallStage::Cancelling;
    install_stop_source_.request_stop();
    notifyUi();
  } else if (install_stage_ == ConnectorInstallStage::Confirmed ||
             install_stage_ == ConnectorInstallStage::Failed) {
    closeInstallWizard();
  }
}

void ConnectorsController::enableAfterInstall(std::string connector_id) {
  const std::string target = connector_id.empty() ? install_target_id_ : std::move(connector_id);
  if (target.empty() || install_enabling_) return;
  install_enabling_ = true;
  notifyUi();
  std::weak_ptr<ConnectorsController> weak_self = weak_from_this();
  setOfficialConnectorEnabledAsync(target, true, /*trigger_activation=*/true, [weak_self](bool ok) {
    auto s = weak_self.lock();
    if (!s || !s->alive_.load(std::memory_order_acquire)) return;
    if (ok) s->resetInstallWizardState();
    else s->install_enabling_ = false;
    s->notifyUi();
  });
}

void ConnectorsController::reopenInstallWizard() {
  if (install_stage_ != ConnectorInstallStage::Idle) { install_wizard_open_ = true; notifyUi(); }
}
void ConnectorsController::closeInstallWizard() {
  if (isPendingStage(install_stage_)) install_wizard_open_ = false;
  else resetInstallWizardState();
  notifyUi();
}

// ---- 激活引导与官方连接器异步启停/卸载 ----

bool ConnectorsController::isActivationModalVisible() const {
  if (activation_target_plugin_id_.empty() || install_wizard_open_) return false;
  const auto entry = findAccountForPlugin(activation_target_plugin_id_);
  return entry.has_value() && entry->display.phase == plugin::ConnectorAccountPhase::Disconnected;
}

void ConnectorsController::triggerActivationPrompt(std::string plugin_id) {
  auto ctrl = app_.lock();
  if (!ctrl || plugin_id.empty() || ctrl->activePage() != MainPage::Plugins) return;
  std::string resolved = resolveConnectorId(ctrl, std::move(plugin_id));
  const auto info = ctrl->pluginManager().getPluginInfo(resolved);
  if (!info.has_value() || !info->installed || !info->enabled_intent) return;
  activation_target_plugin_id_ = std::move(resolved);
  refreshAllIdleAccounts();
  notifyUi();
}
void ConnectorsController::clearActivationPrompt() {
  if (!activation_target_plugin_id_.empty()) { activation_target_plugin_id_.clear(); notifyUi(); }
}

void ConnectorsController::onLeavePluginsPage() {
  // 离开插件页时清理页面局部瞬态弹窗，避免残留态滞留；若安装向导未在后台运行也一并复位关闭
  clearActivationPrompt();
  cancelAccountConfirm();
  if (!isInstallPending() && (install_wizard_open_ || install_stage_ != ConnectorInstallStage::Idle)) {
    closeInstallWizard();
  }
}

void ConnectorsController::setOfficialConnectorEnabledAsync(std::string connector_id, bool enabled,
                                                            bool trigger_activation,
                                                            std::function<void(bool ok)> on_done) {
  plugin::PluginManager* pm = nullptr;
  if (!tryBeginOfficialConnectorOp(connector_id, pm)) { if (on_done) on_done(false); return; }
  if (last_switch_failed_id_ == connector_id) last_switch_failed_id_.clear();
  notifyUi();

  postIoThenUi(
      [pm, id = connector_id, enabled]() { return pm->setPluginEnabled(id, enabled); },
      [id = std::move(connector_id), enabled, trigger_activation, cb = std::move(on_done)](
          const auto& s, const auto& a, Result<void> res) mutable {
        s->busy_connectors_.erase(id);
        if (res) {
          s->last_switch_failed_id_.clear();
          s->persistPluginStatesUi(a);
          if (enabled && trigger_activation) s->triggerActivationPrompt(id);
          else if (!enabled && s->activation_target_plugin_id_ == id) s->clearActivationPrompt();
        } else {
          s->last_switch_failed_id_ = id;
          const std::wstring name_w = connectorDisplayName(a, id);
          showConnectorToast(a, trFormat(L"切换 {name} 失败：{message}",
                                         L"Could not update {name}: {message}",
                                         {{L"name", name_w},
                                          {L"message", utf::utf8ToWide(res.error().message)}}),
                             ToastTone::Warning);
        }
        if (cb) cb(res.ok());
      });
}

void ConnectorsController::uninstallOfficialConnectorAsync(std::string connector_id,
                                                           std::function<void(bool ok)> on_done) {
  plugin::PluginManager* pm = nullptr;
  if (!tryBeginOfficialConnectorOp(connector_id, pm)) { if (on_done) on_done(false); return; }
  notifyUi();

  postIoThenUi(
      [pm, id = connector_id]() { return pm->uninstallOfficialConnector(id); },
      [id = std::move(connector_id), cb = std::move(on_done)](
          const auto& s, const auto& a, Result<void> res) mutable {
        s->busy_connectors_.erase(id);
        const std::wstring name_w = connectorDisplayName(a, id);
        if (res) {
          if (s->activation_target_plugin_id_ == id) s->clearActivationPrompt();
          s->persistPluginStatesUi(a);
          showConnectorToast(a, trFormat(L"已卸载 {name}", L"Uninstalled {name}", {{L"name", name_w}}),
                             ToastTone::Success);
        } else {
          showConnectorToast(a, trFormat(L"卸载 {name} 失败：{message}",
                                         L"Failed to uninstall {name}: {message}",
                                         {{L"name", name_w},
                                          {L"message", utf::utf8ToWide(res.error().message)}}),
                             ToastTone::Warning);
        }
        if (cb) cb(res.ok());
      });
}

void ConnectorsController::clearConnectorSwitchFailed() {
  if (!last_switch_failed_id_.empty()) { last_switch_failed_id_.clear(); notifyUi(); }
}

// ---- 自定义 MCP 异步事务、快照与隔离探活 ----

plugin::ConnectorsSnapshot ConnectorsController::cachedSnapshot() const {
  auto cs = service<plugin::ConnectorsService>();
  return cs ? cs->cachedSnapshot() : plugin::ConnectorsSnapshot{};
}
std::vector<plugin::McpServerRuntimeSnapshot> ConnectorsController::listMcpRuntimeSnapshots() const {
  auto mcp = service<plugin::McpManagerService>();
  return mcp ? mcp->listSnapshots() : std::vector<plugin::McpServerRuntimeSnapshot>{};
}
std::optional<plugin::McpServerRuntimeSnapshot> ConnectorsController::findMcpRuntimeSnapshot(std::string_view name) const {
  auto mcp = service<plugin::McpManagerService>();
  return mcp ? mcp->findSnapshot(name) : std::nullopt;
}
const CustomMcpProbeUiState* ConnectorsController::findProbeState(std::string_view server_name) const {
  auto it = probes_.find(std::string(server_name));
  return it == probes_.end() ? nullptr : &it->second;
}
bool ConnectorsController::isCustomServerBusy(std::string_view row_id) const { return busy_custom_rows_.contains(std::string(row_id)); }
void ConnectorsController::dismissCustomServerFailure() {
  if (custom_failure_.has_value()) { custom_failure_.reset(); notifyUi(); }
}
void ConnectorsController::refreshCustomServersAsync() {
  if (auto cs = service<plugin::ConnectorsService>(); cs && alive_.load(std::memory_order_acquire)) {
    postIoThenUi([cs]() { (void)cs->snapshot(); return 0; }, [](const auto&, const auto&, int) {});
  }
}

void ConnectorsController::runCustomServerMutationAsync(
    std::string busy_row_id, bool mark_saving,
    std::function<Result<plugin::ConnectorsSnapshot>(const std::shared_ptr<plugin::ConnectorsService>&)> work,
    std::function<void(Result<plugin::ConnectorsSnapshot>)> on_done) {
  auto cs = service<plugin::ConnectorsService>();
  if (!cs || !alive_.load(std::memory_order_acquire)) { if (on_done) on_done(makeNoConnectorsServiceErr()); return; }
  if (mark_saving) custom_saving_ = true;
  if (!busy_row_id.empty()) busy_custom_rows_.insert(busy_row_id);
  custom_failure_.reset();
  notifyUi();

  postIoThenUi(
      [cs, work = std::move(work)]() { return work(cs); },
      [busy_row_id = std::move(busy_row_id), mark_saving, cb = std::move(on_done)](
          const auto& s, const auto&, Result<plugin::ConnectorsSnapshot> res) mutable {
        if (mark_saving) s->custom_saving_ = false;
        if (!busy_row_id.empty()) s->busy_custom_rows_.erase(busy_row_id);
        if (!res) {
          const bool conflict = (res.error().code == "CONFLICT");
          s->custom_failure_ = CustomMcpFailureState{conflict, res.error().message};
          if (conflict) s->refreshCustomServersAsync();
        }
        if (cb) cb(std::move(res));
      });
}

void ConnectorsController::saveCustomServerAsync(compat::McpServerDraft draft, std::string expected_revision,
                                                 std::optional<std::string> existing_row_id,
                                                 std::function<void(Result<plugin::ConnectorsSnapshot>)> on_done) {
  runCustomServerMutationAsync({}, true,
      [draft = std::move(draft), rev = std::move(expected_revision), row_id = std::move(existing_row_id)](
          const auto& cs) { return cs->saveServer(draft, rev, row_id); },
      std::move(on_done));
}

void ConnectorsController::removeCustomServerAsync(std::string row_id, std::string expected_revision,
                                                   std::function<void(Result<plugin::ConnectorsSnapshot>)> on_done) {
  if (row_id.empty()) { if (on_done) on_done(makeNoConnectorsServiceErr()); return; }
  runCustomServerMutationAsync(row_id, false,
      [row_id, rev = std::move(expected_revision)](const auto& cs) { return cs->removeServer(row_id, rev); },
      std::move(on_done));
}

void ConnectorsController::setCustomServerEnabledAsync(std::string row_id, bool enabled, std::string expected_revision,
                                                       std::function<void(Result<plugin::ConnectorsSnapshot>)> on_done) {
  if (row_id.empty()) { if (on_done) on_done(makeNoConnectorsServiceErr()); return; }
  runCustomServerMutationAsync(row_id, false,
      [row_id, enabled, rev = std::move(expected_revision)](const auto& cs) {
        return cs->setServerEnabled(row_id, enabled, rev);
      },
      std::move(on_done));
}

void ConnectorsController::probeCustomServerAsync(std::string row_id, std::string server_name,
                                                  std::function<void(Result<proto::McpProbeResult>)> on_done) {
  auto cs = service<plugin::ConnectorsService>();
  if (!cs || !alive_.load(std::memory_order_acquire) || row_id.empty()) {
    if (on_done) on_done(makeNoConnectorsServiceErr());
    return;
  }
  const std::string key = server_name.empty() ? row_id : server_name;
  if (auto sit = probe_stops_.find(key); sit != probe_stops_.end()) sit->second.request_stop();
  auto& stop_src = (probe_stops_[key] = std::stop_source{});
  const uint64_t gen = ++probe_gens_[key];
  probes_[key] = {CustomMcpProbeUiState::Status::Running, 0, false, {}};
  notifyUi();

  postIoThenUi(
      [cs, row_id = std::move(row_id), tok = stop_src.get_token()]() { return cs->probeServer(row_id, tok); },
      [key, gen, cb = std::move(on_done)](const auto& s, const auto&, Result<proto::McpProbeResult> res) mutable {
        auto git = s->probe_gens_.find(key);
        if (git == s->probe_gens_.end() || git->second != gen) return;
        s->probe_stops_.erase(key);
        if (!res) s->probes_[key] = {CustomMcpProbeUiState::Status::Failed, 0, false, res.error().message};
        else if (res.value().ok) s->probes_[key] = {CustomMcpProbeUiState::Status::Passed, res.value().tool_names.size(), res.value().truncated, {}};
        else s->probes_[key] = {CustomMcpProbeUiState::Status::Failed, 0, false, res.value().error};
        if (cb) cb(std::move(res));
      });
}

void ConnectorsController::scanImportsAsync(std::function<void(Result<proto::McpImportAllScan>)> on_done) {
  runConnectorsCallAsync([](const auto& cs) { return cs->scanImports(); }, std::move(on_done));
}
void ConnectorsController::importServersAsync(std::vector<plugin::McpImportPick> picks,
                                              std::function<void(Result<std::vector<plugin::McpImportItemOutcome>>)> on_done) {
  runConnectorsCallAsync([picks = std::move(picks)](const auto& cs) { return cs->importServers(picks); }, std::move(on_done));
}

// ---- 连接器账号查询、操作与二次确认 ----

std::optional<plugin::ConnectorAccountEntry> ConnectorsController::findAccountForPlugin(std::string_view id) const {
  if (auto acct = service<plugin::ConnectorAccountService>()) return acct->findByPackage(id);
  return std::nullopt;
}
std::optional<plugin::ConnectorAccountEntry> ConnectorsController::findAccountByKey(std::string_view key) const {
  if (auto acct = service<plugin::ConnectorAccountService>()) return acct->findByKey(key);
  return std::nullopt;
}
bool ConnectorsController::isAccountCommandBusy(std::string_view key) const { return busy_account_keys_.contains(std::string(key)); }
void ConnectorsController::runAccountOpAsync(std::string key, std::function<void(const std::shared_ptr<plugin::ConnectorAccountService>&)> work) {
  auto acct = service<plugin::ConnectorAccountService>();
  if (!acct || !alive_.load(std::memory_order_acquire) || key.empty() || !busy_account_keys_.insert(key).second) return;
  notifyUi();
  postIoThenUi([acct, work = std::move(work)]() { work(acct); return 0; },
               [key = std::move(key)](const auto& s, const auto&, int) { s->busy_account_keys_.erase(key); });
}
void ConnectorsController::startAccountOp(std::string key, std::string op_kind) {
  if (!op_kind.empty()) runAccountOpAsync(key, [key, op = std::move(op_kind)](const auto& a) { (void)a->startOperation(key, op); });
}
void ConnectorsController::cancelAccountOp(std::string key, std::string op_id) {
  if (!op_id.empty()) runAccountOpAsync(key, [key, op = std::move(op_id)](const auto& a) { (void)a->cancelOperation(key, op); });
}
void ConnectorsController::openAccountAuthUrl(std::string_view url) {
  if (plugin::ConnectorAccountService::isSafeAuthorizationUrl(url)) {
    if (auto acct = service<plugin::ConnectorAccountService>()) (void)acct->openAuthorizationUrl(url);
  }
}
void ConnectorsController::refreshAllIdleAccounts() {
  if (auto acct = service<plugin::ConnectorAccountService>(); acct && alive_.load(std::memory_order_acquire)) {
    postConnectorIo([acct]() { acct->refreshAllIdle(); });
  }
}
void ConnectorsController::openAccountConfirm(std::string key, std::string op_kind, plugin::ConnectorAccountConfirm confirm) {
  if (key.empty() || op_kind.empty()) return;
  pending_account_confirm_ = PendingAccountConfirm{std::move(key), std::move(op_kind), std::move(confirm)};
  notifyUi();
}
void ConnectorsController::confirmAccountOp() {
  if (!pending_account_confirm_.has_value()) return;
  // 先关窗并无条件触发重绘（防止 startAccountOp 早退时弹窗滞留），再发操作命令
  std::string key = std::move(pending_account_confirm_->account_key);
  std::string op_kind = std::move(pending_account_confirm_->op_kind);
  pending_account_confirm_.reset();
  notifyUi();
  startAccountOp(std::move(key), std::move(op_kind));
}
void ConnectorsController::cancelAccountConfirm() {
  if (pending_account_confirm_.has_value()) { pending_account_confirm_.reset(); notifyUi(); }
}

// ---- 对话内推荐卡片异步安装并启用 ----

void ConnectorsController::installAndEnableFromActionCard(std::string session_id,
                                                          std::filesystem::path log_path,
                                                          std::string card_id,
                                                          std::string plugin_id,
                                                          std::string card_title) {
  auto ctrl = app_.lock();
  if (!ctrl || !alive_.load(std::memory_order_acquire) || session_id.empty() || card_id.empty()) return;
  auto ac_svc = service<plugin::ActionCardsService>();
  if (!ac_svc) return;

  if (log_path.empty()) {
    for (const auto& row : ctrl->sessions()) {
      if (row.id == session_id) { log_path = row.log_path; break; }
    }
  }
  const std::string resolved_id = resolveConnectorId(ctrl, std::move(plugin_id));

  // 1) 登记纯内存 in_flight_（绝不向 JSONL 落盘 "installing"）
  std::shared_ptr<std::stop_source> stop_src;
  if (!ac_svc->tryBeginInFlight(session_id, card_id, "install", &stop_src)) return;

  auto rec = std::make_shared<InFlightCardRecord>(
      InFlightCardRecord{session_id, log_path, card_id, "enable_official_plugin", card_title, stop_src, false});
  const std::string flight_key = makeCardFlightKey(session_id, card_id);
  {
    std::scoped_lock lk(in_flight_cards_mu_);
    in_flight_cards_[flight_key] = rec;
  }

  auto* pm = &ctrl->pluginManager();
  auto session_store = ctrl->pluginManager().hostServices().session_store;
  // 2) 投递至连接器 I/O 池执行安装与启用，停机取消时直接落盘 unconfirmed
  postConnectorIo([weak_self = weak_from_this(), pm, ac_svc, session_store, rec, flight_key,
                   orig_sid = std::move(session_id), orig_log = std::move(log_path),
                   card_id = std::move(card_id), resolved_id, card_title = std::move(card_title)]() mutable {
    std::stop_source combined_stop;
    auto on_stop = [&combined_stop]() { combined_stop.request_stop(); };
    std::stop_callback cb_card(rec->stop ? rec->stop->get_token() : std::stop_token{}, on_stop);
    std::stop_callback cb_host(pm->connectorIoStop(), on_stop);

    auto [phase, wire_data] = runOfficialCardInstallSync(pm, resolved_id, combined_stop.get_token());

    auto self_now = weak_self.lock();
    if (!self_now || !self_now->alive_.load(std::memory_order_acquire) || combined_stop.stop_requested()) {
      bool should_persist = false;
      if (self_now) {
        std::scoped_lock lk(self_now->in_flight_cards_mu_);
        if (!rec->settled) { rec->settled = true; should_persist = true; }
        self_now->in_flight_cards_.erase(flight_key);
      }
      ac_svc->finishInFlight(orig_sid, card_id);
      if (should_persist) (void)persistUnconfirmedCardDecisionSync(session_store, *rec);
      return;
    }

    // 3) 正常结算：值捕获 (orig_sid, orig_log) 回主线程落盘并携带真实 seq 标记 pending
    self_now->postUiSafe([ac_svc, rec, flight_key, orig_sid = std::move(orig_sid), orig_log = std::move(orig_log),
                          card_id = std::move(card_id), card_title = std::move(card_title),
                          phase = std::move(phase), wire_data = std::move(wire_data)](
                             const auto& s, const auto& a) mutable {
      {
        std::scoped_lock lk(s->in_flight_cards_mu_);
        rec->settled = true;
        s->in_flight_cards_.erase(flight_key);
      }
      s->persistPluginStatesUi(a);
      ac_svc->finishInFlight(orig_sid, card_id);

      nlohmann::json safe_data = filterCardWireData(wire_data);
      ac_svc->recordDecision(
          orig_sid, plugin::ActionCardDecision{card_id, "enable_official_plugin", phase, safe_data, 0, card_title, true},
          false);

      nlohmann::json ev_data = {{"cardId", card_id}, {"action", "enable_official_plugin"}, {"phase", phase}};
      if (!safe_data.empty()) ev_data["data"] = std::move(safe_data);
      a->appendSessionEventAsync(
          orig_sid, orig_log, "action-cards/decision", std::move(ev_data), {},
          [ac_svc, orig_sid, card_id](bool ok, compat::SessionSeq seq) {
            if (ok && seq > 0) ac_svc->markDecisionPending(orig_sid, card_id, seq);
            else ac_svc->clearDecisionPending(orig_sid, card_id);
          });
    });
  });
}

}  // namespace dsh::ui
