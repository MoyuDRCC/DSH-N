#include "ui/state/app_controller.h"

#include "ui/widgets/markdown_image_cache.h"
#include "ui/views/plugins/cua_pip_window.h"

#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "compat/attachments.h"
#include "compat/paths.h"
#include "compat/session_store.h"
#include "exec/runtime/job_manager.h"
#include "exec/runtime/sandbox_runner.h"
#include "exec/tools/builtin_tools.h"
#include "exec/tools/office_tools.h"
#include "exec/world/local_world.h"
#include "exec/world/observed_files.h"
#include "exec/world/world_registry.h"
#include "plugin/builtins/builtin_plugins.h"
#include "plugin/desktop/desktop_builtins.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/connector_account_service.h"
#include "ui/model/session_projector.h"
#include "ui/state/connectors_controller.h"
#include "ui/state/dock_file_ops.h"
#include "ui/state/session_log_ops.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/shortcut_catalog.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <fstream>

#ifdef _WIN32
#  include <malloc.h>
#  include <windows.h>
#  include <shellapi.h>
#endif

namespace dsh::ui {

namespace {

bool queryInitialSystemDarkMode() {
  if (const el::Platform* plat = el::platformOrNull()) {
    return plat->systemPreferences().darkTheme;
  }
#ifdef _WIN32
  DWORD value = 0;
  DWORD size = sizeof(value);
  if (RegGetValueW(HKEY_CURRENT_USER,
                   L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                   L"AppsUseLightTheme",
                   RRF_RT_REG_DWORD,
                   nullptr,
                   &value,
                   &size) == ERROR_SUCCESS) {
    return value == 0;
  }
#endif
  return true;
}

// 仅放行通过安全白名单的 https:// 与本机回环 http:// 授权链接，调用系统默认浏览器打开
bool openSafeExternalBrowserUrl(std::string_view url) {
  if (!plugin::ConnectorAccountService::isSafeAuthorizationUrl(url)) return false;
#ifdef _WIN32
  const std::wstring wurl = utf::utf8ToWide(url);
  const INT_PTR rc = reinterpret_cast<INT_PTR>(
      ::ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
  return rc > 32;
#else
  std::string escaped;
  escaped.reserve(url.size() + 8);
  for (char ch : url) {
    if (ch == '\'') escaped += "'\\''";
    else escaped.push_back(ch);
  }
  const std::string cmd = "xdg-open '" + escaped + "' >/dev/null 2>&1 &";
  return std::system(cmd.c_str()) == 0;
#endif
}

}  // namespace

AppController::AppController(std::optional<std::filesystem::path> override_home)
    : dsh_home_(compat::resolveDshHome(override_home)),
      bus_(std::make_shared<EventBus>()),
      http_(net::createDefaultHttpTransport()),
      session_store_(std::make_shared<compat::SessionStore>(dsh_home_ / "sessions")),
      workspace_store_(std::make_shared<compat::WorkspaceStore>(dsh_home_ / "storages")),
      cred_store_(std::make_shared<compat::CredentialStore>(dsh_home_)),
      config_store_(std::make_shared<compat::ConfigStore>(dsh_home_)),
      att_store_(std::make_shared<compat::AttachmentStore>(dsh_home_)),
      pool_(4),
      persist_strand_(SerialStrand::create(pool_)),
      interaction_gate_(std::make_shared<InteractionGate>()),
      account_ctrl_(std::make_shared<AccountController>(http_, cred_store_, pool_)),
      providers_(std::make_shared<llm::ProviderRegistry>(
          http_, cred_store_, account_ctrl_->service(), att_store_, dsh_home_)),
      schedule_service_(std::make_shared<agent::ScheduleService>(dsh_home_ / "storages", bus_)) {
  if (auto loaded_cfg = config_store_->load(); loaded_cfg) {
    config_ = std::move(loaded_cfg.value());
  } else {
    config_.update_config_error = (loaded_cfg.error().domain == ErrorDomain::Format) ? "format" : "read";
    initial_update_config_error_detail_ = loaded_cfg.error().message;
  }
  I18nCatalog::shared().configure(dsh_home_, config_.language);
  loadPersistedUiState();
  scanCrashDumpsOnStartup();
  syncLiveProjectionPrefs();
  if (config_.theme_preference == "system") {
    config_.dark_theme = queryInitialSystemDarkMode();
  }
  if (config_.sidebar_group_by == "workspace-tree") {
    session_group_mode_ = SessionGroupMode::WorkspaceTree;
  } else if (config_.sidebar_group_by == "flat") {
    session_group_mode_ = SessionGroupMode::Flat;
  } else {
    session_group_mode_ = SessionGroupMode::ByWorkspace;
  }
  session_order_mode_ =
      (config_.sidebar_order_by == "manual") ? SessionOrderMode::Manual : SessionOrderMode::Updated;
  providers_->loadFromConfig(config_);
  rebuildModelAndEffortOptions();

  const auto cwd = std::filesystem::current_path();
  active_workspace_w_ = cwd.wstring();
  const auto init_sandbox = agent::sandboxModeForPermissionPreset(config_.default_permission_mode);
  auto init_local_world = std::make_shared<exec::LocalWorld>(cwd, init_sandbox);
  world_ = init_local_world;
  world_registry_ = std::make_shared<exec::WorldRegistry>(init_sandbox);
  tools_ = std::make_shared<agent::ToolRegistry>();
  slash_commands_ = std::make_shared<agent::SlashCommandRegistry>();
  session_mgr_ = std::make_shared<agent::SessionManager>(
      session_store_, providers_, tools_, att_store_, bus_, 1);
  session_mgr_->setRunningJobCheck([](std::string_view sid) {
    const auto jobs = exec::BackgroundJobManager::shared().listJobs(sid);
    return std::any_of(jobs.begin(), jobs.end(), [](const auto& job) { return job.running; });
  });
  session_mgr_->setWorldResolver(
      [wr = world_registry_, smgr_weak = std::weak_ptr<agent::SessionManager>(session_mgr_)](
          std::string_view sid, std::string_view ws) {
        if (auto sm = smgr_weak.lock()) {
          if (auto live = sm->findLiveSession(sid)) {
            return wr->resolveForMode(sid, ws, live->sandboxMode());
          }
        }
        return wr->resolve(sid, ws);
      });
  session_mgr_->setInteractionGate(interaction_gate_.get());
  session_mgr_->setDefaultApprovalCallback(
      [gate_weak = std::weak_ptr<InteractionGate>(interaction_gate_),
       app_tok = app_stop_.get_token()](const agent::ToolPreExecuteContext& pre, std::string& deny_reason) -> bool {
        if (auto g = gate_weak.lock()) {
          return g->requestApproval(pre, deny_reason, app_tok);
        }
        deny_reason = "Application shutting down";
        return false;
      });
  {
    agent::AgentOptions def_opts;
    def_opts.selection.provider = config_.default_provider;
    def_opts.selection.model = config_.default_model;
    def_opts.selection.reasoning_effort = config_.default_reasoning_effort;
    def_opts.max_steps_per_turn = config_.max_agent_steps;
    def_opts.context_gov.auto_compact_trigger_tokens = config_.auto_compact_tokens;
    def_opts.preset = config_.default_agent_preset;
    def_opts.permission_preset = agent::normalizePermissionPreset(config_.default_permission_mode);
    def_opts.sandbox_mode = init_sandbox;
    def_opts.approval_policy = agent::approvalPolicyForPermissionPreset(def_opts.permission_preset);
    def_opts.session_log_upload_enabled = config_.session_log_upload_enabled;
    def_opts.workspace_root = utf::wideToUtf8(active_workspace_w_);
    def_opts.ui_locale = config_.language;
    def_opts.interaction_gate = interaction_gate_.get();
    session_mgr_->setDefaultAgentOptions(std::move(def_opts));
  }
  turn_pump_ = std::make_shared<agent::SessionTurnPump>(session_mgr_, bus_, globalAgentControlPool());
  session_mgr_->setWakeupDriver(turn_pump_);
  schedule_service_->bindWakeupDriver(turn_pump_);
  schedule_service_->setArchivedSessionChecker(
      [arch = archived_sessions_sync_](std::string_view sid) -> bool {
        if (!arch || sid.empty()) return false;
        std::lock_guard<std::mutex> lk(arch->mu);
        return arch->ids.contains(std::string(sid));
      });
  exec::registerBuiltinTools(*tools_, init_local_world, http_, schedule_service_, session_mgr_);

  exec::BackgroundJobManager::shared().setCompletionNotifier(
      [this, pump = std::weak_ptr<agent::SessionTurnPump>(turn_pump_)](const exec::JobView& job) {
        pool_.post([pump, job]() {
          if (auto p = pump.lock()) {
            p->notifyBackgroundJobExited(
                job.session_id, job.job_id, job.exit_code, job.description, job.combined_output_preview);
          }
        });
      });
  exec::BackgroundJobManager::shared().setOutputReadHook(
      [pump = std::weak_ptr<agent::SessionTurnPump>(turn_pump_)](
          std::string_view sid, std::string_view jid, bool settled) {
        if (auto p = pump.lock()) {
          p->onJobOutputRead(sid, jid, settled);
        }
      });

  auto ui_alive = ui_alive_;
  plugin::PluginHostServices phost;
  phost.dsh_home = dsh_home_;
  phost.bus = bus_;
  phost.tools = tools_;
  phost.slash_commands = slash_commands_;
  phost.worlds = world_registry_;
  phost.session_mgr = session_mgr_;
  phost.session_store = session_store_;
  phost.cred_store = cred_store_;
  phost.config_store = config_store_;
  phost.providers = providers_;
  phost.http = http_;
  phost.thread_pool = &pool_;
  phost.open_external_url = [ui_alive](std::string_view url) -> bool {
    if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return false;
    return openSafeExternalBrowserUrl(url);
  };
  plugin_mgr_ = std::make_shared<plugin::PluginManager>(std::move(phost));
  plugin::registerHeadlessBuiltinPlugins(*plugin_mgr_, config_);
  plugin::registerDesktopBuiltinPlugins(*plugin_mgr_);
  plugin_mgr_->discoverBundles();
  plugin_mgr_->applySavedStates(config_.plugins);
  plugin_mgr_->startAll();
  config_.plugins = plugin_mgr_->exportSavedStates();
  agent::AgentPresetRegistry::shared().reloadUserPresets(dsh_home_);
  ui_plugin_host_ = std::make_unique<UiPluginHost>(plugin_mgr_, *this);

  // 后台 /models 目录热更新后立即同步模型下拉选项与服务端徽章
  providers_->setOnCatalogUpdated([this, ui_alive]() {
    if (!ui_alive->load(std::memory_order_acquire)) return;
    postUi([this, ui_alive]() {
      if (!ui_alive->load(std::memory_order_acquire)) return;
      rebuildModelAndEffortOptions();
      notifyUiChanged();
    }, el::PostScope::Recompose);
  });
  // 后台作业启动/结束/终止时即时唤醒 UI 刷新顶栏会话岛与边框扫光动效
  exec::BackgroundJobManager::shared().setStateChangeNotifier(
      [this, ui_alive](std::string_view sid) {
        if (!ui_alive->load(std::memory_order_acquire)) return;
        std::string sid_copy(sid);
        postUi([this, ui_alive, sid_copy = std::move(sid_copy)]() {
          if (!ui_alive->load(std::memory_order_acquire)) return;
          if (sid_copy.empty() || active_session_id_ == sid_copy) notifyUiChanged();
        }, el::PostScope::Recompose);
      });
  title_updated_sub_ = bus_->subscribe<agent::SessionTitleUpdatedNotice>(
      [this, ui_alive](const agent::SessionTitleUpdatedNotice& ev) {
        if (!ui_alive->load(std::memory_order_acquire)) return;
        const std::wstring wtitle = utf::utf8ToWide(ev.title);
        postUi([this, ui_alive, sid = ev.session_id, wtitle]() {
          if (!ui_alive->load(std::memory_order_acquire)) return;
          if (active_session_id_ == sid) active_session_title_ = wtitle;
          for (auto& s : sessions_) {
            if (s.id == sid) {
              s.title = wtitle;
              bumpSidebarSearchRev();
              break;
            }
          }
        }, el::PostScope::Recompose);
      });

  dock_state_.setCacheRoot(dsh_home_ / "cache");
  dock_state_.setStorageRoot(compat::nativeDataDir(dsh_home_));
  dock_state_.setEnglish(isEnglish());
  dock_state_.initDefaultTabs();
  schedule_service_->loadFromDisk(active_session_id_);
  syncScheduledItemsFromService();
  initUpdater();
  // 启动时在后台线程池异步清理过期 spill 与临时粘贴图片，避免目录无限膨胀
  if (att_store_) {
    pool_.post([store = att_store_, home = dsh_home_]() {
      (void)store->sweepStaleSpills();
      sweepStaleClipboardAttachmentsIn(home);
    });
  }

  schedules_changed_sub_ = bus_->subscribe<agent::SchedulesChangedNotice>(
      [this, ui_alive](const agent::SchedulesChangedNotice&) {
        if (!ui_alive->load(std::memory_order_acquire)) return;
        postUi([this, ui_alive]() {
          if (!ui_alive->load(std::memory_order_acquire)) return;
          syncScheduledItemsFromService();
        }, el::PostScope::Recompose);
      });
  session_disposed_sub_ = bus_->subscribe<agent::SessionDisposedNotice>(
      [home = dsh_home_](const agent::SessionDisposedNotice& ev) {
        exec::ObservedFileTracker::shared().clearSession(ev.session_id);
        exec::BackgroundJobManager::shared().killSessionJobs(ev.session_id);
        exec::purgeOfficeOutputsForSession(home, ev.session_id);
      });
  session_created_sub_ = bus_->subscribe<agent::SessionCreatedNotice>(
      [this, ui_alive](const agent::SessionCreatedNotice& ev) {
        if (ev.is_subagent || !ui_alive->load(std::memory_order_acquire)) return;
        const std::string sid = ev.session_id;
        postUi([this, ui_alive, sid]() {
          if (!ui_alive->load(std::memory_order_acquire)) return;
          const bool exists = std::any_of(sessions_.begin(), sessions_.end(),
                                          [&](const SessionListRow& r) { return r.id == sid; });
          if (exists || !session_mgr_) return;
          if (auto hdr = session_mgr_->findKnownHeader(sid)) {
            SessionListRow row;
            row.id = hdr->id;
            row.title = utf::utf8ToWide(hdr->id.substr(0, std::min<size_t>(24, hdr->id.size())));
            row.cwd = hdr->cwd.value_or(utf::wideToUtf8(active_workspace_w_));
            row.agent_preset = hdr->agent_preset.value_or("");
            row.origin = hdr->origin.value_or("");
            row.parent_session_id = hdr->parent_session.value_or("");
            row.log_path = compat::generationLogPath(dsh_home_ / "sessions", hdr->cwd, hdr->id, 4);
            row.created_ms = hdr->created_at_ms;
            row.modified_ms = hdr->created_at_ms;
            row.workspace_label = formatWorkspaceDisplayLabel(row.cwd);
            if (row.workspace_label.empty()) row.workspace_label = utf::utf8ToWide(row.cwd);
            const std::string created_id = row.id;
            const std::string created_cwd = row.cwd;
            upsertSessionRow(std::move(row), true);
            attachSessionToWorkspace(created_id, created_cwd);
            rebuildWorkspaceGroups(known_workspaces_);
          }
        }, el::PostScope::Recompose);
      });
  bg_turn_state_sub_ = bus_->subscribe<agent::BackgroundTurnStateNotice>(
      [this, ui_alive](const agent::BackgroundTurnStateNotice& ev) {
        if (!ui_alive->load(std::memory_order_acquire)) return;
        const std::string sid = ev.session_id;
        const bool running = ev.running;
        postUi([this, ui_alive, sid, running]() {
          if (!ui_alive->load(std::memory_order_acquire)) return;
          bool fg_running = false;
          if (!running) {
            if (auto r = findRunState(sid)) {
              std::scoped_lock rlk(r->mu);
              fg_running = r->is_foreground_driver && r->running;
            }
          }
          bool mark_unread = false;
          for (auto& r : sessions_) {
            if (r.id == sid) {
              if (running || !fg_running) {
                r.running_bg = running;
                if (!running) r.running_subagents = 0;
              }
              r.modified_ms = nowEpochMs();
              bumpSidebarSearchRev();
              if (!running && !fg_running && active_session_id_ != sid &&
                  !r.archived && !r.blank && !compat::isHiddenChildOrigin(r.origin)) {
                mark_unread = true;
              }
              break;
            }
          }
          if (mark_unread) {
            setSessionUnread(sid, true);
          }
          if (active_session_id_ == sid) {
            if (running) {
              bindLiveBackgroundSessionIfActive(sid);
            } else if (!fg_running) {
              reloadActiveSessionProjectionAsync();
            }
          }
        }, el::PostScope::Recompose);
      });
}

AppController::~AppController() {
  shutdown();
}

void AppController::shutdown() {
  if (shut_down_.exchange(true, std::memory_order_acq_rel)) return;
  if (ui_alive_) ui_alive_->store(false, std::memory_order_release);
  // 退出前断开自动续跑 UI 回调；是否满足稳定期严格由 settle_ms 定时器决定
  if (plugin_mgr_) {
    if (auto ar_svc = plugin_mgr_->services().get<plugin::SessionAutoResumeService>()) {
      ar_svc->setUiNotify(nullptr);
    }
  }
  if (ui_plugin_host_) ui_plugin_host_->beginShutdown();
  if (connectors_ctrl_) connectors_ctrl_->shutdown();
  if (updater_) updater_->shutdown();
  sidebar_search_stop_.request_stop();
  app_stop_.request_stop();
  md_image_cache_.reset();
  if (account_ctrl_) account_ctrl_->shutdown();
  if (interaction_gate_) interaction_gate_->shutdown();
  if (schedule_service_) schedule_service_->stop();
  if (turn_pump_) turn_pump_->stop();
  exec::BackgroundJobManager::shared().setCompletionNotifier(nullptr);
  exec::BackgroundJobManager::shared().setStateChangeNotifier(nullptr);
  exec::BackgroundJobManager::shared().setOutputReadHook(nullptr);
  exec::BackgroundJobManager::shared().shutdownAll();
#if defined(_WIN32)
  exec::shutdownWinPwshStandbyPool();
#endif
  // 取消所有并发运行中的会话并排空全部按会话隔离的串行域
  {
    std::vector<std::shared_ptr<SessionRunState>> runs;
    {
      std::scoped_lock lk(active_runs_mu_);
      runs.reserve(active_runs_.size());
      for (auto& [_, r] : active_runs_) runs.push_back(r);
    }
    for (auto& r : runs) {
      std::shared_ptr<agent::AgentLoop> lp;
      {
        std::scoped_lock rlk(r->mu);
        r->stop_before_attach = true;
        lp = r->loop;
      }
      if (lp) lp->cancel({agent::AgentCancelCause::Kind::Disposed, "shutdown"});
      detachRunStreamObserver(r);
    }
  }
  if (session_mgr_) {
    for (const auto& s : sessions_) {
      if (auto live = session_mgr_->findLiveSession(s.id)) {
        live->cancel({agent::AgentCancelCause::Kind::Disposed, "shutdown"});
      }
    }
  }
  {
    // 先排空 goal_strands_（其冷会话分支可能向 session_strands_ 投递后续写盘任务），再排空 session_strands_
    auto drainStrandMap = [this](std::unordered_map<std::string, std::weak_ptr<SerialStrand>>& map) {
      std::vector<std::shared_ptr<SerialStrand>> strands;
      {
        std::scoped_lock lk(session_strands_mu_);
        strands.reserve(map.size());
        for (auto& [_, wst] : map) {
          if (auto st = wst.lock()) strands.push_back(std::move(st));
        }
      }
      for (auto& st : strands) {
        auto barrier = std::make_shared<std::promise<void>>();
        auto done = barrier->get_future();
        st->post([barrier]() { barrier->set_value(); });
        done.wait();
      }
    };
    drainStrandMap(goal_strands_);
    drainStrandMap(session_strands_);
  }
  {
    std::scoped_lock lk(win_token_mu_);
    win_token_ = el::WindowPostToken{};
    pre_bind_ui_queue_.clear();
  }
  {
    std::scoped_lock lk(active_runs_mu_);
    active_runs_.clear();
  }
  {
    std::scoped_lock lk(session_strands_mu_);
    session_strands_.clear();
    goal_strands_.clear();
  }
  bg_turn_state_sub_.reset();
  session_created_sub_.reset();
  schedules_changed_sub_.reset();
  session_disposed_sub_.reset();
  if (auto* plat = el::platformOrNull()) {
    plat->setSystemPreferencesChangedHandler(nullptr);
  }
  ui_rev_state_.reset();
  chat_stream_rev_state_.reset();
  title_updated_sub_.reset();
  ui_plugin_host_.reset();
  if (plugin_mgr_) {
    plugin_mgr_->shutdownAll();
  }
  connectors_ctrl_.reset();
  dock_state_.persistCurrentSessionLayout();
  dock_state_.closeAllTerminals();
  if (cua_pip_) cua_pip_->closeWindow();
  dock_state_.closeAllBrowsers();
  pool_.shutdown();
}

void AppController::bindAuxApp(el::App* app) {
  if (!cua_pip_) cua_pip_ = std::make_unique<CuaPipController>(app);
  else cua_pip_->setApp(app);
}

void AppController::openCuaPipWindow() {
  if (cua_pip_) cua_pip_->openPinned(shared_from_this());
}

void AppController::syncCuaPipWindow() {
  if (cua_pip_) cua_pip_->syncWithController(shared_from_this());
}

void AppController::onCuaStateChanged() {
  std::weak_ptr<AppController> weak_self = shared_from_this();
  postUi([weak_self]() {
    if (auto self = weak_self.lock()) self->syncCuaPipWindow();
  }, el::PostScope::Recompose);
}

void AppController::bindReactiveStates(el::State<uint64_t> ui_rev, el::State<uint64_t> chat_stream_rev) {
  ui_rev_state_ = ui_rev;
  chat_stream_rev_state_ = chat_stream_rev;
}

void AppController::observeChatStream() const {
  if (chat_stream_rev_state_.has_value() && chat_stream_rev_state_->valid()) {
    (void)chat_stream_rev_state_->get();
  }
}

void AppController::applySystemPreferences(const el::Platform::SystemPreferences& prefs) {
  // elcpp 默认自动跟随 Platform::systemPreferences().reduceMotion，此处仅在运行期系统偏好变化时刷新界面
  const bool reduce_changed = (last_system_reduce_motion_ != prefs.reduceMotion);
  last_system_reduce_motion_ = prefs.reduceMotion;

  const bool theme_changed =
      !transient_theme_override_ && config_.theme_preference == "system" && config_.dark_theme != prefs.darkTheme;
  if (theme_changed) {
    config_.dark_theme = prefs.darkTheme;
    applyDshThemeTokens(config_.dark_theme, config_.text_font_family, config_.code_font_family);
    if (auto* w = el::currentWindow()) {
      w->setChromeAppearance(config_.dark_theme,
                             config_.dark_theme ? el::Color(0xFF2A2A2Eu) : el::Color(0xFFDCE1EAu));
    }
    if (ui_plugin_host_) ui_plugin_host_->notifyUiContextChanged();
  }
  if (theme_changed || reduce_changed) {
    notifyUiChanged();
  }
}

void AppController::bindWindow(el::WindowPostToken token) {
  {
    // 持锁期间直接冲刷 pre_bind_ui_queue_，确保预热回调严格先于并发 postUi 到达（el::postToWindow 仅入队不重入）
    std::scoped_lock lk(win_token_mu_);
    win_token_ = std::move(token);
    if (win_token_.valid()) {
      for (auto& [fn, scope] : pre_bind_ui_queue_) {
        el::postToWindow(win_token_, std::move(fn), scope);
      }
    }
    pre_bind_ui_queue_.clear();
  }

  std::weak_ptr<AppController> weak_self = shared_from_this();
  if (el::Platform* plat = el::platformOrNull()) {
    const auto init_prefs = plat->systemPreferences();
    last_system_reduce_motion_ = init_prefs.reduceMotion;
    if (!transient_theme_override_ && config_.theme_preference == "system" &&
        config_.dark_theme != init_prefs.darkTheme) {
      applySystemPreferences(init_prefs);
    }
    plat->setSystemPreferencesChangedHandler([weak_self](const el::Platform::SystemPreferences& prefs) {
      if (auto s = weak_self.lock()) {
        // 系统偏好变更回调来自 WndProc/事件泵，无活跃 ViewScope，投递回主窗视图上下文执行
        s->postUi([weak_self, prefs]() {
          if (auto live = weak_self.lock()) {
            live->applySystemPreferences(prefs);
          }
        }, el::PostScope::CallbackOnly);
      }
    });
  }
  auto ui_poster = [weak_self](std::function<void()> fn) {
    if (auto s = weak_self.lock()) {
      s->postUi([weak_self, cb = std::move(fn)]() mutable {
        cb();
        if (auto live = weak_self.lock()) {
          live->updateSidebarPendingInteractionBadges();
        }
      }, el::PostScope::Recompose);
    }
  };
  auto gate_banner_setter = [weak_self](std::string_view sid, std::wstring msg) {
    if (auto s = weak_self.lock()) {
      if (auto run = s->findRunState(sid)) {
        std::scoped_lock rlk(run->mu);
        run->status_banner = msg;
      }
      if (sid.empty() || sid == "ssh-tofu" || sid == s->active_session_id_) {
        s->status_banner_ = std::move(msg);
      }
    }
  };
  auto account_banner_setter = [weak_self](std::wstring msg) {
    if (auto s = weak_self.lock()) {
      s->status_banner_ = std::move(msg);
    }
  };

  auto on_question_withdrawn = [weak_self](std::string sid,
                                           std::string call_id,
                                           std::vector<agent::UserQuestionItem> questions) {
    if (auto s = weak_self.lock()) {
      s->preserveWithdrawnQuestionAnswers(sid, call_id, questions);
    }
  };
  interaction_gate_->bindCallbacks(ui_poster, gate_banner_setter, std::move(on_question_withdrawn));
  account_ctrl_->bindUiCallbacks(ui_poster, account_banner_setter, [weak_self]() {
    auto s = weak_self.lock();
    return s ? s->isEnglish() : false;
  });
  // 对象已由 shared_ptr 托管且插件加载完成后装配 ConnectorsController，并绑定状态持久化与底层服务通知
  if (!connectors_ctrl_) {
    connectors_ctrl_ = std::make_shared<ConnectorsController>(weak_self);
    connectors_ctrl_->setPersistPluginStatesCallback([weak_self]() {
      if (auto s = weak_self.lock()) {
        if (s->plugin_mgr_) s->config_.plugins = s->plugin_mgr_->exportSavedStates();
        s->persistConfigAsync();
        ++s->chat_view_generation_;
        s->notifyUiChanged();
      }
    });
    connectors_ctrl_->bindServices();
    connectors_ctrl_->syncLanguage(isEnglish());
  }
  bindDockRemotePtySpawner();
}

void AppController::updateSidebarPendingInteractionBadges() {
  if (!interaction_gate_) return;
  std::unordered_set<std::string> approval_sids;
  std::unordered_set<std::string> question_sids;
  interaction_gate_->collectPendingSessions(approval_sids, question_sids);
  for (auto& r : sessions_) {
    if (approval_sids.contains(r.id)) {
      r.pending_interaction = "approval";
    } else if (question_sids.contains(r.id)) {
      r.pending_interaction = "question";
    } else if (r.pending_interaction == "approval" || r.pending_interaction == "question") {
      r.pending_interaction.clear();
    }
  }
}

std::shared_ptr<SerialStrand> AppController::sessionStrandFor(const std::string& session_id) {
  std::scoped_lock lk(session_strands_mu_);
  if (auto it = session_strands_.find(session_id); it != session_strands_.end()) {
    if (auto existing = it->second.lock()) return existing;
  }
  // 顺手清理已排空析构的弱引用条目，避免长期运行累积空槽
  for (auto it = session_strands_.begin(); it != session_strands_.end();) {
    if (it->second.expired()) it = session_strands_.erase(it);
    else ++it;
  }
  auto st = SerialStrand::create(globalAgentControlPool());
  session_strands_[session_id] = st;
  return st;
}

std::shared_ptr<SerialStrand> AppController::goalStrandFor(const std::string& session_id) {
  std::scoped_lock lk(session_strands_mu_);
  if (auto it = goal_strands_.find(session_id); it != goal_strands_.end()) {
    if (auto existing = it->second.lock()) return existing;
  }
  for (auto it = goal_strands_.begin(); it != goal_strands_.end();) {
    if (it->second.expired()) it = goal_strands_.erase(it);
    else ++it;
  }
  // 独立于轮次执行通道的目标变更串行通道，确保运行中暂停/清除目标可立即落盘并中止轮次而不死锁
  auto st = SerialStrand::create(globalAgentControlPool());
  goal_strands_[session_id] = st;
  return st;
}

std::shared_ptr<AppController::SessionRunState> AppController::findRunState(
    std::string_view session_id) const {
  if (session_id.empty()) return nullptr;
  std::scoped_lock lk(active_runs_mu_);
  auto it = active_runs_.find(std::string(session_id));
  return (it != active_runs_.end()) ? it->second : nullptr;
}

std::shared_ptr<agent::AgentLoop> AppController::findLiveAgentFor(std::string_view session_id) const {
  if (session_id.empty()) return nullptr;
  if (auto run = findRunState(session_id)) {
    std::scoped_lock rlk(run->mu);
    if (run->loop && run->loop->sessionId() == session_id) {
      return run->loop;
    }
  }
  if (session_mgr_) {
    return session_mgr_->findLiveSession(session_id);
  }
  return nullptr;
}

bool AppController::hasAnyActiveRun() const noexcept {
  std::scoped_lock lk(active_runs_mu_);
  for (const auto& [_, run] : active_runs_) {
    std::scoped_lock rlk(run->mu);
    if (run->running) return true;
  }
  return false;
}

bool AppController::isAgentRunning() const noexcept {
  if (active_session_id_.empty()) return false;
  if (auto run = findRunState(active_session_id_)) {
    std::scoped_lock rlk(run->mu);
    if (run->running) return true;
  }
  if (session_mgr_) {
    if (auto live = session_mgr_->findLiveSession(active_session_id_)) {
      return live->isActivelyRunning();
    }
  }
  return false;
}

bool AppController::isTailHolding() const noexcept {
  if (active_session_id_.empty()) return false;
  if (auto run = findRunState(active_session_id_)) {
    std::scoped_lock rlk(run->mu);
    return run->tail_holding;
  }
  return false;
}

void AppController::stopSessionById(const std::string& session_id, const std::string& reason) {
  if (session_id.empty()) return;
  interaction_gate_->cancelPendingForSession(session_id);
  updateSidebarPendingInteractionBadges();

  std::shared_ptr<agent::AgentLoop> ag;
  bool marked_pre_attach = false;
  if (auto run = findRunState(session_id)) {
    std::scoped_lock rlk(run->mu);
    ag = run->loop;
    if (!run->primary_enqueued && run->running) {
      run->stop_before_attach = true;
      marked_pre_attach = true;
    }
  }
  if (!ag && session_mgr_) {
    ag = session_mgr_->findLiveSession(session_id);
  }
  if (ag) {
    ag->cancel({agent::AgentCancelCause::Kind::User, reason}, /*keep_inbox=*/true);
  }
  if ((ag || marked_pre_attach) && session_id == active_session_id_) {
    status_banner_ = std::wstring(tr(L"正在停止…", L"Stopping…"));
    if (auto run = findRunState(session_id)) {
      std::scoped_lock rlk(run->mu);
      run->status_banner = status_banner_;
    }
    notifyUiChanged();
  }
}

bool AppController::isSupportedVisionImagePath(std::wstring_view path) noexcept {
  auto endsCi = [&](std::wstring_view ext) {
    if (path.size() < ext.size()) return false;
    const size_t off = path.size() - ext.size();
    for (size_t i = 0; i < ext.size(); ++i) {
      if (std::towlower(path[off + i]) != ext[i]) return false;
    }
    return true;
  };
  return endsCi(L".png") || endsCi(L".jpg") || endsCi(L".jpeg") ||
         endsCi(L".gif") || endsCi(L".webp");
}

bool AppController::tryEnqueueRunningTurn(std::string text,
                                          agent::InboxTarget target,
                                          std::vector<std::wstring> attachments) {
  llm::ModelSelection cur_sel;
  cur_sel.provider = config_.default_provider;
  cur_sel.model = config_.default_model;
  auto extra_blocks = encodeImageAttachmentBlocks(attachments, cur_sel);

  // 仅对未被多模态图像块编码的普通文件向模型追加路径说明，避免在 QueueDock / 气泡中泄漏原始路径文本
  const bool vision_ok = agent::modelSupportsImages(providers_, cur_sel);
  std::string llm_text = text;
  if (!attachments.empty()) {
    std::string non_img_block;
    for (const auto& p : attachments) {
      if (!(vision_ok && isSupportedVisionImagePath(p))) {
        non_img_block += "- " + utf::wideToUtf8(p) + "\n";
      }
    }
    if (!non_img_block.empty()) {
      llm_text += "\n\n[Attached files]\n" + non_img_block;
    }
  }

  if (active_session_id_.empty()) return false;
  auto run = findRunState(active_session_id_);
  std::shared_ptr<agent::AgentLoop> live_loop;
  bool is_running = false;
  bool primary_enqueued = false;
  if (run) {
    std::scoped_lock rlk(run->mu);
    is_running = run->running;
    primary_enqueued = run->primary_enqueued;
    live_loop = run->loop;
  }
  if (!is_running) {
    if (!live_loop && session_mgr_) {
      live_loop = session_mgr_->findLiveSession(active_session_id_);
    }
    if (!live_loop || !live_loop->isActivelyRunning()) {
      return false;
    }
    is_running = true;
    primary_enqueued = true;
  }

  std::string msg_id;
  if (live_loop && primary_enqueued) {
    msg_id = live_loop->enqueueMessage(llm_text, target, std::move(extra_blocks));
    if (run && !attachments.empty()) {
      std::scoped_lock rlk(run->mu);
      run->queued_attachments[msg_id] = attachments;
    }
  } else if (run) {
    std::scoped_lock rlk(run->mu);
    if (!run->running) return false;
    if (run->loop && run->primary_enqueued) {
      live_loop = run->loop;
    } else {
      msg_id = "pre-" + std::to_string(nowEpochMs()) + "-" + std::to_string(run->pre_attach_inbox.size());
      SessionRunState::PreAttachInboxItem item;
      item.id = msg_id;
      item.llm_text = std::move(llm_text);
      item.display_text = utf::utf8ToWide(text);
      item.target = target;
      item.blocks = std::move(extra_blocks);
      item.attachments = attachments;
      run->pre_attach_inbox.push_back(std::move(item));
    }
  } else {
    return false;
  }
  if (msg_id.empty() && live_loop) {
    msg_id = live_loop->enqueueMessage(llm_text, target, std::move(extra_blocks));
    if (run && !attachments.empty()) {
      std::scoped_lock rlk(run->mu);
      run->queued_attachments[msg_id] = attachments;
    }
  }
  QueuedPromptItem qi;
  qi.id = std::move(msg_id);
  qi.text = utf::utf8ToWide(text);
  qi.steering = (target == agent::InboxTarget::Steering);
  qi.attachments = std::move(attachments);
  queued_prompts_.push_back(std::move(qi));
  ++user_submit_seq_;
  return true;
}

// 双击 Esc 停止当前轮次（500ms 窗口，过滤只读子代理）
void AppController::handleEscStopAttempt() {
  if (!isAgentRunning()) return;
  if (active_subagent_lineage_.is_subagent && !active_subagent_lineage_.continuable) return;
  const int64_t now = nowEpochMs();
  const bool same_turn =
      (last_esc_session_id_ == active_session_id_ && last_esc_turn_count_ == active_turn_count_);
  if (same_turn && last_esc_stop_ms_ > 0 && (now - last_esc_stop_ms_) <= 500) {
    last_esc_stop_ms_ = 0;
    last_esc_session_id_.clear();
    last_esc_turn_count_ = -1;
    dismissSidebarToast();
    stopActiveTurn();
    return;
  }
  last_esc_stop_ms_ = now;
  last_esc_session_id_ = active_session_id_;
  last_esc_turn_count_ = active_turn_count_;
  showSidebarToast(std::wstring(tr(L"再按一次 Esc 停止生成", L"Press Esc again to stop")),
                   ToastTone::Neutral);
}

bool AppController::hasNextTurnQueue() const noexcept {
  for (const auto& q : queued_prompts_) {
    if (!q.steering) return true;
  }
  return false;
}

// 仅回溯当前会话内用户历史输入，剥离合成附件尾巴且不向空白会话泄漏跨会话历史
std::vector<std::wstring> AppController::sessionPromptHistory() const {
  if (active_session_id_.empty()) return {};
  std::vector<std::wstring> out;
  auto append = [&](std::wstring clean) {
    if (const size_t pos = clean.find(L"\n\n[Attached files]"); pos != std::wstring::npos) {
      clean.resize(pos);
    }
    while (!clean.empty() && std::iswspace(clean.back())) clean.pop_back();
    if (!clean.empty() && (out.empty() || out.back() != clean)) out.push_back(std::move(clean));
  };
  for (const auto& entry : earlier_prompts_) if (entry.first < active_loaded_from_turn_) append(entry.second);
  for (const auto& it : active_items_) {
    if ((it.kind == ChatDisplayItem::Kind::User || it.kind == ChatDisplayItem::Kind::Steering) &&
        !it.body.empty()) {
      append(it.body);
    }
  }
  for (const auto& entry : earlier_prompts_) if (entry.first >= active_loaded_from_turn_) append(entry.second);
  return out;
}

void AppController::removeQueuedPrompt(const std::string& id) {
  if (id.empty()) return;
  auto ag = findLiveAgentFor(active_session_id_);
  if (ag && !id.starts_with("pre-")) {
    (void)ag->removeQueuedMessage(id);
  }
  if (auto run = findRunState(active_session_id_)) {
    std::scoped_lock rlk(run->mu);
    run->queued_attachments.erase(id);
    run->pre_attach_inbox.erase(
        std::remove_if(run->pre_attach_inbox.begin(), run->pre_attach_inbox.end(),
                       [&](const auto& item) { return item.id == id; }),
        run->pre_attach_inbox.end());
  }
  queued_prompts_.erase(
      std::remove_if(queued_prompts_.begin(), queued_prompts_.end(),
                     [&](const QueuedPromptItem& q) { return q.id == id; }),
      queued_prompts_.end());
  notifyUiChanged();
}

void AppController::editQueuedPrompt(const std::string& id, std::wstring new_text) {
  if (id.empty()) return;
  while (!new_text.empty() && std::iswspace(new_text.front())) new_text.erase(new_text.begin());
  while (!new_text.empty() && std::iswspace(new_text.back())) new_text.pop_back();
  // 空文本禁止静默删除排队消息
  if (new_text.empty()) return;
  const std::string u8 = utf::wideToUtf8(new_text);
  auto ag = findLiveAgentFor(active_session_id_);
  if (ag && !id.starts_with("pre-")) {
    (void)ag->replaceQueuedMessage(id, u8);
  } else if (auto run = findRunState(active_session_id_)) {
    std::scoped_lock rlk(run->mu);
    for (auto& item : run->pre_attach_inbox) {
      if (item.id == id) {
        item.llm_text = u8;
        item.display_text = new_text;
      }
    }
  }
  for (auto& q : queued_prompts_) {
    if (q.id == id) {
      q.text = std::move(new_text);
      break;
    }
  }
  notifyUiChanged();
}

void AppController::postUi(el::Slot fn, el::PostScope scope) {
  el::WindowPostToken tok;
  {
    std::scoped_lock lk(win_token_mu_);
    tok = win_token_;
    if (!tok.valid()) {
      if (!shut_down_.load(std::memory_order_acquire)) {
        pre_bind_ui_queue_.emplace_back(std::move(fn), scope);
      }
      return;
    }
  }
  el::postToWindow(tok, std::move(fn), scope);
}

void AppController::notifyUiChanged() {
  bool valid = false;
  {
    std::scoped_lock lk(win_token_mu_);
    valid = win_token_.valid();
  }
  if (!valid) return;
  auto weak = weak_from_this();
  postUi([weak]() {
    if (auto self = weak.lock()) {
      if (self->ui_rev_state_.has_value() && self->ui_rev_state_->valid()) {
        self->ui_rev_state_->set(self->ui_rev_state_->peek() + 1u);
      } else {
        el::requestCompose();
      }
    }
  }, el::PostScope::CallbackOnly);
}

void AppController::notifyChatStreamChanged() {
  bool valid = false;
  {
    std::scoped_lock lk(win_token_mu_);
    valid = win_token_.valid();
  }
  if (!valid) return;
  if (chat_stream_rev_state_.has_value() && chat_stream_rev_state_->valid() &&
      el::currentWindow() != nullptr && !el::detail::isComposing()) {
    chat_stream_rev_state_->set(chat_stream_rev_state_->peek() + 1u);
    return;
  }
  auto weak = weak_from_this();
  postUi([weak]() {
    if (auto self = weak.lock()) {
      if (self->chat_stream_rev_state_.has_value() && self->chat_stream_rev_state_->valid()) {
        self->chat_stream_rev_state_->set(self->chat_stream_rev_state_->peek() + 1u);
      } else {
        el::requestCompose();
      }
    }
  }, el::PostScope::CallbackOnly);
}

DockWorkbenchState::PostUiFn AppController::makeSafePostUi() {
  std::weak_ptr<AppController> weak_self = shared_from_this();
  return [weak_self](el::Slot fn, el::PostScope scope) {
    if (auto self = weak_self.lock()) {
      self->postUi([weak_self, cb = std::move(fn)]() mutable {
        if (auto alive = weak_self.lock()) {
          cb();
        }
      }, scope);
    }
  };
}

void AppController::openDockTab(std::wstring_view kind, std::wstring_view title) {
  openPluginDockTab(kind, title);
}

bool AppController::isDockTabVisible(std::wstring_view kind) const {
  if (!isDockVisibleOnCurrentPage()) return false;
  auto dm = dock_state_.dockModel();
  if (!dm) return false;
  const std::wstring k(kind);
  for (const auto& [pid, pane] : dm->state().panes) {
    (void)pid;
    if (!pane.activeTab.valid()) continue;
    if (const auto* tab = dm->findTab(pane.activeTab); tab && tab->kind == k) return true;
  }
  return false;
}

void AppController::toggleDockTab(std::wstring_view kind, std::wstring_view title) {
  if (isDockTabVisible(kind)) {
    setDockOpen(false);
    return;
  }
  openPluginDockTab(kind, title);
}

float AppController::windowWidth() const noexcept {
  if (auto* w = el::currentWindow()) {
    const float ww = w->size().w;
    if (ww > 1.f) return ww;
  }
  return last_window_width_;
}

bool AppController::sendTimelineFollowUp(std::string message_utf8) {
  if (update_install_locked_ || message_utf8.empty() || active_session_id_.empty()) return false;
  // 运行中通过 Steering 在当前步骤后立即注入，空闲时直接发起新轮次
  if (tryEnqueueRunningTurn(message_utf8, agent::InboxTarget::Steering, {})) {
    notifyUiChanged();
    return true;
  }
  dispatchPromptTurn(std::move(message_utf8), {}, false);
  return true;
}

std::wstring AppController::currentModelDisplayName() const {
  if (auto mdef = providers_->findModelDefinition(config_.default_provider, config_.default_model)) {
    if (!mdef->name.empty()) return utf::utf8ToWide(mdef->name);
  }
  return utf::utf8ToWide(config_.default_model.empty() ? "DeepSeek Chat" : config_.default_model);
}

bool AppController::currentModelBadge(std::wstring& out_text, std::string& out_tone) const {
  out_text.clear();
  out_tone.clear();
  if (!providers_) return false;
  if (auto mdef = providers_->findModelDefinition(config_.default_provider, config_.default_model)) {
    if (mdef->badge.has_value() && !mdef->badge->empty()) {
      const std::string resolved = mdef->badge->resolve(isEnglish());
      if (!resolved.empty()) {
        out_text = utf::utf8ToWide(resolved);
        out_tone = mdef->badge->tone;
        return true;
      }
    }
  }
  return false;
}

std::wstring AppController::activeWorkspaceDisplayName() const {
  const std::wstring name = formatWorkspaceDisplayLabel(utf::wideToUtf8(active_workspace_w_));
  return name.empty() ? active_workspace_w_ : name;
}

std::wstring AppController::resolveAttachmentImagePath(std::string_view sha256_hex) const {
  if (!att_store_ || sha256_hex.empty()) return {};
  const auto p = att_store_->objectPath(sha256_hex);
  std::error_code ec;
  if (!std::filesystem::exists(p, ec) || ec) return {};
  return p.wstring();
}

bool AppController::hasCredentialRef(std::string_view ref) const {
  if (ref.empty()) return false;
  for (const auto& r : managed_cred_refs_) {
    if (r == ref) return true;
  }
  if (const char* env_v = std::getenv(std::string(ref).c_str()); env_v && *env_v) {
    return true;
  }
  return false;
}

int AppController::textFontSizePx() const noexcept {
  if (config_.font_size == "sm") return 13;
  if (config_.font_size == "md") return 14;
  if (config_.font_size == "lg") return 16;
  const int px = std::atoi(config_.font_size.c_str());
  if (px >= 10 && px <= 22) return px;
  return 14;
}

float AppController::resolvedBodyFontSize() const noexcept {
  return static_cast<float>(textFontSizePx());
}

int AppController::codeFontSizePx() const noexcept {
  return std::clamp(config_.code_font_size, 10, 16);
}

int AppController::terminalFontSizePx() const noexcept {
  return std::clamp(config_.terminal_font_size, 10, 20);
}

std::wstring AppController::resolvedCodeFontFamilyW() const {
  const std::string primary = extractPrimaryFontFamily(config_.code_font_family);
#ifdef _WIN32
  return primary.empty() ? std::wstring(L"Consolas") : utf::utf8ToWide(primary);
#else
  return primary.empty() ? std::wstring(L"Cascadia Mono") : utf::utf8ToWide(primary);
#endif
}

std::wstring AppController::resolvedTerminalFontFamilyW() const {
  const std::string primary = extractPrimaryFontFamily(config_.terminal_font_family);
#ifdef _WIN32
  return primary.empty() ? std::wstring(L"Consolas") : utf::utf8ToWide(primary);
#else
  return primary.empty() ? std::wstring(L"Cascadia Mono") : utf::utf8ToWide(primary);
#endif
}

void AppController::toggleDarkTheme() { setThemePreference(config_.dark_theme ? "light" : "dark"); }
void AppController::setDarkTheme(bool dark) { setThemePreference(dark ? "dark" : "light"); }

// 命令行 --theme 临时覆盖主题，仅作用于当前进程视觉与窗口外观，不改写用户持久化配置
void AppController::setTransientThemeOverride(bool dark) {
  transient_theme_override_ = true;
  config_.dark_theme = dark;
  applyDshThemeTokens(config_.dark_theme, config_.text_font_family, config_.code_font_family);
  if (auto* w = el::currentWindow()) {
    w->setChromeAppearance(config_.dark_theme,
                           config_.dark_theme ? el::Color(0xFF2A2A2Eu) : el::Color(0xFFDCE1EAu));
  }
  if (ui_plugin_host_) ui_plugin_host_->notifyUiContextChanged();
  notifyUiChanged();
}

void AppController::applyCurrentThemeToUi() {
  config_.dark_theme = (config_.theme_preference == "system")
                           ? queryInitialSystemDarkMode()
                           : (config_.theme_preference != "light");
  applyDshThemeTokens(config_.dark_theme, config_.text_font_family, config_.code_font_family);
  if (auto* w = el::currentWindow()) {
    w->setChromeAppearance(config_.dark_theme,
                           config_.dark_theme ? el::Color(0xFF2A2A2Eu) : el::Color(0xFFDCE1EAu));
  }
}

void AppController::setThemePreference(std::string pref) {
  transient_theme_override_ = false;
  config_.theme_preference = std::move(pref);
  applyCurrentThemeToUi();
  if (ui_plugin_host_) ui_plugin_host_->notifyUiContextChanged();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::toggleDock() { setDockOpen(!dock_state_.isExpanded()); }

void AppController::setDockOpen(bool open) {
  dock_state_.setExpanded(open);
  if (!open) dock_focused_ = false;
  else dock_focused_ = true;
  notifyUiChanged();
}

void AppController::toggleDockFullscreen() {
  dock_state_.setFullscreen(!dock_state_.isFullscreen());
  if (dock_state_.isExpanded()) dock_focused_ = true;
  notifyUiChanged();
}

void AppController::setDockWidth(float width, bool persist) {
  // 按当前窗口宽度动态限幅，保护中间聊天主区至少 400px 且右侧栏不超过 70%
  const float raw_w = el::currentWindow() ? el::currentWindow()->size().w : 0.f;
  const float win_w = (raw_w > 0.f) ? raw_w : 1440.f;
  const float sb_w = sidebar_open_ ? sidebarWidth() : 0.f;
  const float max_w = std::max(300.f, std::min(win_w * 0.70f, win_w - sb_w - 400.f));
  config_.dock_width = std::clamp(width, 300.f, max_w);
  notifyUiChanged();
  if (persist && !splitterLiveDraggingFlag()) persistConfigAsync();
}

void AppController::setChatContentWidth(float width, bool persist) {
  config_.chat_content_width = (width <= 1.f) ? 0.f : std::clamp(width, 640.f, 2400.f);
  notifyUiChanged();
  if (persist) persistConfigAsync();
}

void AppController::saveSessionScrollState(const std::string& session_id, float offset, bool sticking) {
  if (session_id.empty()) return;
  session_scroll_memory_[session_id] = SessionScrollMemory{std::max(0.f, offset), sticking};
}

std::optional<AppController::SessionScrollMemory> AppController::savedSessionScrollState(
    const std::string& session_id) const {
  if (session_id.empty()) return std::nullopt;
  auto it = session_scroll_memory_.find(session_id);
  if (it == session_scroll_memory_.end()) return std::nullopt;
  return it->second;
}

void AppController::setActivePage(MainPage page) {
  if (active_page_ != page && page != MainPage::Chat) session_panel_overlay_open_ = false;
  active_page_ = page;
  if (page != MainPage::PluginPage) active_plugin_page_id_.clear();
  publishHostEvent("active_page_changed", buildActivePageJson());
  notifyUiChanged();
}
void AppController::setConversationTab(ConversationTab tab) {
  if (conversation_tab_ == tab) return;
  conversation_tab_ = tab;
  if (tab != ConversationTab::Chat) session_panel_overlay_open_ = false;
  if (tab == ConversationTab::Trajectory) {
    loadActiveTrajectoryAsync();
  } else {
    offloadTrajectoryRowsAsync();
  }
  notifyUiChanged();
}
void AppController::setSettingsOpen(bool open) {
  const bool opening = open && !settings_open_;
  settings_open_ = open;
  if (opening) {
    syncExternalSharedConfigIfNeeded();
    if (account_ctrl_->snapshot().signed_in) refreshAccountDetails();
    if (settings_section_ == SettingsSection::Presets) reloadAgentPresets();
  }
  notifyUiChanged();
}
void AppController::openSettings(SettingsSection section) {
  settings_section_ = section;
  settings_open_ = true;
  syncExternalSharedConfigIfNeeded();
  if (section == SettingsSection::Account && account_ctrl_->snapshot().signed_in) {
    refreshAccountDetails();
  } else if (section == SettingsSection::Presets) {
    reloadAgentPresets();
  }
  notifyUiChanged();
}

void AppController::setSettingsSection(SettingsSection section) {
  settings_section_ = section;
  const auto& snap = account_ctrl_->snapshot();
  if (section == SettingsSection::Account && snap.signed_in &&
      !snap.balance.has_value() && !snap.loading_balance) {
    refreshAccountDetails();
  } else if (section == SettingsSection::Presets) {
    reloadAgentPresets();
  }
  notifyUiChanged();
}

void AppController::openPluginsPage(std::string focus_plugin_id) {
  // 关闭设置弹窗并切换到主界面插件管理页
  settings_open_ = false;
  active_page_ = MainPage::Plugins;
  active_plugin_page_id_.clear();
  pending_focus_plugin_id_ = std::move(focus_plugin_id);
  syncExternalSharedConfigIfNeeded();
  notifyUiChanged();
}

std::string AppController::consumePendingFocusPluginId() {
  std::string id;
  id.swap(pending_focus_plugin_id_);
  return id;
}

void AppController::toggleExperimentalPlugin(std::string_view key) {
  std::string pid(key);
  if (key == "voice") pid = "voice-input";
  else if (key == "index") pid = "plugin-market";
  else if (key == "review") pid = "auto-review";
  if (plugin_mgr_) {
    setPluginEnabledUi(pid, !plugin_mgr_->isActive(pid));
  }
}

void AppController::setDefaultPermissionMode(std::string mode) {
  // 设置页默认权限仅作用于后续新建会话，不改写当前或已有历史会话
  config_.default_permission_mode = agent::normalizePermissionPreset(mode);
  const auto parsed = agent::sandboxModeForPermissionPreset(config_.default_permission_mode);
  const std::string policy = agent::approvalPolicyForPermissionPreset(config_.default_permission_mode);
  if (world_registry_) world_registry_->setDefaultSandboxMode(parsed);
  if (active_session_id_.empty() && !staged_permission_mode_.has_value()) {
    resolveActiveWorld();
  }
  if (session_mgr_) {
    auto def = session_mgr_->defaultAgentOptions();
    def.permission_preset = config_.default_permission_mode;
    def.sandbox_mode = parsed;
    def.approval_policy = policy;
    session_mgr_->setDefaultAgentOptions(std::move(def));
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setShortcutsModalOpen(bool open) {
  shortcuts_modal_open_ = open;
  if (!open) shortcut_recording_ = false;
  notifyUiChanged();
}

void AppController::setCustomShortcut(std::string command_id, const el::KeyChord& chord) {
  const std::string serialized = serializeKeyChord(chord);
  el::KeyChord def_chord;
  for (const auto& entry : shortcutCatalog()) {
    if (command_id == entry.id) {
      def_chord = entry.default_chord;
      break;
    }
  }
  if (chord == def_chord) {
    config_.custom_shortcuts.erase(command_id);
  } else {
    config_.custom_shortcuts[std::move(command_id)] = serialized;
  }
  applyShortcutBindings();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::resetCustomShortcut(std::string command_id) {
  config_.custom_shortcuts.erase(command_id);
  applyShortcutBindings();
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::resetAllCustomShortcuts() {
  config_.custom_shortcuts.clear();
  applyShortcutBindings();
  status_banner_ = std::wstring(tr(L"已恢复默认快捷键", L"Default shortcuts restored"));
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::applyShortcutBindings() {
  applyAppShortcutBindings(shared_from_this());
}

void AppController::openChatLink(std::wstring_view url, std::wstring_view base_dir) {
  if (url.empty()) return;
  const bool is_http = url.starts_with(L"http://") || url.starts_with(L"https://");
  if (is_http) {
    if (config_.link_opening == "sidebar") {
      openBrowserInDock(std::wstring(url));
    } else {
      openExternalPath(url);
    }
    return;
  }

  const bool is_remote = isActiveWorkspaceRemote();
  if (auto parsed = parseMarkdownFileLink(url, is_remote); parsed.has_value()) {
    std::wstring target_path = std::move(parsed->path);
    if (!base_dir.empty()) {
      const bool is_abs_posix = !target_path.empty() && target_path.front() == L'/';
      const std::filesystem::path fs_p(target_path);
      if (is_remote) {
        if (!is_abs_posix) {
          std::wstring joined(base_dir);
          if (!joined.empty() && joined.back() != L'/') joined.push_back(L'/');
          joined += target_path;
          target_path = std::filesystem::path(joined).lexically_normal().generic_wstring();
        }
      } else if (fs_p.is_relative()) {
        target_path = (std::filesystem::path(base_dir) / fs_p).lexically_normal().wstring();
      }
    }
    openWorkspaceFileInDock(target_path, parsed->line);
    return;
  }

  openExternalPath(url);
}

std::wstring AppController::resolveChatInlineCodeLink(int turn, std::wstring_view code) const {
  if (code.empty() || code.size() > 512) return {};
  for (wchar_t c : code) {
    if (std::iswspace(c)) return {};
  }
  const bool is_remote = isActiveWorkspaceRemote();
  auto parsed = parseMarkdownFileLink(code, is_remote);
  if (!parsed || parsed->path.empty()) return {};

  // 将工作区内绝对路径统一剥离工作区前缀，避免 deliverables 绝对路径与 changed_files 相对路径误判重名歧义
  const std::string ws_utf8 = activeWorkspaceUtf8();
  auto canonicalTurnKey = [&](std::wstring_view p) {
    const std::string stripped = stripWorkspacePrefixUtf8(utf::wideToUtf8(p), ws_utf8);
    return normalizeFileLookupKey(utf::utf8ToWide(stripped));
  };

  const std::wstring norm_query = canonicalTurnKey(parsed->path);

  // 1. 优先匹配同轮产出/变更/交付文件（精确路径或唯一文件名匹配）
  std::wstring turn_match;
  std::wstring turn_match_key;
  bool turn_ambiguous = false;
  auto considerCandidate = [&](const std::wstring& cand_path) {
    if (cand_path.empty() || turn_ambiguous) return;
    const std::wstring cand_key = canonicalTurnKey(cand_path);
    const std::wstring leaf_key = normalizeFileLookupKey(extractFileLeafName(cand_path));
    if (cand_key != norm_query && leaf_key != norm_query) return;
    if (turn_match.empty()) {
      turn_match = cand_path;
      turn_match_key = cand_key;
    } else if (turn_match_key != cand_key) {
      turn_ambiguous = true;
    }
  };

  for (const auto& it : active_items_) {
    if (it.turn == turn && it.kind == ChatDisplayItem::Kind::TurnTail) {
      for (const auto& d : it.deliverables) considerCandidate(d.path);
      for (const auto& cf : it.changed_files) considerCandidate(cf.rel_path);
      break;
    }
  }
  if (!turn_ambiguous && !turn_match.empty()) {
    return encodeFileLinkUrl(turn_match, parsed->line);
  }

  // 2. 查当前工作区 O(1) 文件索引（精确相对路径或唯一带扩展名文件名）
  if (std::wstring ws_rel = dock_state_.resolveWorkspaceFileMention(parsed->path); !ws_rel.empty()) {
    return encodeFileLinkUrl(ws_rel, parsed->line);
  }

  // 3. 本地模式下，仅对明确本地盘符/POSIX 绝对路径且含扩展名做探测（拒绝 Windows UNC 路径防 SMB 阻塞 UI 线程）
  if (!is_remote && hasFileExtension(extractFileLeafName(parsed->path))) {
    const std::wstring& p = parsed->path;
#if defined(_WIN32)
    const bool is_safe_local_abs =
        p.size() >= 3 && ((p[0] >= L'a' && p[0] <= L'z') || (p[0] >= L'A' && p[0] <= L'Z')) &&
        p[1] == L':' && (p[2] == L'/' || p[2] == L'\\');
#else
    const bool is_safe_local_abs = !p.empty() && p[0] == L'/';
#endif
    if (is_safe_local_abs) {
      std::error_code ec;
      const auto native_p = compat::toNativeLongPath(std::filesystem::path(p));
      if (std::filesystem::is_regular_file(native_p, ec) && !ec) {
        return encodeFileLinkUrl(p, parsed->line);
      }
    }
  }
  return {};
}

uint64_t AppController::chatInlineCodeResolverKey() const noexcept {
  uint64_t h = chat_view_generation_ * 1099511628211ull;
  h ^= dock_state_.workspaceFilesVersion() + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
  return h;
}

void AppController::setTrajectoryFilter(std::wstring text) { trajectory_filter_ = std::move(text); notifyUiChanged(); }
void AppController::setScheduleFilterStatus(std::wstring status) { schedule_filter_status_ = std::move(status); notifyUiChanged(); }
void AppController::setScheduleSearchQuery(std::wstring q) { schedule_search_query_ = std::move(q); notifyUiChanged(); }
void AppController::setComposerDraft(std::wstring text) { composer_draft_ = std::move(text); notifyUiChanged(); }

void AppController::setModelSelection(std::string provider, std::string model, std::string effort) {
  config_.default_provider = std::move(provider);
  config_.default_model = std::move(model);
  config_.default_reasoning_effort = std::move(effort);
  rebuildModelAndEffortOptions();
  if (auto ag = findLiveAgentFor(active_session_id_)) {
    llm::ModelSelection sel;
    sel.provider = config_.default_provider;
    sel.model = config_.default_model;
    sel.reasoning_effort = config_.default_reasoning_effort;
    if (auto mdef = providers_->findModelDefinition(sel.provider, sel.model)) {
      sel.max_tokens = mdef->max_tokens;
    }
    ag->setModelSelection(sel);
  }
  if (session_mgr_) {
    auto def = session_mgr_->defaultAgentOptions();
    def.selection.provider = config_.default_provider;
    def.selection.model = config_.default_model;
    def.selection.reasoning_effort = config_.default_reasoning_effort;
    session_mgr_->setDefaultAgentOptions(std::move(def));
  }
  notifyUiChanged();
  persistConfigAsync();
}

void AppController::setReasoningEffort(std::string effort) {
  setModelSelection(config_.default_provider, config_.default_model, std::move(effort));
}

std::string AppController::activeSessionPermissionMode() const {
  const bool auto_on = plugin_mgr_ && plugin_mgr_->isActive("auto-review");
  std::string raw;
  if (active_session_id_.empty()) {
    raw = staged_permission_mode_.value_or(config_.default_permission_mode);
  } else if (auto it = pending_session_permission_overrides_.find(active_session_id_);
             it != pending_session_permission_overrides_.end()) {
    raw = it->second;
  } else if (!active_session_permission_mode_.empty()) {
    raw = active_session_permission_mode_;
  } else {
    // 已有历史会话在异步投影完成前或无权限事件时回退组合基线 workspace-write，不套用设置页全局默认权限
    raw = "workspace-write";
  }
  std::string norm = agent::normalizePermissionPreset(raw);
  if (norm == "auto" && !auto_on) norm = "danger-full-access";
  return norm;
}

void AppController::setSandboxMode(std::string mode) {
  // 输入框底部权限选择器与 /permission 仅作用于当前会话，不改写设置页全局默认权限
  const std::string norm = agent::normalizePermissionPreset(mode);

  if (active_session_id_.empty()) {
    staged_permission_mode_ = norm;
  } else {
    active_session_permission_mode_ = norm;
    auto ag = findLiveAgentFor(active_session_id_);
    if (ag) {
      pending_session_permission_overrides_.erase(active_session_id_);
      ag->setPermissionPreset(norm);
    } else {
      // 冷打开的历史会话尚未挂载写句柄：暂存会话级覆盖，首次发消息 attachForWrite 后立即落盘生效
      pending_session_permission_overrides_[active_session_id_] = norm;
    }
  }
  resolveActiveWorld();
  notifyUiChanged();
}

void AppController::togglePlanMode() {
  const std::string cur_p = active_session_id_.empty() ? heroSelectedPreset() : active_session_preset_id_;
  if (!plan_mode_) {
    if (auto desc = agent::AgentPresetRegistry::shared().find(cur_p); desc && !desc->allow_plan_mode) {
      status_banner_ = std::wstring(tr(L"当前预设模式未启用 Plan 模式", L"Plan mode is disabled in this preset"));
      notifyUiChanged();
      return;
    }
  }
  plan_mode_ = !plan_mode_;
  if (auto ag = findLiveAgentFor(active_session_id_)) ag->setPlanMode(plan_mode_);
  notifyUiChanged();
}

void AppController::persistConfigAsync() {
  auto cfg_copy = config_;
  auto store = config_store_;
  auto strand_upd = strand_update_fields_;
  auto self = shared_from_this();
  pending_config_saves_.fetch_add(1, std::memory_order_acq_rel);
  persist_strand_->post([self, store, strand_upd, cfg_copy = std::move(cfg_copy)]() mutable {
    // 严格复用 persist_strand_ 已提交的最新更新渠道，杜绝设置保存与渠道切换并发覆写
    if (strand_upd && strand_upd->active) {
      cfg_copy.update_channel = strand_upd->channel;
      cfg_copy.update_channel_unlocked = strand_upd->unlocked;
    }
    (void)store->save(cfg_copy);
    self->pending_config_saves_.fetch_sub(1, std::memory_order_acq_rel);
  });
}

void AppController::persistWorkspaceSnapshotAsync() {
  auto snap_copy = workspace_snapshot_;
  auto ws = workspace_store_;
  persist_strand_->post([ws, snap_copy = std::move(snap_copy)]() { (void)ws->save(snap_copy); });
}

void AppController::copyToClipboard(std::wstring_view text) {
  el::platform().setClipboardText(text);
  status_banner_ = std::wstring(tr(L"已复制到剪贴板", L"Copied to clipboard"));
  notifyUiChanged();
}

void AppController::requestAppQuit(std::function<void()> on_need_focus, std::function<void()> do_quit) {
  if (quit_confirm_open_) {
    if (on_need_focus) on_need_focus();
    return;
  }

  bool has_active = hasAnyActiveRun() || isAgentRunning();
  if (!has_active) {
    for (const auto& r : sessions_) {
      if (isSessionRunningLive(r.id)) {
        has_active = true;
        break;
      }
    }
  }

  bool has_scheduled = false;
  if (schedule_service_) {
    for (const auto& t : schedule_service_->list()) {
      if (!t.finished && !t.paused) {
        has_scheduled = true;
        break;
      }
    }
  }

  if (!has_active && !has_scheduled) {
    if (do_quit) do_quit();
    return;
  }

  quit_confirm_open_ = true;
  quit_confirm_active_tasks_ = has_active;
  quit_confirm_scheduled_tasks_ = has_scheduled;
  quit_confirm_callback_ = std::move(do_quit);
  if (on_need_focus) on_need_focus();
  notifyUiChanged();
}

void AppController::confirmAppQuit() {
  auto cb = std::move(quit_confirm_callback_);
  quit_confirm_open_ = false;
  quit_confirm_active_tasks_ = false;
  quit_confirm_scheduled_tasks_ = false;
  quit_confirm_callback_ = nullptr;
  notifyUiChanged();
  if (cb) cb();
}

void AppController::loadPersistedUiState() {
  const auto path = dsh_home_ / "storages" / "ui_chat_state.json";
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) return;
  try {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return;
    const auto j = nlohmann::json::parse(ifs);
    if (!j.is_object()) return;
    if (j.contains("sessionPanelPinned") && j["sessionPanelPinned"].is_boolean()) {
      session_panel_pinned_ = j["sessionPanelPinned"].get<bool>();
    }
    if (j.contains("sessionPanelOrder") && j["sessionPanelOrder"].is_array()) {
      session_panel_section_order_.clear();
      for (const auto& s : j["sessionPanelOrder"]) {
        if (s.is_string()) session_panel_section_order_.push_back(s.get<std::string>());
      }
    }
    if (j.contains("actionCardNoticeDismissed") && j["actionCardNoticeDismissed"].is_boolean()) {
      action_card_notice_dismissed_ = j["actionCardNoticeDismissed"].get<bool>();
    }
    if (j.contains("voiceOnboardingSeen") && j["voiceOnboardingSeen"].is_boolean()) {
      voice_onboarding_seen_ = j["voiceOnboardingSeen"].get<bool>();
    }
    if (j.contains("drafts") && j["drafts"].is_object()) {
      for (const auto& [k, v] : j["drafts"].items()) {
        if (!v.is_object()) continue;
        SessionDraftState st;
        st.draft = utf::utf8ToWide(v.value("text", std::string{}));
        if (v.contains("attachments") && v["attachments"].is_array()) {
          for (const auto& a : v["attachments"]) {
            if (a.is_string()) st.attachments.push_back(utf::utf8ToWide(a.get<std::string>()));
          }
        }
        if (v.contains("quote") && v["quote"].is_object()) {
          PendingQuoteChip qc;
          qc.label = utf::utf8ToWide(v["quote"].value("label", v["quote"].value("preview", std::string{})));
          qc.content = utf::utf8ToWide(v["quote"].value("content", v["quote"].value("fullText", std::string{})));
          if (!qc.content.empty()) st.quote_chip = std::move(qc);
        }
        if (!st.draft.empty() || !st.attachments.empty() || st.quote_chip.has_value()) {
          session_drafts_[k] = std::move(st);
        }
      }
      restoreSessionDraft({});
    }
  } catch (...) {
  }
}

void AppController::persistUiPrefsJsonAsync() {
  if (!persist_strand_) return;
  nlohmann::json root;
  root["sessionPanelPinned"] = session_panel_pinned_;
  root["sessionPanelOrder"] = session_panel_section_order_;
  root["actionCardNoticeDismissed"] = action_card_notice_dismissed_;
  root["voiceOnboardingSeen"] = voice_onboarding_seen_;
  nlohmann::json drafts = nlohmann::json::object();
  for (const auto& [k, st] : session_drafts_) {
    nlohmann::json d = nlohmann::json::object();
    if (!st.draft.empty()) d["text"] = utf::wideToUtf8(st.draft);
    if (!st.attachments.empty()) {
      nlohmann::json arr = nlohmann::json::array();
      for (const auto& a : st.attachments) arr.push_back(utf::wideToUtf8(a));
      d["attachments"] = std::move(arr);
    }
    if (st.quote_chip.has_value()) {
      d["quote"] = {
          {"label", utf::wideToUtf8(st.quote_chip->label)},
          {"content", utf::wideToUtf8(st.quote_chip->content)},
      };
    }
    if (!d.empty()) drafts[k] = std::move(d);
  }
  root["drafts"] = std::move(drafts);

  const auto path = dsh_home_ / "storages" / "ui_chat_state.json";
  persist_strand_->post([path, payload = root.dump(2)]() {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    const auto tmp = path.wstring() + L".tmp";
    {
      std::ofstream ofs(std::filesystem::path(tmp), std::ios::binary | std::ios::trunc);
      if (!ofs) return;
      ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
    }
    std::filesystem::rename(std::filesystem::path(tmp), path, ec);
    if (ec) {
      std::filesystem::remove(path, ec);
      std::filesystem::rename(std::filesystem::path(tmp), path, ec);
    }
  });
}

void AppController::cancelAppQuit() {
  if (!quit_confirm_open_) return;
  quit_confirm_open_ = false;
  quit_confirm_active_tasks_ = false;
  quit_confirm_scheduled_tasks_ = false;
  quit_confirm_callback_ = nullptr;
  notifyUiChanged();
}

void AppController::setWorktreeUseBranchPrefix(bool use_prefix) {
  if (config_.worktree_use_branch_prefix == use_prefix) return;
  config_.worktree_use_branch_prefix = use_prefix;
  persistConfigAsync();
  notifyUiChanged();
}

void AppController::setComposerDropHovered(bool hovered) {
  if (composer_drop_hovered_ == hovered) return;
  composer_drop_hovered_ = hovered;
  notifyUiChanged();
}

bool AppController::isChatImportModalOpen() const noexcept {
  return ui_plugin_host_ && ui_plugin_host_->isChatImportModalOpen();
}

void AppController::closeChatImportModal() {
  if (ui_plugin_host_) ui_plugin_host_->closeChatImportModal();
}

void AppController::setMcpImportModalOpen(bool open) {
  if (mcp_import_modal_open_ == open) return;
  mcp_import_modal_open_ = open;
  if (!open) {
    mcp_import_busy_ = false;
    mcp_import_risk_open_ = false;
    mcp_import_risk_close_cb_ = {};
  }
  notifyUiChanged();
}

void AppController::setMcpImportRiskOpen(bool open, std::function<void()> close_cb) {
  mcp_import_risk_open_ = open;
  mcp_import_risk_close_cb_ = open ? std::move(close_cb) : std::function<void()>{};
}

namespace {

std::wstring trimWide(std::wstring_view s) {
  size_t b = 0;
  while (b < s.size() && std::iswspace(s[b])) ++b;
  size_t e = s.size();
  while (e > b && std::iswspace(s[e - 1])) --e;
  return std::wstring(s.substr(b, e - b));
}

std::wstring stripRecommendedLabel(std::wstring label) {
  const auto trimSuffix = [&](std::wstring_view suf) {
    if (label.size() > suf.size() && label.ends_with(suf)) {
      label.resize(label.size() - suf.size());
      label = trimWide(label);
    }
  };
  trimSuffix(L"(Recommended)");
  trimSuffix(L"（推荐）");
  return label;
}

void appendParagraphText(std::wstring& dst, std::wstring_view addition) {
  if (addition.empty()) return;
  while (!dst.empty() && std::iswspace(dst.back())) dst.pop_back();
  if (!dst.empty()) dst += L"\n\n";
  dst.append(addition);
}

}  // namespace

// 撤回提问卡片时将用户已答或修改的问题与答案按 answerBlockText 格式转入目标会话输入草稿（至多一次）
void AppController::preserveWithdrawnQuestionAnswers(
    const std::string& sid,
    const std::string& call_id,
    const std::vector<agent::UserQuestionItem>& questions) {
  if (call_id.empty() || !preserved_question_call_ids_.insert(call_id).second) return;
  auto it = question_wizard_drafts_.find(call_id);
  if (it == question_wizard_drafts_.end()) return;
  QuestionWizardDraft draft = std::move(it->second);
  question_wizard_drafts_.erase(it);

  const bool en = isEnglish();
  std::wstring combined;
  for (size_t i = 0; i < questions.size(); ++i) {
    const std::wstring custom = (i < draft.custom_inputs.size()) ? trimWide(draft.custom_inputs[i]) : std::wstring{};
    const bool touched = (i < draft.touched.size() && draft.touched[i]);
    const bool changed = !custom.empty() || touched;
    if (i >= draft.cur_idx && !changed) continue;

    std::vector<std::wstring> values;
    if (custom.empty() || questions[i].multi_select) {
      if (i < draft.answers.size()) {
        for (const auto& sel : draft.answers[i]) {
          std::wstring clean = stripRecommendedLabel(trimWide(sel));
          if (!clean.empty()) values.push_back(std::move(clean));
        }
      }
    }
    if (!custom.empty()) values.push_back(custom);
    if (values.empty()) continue;

    const std::wstring q_w = utf::utf8ToWide(questions[i].question);
    const std::wstring h_w = utf::utf8ToWide(questions[i].header);
    const std::wstring heading = (!h_w.empty() && h_w != q_w) ? (h_w + L" — " + q_w) : q_w;
    std::wstring joined;
    for (size_t k = 0; k < values.size(); ++k) {
      if (k > 0) joined += L", ";
      joined += values[k];
    }
    const std::wstring block = heading + L"\n" + (en ? L"Answer: " : L"回答：") + joined;
    if (!combined.empty()) combined += L"\n\n";
    combined += block;
  }

  if (combined.empty()) return;
  if (sid == active_session_id_) {
    appendParagraphText(composer_draft_, combined);
    saveCurrentSessionDraft();
  } else {
    const std::string key = sid.empty() ? "__hero__" : sid;
    appendParagraphText(session_drafts_[key].draft, combined);
    persistUiPrefsJsonAsync();
  }
  notifyUiChanged();
}

// 排队条目在行内编辑期间被认领/移除时，将已改动且未保存的文本段落式追加到所属会话输入框草稿末尾
void AppController::preserveUnsavedQueuedEditToComposer(std::string sid, std::wstring unsaved_text) {
  if (trimWide(unsaved_text).empty()) return;
  if (sid == active_session_id_) {
    appendParagraphText(composer_draft_, unsaved_text);
    saveCurrentSessionDraft();
  } else {
    const std::string key = sid.empty() ? "__hero__" : sid;
    appendParagraphText(session_drafts_[key].draft, unsaved_text);
    persistUiPrefsJsonAsync();
  }
  notifyUiChanged();
}

}  // namespace dsh::ui
