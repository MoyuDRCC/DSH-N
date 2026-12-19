#include "ui/state/app_controller.h"

#include "agent/multi/schedule_service.h"
#include "agent/multi/session_turn_pump.h"
#include "base/utf.h"
#include "exec/runtime/job_manager.h"

#include <algorithm>
#include <cctype>

namespace dsh::ui {

namespace {

update::UpdateChannel resolveInitialChannel(const compat::NativeUiConfig& cfg) noexcept {
  if (!cfg.update_config_error.empty()) {
    return update::UpdateChannel::Stable;
  }
  if (cfg.update_channel.empty()) {
    return update::defaultBuildUpdateChannel();
  }
  if (cfg.update_channel == "nightly" && !cfg.update_channel_unlocked) {
    return update::UpdateChannel::Stable;
  }
  if (auto parsed = update::parseUpdateChannel(cfg.update_channel)) {
    return *parsed;
  }
  return update::defaultBuildUpdateChannel();
}

std::string toLowerAscii(std::string_view sv) {
  std::string out(sv);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

bool isPermissionSaveError(const Error& err) {
  if (err.domain != ErrorDomain::Io) return false;
  const std::string low = toLowerAscii(err.message);
  return low.find("permission") != std::string::npos ||
         low.find("denied") != std::string::npos ||
         low.find("eacces") != std::string::npos ||
         low.find("eperm") != std::string::npos ||
         low.find("win32=5") != std::string::npos;
}

}  // namespace

void AppController::initUpdater() {
  const auto exe_path = update::currentExecutablePath();
  const auto install_mode = update::detectInstallMode(exe_path);
  const auto updates_root = dsh_home_ / "updates";

  update::UpdateCoordinatorOptions opts;
  opts.updates_root = updates_root;
  opts.current_version = DSH_APP_VERSION;
  opts.initial_channel = resolveInitialChannel(config_);
  opts.initial_unlocked = config_.update_channel_unlocked && config_.update_config_error.empty();
  opts.initial_config_error = config_.update_config_error;
  opts.initial_config_error_details = initial_update_config_error_detail_;
  opts.mirror_url = config_.update_mirror_url;
  opts.install_mode = install_mode;
  opts.target_dir = exe_path.parent_path();

  auto ui_alive = ui_alive_;
  updater_ = std::make_unique<update::UpdateCoordinator>(
      http_,
      std::move(opts),
      [this, ui_alive](const update::UpdateSnapshot& snap) {
        if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
        postUi(
            [this, ui_alive, snap]() {
              if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
              update_snapshot_ = snap;
              // 仅在非渠道切换过渡态下同步权威渠道与解锁态，避免切渠道前旧快照短暂回滚 UI 内存态
              if (snap.config_error.empty() && !snap.channel_changing) {
                config_.update_channel_unlocked = snap.channel_unlocked;
                if (snap.generation > 1) {
                  config_.update_channel = std::string(update::channelToString(snap.channel));
                }
                config_.update_config_error.clear();
              }
              // 渠道切换等导致代际号变更时，自动作废旧代际打开的确认框
              if (update_dialog_.kind != UpdateDialogState::Kind::None &&
                  update_dialog_.kind != UpdateDialogState::Kind::ConfigError &&
                  update_dialog_.generation != snap.generation) {
                update_dialog_ = {};
                update_prompt_check_token_ = 0;
                update_prompt_after_download_ = false;
                pending_ready_prompt_ = false;
              }
              notifyUiChanged();
            },
            el::PostScope::Recompose);
      });
  update_snapshot_ = updater_->snapshot();

  // 同步检测上次便携自替换是否回传失败诊断（单次 stat，零延迟，避免早于 bindWindow 丢弃首帧弹窗）
  if (auto err = update::consumeLastInstallError(updates_root)) {
    updater_->reportStartupInstallFailure(*err);
    update_snapshot_ = updater_->snapshot();
    update_dialog_ = {};
    update_dialog_.kind = UpdateDialogState::Kind::Failure;
    update_dialog_.version = update_snapshot_.version;
    update_dialog_.generation = update_snapshot_.generation;
    update_dialog_.failure_kind = update_snapshot_.failure_kind;
    update_dialog_.technical_details = update_snapshot_.technical_details.empty()
                                           ? update_snapshot_.error_message
                                           : update_snapshot_.technical_details;
  }

  // 启动时异步清理历史已安装版本的暂存目录
  pool_.post([updates_root]() {
    update::cleanupStaleStagingDirs(updates_root, DSH_APP_VERSION);
  });
}

void AppController::bindUpdateHostCallbacks(std::function<void()> on_focus,
                                            std::function<void()> on_quit,
                                            std::function<bool()> is_window_visible) {
  update_focus_handler_ = std::move(on_focus);
  update_quit_handler_ = std::move(on_quit);
  update_window_visible_handler_ = std::move(is_window_visible);
}

void AppController::startUpdateSchedule() {
  if (updater_) updater_->startSchedule();
}

void AppController::onWindowActivatedForUpdateCheck() {
  if (pending_ready_prompt_) {
    pending_ready_prompt_ = false;
    if (updater_) {
      update_snapshot_ = updater_->snapshot();
      if (update_snapshot_.phase == update::UpdatePhase::Ready && !update_snapshot_.version.empty()) {
        openUpdateReadyOrActiveDialog(update_snapshot_.version, update_snapshot_.generation);
      }
    }
  }
  if (updater_) updater_->onWindowForeground();
}

std::optional<update::PendingUpdateHandoff> AppController::takePendingUpdateHandoff() {
  auto out = std::move(pending_update_handoff_);
  pending_update_handoff_.reset();
  return out;
}

bool AppController::hasActiveUpdateBlockingTasks() const {
  if (hasAnyActiveRun() || isAgentRunning()) return true;
  if (turn_pump_ && turn_pump_->hasActivePumps()) return true;
  for (const auto& r : sessions_) {
    if (isSessionRunningLive(r.id)) return true;
  }
  for (const auto& j : exec::BackgroundJobManager::shared().listJobs()) {
    if (j.isRunning()) return true;
  }
  return false;
}

void AppController::setUpdateChannel(std::string channel) {
  selectUpdateChannel(std::move(channel), false);
}

void AppController::selectUpdateChannel(std::string channel, bool unlock_nightly) {
  const auto parsed = update::parseUpdateChannel(channel);
  if (!parsed || !updater_) return;

  const auto cur = updater_->snapshot();
  if (cur.channel_changing || cur.phase == update::UpdatePhase::Installing) return;
  if (*parsed == update::UpdateChannel::Nightly && !cur.channel_unlocked && !unlock_nightly) return;
  if (cur.config_error.empty() && cur.channel == *parsed && (!unlock_nightly || cur.channel_unlocked)) return;

  const bool next_unlocked = cur.channel_unlocked || unlock_nightly;
  const std::string next_ch_str(update::channelToString(*parsed));

  // 先在 persist_strand_ 串行落盘再切渠道：与 persistConfigAsync 严格保序，且落盘失败绝不中断在途下载
  updater_->setChannelPersisting(true);
  auto cfg_store = config_store_;
  auto strand_upd = strand_update_fields_;
  auto ui_alive = ui_alive_;
  auto weak_self = weak_from_this();
  pending_config_saves_.fetch_add(1, std::memory_order_acq_rel);
  persist_strand_->post([this, ui_alive, weak_self, cfg_store, strand_upd, ch = *parsed, next_ch_str, unlock_nightly, next_unlocked]() {
    Result<void> pr = cfg_store ? cfg_store->saveNativeUpdateFields(next_ch_str, next_unlocked)
                                : Result<void>::success();
    if (pr && strand_upd) {
      strand_upd->active = true;
      strand_upd->channel = next_ch_str;
      strand_upd->unlocked = next_unlocked;
    }
    pending_config_saves_.fetch_sub(1, std::memory_order_acq_rel);
    if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;

    if (!pr) {
      postUi(
          [this, ui_alive, weak_self, err = pr.error()]() {
            if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
            if (updater_) updater_->setChannelPersisting(false);
            if (isPermissionSaveError(err)) {
              showSidebarToast(std::wstring(tr(L"保存失败，没有写入权限", L"Could not save: permission denied")),
                               ToastTone::Warning);
            } else {
              showSidebarToast(std::wstring(tr(L"保存失败", L"Could not save")), ToastTone::Warning);
            }
            notifyUiChanged();
          },
          el::PostScope::Recompose);
      return;
    }

    postUi(
        [this, ui_alive, weak_self, ch, next_ch_str, unlock_nightly, next_unlocked]() {
          if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
          // 落盘成功后立刻同步 UI 内存态，确保网络检查期间任何 persistConfigAsync 都携带新渠道
          config_.update_channel = next_ch_str;
          config_.update_channel_unlocked = next_unlocked;
          config_.update_config_error.clear();
          if (!updater_) return;
          updater_->switchChannelAsync(
              ch,
              unlock_nightly,
              nullptr,
              [this, ui_alive, weak_self](Result<bool> res, const update::UpdateSnapshot& snap) {
                if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
                postUi(
                    [this, ui_alive, weak_self, res = std::move(res), snap]() {
                      if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
                      update_snapshot_ = snap;
                      if (!res) {
                        const auto& err = res.error();
                        if (err.code == "STAGING_CLEANUP_FAILED" || !snap.config_error.empty()) {
                          std::wstring msg =
                              (err.code == "STAGING_CLEANUP_FAILED")
                                  ? std::wstring(tr(L"更新已暂停：无法清理旧更新，请重启应用",
                                                    L"Updates paused: cannot discard previous update; restart the app"))
                                  : std::wstring(tr(L"未能应用更新配置", L"Could not apply update settings"));
                          showActionToast(
                              std::move(msg),
                              ToastTone::Warning,
                              std::wstring(tr(L"查看详情", L"View details")),
                              [weak_self]() {
                                if (auto self = weak_self.lock()) self->openUpdatePrompt(false);
                              },
                              10'000);
                        } else {
                          showSidebarToast(std::wstring(tr(L"保存失败", L"Could not save")), ToastTone::Warning);
                        }
                      } else if (res.value()) {
                        config_.update_channel = std::string(update::channelToString(snap.channel));
                        config_.update_channel_unlocked = snap.channel_unlocked;
                        config_.update_config_error.clear();
                        showSidebarToast(std::wstring(tr(L"更新渠道已切换", L"Update channel changed")),
                                         ToastTone::Success);
                      }
                      notifyUiChanged();
                    },
                    el::PostScope::Recompose);
              });
          updater_->setChannelPersisting(false);
        },
        el::PostScope::Recompose);
  });
}

void AppController::openUpdateReadyOrActiveDialog(const std::string& version, uint64_t generation) {
  const bool active = hasActiveUpdateBlockingTasks();
  update_dialog_ = {};
  update_dialog_.kind = active ? UpdateDialogState::Kind::ActiveTasksConfirm
                               : UpdateDialogState::Kind::ReadyConfirm;
  update_dialog_.version = version;
  update_dialog_.generation = generation;
  update_dialog_.had_active_tasks = active;
  notifyUiChanged();
}

void AppController::openUpdateFailureDialog(const update::UpdateSnapshot& snap) {
  update_dialog_ = {};
  update_dialog_.kind = UpdateDialogState::Kind::Failure;
  update_dialog_.version = snap.version;
  update_dialog_.generation = snap.generation;
  update_dialog_.failure_kind = snap.failure_kind;
  update_dialog_.technical_details = snap.technical_details.empty() ? snap.error_message : snap.technical_details;
  notifyUiChanged();
}

void AppController::openUpdatePrompt(bool manual) {
  if (!updater_) return;
  update_snapshot_ = updater_->snapshot();

  // 配置文件异常或旧暂存清理异常时，优先打开配置恢复弹窗（对齐原版 main.ts:1095）
  if (!update_snapshot_.config_error.empty()) {
    update_dialog_ = {};
    update_dialog_.kind = UpdateDialogState::Kind::ConfigError;
    update_dialog_.generation = update_snapshot_.generation;
    update_dialog_.config_error = update_snapshot_.config_error;
    if (config_store_) {
      update_dialog_.config_file_path = update::pathToUtf8(config_store_->nativeConfigPath());
    }
    update_dialog_.technical_details = update_snapshot_.technical_details;
    notifyUiChanged();
    return;
  }

  // 渠道正在切换或安装正在移交时暂不弹新确认框，避免旧代际误判或弹窗卡死
  if (update_snapshot_.channel_changing || update_snapshot_.phase == update::UpdatePhase::Installing) {
    return;
  }

  // 下载中或校验中点击：弹出后台下载进度说明框（不打断下载）
  if (update_snapshot_.phase == update::UpdatePhase::Downloading ||
      update_snapshot_.phase == update::UpdatePhase::Verifying) {
    update_dialog_ = {};
    update_dialog_.kind = UpdateDialogState::Kind::DownloadingInfo;
    update_dialog_.generation = update_snapshot_.generation;
    update_dialog_.version = update_snapshot_.version;
    notifyUiChanged();
    return;
  }

  // 已就绪或上次安装失败且磁盘仍保留已校验产物：无论侧栏还是菜单点击均直接进入安装确认（对齐原版 main.ts:1151）
  if (update_snapshot_.phase == update::UpdatePhase::Ready && !update_snapshot_.version.empty()) {
    openUpdateReadyOrActiveDialog(update_snapshot_.version, update_snapshot_.generation);
    return;
  }
  if (update_snapshot_.phase == update::UpdatePhase::Error &&
      update_snapshot_.failed_op == update::UpdateFailedOperation::Install &&
      updater_->hasReadyStagedTarget()) {
    openUpdateReadyOrActiveDialog(update_snapshot_.version, update_snapshot_.generation);
    return;
  }

  // 发现新版本或上次下载失败（从侧栏胶囊点击）：直接启动后台下载（对齐原版 main.ts:1158-1170）
  if (!manual &&
      (update_snapshot_.phase == update::UpdatePhase::Available ||
       (update_snapshot_.phase == update::UpdatePhase::Error &&
        update_snapshot_.failed_op == update::UpdateFailedOperation::Download))) {
    startUpdateDownload();
    return;
  }

  // 其余情形（手动检查、空闲、上次检查失败、或无暂存产物的安装失败重试）：执行显式检查
  const bool should_check =
      manual ||
      update_snapshot_.phase == update::UpdatePhase::Idle ||
      update_snapshot_.phase == update::UpdatePhase::Checking ||
      (update_snapshot_.phase == update::UpdatePhase::Error &&
       (update_snapshot_.failed_op == update::UpdateFailedOperation::Check ||
        update_snapshot_.failed_op == update::UpdateFailedOperation::Install));
  if (!should_check) return;

  // 若已有在途手动检查，复用该检查并重新展示检查中弹窗，避免并发重复弹窗
  if (update_prompt_check_token_ != 0) {
    update_dialog_ = {};
    update_dialog_.kind = UpdateDialogState::Kind::Checking;
    update_dialog_.generation = update_snapshot_.generation;
    notifyUiChanged();
    return;
  }

  const uint64_t expected_gen = update_snapshot_.generation;
  const uint64_t check_token = ++update_prompt_check_seq_;
  update_prompt_check_token_ = check_token;
  update_dialog_ = {};
  update_dialog_.kind = UpdateDialogState::Kind::Checking;
  update_dialog_.generation = expected_gen;
  notifyUiChanged();

  auto ui_alive = ui_alive_;
  updater_->checkAsync(true, [this, ui_alive, expected_gen, check_token, manual](const update::UpdateSnapshot& snap) {
    if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
    postUi(
        [this, ui_alive, expected_gen, check_token, manual, snap]() {
          if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
          update_snapshot_ = snap;
          const bool still_waiting = (update_prompt_check_token_ == check_token);
          if (still_waiting) update_prompt_check_token_ = 0;
          if (snap.generation != expected_gen || !still_waiting) {
            notifyUiChanged();
            return;
          }
          if (snap.phase == update::UpdatePhase::Ready) {
            openUpdateReadyOrActiveDialog(snap.version, snap.generation);
            return;
          }
          if (snap.phase == update::UpdatePhase::Error &&
              snap.failed_op == update::UpdateFailedOperation::Install &&
              updater_ && updater_->hasReadyStagedTarget()) {
            openUpdateReadyOrActiveDialog(snap.version, snap.generation);
            return;
          }
          if (snap.phase == update::UpdatePhase::Error) {
            openUpdateFailureDialog(snap);
            return;
          }
          if (snap.phase == update::UpdatePhase::Idle && !snap.channel_changing) {
            if (update_dialog_.kind == UpdateDialogState::Kind::Checking) {
              update_dialog_ = {};
              update_dialog_.kind = UpdateDialogState::Kind::UpToDate;
              update_dialog_.generation = snap.generation;
              notifyUiChanged();
            }
            return;
          }
          if (snap.phase == update::UpdatePhase::Available) {
            if (manual) {
              update_dialog_ = {};
              update_dialog_.kind = UpdateDialogState::Kind::Available;
              update_dialog_.generation = snap.generation;
              update_dialog_.version = snap.version;
              notifyUiChanged();
            } else {
              update_dialog_ = {};
              startUpdateDownload();
            }
            return;
          }
          if (update_dialog_.kind == UpdateDialogState::Kind::Checking) {
            update_dialog_ = {};
          }
          notifyUiChanged();
        },
        el::PostScope::Recompose);
  });
}

void AppController::startUpdateDownload() {
  if (!updater_) return;
  const std::string target_ver = update_snapshot_.version;
  const uint64_t expected_gen = update_snapshot_.generation;
  if (target_ver.empty()) return;

  update_dialog_ = {};
  update_prompt_after_download_ = true;
  pending_ready_prompt_ = false;
  notifyUiChanged();

  auto ui_alive = ui_alive_;
  updater_->downloadAsync(target_ver, expected_gen, [this, ui_alive, expected_gen](const update::UpdateSnapshot& snap) {
    if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
    postUi(
        [this, ui_alive, expected_gen, snap]() {
          if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
          update_snapshot_ = snap;
          if (snap.generation != expected_gen) {
            update_prompt_after_download_ = false;
            pending_ready_prompt_ = false;
            notifyUiChanged();
            return;
          }
          if (snap.phase == update::UpdatePhase::Ready && update_prompt_after_download_) {
            update_prompt_after_download_ = false;
            // 若主窗正隐藏在系统托盘或最小化，延迟至用户主动激活主窗再弹安装确认，避免后台静默抢焦
            const bool visible = !update_window_visible_handler_ || update_window_visible_handler_();
            if (visible) {
              if (update_focus_handler_) update_focus_handler_();
              openUpdateReadyOrActiveDialog(snap.version, snap.generation);
            } else {
              pending_ready_prompt_ = true;
              notifyUiChanged();
            }
            return;
          }
          if (snap.phase == update::UpdatePhase::Error) {
            update_prompt_after_download_ = false;
            openUpdateFailureDialog(snap);
            return;
          }
          notifyUiChanged();
        },
        el::PostScope::Recompose);
  });
}

void AppController::confirmInstallAndRestart() {
  if (!updater_) return;
  if (update_dialog_.kind != UpdateDialogState::Kind::ReadyConfirm &&
      update_dialog_.kind != UpdateDialogState::Kind::ActiveTasksConfirm) {
    return;
  }
  const std::string ver = update_dialog_.version;
  const uint64_t gen = update_dialog_.generation;
  const bool had_active = update_dialog_.had_active_tasks;

  // 立即加前后台双准入锁，阻止确认期间及退出过程中启动新对话、定时任务或后台子代理唤醒
  update_install_locked_ = true;
  if (turn_pump_) turn_pump_->setAdmissionLocked(true);

  const auto releaseLocks = [&]() {
    update_install_locked_ = false;
    if (turn_pump_) turn_pump_->setAdmissionLocked(false);
  };

  const bool active_now = hasActiveUpdateBlockingTasks();
  if (!had_active && active_now) {
    releaseLocks();
    updater_->reportInstallFailure(
        update::UpdateFailureKind::TasksChanged,
        "New tasks started while confirming update installation");
    update_snapshot_ = updater_->snapshot();
    openUpdateFailureDialog(update_snapshot_);
    return;
  }

  auto handoff = updater_->beginInstallHandoff(ver, gen);
  if (!handoff) {
    releaseLocks();
    updater_->reportInstallFailure(
        update::UpdateFailureKind::Install,
        handoff.error().message,
        handoff.error().code + ": " + handoff.error().message);
    update_snapshot_ = updater_->snapshot();
    openUpdateFailureDialog(update_snapshot_);
    return;
  }

  // 停止定时任务调度，保存移交描述并触发优雅退出（由 main() 尾声在释放单实例锁后拉起安装器）
  if (schedule_service_) schedule_service_->stop();
  pending_update_handoff_ = std::move(handoff.value());
  update_dialog_ = {};
  update_snapshot_ = updater_->snapshot();
  notifyUiChanged();

  if (update_quit_handler_) {
    update_quit_handler_();
  } else {
    el::windowClose();
  }
}

void AppController::dismissUpdateDialog() {
  if (update_dialog_.kind == UpdateDialogState::Kind::Checking) {
    update_prompt_check_token_ = 0;
  }
  update_dialog_ = {};
  notifyUiChanged();
}

void AppController::toggleUpdateDialogDetails() {
  update_dialog_.details_expanded = !update_dialog_.details_expanded;
  notifyUiChanged();
}

void AppController::reloadUpdateSettingsFromDisk() {
  if (!config_store_ || !updater_ || update_dialog_.reloading) return;
  auto loaded = config_store_->load();
  if (!loaded) {
    const std::string code = (loaded.error().domain == ErrorDomain::Format) ? "format" : "read";
    updater_->suspendConfiguration(code, loaded.error().message);
    update_snapshot_ = updater_->snapshot();
    update_dialog_.kind = UpdateDialogState::Kind::ConfigError;
    update_dialog_.config_error = code;
    update_dialog_.config_file_path = update::pathToUtf8(config_store_->nativeConfigPath());
    update_dialog_.technical_details = loaded.error().message;
    update_dialog_.reloading = false;
    notifyUiChanged();
    return;
  }
  if (!loaded.value().update_config_error.empty()) {
    const std::string code = loaded.value().update_config_error;
    updater_->suspendConfiguration(code, "Invalid update setting value in dsh-native/config.json");
    update_snapshot_ = updater_->snapshot();
    update_dialog_.kind = UpdateDialogState::Kind::ConfigError;
    update_dialog_.config_error = code;
    update_dialog_.config_file_path = update::pathToUtf8(config_store_->nativeConfigPath());
    update_dialog_.technical_details = update_snapshot_.technical_details;
    update_dialog_.reloading = false;
    notifyUiChanged();
    return;
  }

  config_.update_channel = loaded.value().update_channel;
  config_.update_channel_unlocked = loaded.value().update_channel_unlocked;
  config_.update_mirror_url = loaded.value().update_mirror_url;
  config_.update_config_error.clear();
  updater_->setMirrorUrl(config_.update_mirror_url);
  if (auto strand_upd = strand_update_fields_) {
    persist_strand_->post([strand_upd, ch = config_.update_channel, unlocked = config_.update_channel_unlocked]() {
      strand_upd->active = true;
      strand_upd->channel = ch;
      strand_upd->unlocked = unlocked;
    });
  }

  const auto target_ch = resolveInitialChannel(config_);
  update_dialog_.reloading = true;
  notifyUiChanged();

  updater_->switchChannelAsync(
      target_ch,
      config_.update_channel_unlocked,
      nullptr,
      [this, ui_alive = ui_alive_](Result<bool> res, const update::UpdateSnapshot& snap) {
        if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
        postUi(
            [this, ui_alive, res = std::move(res), snap]() {
              if (!ui_alive || !ui_alive->load(std::memory_order_acquire)) return;
              update_snapshot_ = snap;
              if (res && snap.config_error.empty()) {
                update_dialog_ = {};
                showSidebarToast(std::wstring(tr(L"配置已重新读取", L"Settings reloaded")), ToastTone::Success);
              } else {
                update_dialog_.kind = UpdateDialogState::Kind::ConfigError;
                update_dialog_.config_error = snap.config_error.empty() ? "cleanup" : snap.config_error;
                if (config_store_) {
                  update_dialog_.config_file_path = update::pathToUtf8(config_store_->nativeConfigPath());
                }
                update_dialog_.technical_details = !res ? res.error().message : snap.technical_details;
                update_dialog_.reloading = false;
              }
              notifyUiChanged();
            },
            el::PostScope::Recompose);
      });
}

void AppController::revealUpdateConfigFile() {
  if (!config_store_) return;
  revealPathInFileManager(utf::utf8ToWide(update::pathToUtf8(config_store_->nativeConfigPath())));
}

}  // namespace dsh::ui
