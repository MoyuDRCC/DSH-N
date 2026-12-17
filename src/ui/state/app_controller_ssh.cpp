#include "ui/state/app_controller.h"

#include "base/utf.h"
#include "exec/ssh/ssh_config.h"
#include "exec/world/local_world.h"
#include "exec/world/world_registry.h"
#include "plugin/services/ssh_service.h"

#include <algorithm>

namespace dsh::ui {

namespace {

std::shared_ptr<plugin::SshPluginService> getSshService(
    const std::shared_ptr<plugin::PluginManager>& mgr) {
  if (!mgr) return nullptr;
  return mgr->services().get<plugin::SshPluginService>();
}

}  // namespace

void AppController::resolveActiveWorld() {
  const std::string ws_utf8 = utf::wideToUtf8(active_workspace_w_);
  const auto mode = agent::sandboxModeForPermissionPreset(activeSessionPermissionMode());
  if (world_registry_ && !ws_utf8.empty()) {
    world_ = world_registry_->resolveForMode(active_session_id_, ws_utf8, mode);
    return;
  }
  world_ = std::make_shared<exec::LocalWorld>(
      ws_utf8.empty() ? std::filesystem::current_path() : std::filesystem::path(active_workspace_w_),
      mode);
}

void AppController::bindDockRemotePtySpawner() {
  std::weak_ptr<AppController> weak_self = shared_from_this();
  dock_state_.setRemotePtySpawner(
      [weak_self](
          std::string host_id,
          std::string remote_dir,
          int cols,
          int rows,
          agent::IWorldPtySession::DataCallback on_data,
          agent::IWorldPtySession::ExitCallback on_exit,
          std::function<void(Result<std::unique_ptr<agent::IWorldPtySession>>)> on_opened) {
        auto self = weak_self.lock();
        if (!self) return;
        auto svc = getSshService(self->plugin_mgr_);
        if (!svc || !svc->session_pool) {
          on_opened(Error::make(ErrorDomain::Io, "SSH_PLUGIN_INACTIVE",
                                "SSH builtin service is not active"));
          return;
        }
        auto pool_svc = svc->session_pool;
        auto* gate = self->interaction_gate_.get();
        const auto stop = self->app_stop_.get_token();
        self->pool_.post([pool_svc, gate, stop,
                          host_id = std::move(host_id),
                          remote_dir = std::move(remote_dir),
                          cols, rows,
                          on_data = std::move(on_data),
                          on_exit = std::move(on_exit),
                          on_opened = std::move(on_opened)]() mutable {
          auto conn = pool_svc->acquire(host_id, gate, stop);
          if (!conn) {
            on_opened(conn.error());
            return;
          }
          std::string eff_dir = remote_dir;
          if (eff_dir.empty()) {
            eff_dir = conn.value()->endpoint().default_remote_dir;
          }
          if (eff_dir.empty() || eff_dir == "~") {
            eff_dir = conn.value()->remoteHomeDir();
          } else if (eff_dir.starts_with("~/")) {
            eff_dir = exec::ssh::normalizeRemotePosixPath(
                eff_dir.substr(2), conn.value()->remoteHomeDir());
          }
          auto pty = conn.value()->openPtySession(
              eff_dir, cols, rows, std::move(on_data), std::move(on_exit));
          on_opened(std::move(pty));
        });
      });
}

std::vector<compat::SshHostProfile> AppController::listSshHosts() const {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->host_store) return {};
  return svc->host_store->listAll();
}

bool AppController::hasSshHostSecret(std::string_view id) const {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->host_store) return false;
  return svc->host_store->hasSecret(id);
}

std::optional<std::string> AppController::readSshHostSecret(
    const compat::SshHostProfile& profile) const {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->host_store) return std::nullopt;
  return svc->host_store->readSecret(profile);
}

std::wstring AppController::pickSshIdentityFile() {
  el::ui::FileDialogOptions opt;
  opt.mode = el::ui::FileDialogMode::OpenFile;
  opt.multiple = false;
  opt.title = std::wstring(tr(L"选择 SSH 私钥文件", L"Select SSH private key"));
  auto chosen = el::ui::showFileDialog(opt);
  return chosen.empty() ? std::wstring{} : chosen.front();
}

Result<compat::SshHostProfile> AppController::saveSshHostProfile(
    compat::SshHostProfile profile,
    std::optional<std::string> secret_value) {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->host_store) {
    return Error::make(ErrorDomain::Internal, "SSH_SERVICE_MISSING",
                       isEnglish() ? "SSH service is disabled" : "SSH 插件服务未启用");
  }
  auto saved = svc->host_store->upsert(std::move(profile), std::move(secret_value));
  if (!saved) return saved.error();

  if (svc->session_pool) {
    svc->session_pool->evict(saved->id);
  }
  showSidebarToast(
      std::wstring(tr(L"已保存 SSH 主机配置: ", L"Saved SSH host: ")) + utf::utf8ToWide(saved->id),
      ToastTone::Success);
  notifyUiChanged();
  return saved;
}

void AppController::deleteSshHostProfile(const std::string& id) {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->host_store || id.empty()) return;
  if (svc->session_pool) {
    svc->session_pool->evict(id);
  }
  (void)svc->host_store->remove(id);
  ssh_test_states_.erase(id);
  showSidebarToast(
      std::wstring(tr(L"已移除 SSH 主机配置: ", L"Removed SSH host: ")) + utf::utf8ToWide(id),
      ToastTone::Neutral);
  notifyUiChanged();
}

void AppController::syncSystemSshConfigUi() {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->host_store) return;
  auto res = svc->host_store->syncSystemSshConfig();
  if (!res) {
    showSidebarToast(
        std::wstring(isEnglish() ? L"Failed to sync ~/.ssh/config: "
                                 : L"同步 ~/.ssh/config 失败: ") +
            utf::utf8ToWide(res.error().message),
        ToastTone::Warning);
  } else {
    showSidebarToast(
        isEnglish() ? (L"Synced " + std::to_wstring(*res) + L" host(s) from ~/.ssh/config")
                    : (L"已从 ~/.ssh/config 同步 " + std::to_wstring(*res) + L" 台主机"),
        ToastTone::Success);
  }
  notifyUiChanged();
}

void AppController::testSshHostConnectionAsync(const std::string& id) {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool || id.empty()) return;

  SshConnectionTestUiState st;
  st.testing = true;
  ssh_test_states_[id] = std::move(st);
  notifyUiChanged();

  auto self = shared_from_this();
  auto pool_svc = svc->session_pool;
  auto* gate = interaction_gate_.get();
  const auto stop = app_stop_.get_token();
  pool_.post([self, pool_svc, gate, stop, id]() {
    pool_svc->evict(id);
    auto res = pool_svc->testConnection(id, gate, stop);
    self->postUi([self, id, res = std::move(res)]() mutable {
      SshConnectionTestUiState fin;
      fin.testing = false;
      if (res) {
        fin.ok = true;
        fin.handshake_ms = res->handshake_ms;
        fin.endpoint = utf::utf8ToWide(res->resolved_endpoint);
        fin.fingerprint = utf::utf8ToWide(res->fingerprint);
        fin.remote_uname = utf::utf8ToWide(res->remote_uname);
        fin.remote_home = utf::utf8ToWide(res->remote_home);
      } else {
        fin.ok = false;
        fin.error = utf::utf8ToWide("[" + res.error().code + "] " + res.error().message);
      }
      self->ssh_test_states_[id] = std::move(fin);
    }, el::PostScope::Recompose);
  });
}

const SshConnectionTestUiState* AppController::findSshTestState(const std::string& id) const {
  auto it = ssh_test_states_.find(id);
  return it == ssh_test_states_.end() ? nullptr : &it->second;
}

std::vector<SshActiveConnectionUiView> AppController::listSshConnectionStates() const {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool) return {};
  const auto states = svc->session_pool->listActiveStates();
  std::vector<SshActiveConnectionUiView> out;
  out.reserve(states.size());
  for (const auto& s : states) {
    SshActiveConnectionUiView v;
    v.host_id = s.host_id;
    v.endpoint = utf::utf8ToWide(s.resolved_endpoint);
    v.fingerprint = utf::utf8ToWide(s.fingerprint);
    v.healthy = s.healthy;
    v.active_execs = s.active_execs;
    v.active_ptys = s.active_ptys;
    v.active_forwards = s.active_forwards;
    out.push_back(std::move(v));
  }
  return out;
}

void AppController::disconnectSshHostAsync(const std::string& id) {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool || id.empty()) return;

  auto self = shared_from_this();
  auto pool_svc = svc->session_pool;
  pool_.post([self, pool_svc, id]() {
    const auto rep = pool_svc->disconnect(id);
    self->postUi([self, id, rep]() {
      self->ssh_test_states_.erase(id);
      const std::wstring id_w = utf::utf8ToWide(id);
      if (rep.was_connected) {
        self->showSidebarToast(
            self->isEnglish()
                ? (L"Disconnected " + id_w + L" (closed " + std::to_wstring(rep.closed_forwards) + L" forward(s))")
                : (L"已断开 " + id_w + L"（关闭转发 " + std::to_wstring(rep.closed_forwards) + L" 条）"),
            ToastTone::Neutral);
      } else {
        self->showSidebarToast(
            self->isEnglish() ? (id_w + L" is not connected") : (id_w + L" 当前未连接"),
            ToastTone::Neutral);
      }
    }, el::PostScope::Recompose);
  });
}

Result<std::vector<SshKnownHostKeyUiView>> AppController::querySshHostFingerprints(
    const std::string& id) const {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool) {
    return Error::make(ErrorDomain::Internal, "SSH_SERVICE_MISSING", "SSH service is unavailable");
  }
  auto keys = svc->session_pool->queryKnownHostFingerprints(id);
  if (!keys) return keys.error();

  std::vector<SshKnownHostKeyUiView> out;
  out.reserve(keys->size());
  for (const auto& k : *keys) {
    out.push_back({
        utf::utf8ToWide(k.host_pattern),
        utf::utf8ToWide(k.algorithm),
        utf::utf8ToWide(k.fingerprint),
    });
  }
  return out;
}

Result<size_t> AppController::forgetSshHostFingerprints(const std::string& id) {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool) {
    return Error::make(ErrorDomain::Internal, "SSH_SERVICE_MISSING", "SSH service is unavailable");
  }
  auto removed = svc->session_pool->forgetKnownHostKeys(id);
  if (!removed) return removed.error();
  ssh_test_states_.erase(id);
  const std::wstring id_w = utf::utf8ToWide(id);
  showSidebarToast(
      isEnglish()
          ? (L"Removed " + std::to_wstring(*removed) + L" known_hosts entry(ies) for " + id_w)
          : (L"已清除 " + id_w + L" 的 " + std::to_wstring(*removed) + L" 条主机密钥记录"),
      ToastTone::Neutral);
  notifyUiChanged();
  return removed;
}

std::vector<SshPortForwardUiView> AppController::listSshPortForwards() const {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool) return {};
  const auto items = svc->session_pool->listForwards();
  std::vector<SshPortForwardUiView> out;
  out.reserve(items.size());
  for (const auto& f : items) {
    SshPortForwardUiView v;
    v.id = f.id;
    v.host_id = f.host_id;
    v.local_addr = utf::utf8ToWide(f.local_host + ":" + std::to_string(f.local_port));
    v.remote_addr = utf::utf8ToWide(f.remote_host + ":" + std::to_string(f.remote_port));
    v.active_connections = f.active_connections;
    out.push_back(std::move(v));
  }
  return out;
}

void AppController::clearSshForwardError() {
  if (!ssh_forward_error_.empty()) {
    ssh_forward_error_.clear();
    notifyUiChanged();
  }
}

void AppController::openSshPortForwardAsync(
    std::string host_id,
    std::string local_host,
    uint16_t local_port,
    std::string remote_host,
    uint16_t remote_port,
    std::function<void(bool ok, std::wstring error)> on_done) {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool || host_id.empty()) {
    if (on_done) on_done(false, std::wstring(tr(L"SSH 服务不可用", L"SSH service is unavailable")));
    return;
  }
  ssh_forward_busy_ = true;
  ssh_forward_error_.clear();
  notifyUiChanged();

  auto self = shared_from_this();
  auto pool_svc = svc->session_pool;
  auto* gate = interaction_gate_.get();
  const auto stop = app_stop_.get_token();
  pool_.post([self, pool_svc, gate, stop,
              host_id = std::move(host_id),
              local_host = std::move(local_host),
              local_port,
              remote_host = std::move(remote_host),
              remote_port,
              on_done = std::move(on_done)]() mutable {
    auto res = pool_svc->openForward(host_id, std::move(local_host), local_port,
                                     std::move(remote_host), remote_port, gate, stop);
    self->postUi([self, res = std::move(res), on_done = std::move(on_done)]() mutable {
      self->ssh_forward_busy_ = false;
      if (res) {
        self->ssh_forward_error_.clear();
        const std::wstring ep = utf::utf8ToWide(
            res->local_host + ":" + std::to_string(res->local_port));
        self->showSidebarToast(
            self->isEnglish() ? (L"Port forward listening on " + ep) : (L"端口转发已开启监听: " + ep),
            ToastTone::Success);
        if (on_done) on_done(true, {});
      } else {
        const std::wstring err = utf::utf8ToWide(res.error().message);
        self->ssh_forward_error_ = err;
        if (on_done) on_done(false, err);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::closeSshPortForwardAsync(std::string forward_id) {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool || forward_id.empty()) return;

  auto self = shared_from_this();
  auto pool_svc = svc->session_pool;
  pool_.post([self, pool_svc, forward_id = std::move(forward_id)]() mutable {
    auto res = pool_svc->closeForward(forward_id);
    self->postUi([self, forward_id, res = std::move(res)]() {
      if (res && *res) {
        self->ssh_forward_error_.clear();
        self->showSidebarToast(
            self->isEnglish() ? (L"Closed port forward " + utf::utf8ToWide(forward_id))
                              : (L"已停止端口转发 " + utf::utf8ToWide(forward_id)),
            ToastTone::Neutral);
      } else if (!res) {
        self->ssh_forward_error_ = utf::utf8ToWide(res.error().message);
      }
    }, el::PostScope::Recompose);
  });
}

void AppController::openSshWorkspaceModal(std::string preselect_host_id) {
  const auto hosts = listSshHosts();
  ssh_modal_.cancelStop();
  ssh_modal_.open = true;
  ssh_modal_.resetAttempt();

  if (hosts.empty()) {
    ssh_modal_.host_id.clear();
    ssh_modal_.current_dir = L"/";
    notifyUiChanged();
    return;
  }

  std::string chosen = std::move(preselect_host_id);
  if (chosen.empty()) {
    if (auto cur_uri = exec::ssh::parseSshWorkspaceUri(utf::wideToUtf8(active_workspace_w_))) {
      chosen = cur_uri->host_id;
    }
  }
  const compat::SshHostProfile* matched = nullptr;
  for (const auto& h : hosts) {
    if (h.id == chosen) {
      matched = &h;
      break;
    }
  }
  if (!matched) matched = &hosts.front();
  selectSshModalHost(matched->id);
}

void AppController::closeSshWorkspaceModal(bool clear_pending_group) {
  ++ssh_modal_.req_gen;
  ssh_modal_.cancelStop();
  ssh_modal_.open = false;
  // 退场动效期间冻结当前进度/目录/错误快照，待 Dialog::onClosed 卸载完毕再由 finalizeSshWorkspaceModalClosed 统一清零
  if (clear_pending_group) {
    pending_add_target_mode_.clear();
    pending_add_target_group_.clear();
  }
  notifyUiChanged();
}

void AppController::finalizeSshWorkspaceModalClosed(uint64_t closed_gen) {
  if (ssh_modal_.req_gen != closed_gen || ssh_modal_.open) return;
  ssh_modal_.resetAttempt();
}

void AppController::selectSshModalHost(std::string host_id) {
  ssh_modal_.host_id = std::move(host_id);
  ssh_modal_.resetAttempt();
  std::wstring init_dir = L"~";
  if (auto svc = getSshService(plugin_mgr_); svc && svc->host_store) {
    if (auto prof = svc->host_store->findById(ssh_modal_.host_id);
        prof.has_value() && !prof->default_remote_dir.empty()) {
      init_dir = utf::utf8ToWide(prof->default_remote_dir);
    }
  }
  navigateSshModalDir(std::move(init_dir));
}

void AppController::cancelSshModalConnect() {
  ++ssh_modal_.req_gen;
  ssh_modal_.cancelStop();
  ssh_modal_.loading = false;
  ssh_modal_.connecting = false;
  ssh_modal_.show_progress = false;
  ssh_modal_.progress_delay_elapsed = false;
  ssh_modal_.error_code = L"SSH_CANCELLED";
  ssh_modal_.error = std::wstring(tr(L"已取消连接，可重新尝试或切换其他主机。",
                                     L"Connection cancelled. Retry or select another host."));
  notifyUiChanged();
}

void AppController::retrySshModalConnect() {
  if (ssh_modal_.host_id.empty()) return;
  navigateSshModalDir(ssh_modal_.current_dir.empty() ? std::wstring(L"~") : ssh_modal_.current_dir);
}

void AppController::copySshModalLogs() {
  if (ssh_modal_.logs.empty()) return;
  std::wstring joined;
  for (size_t i = 0; i < ssh_modal_.logs.size(); ++i) {
    if (i > 0) joined.push_back(L'\n');
    const auto& line = ssh_modal_.logs[i];
    if (line.level == exec::ssh::SshProgressLogLevel::Warn) joined += L"[WARN] ";
    else if (line.level == exec::ssh::SshProgressLogLevel::Error) joined += L"[ERROR] ";
    joined += line.text;
  }
  copyTextWithToast(joined, std::wstring(tr(L"已复制连接诊断日志", L"Diagnostic log copied")));
}

void AppController::navigateSshModalDir(std::wstring remote_dir) {
  auto svc = getSshService(plugin_mgr_);
  if (!svc || !svc->session_pool || ssh_modal_.host_id.empty()) {
    ssh_modal_.loading = false;
    ssh_modal_.connecting = false;
    ssh_modal_.show_progress = false;
    ssh_modal_.progress_delay_elapsed = false;
    notifyUiChanged();
    return;
  }

  ssh_modal_.cancelStop();
  auto attempt_stop = std::make_shared<std::stop_source>();
  ssh_modal_.stop = attempt_stop;

  if (remote_dir.empty()) remote_dir = L"~";
  ssh_modal_.current_dir = remote_dir;
  ssh_modal_.resetAttempt();
  ssh_modal_.loading = true;
  const uint64_t req_gen = ++ssh_modal_.req_gen;
  notifyUiChanged();

  auto self = shared_from_this();
  auto pool_svc = svc->session_pool;
  auto* gate = interaction_gate_.get();
  const std::string host_id = ssh_modal_.host_id;
  const std::string req_u8 = utf::wideToUtf8(remote_dir);

  // 短延迟 250ms 后才允许展开连接进度面板（与 on_stage 双向交汇，消除线程池排队导致的竞态丢触发）
  std::weak_ptr<AppController> weak_self = self;
  el::postDelayed(0.25, [weak_self, req_gen]() {
    auto c = weak_self.lock();
    if (!c || c->ssh_modal_.req_gen != req_gen || !c->ssh_modal_.loading) return;
    c->ssh_modal_.progress_delay_elapsed = true;
    if (c->ssh_modal_.connecting && !c->ssh_modal_.show_progress) {
      c->ssh_modal_.show_progress = true;
      c->notifyUiChanged();
    }
  });

  pool_.post([self, pool_svc, gate, attempt_stop, req_gen, host_id, req_u8]() {
    // 联动应用全局退出令牌，防止应用关闭时残留阻塞连接线程
    std::stop_callback app_cancel(self->app_stop_.get_token(), [attempt_stop]() {
      attempt_stop->request_stop();
    });
    const auto stop = attempt_stop->get_token();

    exec::ssh::SshConnectProgressReporter progress;
    progress.on_stage = [self, req_gen](exec::ssh::SshConnectStage st) {
      self->postUi([self, req_gen, st]() {
        if (self->ssh_modal_.req_gen != req_gen) return;
        self->ssh_modal_.connecting = true;
        self->ssh_modal_.stage = st;
        if (self->ssh_modal_.progress_delay_elapsed) {
          self->ssh_modal_.show_progress = true;
        }
        if (self->ssh_modal_.show_progress) {
          self->notifyUiChanged();
        }
      }, el::PostScope::CallbackOnly);
    };
    progress.on_log = [self, req_gen](exec::ssh::SshProgressLogLevel lv, std::string msg) {
      std::wstring msg_w = utf::utf8ToWide(msg);
      self->postUi([self, req_gen, lv, msg_w = std::move(msg_w)]() mutable {
        if (self->ssh_modal_.req_gen != req_gen) return;
        // 单次尝试最多保留 200 行诊断日志；进度未展开前静默积累，不触发多余重绘
        while (self->ssh_modal_.logs.size() >= 200u) {
          self->ssh_modal_.logs.pop_front();
        }
        self->ssh_modal_.logs.push_back(SshModalLogLine{lv, std::move(msg_w)});
        ++self->ssh_modal_.log_seq;
        if (self->ssh_modal_.show_progress) {
          self->notifyUiChanged();
        }
      }, el::PostScope::CallbackOnly);
    };

    auto conn = pool_svc->acquire(host_id, gate, stop, 0, &progress);
    if (!conn) {
      const std::wstring err_code = utf::utf8ToWide(conn.error().code);
      const std::wstring err = utf::utf8ToWide(conn.error().message);
      self->postUi([self, req_gen, err_code, err]() {
        if (self->ssh_modal_.req_gen != req_gen) return;
        self->ssh_modal_.loading = false;
        self->ssh_modal_.connecting = false;
        self->ssh_modal_.show_progress = false;
        self->ssh_modal_.stop.reset();
        self->ssh_modal_.error_code = err_code;
        self->ssh_modal_.error = err;
        self->ssh_modal_.entries.clear();
      }, el::PostScope::Recompose);
      return;
    }

    const std::string& home = conn.value()->remoteHomeDir();
    std::string target_dir = req_u8;
    if (target_dir == "~") {
      target_dir = home;
    } else if (target_dir.starts_with("~/")) {
      target_dir = exec::ssh::normalizeRemotePosixPath(target_dir.substr(2), home);
    } else {
      target_dir = exec::ssh::normalizeRemotePosixPath(target_dir, home);
    }

    auto listed = conn.value()->sftpListDir(target_dir);
    if (!listed) {
      const std::wstring err_code = utf::utf8ToWide(listed.error().code);
      const std::wstring err = utf::utf8ToWide(listed.error().message);
      self->postUi([self, req_gen, target_dir, err_code, err]() {
        if (self->ssh_modal_.req_gen != req_gen) return;
        self->ssh_modal_.current_dir = utf::utf8ToWide(target_dir);
        self->ssh_modal_.loading = false;
        self->ssh_modal_.connecting = false;
        self->ssh_modal_.show_progress = false;
        self->ssh_modal_.stop.reset();
        self->ssh_modal_.error_code = err_code;
        self->ssh_modal_.error = err;
        self->ssh_modal_.entries.clear();
      }, el::PostScope::Recompose);
      return;
    }

    auto items = std::move(listed.value());
    std::sort(items.begin(), items.end(), [](const agent::DirEntry& a, const agent::DirEntry& b) {
      if (a.is_dir != b.is_dir) return a.is_dir > b.is_dir;
      return a.name < b.name;
    });

    std::vector<SshRemoteDirEntryView> views;
    views.reserve(items.size());
    for (const auto& d : items) {
      if (d.name.empty() || d.name == "." || d.name == "..") continue;
      SshRemoteDirEntryView v;
      v.name = utf::utf8ToWide(d.name);
      v.full_path = utf::utf8ToWide(
          exec::ssh::normalizeRemotePosixPath(d.name, target_dir));
      v.is_dir = d.is_dir;
      v.size_bytes = d.size_bytes;
      views.push_back(std::move(v));
    }

    self->postUi([self, req_gen, target_dir, views = std::move(views)]() mutable {
      if (self->ssh_modal_.req_gen != req_gen) return;
      self->ssh_modal_.current_dir = utf::utf8ToWide(target_dir);
      self->ssh_modal_.loading = false;
      self->ssh_modal_.connecting = false;
      self->ssh_modal_.show_progress = false;
      self->ssh_modal_.stop.reset();
      self->ssh_modal_.error.clear();
      self->ssh_modal_.error_code.clear();
      self->ssh_modal_.entries = std::move(views);
    }, el::PostScope::Recompose);
  });
}

void AppController::navigateSshModalParent() {
  const std::string cur = utf::wideToUtf8(ssh_modal_.current_dir);
  if (cur.empty() || cur == "/") return;
  const std::string parent = exec::ssh::normalizeRemotePosixPath("..", cur);
  navigateSshModalDir(utf::utf8ToWide(parent));
}

void AppController::confirmSshWorkspaceModal(std::wstring override_dir) {
  if (ssh_modal_.host_id.empty()) return;
  std::string dir_u8 = utf::wideToUtf8(override_dir.empty() ? ssh_modal_.current_dir : override_dir);
  if (dir_u8.empty()) dir_u8 = "~";
  const std::string uri = exec::ssh::formatSshWorkspaceUri(ssh_modal_.host_id, dir_u8);
  closeSshWorkspaceModal(false);
  addWorkspaceFolder(uri);
}

}  // namespace dsh::ui
