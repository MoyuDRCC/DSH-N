#include "ui/state/app_controller.h"

#include "agent/agent_loop.h"
#include "agent/multi/team_service.h"
#include "agent/session_manager.h"
#include "agent/surface.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/attachments.h"
#include "compat/session_store.h"
#include "plugin/services/action_cards_service.h"
#include "plugin/services/cua_service.h"
#include "plugin/services/forge_service.h"
#include "plugin/services/session_ext_services.h"
#include "plugin/services/voice_input_service.h"
#include "plugin/services/worktree_service.h"
#include "ui/state/connectors_controller.h"
#include "ui/views/plugins/cua_pip_window.h"

#include <algorithm>
#include <cwctype>

namespace dsh::ui {

bool AppController::defaultTeamModeEnabled() const noexcept {
  if (!plugin_mgr_) return false;
  if (auto svc = plugin_mgr_->services().get<agent::TeamService>()) {
    return svc->defaultEnabled();
  }
  return false;
}

void AppController::applyTeamDefaultPreference(bool enabled) {
  config_.agent_team_default_enabled = enabled;
  auto& st = config_.plugins["subagent"];
  if (!st.config.is_object()) st.config = nlohmann::json::object();
  st.config["team_default_enabled"] = enabled;
  if (plugin_mgr_) {
    if (auto svc = plugin_mgr_->services().get<agent::TeamService>()) {
      svc->setDefaultEnabled(enabled);
    }
  }
  persistConfigAsync();
}

bool AppController::canConfigureTeamMode() const noexcept {
  if (active_subagent_lineage_.is_subagent) return false;
  const std::string preset = active_session_id_.empty() ? heroSelectedPreset() : active_session_preset_id_;
  if (preset == "minimal") return false;
  return plugin_mgr_ && plugin_mgr_->isActive("subagent");
}

bool AppController::isTeamModeEnabled() const noexcept {
  if (!canConfigureTeamMode()) return false;
  if (active_session_id_.empty()) {
    return staged_team_mode_.value_or(defaultTeamModeEnabled());
  }
  return active_team_projection_.enabled;
}

void AppController::requestSetTeamMode(bool enabled) {
  if (!canConfigureTeamMode()) return;
  if (isTeamModeEnabled() == enabled) return;

  // 已进入对话轮次的会话关闭团队协作前，弹出独立于模型菜单生命周期的二次确认弹窗
  if (!enabled && !active_session_id_.empty() && (active_turn_count_ > 0 || isAgentRunning())) {
    pending_team_disable_session_id_ = active_session_id_;
    notifyUiChanged();
    return;
  }
  commitSetTeamMode(active_session_id_, enabled);
}

void AppController::confirmDisableTeamMode() {
  if (!pending_team_disable_session_id_.has_value()) return;
  std::string target_sid = std::move(*pending_team_disable_session_id_);
  pending_team_disable_session_id_.reset();
  commitSetTeamMode(std::move(target_sid), false);
}

void AppController::cancelDisableTeamMode() {
  if (!pending_team_disable_session_id_.has_value()) return;
  pending_team_disable_session_id_.reset();
  notifyUiChanged();
}

void AppController::commitSetTeamMode(std::string target_session_id, bool enabled) {
  if (target_session_id.empty()) {
    staged_team_mode_ = enabled;
    active_team_projection_.enabled = enabled;
    applyTeamDefaultPreference(enabled);
    notifyUiChanged();
    return;
  }

  const bool prev_enabled = active_team_projection_.enabled;
  if (target_session_id == active_session_id_) {
    active_team_projection_.enabled = enabled;
    notifyUiChanged();
  }

  std::filesystem::path log_path;
  if (target_session_id == active_session_id_ && !active_log_path_.empty()) {
    log_path = active_log_path_;
  } else {
    auto it = std::find_if(sessions_.begin(), sessions_.end(),
                           [&](const SessionListRow& r) { return r.id == target_session_id; });
    if (it != sessions_.end()) log_path = it->log_path;
  }

  auto self = shared_from_this();
  sessionStrandFor(target_session_id)->post([self, target_session_id, enabled, prev_enabled, log_path]() {
    auto rollbackWithError = [&](const std::string& reason) {
      const std::wstring msg =
          (self->liveProjectionPrefs().english
               ? L"Could not confirm the agent teamwork setting was saved. Try again: "
               : L"无法确认智能体团队协作设置已保存，请重试：") +
          utf::utf8ToWide(reason);
      self->postUi([self, target_session_id, prev_enabled, msg]() {
        if (self->active_session_id_ == target_session_id) {
          self->active_team_projection_.enabled = prev_enabled;
        }
        self->showSidebarToast(msg, ToastTone::Warning);
      }, el::PostScope::Recompose);
    };

    if (self->session_mgr_ && self->session_mgr_->findLiveSession(target_session_id)) {
      if (self->plugin_mgr_) {
        if (auto svc = self->plugin_mgr_->services().get<agent::TeamService>()) {
          auto res = svc->setEnabled(target_session_id, enabled);
          if (!res) {
            rollbackWithError(res.error().message);
          } else {
            self->postUi([self, enabled]() { self->applyTeamDefaultPreference(enabled); },
                         el::PostScope::Recompose);
          }
          return;
        }
      }
    }

    if (log_path.empty()) {
      rollbackWithError("Session log path unavailable");
      return;
    }

    if (auto loaded = self->session_store_->readSession(log_path); loaded) {
      const auto st = agent::replayTeamState(target_session_id, loaded.value().events);
      if (st.enabled.has_value() && *st.enabled == enabled) {
        self->postUi([self, enabled]() { self->applyTeamDefaultPreference(enabled); },
                     el::PostScope::Recompose);
        return;
      }
    }

    auto wh = self->session_store_->openForWrite(log_path);
    if (!wh) {
      rollbackWithError(wh.error().message);
      return;
    }
    compat::SessionEvent ev;
    ev.type = "team/mode";
    ev.seq = wh.value().nextSeq();
    ev.time_ms = nowEpochMs();
    ev.data = {{"enabled", enabled}};
    auto ar = wh.value().appendEvents({std::move(ev)});
    wh.value().close();
    if (!ar) {
      rollbackWithError(ar.error().message);
    } else {
      self->postUi([self, enabled]() { self->applyTeamDefaultPreference(enabled); },
                   el::PostScope::Recompose);
    }
  });
}

std::vector<compat::SessionEvent> AppController::activeSessionEvents() const {
  if (!active_log_path_.empty() && session_store_) {
    if (auto loaded = session_store_->readSession(active_log_path_); loaded) {
      return std::move(loaded.value().events);
    }
  } else if (auto ag = findLiveAgentFor(active_session_id_)) {
    if (auto snap = ag->tryEventsSnapshot(); snap) return std::move(snap.value());
  }
  return {};
}

// 在 UI 线程安全抓取当前会话路径与实时循环快照，投递至后台线程池解析历史日志事件
void AppController::loadActiveSessionEventsAsync(
    std::function<void(std::string session_id, uint64_t gen, std::vector<compat::SessionEvent> events)> on_loaded) {
  if (!on_loaded) return;
  const std::string sid = active_session_id_;
  const uint64_t gen = chat_view_generation_;
  const std::filesystem::path log_path = active_log_path_;
  const auto ag = findLiveAgentFor(sid);
  auto self = shared_from_this();
  pool_.post([self, sid, gen, log_path, ag, cb = std::move(on_loaded)]() mutable {
    std::vector<compat::SessionEvent> evs;
    if (!log_path.empty() && self->session_store_) {
      if (auto loaded = self->session_store_->readSession(log_path); loaded) {
        evs = std::move(loaded.value().events);
      }
    } else if (ag) {
      if (auto snap = ag->tryEventsSnapshot(); snap) {
        evs = std::move(snap.value());
      }
    }
    cb(std::move(sid), gen, std::move(evs));
  });
}

// 统一创建 Welcome Hero 预隔离工作树（同步维护 hero_worktree_* 状态字段并在目录变更时安全回滚）
void AppController::createHeroWorktreeWithOptionsAsync(std::string base_branch, std::string custom_branch_name) {
  if (hero_worktree_busy_ || hero_worktree_enabled_ || !active_session_id_.empty() ||
      !plugin_mgr_ || !plugin_mgr_->isActive("forge")) {
    return;
  }
  if (active_workspace_w_.empty() || isActiveWorkspaceRemote()) return;
  auto wt_svc = plugin_mgr_->services().get<plugin::WorktreeService>();
  if (!wt_svc) return;

  const std::string origin_ws = utf::wideToUtf8(active_workspace_w_);
  if (origin_ws.starts_with("ssh://")) return;
  hero_worktree_origin_ws_ = origin_ws;
  hero_worktree_busy_ = true;
  notifyUiChanged();

  std::weak_ptr<AppController> weak_self = shared_from_this();
  auto on_done = [weak_self, wt_svc, origin_ws](Result<plugin::WorktreeBindingInfo> res) {
    if (auto self = weak_self.lock()) {
      self->postUi([self, wt_svc, origin_ws, r = std::move(res)]() mutable {
        self->hero_worktree_busy_ = false;
        const bool still_matching = self->active_session_id_.empty() && self->plugin_mgr_ &&
                                    self->plugin_mgr_->isActive("forge") &&
                                    utf::wideToUtf8(self->active_workspace_w_) == origin_ws;
        if (!still_matching) {
          self->hero_worktree_enabled_ = false;
          self->hero_worktree_slug_.clear();
          self->hero_worktree_branch_.clear();
          self->hero_worktree_path_.clear();
          self->hero_worktree_origin_ws_.clear();
          if (r) wt_svc->exitWorktreeAsync("__hero_new_session__", [](auto) {});
          return;
        }
        if (!r) {
          self->hero_worktree_enabled_ = false;
          self->hero_worktree_origin_ws_.clear();
          self->showSidebarToast(utf::utf8ToWide(r.error().message), ToastTone::Warning);
          return;
        }
        self->hero_worktree_enabled_ = true;
        self->hero_worktree_repo_root_ = r.value().repo_root;
        self->hero_worktree_slug_ = r.value().name;
        self->hero_worktree_branch_ = r.value().branch;
        self->hero_worktree_path_ = r.value().worktree_path;
        self->onWorktreeRootChanged(r.value().worktree_path);
      }, el::PostScope::Recompose);
    } else if (res) {
      wt_svc->exitWorktreeAsync("__hero_new_session__", [](auto) {});
    }
  };

  if (base_branch.empty() && custom_branch_name.empty()) {
    wt_svc->enterWorktreeAsync("__hero_new_session__", origin_ws, {}, {}, std::move(on_done));
  } else {
    wt_svc->createWorktreeWithOptionsAsync("__hero_new_session__", origin_ws, base_branch, custom_branch_name,
                                           std::move(on_done));
  }
}

// 切换 Welcome Hero 新会话隔离工作树：开启时立即创建并切入 .agents/worktrees 隔离检出，关闭时退回主检出
void AppController::toggleHeroWorktree() {
  if (hero_worktree_busy_ || !active_session_id_.empty() || !plugin_mgr_ || !plugin_mgr_->isActive("forge")) return;
  if (active_workspace_w_.empty() || isActiveWorkspaceRemote()) return;
  if (!hero_worktree_enabled_) {
    createHeroWorktreeWithOptionsAsync({}, {});
    return;
  }
  auto wt_svc = plugin_mgr_->services().get<plugin::WorktreeService>();
  if (!wt_svc) return;

  std::weak_ptr<AppController> weak_self = shared_from_this();
  const std::string restore_ws =
      !hero_worktree_origin_ws_.empty() ? hero_worktree_origin_ws_ : hero_worktree_repo_root_;
  hero_worktree_busy_ = true;
  notifyUiChanged();
  wt_svc->exitWorktreeAsync("__hero_new_session__", [weak_self, restore_ws](Result<plugin::WorktreeBindingInfo> res) {
    if (auto self = weak_self.lock()) {
      self->postUi([self, restore_ws, r = std::move(res)]() {
        self->hero_worktree_busy_ = false;
        self->hero_worktree_enabled_ = false;
        self->hero_worktree_slug_.clear();
        self->hero_worktree_branch_.clear();
        self->hero_worktree_path_.clear();
        self->hero_worktree_origin_ws_.clear();
        if (!r && !restore_ws.empty()) {
          self->onWorktreeRootChanged(restore_ws);
        } else if (r && !r.value().repo_root.empty()) {
          self->onWorktreeRootChanged(r.value().repo_root);
        } else if (!restore_ws.empty()) {
          self->onWorktreeRootChanged(restore_ws);
        }
      }, el::PostScope::Recompose);
    }
  });
}

// 当从 Hero 启动新会话或手动切换工作区时，将预创建的隔离工作树绑定至真实会话 ID 或清理过期状态
void AppController::syncHeroWorktreeBinding() {
  if (!hero_worktree_enabled_ || hero_worktree_busy_) return;
  const std::string cur_ws = utf::wideToUtf8(active_workspace_w_);
  auto wt_svc = plugin_mgr_ ? plugin_mgr_->services().get<plugin::WorktreeService>() : nullptr;
  if (active_session_id_.empty()) {
    if (!hero_worktree_path_.empty() && cur_ws != hero_worktree_path_) {
      hero_worktree_enabled_ = false;
      hero_worktree_slug_.clear();
      hero_worktree_branch_.clear();
      hero_worktree_path_.clear();
      hero_worktree_origin_ws_.clear();
      if (wt_svc) wt_svc->exitWorktreeAsync("__hero_new_session__", [](auto) {});
    }
    return;
  }
  const std::string sid = active_session_id_;
  const std::string repo = hero_worktree_repo_root_;
  const std::string slug = hero_worktree_slug_;
  const std::string wt_path = hero_worktree_path_;
  hero_worktree_enabled_ = false;
  hero_worktree_slug_.clear();
  hero_worktree_branch_.clear();
  hero_worktree_path_.clear();
  hero_worktree_origin_ws_.clear();
  if (wt_svc) {
    const bool bind_new = (!repo.empty() && !slug.empty() && cur_ws == wt_path);
    std::weak_ptr<AppController> weak_self = shared_from_this();
    wt_svc->exitWorktreeAsync("__hero_new_session__", [weak_self, wt_svc, bind_new, sid, repo, slug](auto) {
      if (!bind_new) return;
      wt_svc->enterWorktreeAsync(sid, repo, slug, {}, [weak_self](auto) {
        if (auto self = weak_self.lock()) {
          self->postUi([self]() { self->notifyUiChanged(); }, el::PostScope::Recompose);
        }
      });
    });
  }
}

void AppController::navigateMainPage(MainPage page, std::string plugin_page_id) {
  ++navigation_intent_seq_;
  active_page_ = page;
  active_plugin_page_id_ = std::move(plugin_page_id);
  publishHostEvent("active_page_changed", buildActivePageJson());
  notifyUiChanged();
}

bool AppController::isModalObscuringWebView() const noexcept {
  const bool has_plugins_connector_modal =
      active_page_ == MainPage::Plugins && connectors_ctrl_ &&
      (connectors_ctrl_->isInstallWizardOpen() ||
       connectors_ctrl_->isActivationModalVisible() ||
       connectors_ctrl_->pendingAccountConfirm().has_value());
  return isSettingsOpen() || isShortcutsModalOpen() || isRenameModalOpen() ||
         isSshWorkspaceModalOpen() ||
         pendingSshTofuQuestion().has_value() ||
         isSignInModalOpen() || isSignOutModalOpen() || isQuitConfirmModalOpen() ||
         isUpdateDialogOpen() ||
         isMcpImportModalOpen() || isChatImportModalOpen() ||
         voice_onboarding_modal_open_ ||
         has_plugins_connector_modal ||
         (ui_plugin_host_ && ui_plugin_host_->hasActivePluginModal());
}

void AppController::openSessionById(std::string_view session_id) {
  if (session_id.empty()) return;
  revealAndSelectSession(std::string(session_id));
}

void AppController::showToast(std::wstring msg, bool warning) {
  showSidebarToast(std::move(msg), warning ? ToastTone::Warning : ToastTone::Neutral);
}

void AppController::restartPlugin(std::string_view plugin_id) {
  restartPluginUi(plugin_id);
}

void AppController::restartPluginUi(std::string_view plugin_id) {
  if (!plugin_mgr_ || plugin_id.empty()) return;
  if (plugin_id == "computer-use" && cua_pip_) {
    // 重启前先卸载本地投屏窗，避免重建服务期间残留悬空绑定
    cua_pip_->closeWindow();
  }
  auto r = plugin_mgr_->restartPlugin(plugin_id);
  if (!r) {
    showSidebarToast(std::wstring(tr(L"重启插件失败: ", L"Failed to restart plugin: ")) +
                         utf::utf8ToWide(r.error().message),
                     ToastTone::Warning);
  } else {
    config_.plugins = plugin_mgr_->exportSavedStates();
    if (ui_plugin_host_) ui_plugin_host_->bindServiceNotifications();
    showSidebarToast(std::wstring(tr(L"插件已重启: ", L"Plugin restarted: ")) + utf::utf8ToWide(plugin_id),
                     ToastTone::Success);
    persistConfigAsync();
    ++chat_view_generation_;
  }
  if (plugin_id == "computer-use") {
    if (!plugin_mgr_->isActive("computer-use")) {
      if (cua_pip_) cua_pip_->closeWindow();
    } else {
      syncCuaPipWindow();
    }
  }
  notifyUiChanged();
}

void AppController::appendComposerDraft(std::wstring_view text) {
  if (!composer_draft_.empty() && composer_draft_.back() != L' ') {
    composer_draft_.push_back(L' ');
  }
  composer_draft_.append(text);
  notifyUiChanged();
}

std::pair<std::wstring, int> AppController::snapshotComposerDraftAndCaret() const {
  return {composer_draft_, composer_caret_pos_};
}

// 语音转写完成写入输入框：草稿未变动时插回开录时光标处；若录音/转写期间有手工编辑，则保留编辑并插在当前光标处
void AppController::insertVoiceTranscript(std::wstring_view text,
                                          const std::wstring& recorded_draft_snapshot,
                                          int recorded_caret_pos) {
  if (text.empty()) return;
  const bool draft_unchanged = (composer_draft_ == recorded_draft_snapshot);
  const int preferred_caret = draft_unchanged ? recorded_caret_pos : composer_caret_pos_;
  const size_t pos = (preferred_caret >= 0 && static_cast<size_t>(preferred_caret) <= composer_draft_.size())
                         ? static_cast<size_t>(preferred_caret)
                         : composer_draft_.size();
  auto isAsciiWord = [](wchar_t c) noexcept {
    return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
  };
  std::wstring ins;
  ins.reserve(text.size() + 2u);
  if (pos > 0 && isAsciiWord(composer_draft_[pos - 1]) && isAsciiWord(text.front())) {
    ins.push_back(L' ');
  }
  ins.append(text);
  if (pos < composer_draft_.size() && isAsciiWord(text.back()) && isAsciiWord(composer_draft_[pos])) {
    ins.push_back(L' ');
  }
  composer_draft_.insert(pos, ins);
  const int new_caret = static_cast<int>(pos + ins.size());
  composer_caret_pos_ = new_caret;
  requestComposerCaretAt(new_caret);
  saveCurrentSessionDraft();
  requestFocusComposer();
}

// 主窗口失去焦点时自动中止进行中的语音录音，防止后台无感知持续采集麦克风
void AppController::onWindowDeactivated() {
  if (!plugin_mgr_) return;
  if (auto vsvc = plugin_mgr_->services().get<plugin::VoiceInputService>();
      vsvc && vsvc->isRecording()) {
    vsvc->cancelRecording();
  }
}

// 主窗口重获焦点时重新探测桌面环境；仅状态变化时重绘 CUA 详情页，避免 alt-tab 触发整窗重组
void AppController::onWindowActivatedForCuaStatus() {
  if (!plugin_mgr_) return;
  auto svc = plugin_mgr_->services().get<plugin::CuaAccessService>();
  if (!svc) return;
  const auto env = svc->queryEnvStatus();
  const bool changed = !last_cua_env_status_ ||
      last_cua_env_status_->desktop_status_known != env.desktop_status_known ||
      last_cua_env_status_->desktop_interactive != env.desktop_interactive ||
      last_cua_env_status_->wgc_available != env.wgc_available ||
      last_cua_env_status_->uia_available != env.uia_available ||
      last_cua_env_status_->process_elevated != env.process_elevated ||
      last_cua_env_status_->virtual_w != env.virtual_w ||
      last_cua_env_status_->virtual_h != env.virtual_h ||
      last_cua_env_status_->monitor_count != env.monitor_count;
  last_cua_env_status_ = env;
  if (changed) notifyUiChanged();
}

// 主窗口重获焦点时按 10 秒节流异步刷新当前工作区与右侧栏已打开的 Forge PR/MR 页签
void AppController::onWindowActivatedForForgeRefresh() {
  if (isSessionPanelPinned() || isSessionPanelOverlayOpen()) refreshEnvironmentResourcesCheck();
  if (!plugin_mgr_) return;
  auto forge_svc = plugin_mgr_->services().get<plugin::ForgeService>();
  if (!forge_svc) return;

  const auto now = std::chrono::steady_clock::now();
  if (last_forge_focus_refresh_ != std::chrono::steady_clock::time_point{} &&
      (now - last_forge_focus_refresh_) < std::chrono::seconds(10)) {
    return;
  }

  std::vector<std::string> targets;
  bool has_forge_ws_tab = false;
  if (auto dm = dock_state_.dockModel()) {
    for (const auto& [_, tab] : dm->state().tabs) {
      if (tab.kind == L"forge") {
        has_forge_ws_tab = true;
      } else if (tab.kind == L"forge-review" && !tab.contentId.empty()) {
        std::string key = utf::wideToUtf8(tab.contentId);
        if (std::find(targets.begin(), targets.end(), key) == targets.end()) {
          targets.push_back(std::move(key));
        }
      }
    }
  }

  const std::string ws = utf::wideToUtf8(active_workspace_w_);
  if (!ws.empty()) {
    const auto snap = forge_svc->snapshotForWorkspace(ws);
    if (has_forge_ws_tab || snap.readiness != plugin::ForgePrView::Readiness::NotGitRepo) {
      targets.push_back(ws);
    }
  }

  bool triggered = false;
  for (const auto& key : targets) {
    if (forge_svc->snapshotForWorkspace(key).action_busy) continue;
    forge_svc->requestRefresh(active_session_id_, key);
    triggered = true;
  }
  if (triggered) {
    last_forge_focus_refresh_ = now;
  }
}

void AppController::dismissVoiceOnboardingModal() {
  const bool changed = voice_onboarding_modal_open_ || !voice_onboarding_seen_;
  voice_onboarding_modal_open_ = false;
  if (!voice_onboarding_seen_) {
    voice_onboarding_seen_ = true;
    persistUiPrefsJsonAsync();
  }
  if (changed) notifyUiChanged();
}

void AppController::savePluginConfig(std::string_view plugin_id, nlohmann::json patch) {
  if (!plugin_mgr_) return;
  auto r = plugin_mgr_->updatePluginConfig(plugin_id, std::move(patch));
  if (!r) {
    showSidebarToast(
        std::wstring(tr(L"更新插件配置失败: ", L"Failed to update plugin config: ")) +
            utf::utf8ToWide(r.error().message),
        ToastTone::Warning);
  } else {
    config_.plugins = plugin_mgr_->exportSavedStates();
    if (ui_plugin_host_) ui_plugin_host_->bindServiceNotifications();
    showSidebarToast(std::wstring(tr(L"插件配置已更新并生效", L"Plugin config updated")), ToastTone::Success);
    persistConfigAsync();
    ++chat_view_generation_;
  }
  if (plugin_id == "computer-use") {
    if (!plugin_mgr_->isActive("computer-use")) {
      if (cua_pip_) cua_pip_->closeWindow();
    } else {
      syncCuaPipWindow();
    }
  }
  notifyUiChanged();
}

void AppController::refreshPluginsUi() {
  if (!plugin_mgr_ || refreshing_plugins_) return;
  refreshing_plugins_ = true;
  notifyUiChanged();

  if (auto msvc = plugin_mgr_->services().get<plugin::PluginMarketService>()) {
    msvc->refreshCatalogAsync();
  }
  auto self = shared_from_this();
  const auto pm = plugin_mgr_;
  pool_.post([self, pm]() {
    pm->discoverBundles();
    self->postUi([self]() {
      if (self->connectors_ctrl_) {
        self->connectors_ctrl_->checkExternalPatchReload();
        self->connectors_ctrl_->refreshAllIdleAccounts();
      }
      if (self->ui_plugin_host_) self->ui_plugin_host_->bindServiceNotifications();
      self->refreshing_plugins_ = false;
      self->showSidebarToast(self->isEnglish() ? L"Plugins refreshed" : L"已刷新插件列表", ToastTone::Neutral);
      self->notifyUiChanged();
    }, el::PostScope::Recompose);
  });
}

void AppController::setPluginEnabledUi(std::string_view plugin_id, bool enabled) {
  if (!plugin_mgr_) return;
  const auto info_before = plugin_mgr_->getPluginInfo(plugin_id);
  const bool was_enabled = info_before.has_value() && info_before->enabled_intent;
  const auto wt_svc_before = (!enabled && plugin_id == "forge")
                                 ? plugin_mgr_->services().get<plugin::WorktreeService>()
                                 : nullptr;
  // 停用自动电脑操作插件前先卸载本地投屏窗，避免持有旧服务句柄泄漏窗口
  if (!enabled && plugin_id == "computer-use" && cua_pip_) {
    cua_pip_->closeWindow();
  }
  auto r = plugin_mgr_->setPluginEnabled(plugin_id, enabled);
  if (!r) {
    showSidebarToast(
        std::wstring(tr(L"切换插件失败: ", L"Failed to toggle plugin: ")) + utf::utf8ToWide(r.error().message),
        ToastTone::Warning);
  } else {
    // 语音输入首次由关闭切换为启用时弹出一次轻量引导弹窗并持久化已读状态
    if (enabled && !was_enabled && plugin_id == "voice-input" && !voice_onboarding_seen_) {
      voice_onboarding_seen_ = true;
      voice_onboarding_modal_open_ = true;
      persistUiPrefsJsonAsync();
    }
    // 停用 Forge 时级联停用 Worktree，并还原尚未开启会话的预创建隔离工作树目录
    if (!enabled && plugin_id == "forge") {
      if (hero_worktree_enabled_) {
        const std::string restore_ws =
            !hero_worktree_origin_ws_.empty() ? hero_worktree_origin_ws_ : hero_worktree_repo_root_;
        hero_worktree_enabled_ = false;
        hero_worktree_busy_ = false;
        hero_worktree_slug_.clear();
        hero_worktree_branch_.clear();
        hero_worktree_path_.clear();
        hero_worktree_origin_ws_.clear();
        if (auto wt_svc = wt_svc_before ? wt_svc_before : plugin_mgr_->services().get<plugin::WorktreeService>()) {
          wt_svc->exitWorktreeAsync("__hero_new_session__", [](auto) {});
        }
        if (active_session_id_.empty() && !restore_ws.empty()) onWorktreeRootChanged(restore_ws);
      }
      if (plugin_mgr_->isActive("worktree")) {
        (void)plugin_mgr_->setPluginEnabled("worktree", false);
      }
    }
    // 停用自动审查插件后，清理默认配置、草稿态、待落盘覆盖与当前会话中残留的 "auto"（不经 activeSessionPermissionMode 折叠判断）
    if (!plugin_mgr_->isActive("auto-review")) {
      // 停用 Auto 审查后，默认模式与残留的 auto 选择迁移到 Workspace write（无法收紧的会话已由插件回退完全访问）
      if (config_.default_permission_mode == "auto") {
        setDefaultPermissionMode("workspace-write");
      }
      if (staged_permission_mode_.has_value() && *staged_permission_mode_ == "auto") {
        staged_permission_mode_ = "workspace-write";
      }
      for (auto& [_, ov] : pending_session_permission_overrides_) {
        if (ov == "auto") ov = "workspace-write";
      }
      if (active_session_permission_mode_ == "auto") {
        active_session_permission_mode_ = "workspace-write";
      }
      resolveActiveWorld();
    }
    // 停用侧边对话插件时同步关闭右侧栏已打开的侧边子对话页签，并刷新快捷键绑定
    if (plugin_id == "sidechat") {
      if (!enabled) {
        for (const auto& s : sessions_) {
          if (compat::isSideOrigin(s.origin)) {
            (void)dock_state_.closeSessionTab(s.id);
          }
        }
      }
      applyShortcutBindings();
    }
    config_.plugins = plugin_mgr_->exportSavedStates();
    if (ui_plugin_host_) {
      ui_plugin_host_->bindHostController(shared_from_this());
      ui_plugin_host_->bindServiceNotifications();
    }
    if (plugin_id == "computer-use") {
      if (!plugin_mgr_->isActive("computer-use")) {
        if (cua_pip_) cua_pip_->closeWindow();
      } else {
        syncCuaPipWindow();
      }
    }
    persistConfigAsync();
    ++chat_view_generation_;
  }
  notifyUiChanged();
}

void AppController::actOnActionCard(std::string card_id,
                                    std::string action,
                                    std::string verb,
                                    nlohmann::json details) {
  if (card_id.empty() || !plugin_mgr_) return;
  const std::string orig_sid = active_session_id_;
  const std::filesystem::path orig_log = active_log_path_;

  std::string phase = "dismissed";
  if (verb == "dismiss") {
    phase = "dismissed";
  } else if (verb == "cancel") {
    phase = "cancelled";
  } else if (action == "enable_official_plugin" && verb == "enable") {
    const std::string resolved_id =
        UiPluginHost::resolveOfficialPluginId(*plugin_mgr_, llm::jsonStrOr(details, "name"));
    const auto info = !resolved_id.empty() ? plugin_mgr_->getPluginInfo(resolved_id) : std::nullopt;
    if (!info.has_value()) {
      phase = "failed";
    } else if (info->manifest.official_connector && !info->installed && connectors_ctrl_ && !orig_sid.empty()) {
      // 未安装官方连接器交由 ConnectorsController 走后台原生安装与启用闭环，不阻塞 UI 线程
      connectors_ctrl_->installAndEnableFromActionCard(
          orig_sid, orig_log, card_id, resolved_id, llm::jsonStrOr(details, "title"));
      return;
    } else if (plugin_mgr_->isActive(resolved_id)) {
      phase = "already-enabled";
    } else {
      setPluginEnabledUi(resolved_id, true);
      phase = plugin_mgr_->isActive(resolved_id) ? "enabled" : "failed";
    }
  } else if (action == "create_personalized_page" && verb == "create") {
    phase = "creating";
  }

  // 构造 action-cards/decision 的 data 对象：
  // - create_personalized_page 仅保留 CreationSlot（sidebar-left | sidebar-right | page）与 customLocation（自定义位置保留合法回退 slot）
  // - enable_official_plugin 仅允许 PluginData 白名单键（application / errorCode / pendingBuilds）
  nlohmann::json wire_data = nlohmann::json::object();
  const std::string card_title = llm::jsonStrOr(details, "title");
  if (details.is_object()) {
    if (action == "create_personalized_page") {
      auto isValidSlot = [](std::string_view s) {
        return s == "sidebar-left" || s == "sidebar-right" || s == "page";
      };
      const std::string slot = llm::jsonStrOr(details, "slot", llm::jsonStrOr(details, "location"));
      const std::string custom_loc = llm::jsonStrOr(details, "customLocation");
      if (isValidSlot(slot)) {
        wire_data["slot"] = slot;
      } else if (!custom_loc.empty()) {
        const std::string fb = llm::jsonStrOr(details, "fallbackSlot");
        wire_data["slot"] = isValidSlot(fb) ? fb : std::string{"sidebar-right"};
      }
      if (!custom_loc.empty()) wire_data["customLocation"] = custom_loc;
    } else if (action == "enable_official_plugin") {
      for (const char* k : {"application", "errorCode", "pendingBuilds"}) {
        if (details.contains(k) && !details[k].is_null()) wire_data[k] = details[k];
      }
    }
  }

  if (!orig_sid.empty()) {
    auto ac = plugin_mgr_->services().get<plugin::ActionCardsService>();
    plugin::ActionCardDecision dec;
    dec.card_id = card_id;
    dec.action = action;
    dec.phase = phase;
    dec.data = wire_data;
    dec.title = card_title;
    dec.pending_persist = true;
    if (ac) {
      // 先立即刷新 UI 乐观状态（暂不入模型待回执队列，待磁盘分配真实 seq 后再通过 markDecisionPending 入队）
      ac->recordDecision(orig_sid, std::move(dec), false);
    }

    nlohmann::json ev_data = {
        {"cardId", card_id},
        {"action", action},
        {"phase", phase},
    };
    if (!wire_data.empty()) ev_data["data"] = std::move(wire_data);
    appendSessionEventAsync(
        orig_sid, orig_log, "action-cards/decision", std::move(ev_data), {},
        [ac, orig_sid, card_id](bool ok, compat::SessionSeq seq) {
          if (!ac) return;
          if (ok && seq > 0) {
            ac->markDecisionPending(orig_sid, card_id, seq);
          } else {
            ac->clearDecisionPending(orig_sid, card_id);
          }
        });
  }

  if (action == "create_personalized_page" && verb == "create") {
    const std::string title = llm::jsonStrOr(details, "title");
    const std::string brief = llm::jsonStrOr(details, "brief");
    const std::string custom_prompt = llm::jsonStrOr(details, "prompt");
    const std::string slot = llm::jsonStrOr(details, "slot", llm::jsonStrOr(details, "location", "sidebar-right"));
    const std::string custom_loc = llm::jsonStrOr(details, "customLocation");
    std::string placement_desc;
    if (slot == "custom" && !custom_loc.empty()) {
      placement_desc = custom_loc;
    } else if (slot == "page") {
      placement_desc = isEnglish() ? "standalone top-level page" : "独立主页面";
    } else if (slot == "sidebar-left" || slot == "sidebar") {
      placement_desc = isEnglish() ? "left sidebar entry" : "左侧边栏入口";
    } else {
      placement_desc = isEnglish() ? "right sidebar panel" : "右侧工作栏面板";
    }
    std::string draft_u8 = custom_prompt;
    if (draft_u8.empty()) {
      draft_u8 = isEnglish()
                     ? ("Create an extension for: " + title + "\nTarget placement: " + placement_desc +
                        (brief.empty() ? "" : ("\n\nRequirements:\n" + brief)))
                     : ("请为当前需求构建扩展界面或工具：" + title + "\n挂载位置：" + placement_desc +
                        (brief.empty() ? "" : ("\n\n具体说明：\n" + brief)));
    } else {
      draft_u8 += isEnglish() ? ("\n\nTarget placement: " + placement_desc)
                              : ("\n\n挂载位置：" + placement_desc);
    }
    composer_draft_ = utf::utf8ToWide(draft_u8);
    startCreatorDraft();
    return;
  }

  notifyUiChanged();
}

std::wstring AppController::pickDirectoryForPluginInstall() {
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::OpenDirectory;
  opt.multiple = false;
  opt.title = isEnglish() ? L"Select plugin directory containing plugin.json"
                          : L"选择包含 plugin.json 的扩展插件目录";
  opt.initialDir = active_workspace_w_;
  auto chosen = el::ui::showFileDialog(opt);
  return chosen.empty() ? std::wstring{} : chosen.front();
}

std::wstring AppController::pickPackageFileForPluginInstall() {
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::OpenFile;
  opt.multiple = false;
  opt.title = isEnglish() ? L"Select .dshn plugin package" : L"选择 .dshn 插件安装包";
  opt.initialDir = active_workspace_w_;
  opt.filters = {{isEnglish() ? L"DSH-N Plugin Package (*.dshn)" : L"DSH-N 插件安装包 (*.dshn)", L"dshn"}};
  auto chosen = el::ui::showFileDialog(opt);
  return chosen.empty() ? std::wstring{} : chosen.front();
}

Result<plugin::PackagePreviewInfo> AppController::inspectPluginPackage(
    const std::filesystem::path& pkg_path) const {
  if (!plugin_mgr_) {
    return Error::make(ErrorDomain::Internal, "NO_PLUGIN_MANAGER", "PluginManager is not initialized");
  }
  return plugin_mgr_->inspectPackageFile(pkg_path);
}

void AppController::installPluginFromPathAsync(std::filesystem::path src_path,
                                               bool enable_immediately,
                                               std::function<void(Result<std::string>)> on_done) {
  if (!plugin_mgr_) {
    if (on_done) {
      on_done(Error::make(ErrorDomain::Internal, "NO_PLUGIN_MANAGER", "PluginManager is not initialized"));
    }
    return;
  }
  ++external_plugin_install_inflight_;
  showSidebarToast(std::wstring(tr(L"正在安装插件…", L"Installing plugin…")), ToastTone::Neutral);
  notifyUiChanged();

  auto self = shared_from_this();
  const auto pm = plugin_mgr_;
  const auto home = dsh_home_;
  pool_.post([self, pm, home, src_path = std::move(src_path), enable_immediately,
              cb = std::move(on_done)]() mutable {
    std::string ext = utf::wideToUtf8(src_path.extension().wstring());
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::error_code ec;
    Result<std::string> res = Error::make(ErrorDomain::Internal, "INSTALL_FAILED", "Unknown install error");
    bool is_pkg = (ext == ".dshn" || std::filesystem::is_regular_file(src_path, ec));
    if (is_pkg) {
      res = pm->installPackageFile(src_path, enable_immediately);
    } else {
      res = pm->installBundleFromDirectory(src_path, enable_immediately);
    }

    self->postUi([self, is_pkg, enable_immediately, res = std::move(res), cb = std::move(cb)]() mutable {
      if (self->external_plugin_install_inflight_ > 0) --self->external_plugin_install_inflight_;
      if (res) {
        self->config_.plugins = self->plugin_mgr_->exportSavedStates();
        if (self->ui_plugin_host_) self->ui_plugin_host_->bindServiceNotifications();
        const std::wstring msg =
            std::wstring(is_pkg
                             ? (enable_immediately
                                    ? self->tr(L"已安装并启用插件包: ", L"Installed and enabled package: ")
                                    : self->tr(L"已安装插件包: ", L"Installed package: "))
                             : (enable_immediately
                                    ? self->tr(L"已安装并启用扩展插件: ", L"Installed and enabled plugin: ")
                                    : self->tr(L"已安装扩展插件: ", L"Installed plugin: "))) +
            utf::utf8ToWide(res.value());
        self->showSidebarToast(msg, ToastTone::Success);
        self->persistConfigAsync();
      } else {
        self->showSidebarToast(
            std::wstring(self->tr(L"安装插件失败: ", L"Failed to install plugin: ")) +
                utf::utf8ToWide(res.error().message),
            ToastTone::Warning);
      }
      self->notifyUiChanged();
      if (cb) cb(std::move(res));
    }, el::PostScope::Recompose);
  });
}

Result<std::string> AppController::installPluginFromPath(const std::filesystem::path& src_path,
                                                         bool enable_immediately) {
  if (!plugin_mgr_) {
    return Error::make(ErrorDomain::Internal, "NO_PLUGIN_MANAGER", "PluginManager is not initialized");
  }
  std::string ext = utf::wideToUtf8(src_path.extension().wstring());
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  std::error_code ec;
  if (ext == ".dshn" || std::filesystem::is_regular_file(src_path, ec)) {
    auto res = plugin_mgr_->installPackageFile(src_path, enable_immediately);
    if (!res) return res.error();
    config_.plugins = plugin_mgr_->exportSavedStates();
    if (ui_plugin_host_) ui_plugin_host_->bindServiceNotifications();
    const std::wstring msg = std::wstring(enable_immediately
                                              ? tr(L"已安装并启用插件包: ", L"Installed and enabled package: ")
                                              : tr(L"已安装插件包: ", L"Installed package: ")) +
                             utf::utf8ToWide(res.value());
    showSidebarToast(msg, ToastTone::Success);
    persistConfigAsync();
    notifyUiChanged();
    return res.value();
  }
  return installLocalBundleFromPath(src_path, enable_immediately);
}

Result<std::string> AppController::installLocalBundleFromPath(const std::filesystem::path& src_dir,
                                                              bool enable_immediately) {
  if (!plugin_mgr_) {
    return Error::make(ErrorDomain::Internal, "NO_PLUGIN_MANAGER", "PluginManager is not initialized");
  }
  auto res = plugin_mgr_->installBundleFromDirectory(src_dir, enable_immediately);
  if (!res) return res.error();
  const std::string id = res.value();
  config_.plugins = plugin_mgr_->exportSavedStates();
  if (ui_plugin_host_) ui_plugin_host_->bindServiceNotifications();
  showSidebarToast(
      std::wstring(enable_immediately
                       ? tr(L"已安装并启用扩展插件: ", L"Installed and enabled plugin: ")
                       : tr(L"已安装扩展插件: ", L"Installed plugin: ")) +
          utf::utf8ToWide(id),
      ToastTone::Success);
  persistConfigAsync();
  notifyUiChanged();
  return id;
}

void AppController::updatePluginFromPathAsync(std::filesystem::path src_path,
                                             std::function<void(Result<plugin::PluginUpdateInfo>)> on_done) {
  if (!plugin_mgr_) {
    if (on_done) {
      on_done(Error::make(ErrorDomain::Internal, "NO_PLUGIN_MANAGER", "PluginManager is not initialized"));
    }
    return;
  }
  ++external_plugin_install_inflight_;
  showSidebarToast(std::wstring(tr(L"正在更新插件…", L"Updating plugin…")), ToastTone::Neutral);
  notifyUiChanged();

  auto self = shared_from_this();
  const auto pm = plugin_mgr_;
  pool_.post([self, pm, src_path = std::move(src_path), cb = std::move(on_done)]() mutable {
    std::wstring ext = src_path.extension().wstring();
    for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    std::error_code ec;
    const bool is_pkg = ext == L".dshn" || std::filesystem::is_regular_file(src_path, ec);
    Result<plugin::PluginUpdateInfo> res =
        is_pkg ? pm->updateBundleFromPackage(src_path) : pm->updateBundleFromDirectory(src_path);
    self->postUi([self, res = std::move(res), cb = std::move(cb)]() mutable {
      if (self->external_plugin_install_inflight_ > 0) --self->external_plugin_install_inflight_;
      if (res) {
        self->config_.plugins = self->plugin_mgr_->exportSavedStates();
        if (self->ui_plugin_host_) self->ui_plugin_host_->bindServiceNotifications();
        const auto& u = res.value();
        self->showSidebarToast(
            std::wstring(self->tr(L"已更新插件: ", L"Updated plugin: ")) + utf::utf8ToWide(u.id) +
                L" (" + utf::utf8ToWide(u.from_version) + L" → " + utf::utf8ToWide(u.to_version) + L")",
            ToastTone::Success);
        self->persistConfigAsync();
      } else {
        self->showSidebarToast(
            std::wstring(self->tr(L"更新插件失败: ", L"Failed to update plugin: ")) +
                utf::utf8ToWide(res.error().message),
            ToastTone::Warning);
      }
      self->notifyUiChanged();
      if (cb) cb(std::move(res));
    }, el::PostScope::Recompose);
  });
}

void AppController::rollbackPluginAsync(std::string plugin_id,
                                        std::function<void(Result<plugin::PluginUpdateInfo>)> on_done) {
  if (!plugin_mgr_) {
    if (on_done) {
      on_done(Error::make(ErrorDomain::Internal, "NO_PLUGIN_MANAGER", "PluginManager is not initialized"));
    }
    return;
  }
  ++external_plugin_install_inflight_;
  showSidebarToast(std::wstring(tr(L"正在回滚插件…", L"Rolling back plugin…")), ToastTone::Neutral);
  notifyUiChanged();

  auto self = shared_from_this();
  const auto pm = plugin_mgr_;
  pool_.post([self, pm, plugin_id = std::move(plugin_id), cb = std::move(on_done)]() mutable {
    Result<plugin::PluginUpdateInfo> res = pm->rollbackBundle(plugin_id);
    self->postUi([self, res = std::move(res), cb = std::move(cb)]() mutable {
      if (self->external_plugin_install_inflight_ > 0) --self->external_plugin_install_inflight_;
      if (res) {
        self->config_.plugins = self->plugin_mgr_->exportSavedStates();
        if (self->ui_plugin_host_) self->ui_plugin_host_->bindServiceNotifications();
        const auto& u = res.value();
        self->showSidebarToast(
            std::wstring(self->tr(L"已回滚插件: ", L"Rolled back plugin: ")) + utf::utf8ToWide(u.id) +
                L" (" + utf::utf8ToWide(u.from_version) + L" → " + utf::utf8ToWide(u.to_version) + L")",
            ToastTone::Success);
        self->persistConfigAsync();
      } else {
        self->showSidebarToast(
            std::wstring(self->tr(L"回滚插件失败: ", L"Failed to roll back plugin: ")) +
                utf::utf8ToWide(res.error().message),
            ToastTone::Warning);
      }
      self->notifyUiChanged();
      if (cb) cb(std::move(res));
    }, el::PostScope::Recompose);
  });
}

void AppController::pickAndInstallLocalBundle() {
  const std::wstring dir = pickDirectoryForPluginInstall();
  if (dir.empty()) return;
  installPluginFromPathAsync(std::filesystem::path(dir), true);
}

void AppController::onWorktreeRootChanged(const std::string& new_workspace_utf8) {
  if (new_workspace_utf8.empty()) return;
  active_workspace_w_ = utf::utf8ToWide(new_workspace_utf8);
  resolveActiveWorld();
  refreshWorkspaceFiles();
  notifyUiChanged();
}

void AppController::installMarketPluginUi(std::string_view entry_id) {
  if (!plugin_mgr_ || entry_id.empty()) return;
  auto msvc = plugin_mgr_->services().get<plugin::PluginMarketService>();
  if (!msvc) return;
  ++external_plugin_install_inflight_;
  showSidebarToast(std::wstring(tr(L"正在下载并安装扩展包…", L"Downloading and installing plugin…")),
                   ToastTone::Neutral);
  notifyUiChanged();
  const std::string eid(entry_id);
  auto self = shared_from_this();
  pool_.post([self, msvc, eid]() {
    auto r = msvc->installEntry(eid);
    self->postUi([self, r = std::move(r)]() mutable {
      if (self->external_plugin_install_inflight_ > 0) --self->external_plugin_install_inflight_;
      if (!r) {
        self->showSidebarToast(
            std::wstring(self->tr(L"安装扩展包失败: ", L"Failed to install plugin: ")) +
                utf::utf8ToWide(r.error().message),
            ToastTone::Warning);
      } else {
        self->config_.plugins = self->plugin_mgr_->exportSavedStates();
        if (self->ui_plugin_host_) self->ui_plugin_host_->bindServiceNotifications();
        self->showSidebarToast(
            std::wstring(self->tr(L"已安装并启用扩展包: ", L"Installed and enabled plugin: ")) +
                utf::utf8ToWide(r.value()),
            ToastTone::Success);
        self->persistConfigAsync();
      }
      self->notifyUiChanged();
    }, el::PostScope::Recompose);
  });
}

void AppController::uninstallExternalPluginUi(std::string_view plugin_id, bool purge_data) {
  if (!plugin_mgr_ || plugin_id.empty()) return;
  showSidebarToast(std::wstring(tr(L"正在卸载插件…", L"Uninstalling plugin…")), ToastTone::Neutral);
  notifyUiChanged();
  const std::string pid(plugin_id);
  auto self = shared_from_this();
  const auto pm = plugin_mgr_;
  pool_.post([self, pm, pid, purge_data]() {
    auto r = pm->uninstallBundle(pid, purge_data);
    self->postUi([self, pid, r = std::move(r)]() mutable {
      if (!r) {
        self->showSidebarToast(
            std::wstring(self->tr(L"卸载失败: ", L"Uninstall failed: ")) +
                utf::utf8ToWide(r.error().message),
            ToastTone::Warning);
      } else {
        self->config_.plugins = self->plugin_mgr_->exportSavedStates();
        self->showSidebarToast(
            std::wstring(self->tr(L"已卸载插件: ", L"Uninstalled plugin: ")) + utf::utf8ToWide(pid),
            ToastTone::Success);
        self->persistConfigAsync();
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::pickAndImportDeepSeekChat() {
  if (!ui_plugin_host_) return;
  ui_plugin_host_->bindHostController(shared_from_this());
  ui_plugin_host_->openChatImportModal();
}

}  // namespace dsh::ui
