#include "ui/state/app_controller.h"
#include "ui/state/app_controller_internal.h"

#include "ui/widgets/markdown_image_cache.h"
#include "ui/views/plugins/cua_pip_window.h"

#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/multi/team_service.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
#include "agent/system_prompt.h"
#include "agent/subagent_events.h"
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
#include "plugin/builtins/telemetry_otel_plugin.h"
#include "plugin/desktop/desktop_builtins.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/connector_account_service.h"
#include "ui/model/session_projector.h"
#include "ui/state/connectors_controller.h"
#include "ui/state/dock_file_ops.h"
#include "ui/state/session_log_ops.h"
#include "ui/theme/dsh_theme.h"
#include "ui/theme/shortcut_catalog.h"
#include "update/update_installer.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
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
      workspace_registry_(std::make_shared<agent::WorkspaceRegistry>(dsh_home_)),
      cred_store_(std::make_shared<compat::CredentialStore>(dsh_home_)),
      config_store_(std::make_shared<compat::ConfigStore>(dsh_home_)),
      att_store_(std::make_shared<compat::AttachmentStore>(dsh_home_)),
      pool_(4),
      persist_strand_(SerialStrand::create(pool_)),
      interaction_gate_(std::make_shared<InteractionGate>()),
      account_ctrl_(std::make_shared<AccountController>(http_, cred_store_, pool_)),
      providers_(std::make_shared<llm::ProviderRegistry>(
          http_, cred_store_, account_ctrl_->service(), att_store_, dsh_home_)),
      schedule_service_(std::make_shared<agent::ScheduleService>(dsh_home_ / "storages", bus_)),
      prompt_live_settings_(std::make_shared<agent::PromptLiveSettings>()) {
  // Registry 是 workspace 唯一真源：构造即打开 v3（含 v2 迁移/恢复）。打开/加载失败必须显式拒绝 UI 启动，
  // 不能带着空快照继续扫描会话或回退 cwd 分组；这里记录错误后提前结束构造，由桌面入口呈现错误并退出。
  if (auto ws_open = workspace_registry_->open(); !ws_open) {
    workspace_registry_startup_error_ = ws_open.error().message;
    DSH_LOG_ERROR("workspace", "Workspace registry open failed; UI startup rejected: " + ws_open.error().message);
    return;
  }
  // 仅 Windows 安装版/便携桌面进程注入安装目录；开发构建不设守卫，避免误伤构建目录内的工作区。
  if (const auto install_dir = update::currentInstallationDirectory(); !install_dir.empty()) {
    if (auto set_dir = workspace_registry_->setInstallationDirectory(utf::wideToUtf8(install_dir.wstring())); !set_dir) {
      workspace_registry_startup_error_ = set_dir.error().message;
      DSH_LOG_ERROR("workspace", "Invalid installation directory configuration: " + set_dir.error().message);
      return;
    }
  }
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
  workspace_registry_->bindSessionRuntime(session_store_, session_mgr_, bus_);
  session_mgr_->setRunningJobCheck([](std::string_view sid) {
    const auto jobs = exec::BackgroundJobManager::shared().listJobs(sid);
    return std::any_of(jobs.begin(), jobs.end(), [](const auto& job) { return job.isRunning(); });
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
    agent::applyCompactionBasicConfig(def_opts.context_gov, config_.compaction_basic, config_.compaction_basic_valid,
                                      config_.compaction_basic_error);
    def_opts.preset = defaultAgentPreset();
    def_opts.permission_preset = agent::normalizePermissionPreset(config_.default_permission_mode);
    def_opts.sandbox_mode = init_sandbox;
    def_opts.approval_policy = agent::approvalPolicyForPermissionPreset(def_opts.permission_preset);
    def_opts.session_log_upload_enabled = config_.session_log_upload_enabled;
    def_opts.disable_progress_updates = config_.progress_updates_disabled;
    def_opts.include_harness_identity = config_.include_harness_identity;
    def_opts.include_runtime_context = config_.include_runtime_context;
    def_opts.prompt_live_settings = prompt_live_settings_;
    def_opts.workspace_root = utf::wideToUtf8(active_workspace_w_);
    def_opts.ui_locale = config_.language;
    def_opts.workspace_registry = workspace_registry_;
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
  exec::registerBuiltinTools(*tools_, init_local_world, http_, schedule_service_, session_mgr_, world_registry_);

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
      bumpAuxiliaryUiVersion();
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
      [home = dsh_home_, gate = interaction_gate_](const agent::SessionDisposedNotice& ev) {
        exec::ObservedFileTracker::shared().clearSession(ev.session_id);
        exec::BackgroundJobManager::shared().killSessionJobs(ev.session_id);
        exec::purgeOfficeOutputsForSession(home, ev.session_id);
        if (gate) gate->clearSessionAlwaysAllow(ev.session_id);
      });
  workspace_session_deleted_sub_ = bus_->subscribe<agent::WorkspaceSessionDeletedNotice>(
      [this, ui_alive](const agent::WorkspaceSessionDeletedNotice& ev) {
        if (!ui_alive->load(std::memory_order_acquire)) return;
        const auto ids = ev.session_ids;
        postUi([this, ui_alive, ids]() {
          if (!ui_alive->load(std::memory_order_acquire)) return;
          removeDeletedSessionRows(ids);
        }, el::PostScope::Recompose);
      });
  session_created_sub_ = bus_->subscribe<agent::SessionCreatedNotice>(
      [this, ui_alive](const agent::SessionCreatedNotice& ev) {
        if (ev.is_subagent || !ui_alive->load(std::memory_order_acquire)) return;
        const std::string sid = ev.session_id;
        const std::string creator_workspace_id = ev.creator_workspace_id;
        postUi([this, ui_alive, sid, creator_workspace_id]() {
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
            upsertSessionRow(std::move(row), true);
            // 仅显式 creator（UI 首轮）可归属；ScheduleService/插件/后台事件 creator 为空，保持未分组，绝不按 active workspace 猜测。
            if (!creator_workspace_id.empty()) attachSessionToWorkspaceById(sid, creator_workspace_id);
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
                // 父轮次结束不等于子代理结束：计数由 SubagentLifecycleNotice 的权威值更新，不能在此清零。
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
  subagent_lifecycle_sub_ = bus_->subscribe<agent::SubagentLifecycleNotice>(
      [this, ui_alive](const agent::SubagentLifecycleNotice& ev) {
        if (!ui_alive->load(std::memory_order_acquire)) return;
        postUi([this, ui_alive, notice = ev]() mutable {
          if (!ui_alive->load(std::memory_order_acquire)) return;
          // 事件只写共享目录；行计数、活动血缘和面板都不再各自维护第二套事实。
          if (subagent_catalog_store_.noteLifecycle(notice)) {
            syncSubagentCatalogDerived();
            bumpSidebarSearchRev();
          }
        }, el::PostScope::Recompose);
      });
  // 插件启停会改变哪些任务覆盖行存在：版本前进并触发设置页/插件页重新读取快照。
  plugin_state_changed_sub_ = bus_->subscribe<plugin::PluginStateChangedEvent>(
      [this, ui_alive](const plugin::PluginStateChangedEvent&) {
        if (!ui_alive->load(std::memory_order_acquire)) return;
        postUi([this, ui_alive]() {
          if (!ui_alive->load(std::memory_order_acquire)) return;
          bumpAuxiliaryUiVersion();
          notifyUiChanged();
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
  workspace_session_deleted_sub_.reset();
  plugin_state_changed_sub_.reset();
  if (auto* plat = el::platformOrNull()) {
    plat->setSystemPreferencesChangedHandler(nullptr);
  }
  ui_rev_state_.reset();
  chat_stream_rev_state_.reset();
  title_updated_sub_.reset();
  ui_plugin_host_.reset();
  // 先彻底停机并销毁 CUA 悬浮窗及 15fps 投屏工作线程，再停机插件后端，防止退出期访问已停机 WGC 管理器或悬空 el::App*
  if (cua_pip_) {
    cua_pip_->shutdown();
    cua_pip_.reset();
  }
  if (plugin_mgr_) {
    plugin_mgr_->shutdownAll();
  }
  connectors_ctrl_.reset();
  dock_state_.persistCurrentSessionLayout();
  dock_state_.closeAllTerminals();
  dock_state_.closeAllBrowsers();
  pool_.shutdown();
}

void AppController::bindAuxApp(el::App* app) {
  if (!cua_pip_) cua_pip_ = std::make_unique<CuaPipController>(app);
  else cua_pip_->setApp(app);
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
  auto gate_banner_setter = [](std::string_view, std::wstring) {
    // 审批与提问卡片直接由输入框席位承载，无需额外横幅回调
  };
  auto account_banner_setter = [weak_self](std::wstring msg) {
    if (auto s = weak_self.lock(); s && !msg.empty()) {
      s->showSidebarToast(std::move(msg), ToastTone::Neutral);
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


}  // namespace dsh::ui
