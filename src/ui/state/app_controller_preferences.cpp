#include "ui/state/app_controller.h"

#include "ui/widgets/markdown_image_cache.h"
#include "ui/views/plugins/cua_pip_window.h"

#include "agent/agent_loop.h"
#include "agent/multi/schedule_service.h"
#include "agent/multi/session_turn_pump.h"
#include "agent/multi/team_service.h"
#include "agent/preset_registry.h"
#include "agent/session_manager.h"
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

bool isDeepSeekProviderId(std::string_view provider) noexcept {
  return provider == "deepseek" || provider == "deepseek-official" ||
         provider == "deepseek-account" || provider.starts_with("deepseek");
}

std::string derivePermissionModeFromState(agent::SandboxMode sb,
                                          std::string_view policy,
                                          bool auto_on) {
  if (sb == agent::SandboxMode::ReadOnly && (policy == "on-request" || policy == "ask")) {
    return "read-only";
  }
  if (sb == agent::SandboxMode::WorkspaceWrite && (policy == "on-request" || policy == "ask")) {
    return "workspace-write";
  }
  if (sb == agent::SandboxMode::DangerFullAccess && policy == "auto") {
    return auto_on ? "auto" : "danger-full-access";
  }
  if (sb == agent::SandboxMode::DangerFullAccess && policy == "never") {
    return "danger-full-access";
  }
  return "custom";
}

}  // namespace

llm::ModelSelection AppController::modelSelectionForSession(std::string_view session_id) const {
  auto makeGlobalDefault = [&]() {
    llm::ModelSelection sel;
    sel.provider = config_.default_provider;
    sel.model = config_.default_model;
    sel.reasoning_effort = config_.default_reasoning_effort;
    if (sel.reasoning_effort.empty() && isDeepSeekProviderId(sel.provider)) {
      sel.reasoning_effort = "high";
    }
    if (providers_) {
      if (auto mdef = providers_->findModelDefinition(sel.provider, sel.model)) {
        sel.max_tokens = mdef->max_tokens;
      }
    }
    return sel;
  };
  if (session_id.empty()) {
    return staged_model_selection_.value_or(makeGlobalDefault());
  }
  const std::string sid(session_id);
  if (auto it = pending_session_model_overrides_.find(sid);
      it != pending_session_model_overrides_.end() && !it->second.provider.empty() && !it->second.model.empty()) {
    return it->second;
  }
  if (auto live = findLiveAgentFor(sid)) {
    auto sel = live->options().selection;
    if (!sel.provider.empty() && !sel.model.empty()) return sel;
  }
  if (sid == active_session_id_ && active_session_model_selection_.has_value() &&
      !active_session_model_selection_->provider.empty() && !active_session_model_selection_->model.empty()) {
    return *active_session_model_selection_;
  }
  for (const auto& entry : cached_tail_views_) {
    if (entry.session_id == sid &&
        !entry.view.active_provider.empty() && !entry.view.active_model.empty()) {
      llm::ModelSelection cached_sel;
      cached_sel.provider = entry.view.active_provider;
      cached_sel.model = entry.view.active_model;
      cached_sel.reasoning_effort = entry.view.active_reasoning_effort;
      if (providers_) {
        if (auto mdef = providers_->findModelDefinition(cached_sel.provider, cached_sel.model)) {
          cached_sel.max_tokens = mdef->max_tokens;
        }
      }
      return cached_sel;
    }
  }
  return makeGlobalDefault();
}

llm::ModelSelection AppController::activeModelSelection() const {
  return modelSelectionForSession(active_session_id_);
}

void AppController::setModelSelection(std::string provider,
                                      std::string model,
                                      std::string effort,
                                      bool preserve_effort_if_compatible) {
  setModelSelectionForSession(active_session_id_, std::move(provider), std::move(model),
                              std::move(effort), preserve_effort_if_compatible);
}

void AppController::setModelSelectionForSession(std::string_view session_id,
                                                std::string provider,
                                                std::string model,
                                                std::string effort,
                                                bool preserve_effort_if_compatible) {
  const std::string sid(session_id);
  const bool is_active = (sid == active_session_id_);
  if (!sid.empty() && isReadOnlySubagentSession(sid)) {
    showSidebarToast(std::wstring(tr(L"只读子代理会话不允许切换模型", L"Cannot switch model in a read-only subagent")),
                     ToastTone::Warning);
    return;
  }

  // 解析新模型兼容的思考强度：切换模型时优先保留当前兼容档位，否则落回该模型默认档位（DeepSeek 默认 high）
  std::vector<std::string> supported_efforts;
  bool efforts_disabled = false;
  int max_tokens = 0;
  if (providers_) {
    if (auto mdef = providers_->findModelDefinition(provider, model)) {
      max_tokens = mdef->max_tokens;
      if (mdef->reasoning_efforts_specified && !mdef->has_reasoning_efforts) {
        efforts_disabled = true;
      } else if (!mdef->reasoning_efforts.empty()) {
        for (const auto& [lvl, _] : mdef->reasoning_efforts) supported_efforts.push_back(lvl);
      }
    }
  }
  if (!efforts_disabled && supported_efforts.empty()) {
    if (isDeepSeekProviderId(provider)) {
      supported_efforts = {"off", "low", "high", "max"};
    } else {
      supported_efforts = {"off", "low", "medium", "high"};
    }
  }

  std::string resolved_effort = std::move(effort);
  if (efforts_disabled) {
    resolved_effort.clear();
  } else if (preserve_effort_if_compatible) {
    const std::string cur_eff = modelSelectionForSession(sid).reasoning_effort;
    const bool compatible = !cur_eff.empty() &&
                            std::find(supported_efforts.begin(), supported_efforts.end(), cur_eff) !=
                                supported_efforts.end();
    if (compatible) {
      resolved_effort = cur_eff;
    } else {
      resolved_effort = isDeepSeekProviderId(provider) ? "high" : std::string{};
    }
  }

  llm::ModelSelection sel;
  sel.provider = std::move(provider);
  sel.model = std::move(model);
  sel.reasoning_effort = std::move(resolved_effort);
  sel.max_tokens = max_tokens;

  if (is_active) {
    // 主区切换时同步更新未来新会话默认值，但不污染其他已有会话
    config_.default_provider = sel.provider;
    config_.default_model = sel.model;
    config_.default_reasoning_effort = sel.reasoning_effort;
    if (session_mgr_) {
      auto def = session_mgr_->defaultAgentOptions();
      def.selection = sel;
      session_mgr_->setDefaultAgentOptions(std::move(def));
    }
    persistConfigAsync();
  }

  if (sid.empty()) {
    staged_model_selection_ = sel;
  } else {
    const std::optional<llm::ModelSelection> prev_active_sel = active_session_model_selection_;
    if (is_active) active_session_model_selection_ = sel;
    pending_session_model_overrides_[sid] = sel;
    std::filesystem::path log_path = is_active ? active_log_path_ : std::filesystem::path{};
    auto self = shared_from_this();
    mutateSessionOnStrand(
        sid, std::move(log_path),
        [sel](const std::shared_ptr<agent::AgentLoop>& live) {
          live->setModelSelection(sel);
          return true;
        },
        [sel](const compat::SessionHeader&, compat::SessionSeq next_seq) {
          nlohmann::json d = {
              {"provider", sel.provider},
              {"model", sel.model},
              {"reasoningEffort", sel.reasoning_effort.empty() ? nlohmann::json(nullptr)
                                                               : nlohmann::json(sel.reasoning_effort)},
          };
          return std::vector<compat::SessionEvent>{
              compat::SessionEvent{"model/selection", next_seq, nowEpochMs(), std::move(d)},
          };
        },
        [self, sid, sel, prev_active_sel](bool ok) {
          if (auto it = self->pending_session_model_overrides_.find(sid);
              it != self->pending_session_model_overrides_.end() &&
              it->second.provider == sel.provider &&
              it->second.model == sel.model &&
              it->second.reasoning_effort == sel.reasoning_effort) {
            self->pending_session_model_overrides_.erase(it);
          }
          if (!ok) {
            if (self->active_session_id_ == sid) {
              self->active_session_model_selection_ = prev_active_sel;
              self->rebuildModelAndEffortOptions();
            }
            self->notifyUiChanged();
          }
        });
  }

  if (is_active) rebuildModelAndEffortOptions();
  notifyUiChanged();
}

void AppController::setReasoningEffort(std::string effort) {
  const auto cur = activeModelSelection();
  setModelSelection(cur.provider, cur.model, std::move(effort), /*preserve_effort_if_compatible=*/false);
}

std::string AppController::activeSessionPermissionMode() const {
  const bool auto_on = plugin_mgr_ && plugin_mgr_->isActive("auto-review");
  if (active_session_id_.empty()) {
    std::string norm = agent::normalizePermissionPreset(
        staged_permission_mode_.value_or(config_.default_permission_mode));
    if (norm == "auto" && !auto_on) norm = "workspace-write";
    return norm;
  }
  if (auto it = pending_session_permission_overrides_.find(active_session_id_);
      it != pending_session_permission_overrides_.end()) {
    std::string norm = agent::normalizePermissionPreset(it->second);
    if (norm == "auto" && !auto_on) norm = "workspace-write";
    return norm;
  }
  if (auto live = findLiveAgentFor(active_session_id_)) {
    return derivePermissionModeFromState(live->sandboxMode(), live->approvalPolicy(), auto_on);
  }
  if (!active_session_permission_mode_.empty()) {
    if (active_session_permission_mode_ == "custom") return "custom";
    std::string norm = agent::normalizePermissionPreset(active_session_permission_mode_);
    if (norm == "auto" && !auto_on) norm = "workspace-write";
    return norm;
  }
  // 已有历史会话在异步投影完成前或无权限事件时回退组合基线 workspace-write，不套用设置页全局默认权限
  return "workspace-write";
}

std::string AppController::permissionModeForSession(std::string_view session_id) const {
  if (session_id.empty() || session_id == active_session_id_) {
    return activeSessionPermissionMode();
  }
  const bool auto_on = plugin_mgr_ && plugin_mgr_->isActive("auto-review");
  const std::string sid(session_id);
  if (auto it = pending_session_permission_overrides_.find(sid);
      it != pending_session_permission_overrides_.end()) {
    std::string norm = agent::normalizePermissionPreset(it->second);
    if (norm == "auto" && !auto_on) norm = "workspace-write";
    return norm;
  }
  if (auto live = findLiveAgentFor(sid)) {
    return derivePermissionModeFromState(live->sandboxMode(), live->approvalPolicy(), auto_on);
  }
  for (const auto& entry : cached_tail_views_) {
    if (entry.session_id == sid && !entry.view.permission_preset.empty()) {
      if (entry.view.permission_preset == "custom") return "custom";
      std::string norm = agent::normalizePermissionPreset(entry.view.permission_preset);
      if (norm == "auto" && !auto_on) norm = "workspace-write";
      return norm;
    }
  }
  return "workspace-write";
}

void AppController::setSandboxModeForSession(std::string_view session_id,
                                             std::string mode,
                                             bool record_audit,
                                             std::string raw_input) {
  const std::string norm = agent::normalizePermissionPreset(mode);
  const std::string sid(session_id);

  if (sid.empty()) {
    staged_permission_mode_ = norm;
    resolveActiveWorld();
    notifyUiChanged();
    return;
  }

  const std::string prev_active_perm = active_session_permission_mode_;
  if (sid == active_session_id_) {
    active_session_permission_mode_ = norm;
    resolveActiveWorld();
  }
  pending_session_permission_overrides_[sid] = norm;
  notifyUiChanged();

  std::filesystem::path log_path = (sid == active_session_id_) ? active_log_path_ : std::filesystem::path{};
  const std::string cmd_id = record_audit ? ("cmd-" + crypto::randomUuidV4().substr(0, 8)) : std::string{};
  auto self = shared_from_this();
  mutateSessionOnStrand(
      sid, std::move(log_path),
      [norm, record_audit, cmd_id, raw_input](const std::shared_ptr<agent::AgentLoop>& live) {
        std::vector<compat::SessionEvent> audit;
        if (record_audit) {
          audit = makeCommandAuditEvents(0, nowEpochMs(), cmd_id, "permission", norm, raw_input, true,
                                         "Permission switched to " + norm);
          (void)live->appendDomainEvent("command/run", std::move(audit[0].data));
        }
        live->setPermissionPreset(norm);
        if (record_audit) {
          (void)live->appendDomainEvent("command/done", std::move(audit[1].data));
        }
        return true;
      },
      [norm, record_audit, cmd_id, raw_input](const compat::SessionHeader&, compat::SessionSeq next_seq) {
        const auto target_sb = agent::sandboxModeForPermissionPreset(norm);
        const std::string wire_policy = (norm == "danger-full-access") ? "never" : "ask";
        const int64_t ts = nowEpochMs();
        std::vector<compat::SessionEvent> evs;
        std::vector<compat::SessionEvent> audit;
        if (record_audit) {
          audit = makeCommandAuditEvents(next_seq, ts, cmd_id, "permission", norm, raw_input, true,
                                         "Permission switched to " + norm);
          evs.push_back(std::move(audit[0]));
          ++next_seq;
        }
        evs.push_back({"permission/preset", next_seq++, ts, {{"preset", norm}}});
        evs.push_back({"sandbox/mode", next_seq++, ts, {{"mode", std::string(agent::sandboxModeName(target_sb))}}});
        evs.push_back({"approval/policy", next_seq++, ts, {{"policy", wire_policy}}});
        if (record_audit) {
          audit[1].seq = next_seq++;
          evs.push_back(std::move(audit[1]));
        }
        return evs;
      },
      [self, sid, norm, prev_active_perm](bool ok) {
        if (auto it = self->pending_session_permission_overrides_.find(sid);
            it != self->pending_session_permission_overrides_.end() && it->second == norm) {
          self->pending_session_permission_overrides_.erase(it);
        }
        if (!ok) {
          if (self->active_session_id_ == sid) {
            self->active_session_permission_mode_ = prev_active_perm;
            self->resolveActiveWorld();
          }
          self->notifyUiChanged();
        }
      });
}

void AppController::setSandboxMode(std::string mode) {
  setSandboxModeForSession(active_session_id_, std::move(mode), false);
}

bool AppController::isPlanModeForSession(std::string_view session_id) const {
  if (session_id.empty() || session_id == active_session_id_) return plan_mode_;
  const std::string sid(session_id);
  if (auto it = pending_session_plan_overrides_.find(sid); it != pending_session_plan_overrides_.end()) {
    return it->second;
  }
  if (auto live = findLiveAgentFor(sid)) {
    return live->planMode();
  }
  for (const auto& entry : cached_tail_views_) {
    if (entry.session_id == sid) return entry.view.plan_mode;
  }
  return false;
}

bool AppController::isReadOnlySubagentSession(std::string_view session_id) const {
  if (session_id.empty()) return false;
  if (session_id == active_session_id_) {
    return active_subagent_lineage_.is_subagent && !active_subagent_lineage_.continuable;
  }
  const std::string sid(session_id);
  const SessionListRow* row = nullptr;
  for (const auto& r : sessions_) {
    if (r.id == sid) {
      row = &r;
      break;
    }
  }
  const auto hdr = session_mgr_ ? session_mgr_->findKnownHeader(sid) : std::nullopt;
  const std::string origin =
      (row && !row->origin.empty()) ? row->origin : (hdr && hdr->origin ? *hdr->origin : std::string{});
  const int depth = hdr ? hdr->delegation_depth : 0;
  // 团队成员或显式非子代理会话绝不误判为只读
  if (origin == "team" || origin == "teammate") return false;
  if (!compat::isSubagentOrigin(origin) && depth <= 0) return false;

  if (auto cit = subagent_continuable_cache_.find(sid); cit != subagent_continuable_cache_.end()) {
    return !cit->second;
  }

  // mode 只取 descriptor/catalog 的规范字段；缺失或非法值按只读 unknown 处理，绝不由 agent_type/preset 猜。
  for (const auto& sp : active_spawned_subagents_) {
    if (sp.child_session_id == sid && !sp.mode.empty()) return sp.mode != "continuable";
  }
  for (const auto& sp : active_subagent_lineage_.siblings) {
    if (sp.child_session_id == sid && !sp.mode.empty()) return sp.mode != "continuable";
  }
  const std::string parent_id =
      (row && !row->parent_session_id.empty())
          ? row->parent_session_id
          : (hdr && hdr->parent_session ? *hdr->parent_session : std::string{});
  for (const auto& entry : cached_tail_views_) {
    if (!parent_id.empty() && entry.session_id != parent_id) continue;
    for (const auto& sp : entry.view.spawned_subagents) {
      if (sp.child_session_id == sid && !sp.mode.empty()) return sp.mode != "continuable";
    }
  }
  for (const auto& task : active_team_projection_.tasks) {
    if (task.owner_id.has_value() && *task.owner_id == sid) return false;
  }

  // 检查活体子会话的 subagent/descriptor 与活体父会话的 subagent/catalog 模式
  if (auto live_child = findLiveAgentFor(sid)) {
    std::optional<bool> cont;
    live_child->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      for (const auto& ev : evs) {
        if (ev.type == "subagent/descriptor" && ev.data.is_object()) {
          const std::string mode = safeJsonStr(ev.data, "mode");
          if (mode == "continuable") cont = true;
          else if (!mode.empty()) cont = false;
          else cont.reset();
        }
      }
    });
    if (cont.has_value()) {
      subagent_continuable_cache_[sid] = *cont;
      return !*cont;
    }
  }
  if (!parent_id.empty()) {
    if (auto live_parent = findLiveAgentFor(parent_id)) {
      std::optional<bool> cont;
      live_parent->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
        for (const auto& ev : evs) {
          if ((ev.type == "subagent/catalog" || ev.type == "subagent/spawn") && ev.data.is_object()) {
            std::string cid = safeJsonStr(ev.data, "childId");
            if (cid.empty()) cid = safeJsonStr(ev.data, "childSessionId");
            if (cid != sid) continue;
            const std::string mode = safeJsonStr(ev.data, "mode");
            if (mode == "continuable") {
              cont = true;
            } else if (!mode.empty()) {
              cont = false;
            }
          }
        }
      });
      if (cont.has_value()) {
        subagent_continuable_cache_[sid] = *cont;
        return !*cont;
      }
    }
  }
  if (plugin_mgr_) {
    if (auto tsvc = plugin_mgr_->services().get<agent::TeamService>()) {
      if (tsvc->isEnabled(sid) || (!parent_id.empty() && tsvc->isEnabled(parent_id))) {
        return false;
      }
    }
  }
  return true;
}

std::wstring AppController::workspacePathForSession(std::string_view session_id) const {
  if (session_id.empty() || session_id == active_session_id_) return active_workspace_w_;
  for (const auto& r : sessions_) {
    if (r.id == session_id && !r.cwd.empty()) {
      return utf::utf8ToWide(r.cwd);
    }
  }
  return active_workspace_w_;
}

void AppController::setPlanModeForSession(std::string_view session_id,
                                          bool enabled,
                                          bool record_audit,
                                          std::string raw_input) {
  const std::string sid(session_id);
  const bool is_active = (sid == active_session_id_);
  if (enabled && !isPlanModeAllowedForSession(sid)) {
    showSidebarToast(std::wstring(tr(L"当前预设模式未启用 Plan 模式", L"Plan mode is disabled in this preset")),
                     ToastTone::Warning);
    return;
  }
  const bool prev_plan = plan_mode_;
  if (is_active) {
    plan_mode_ = enabled;
  }
  if (sid.empty()) {
    notifyUiChanged();
    return;
  }

  pending_session_plan_overrides_[sid] = enabled;
  notifyUiChanged();

  std::filesystem::path log_path = is_active ? active_log_path_ : std::filesystem::path{};
  const std::string cmd_id = record_audit ? ("cmd-" + crypto::randomUuidV4().substr(0, 8)) : std::string{};
  const std::string args = enabled ? "on" : "off";
  auto self = shared_from_this();
  mutateSessionOnStrand(
      sid, std::move(log_path),
      [enabled, record_audit, cmd_id, args, raw_input](const std::shared_ptr<agent::AgentLoop>& live) {
        std::vector<compat::SessionEvent> audit;
        if (record_audit) {
          audit = makeCommandAuditEvents(0, nowEpochMs(), cmd_id, "plan", args,
                                         raw_input.empty() ? "/plan" : raw_input, true,
                                         enabled ? "Entered Plan mode" : "Exited Plan mode");
          (void)live->appendDomainEvent("command/run", std::move(audit[0].data));
        }
        live->setPlanMode(enabled);
        if (record_audit) {
          (void)live->appendDomainEvent("command/done", std::move(audit[1].data));
        }
        return true;
      },
      [enabled, record_audit, cmd_id, args, raw_input](const compat::SessionHeader&, compat::SessionSeq next_seq) {
        const int64_t ts = nowEpochMs();
        std::vector<compat::SessionEvent> evs;
        std::vector<compat::SessionEvent> audit;
        if (record_audit) {
          audit = makeCommandAuditEvents(next_seq, ts, cmd_id, "plan", args,
                                         raw_input.empty() ? "/plan" : raw_input, true,
                                         enabled ? "Entered Plan mode" : "Exited Plan mode");
          evs.push_back(std::move(audit[0]));
          ++next_seq;
        }
        evs.push_back({"plan/mode", next_seq++, ts, {{"active", enabled}}});
        if (record_audit) {
          audit[1].seq = next_seq++;
          evs.push_back(std::move(audit[1]));
        }
        return evs;
      },
      [self, sid, enabled, prev_plan](bool ok) {
        if (auto it = self->pending_session_plan_overrides_.find(sid);
            it != self->pending_session_plan_overrides_.end() && it->second == enabled) {
          self->pending_session_plan_overrides_.erase(it);
        }
        if (!ok) {
          if (self->active_session_id_ == sid) {
            self->plan_mode_ = prev_plan;
          }
          self->notifyUiChanged();
        }
      });
}

void AppController::togglePlanMode() {
  if (!plan_mode_ && !isPlanModeAllowed()) {
    showSidebarToast(std::wstring(tr(L"当前预设模式未启用 Plan 模式", L"Plan mode is disabled in this preset")),
                     ToastTone::Warning);
    return;
  }
  setPlanModeForSession(active_session_id_, !plan_mode_, false);
}

void AppController::persistConfigAsync() {
  // 辅助模型行正在异步提交时，普通配置保存先记账稍后再写，避免陈旧 config_ 覆盖刚确认的行。
  if (auxiliary_write_pending_.load(std::memory_order_acquire) > 0) {
    auxiliary_config_resave_needed_ = true;
    return;
  }
  auto cfg_copy = config_;
  auto store = config_store_;
  auto strand_upd = strand_update_fields_;
  auto self = shared_from_this();
  const uint64_t generation = ++persist_generation_;
  pending_config_saves_.fetch_add(1, std::memory_order_acq_rel);
  persist_strand_->post([self, store, strand_upd, cfg_copy = std::move(cfg_copy), generation]() mutable {
    // 严格复用 persist_strand_ 已提交的最新更新渠道，杜绝设置保存与渠道切换并发覆写
    if (strand_upd && strand_upd->active) {
      cfg_copy.update_channel = strand_upd->channel;
      cfg_copy.update_channel_unlocked = strand_upd->unlocked;
    }
    const auto saved = store->save(cfg_copy);
    const bool ok = saved.ok();
    const auto chat_snapshot = cfg_copy.chat_enabled;
    const auto legacy_snapshot = cfg_copy.legacy_enabled;
    self->pending_config_saves_.fetch_sub(1, std::memory_order_acq_rel);
    self->postUi([self, ok, generation, chat_snapshot, legacy_snapshot]() {
      self->handleConfigSaveResult(ok, generation, chat_snapshot, legacy_snapshot);
    }, el::PostScope::Recompose);
  });
}

void AppController::handleConfigSaveResult(bool ok,
                                            uint64_t generation,
                                            std::optional<bool> chat_enabled_snapshot,
                                            std::optional<bool> legacy_snapshot) {
  // 成功结果按代次更新“最后成功保存值”，即使后续保存仍在途也要记录；错误只由最新代次的结果置/清
  if (ok) {
    if (generation > last_saved_generation_) {
      last_saved_generation_ = generation;
      last_saved_chat_enabled_ = chat_enabled_snapshot;
      last_saved_legacy_enabled_ = legacy_snapshot;
    }
    if (generation != persist_generation_) return;
    chat_mode_error_ = ChatModeError::None;
    legacy_save_error_ = ChatModeError::None;
    notifyUiChanged();
    return;
  }
  // 旧代次的失败已被更新的保存意图覆盖，不再提示
  if (generation != persist_generation_) return;
  // 保存失败不回滚内存：当前值与最后一次成功保存值不同才置保存失败错误
  bool error_changed = false;
  if (config_.chat_enabled != last_saved_chat_enabled_ &&
      chat_mode_error_ != ChatModeError::SaveFailed) {
    chat_mode_error_ = ChatModeError::SaveFailed;
    error_changed = true;
  }
  if (config_.legacy_enabled != last_saved_legacy_enabled_ &&
      legacy_save_error_ != ChatModeError::SaveFailed) {
    legacy_save_error_ = ChatModeError::SaveFailed;
    error_changed = true;
  }
  if (error_changed) notifyUiChanged();
}

void AppController::persistWorkspaceSnapshotAsync() {
  // WorkspaceRegistry 是唯一写入者；该遗留入口不再落盘，修改必须经 Registry 成功后刷新缓存。
}

void AppController::copyToClipboard(std::wstring_view text) {
  el::platform().setClipboardText(text);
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

void AppController::setPluginWorkspaceTab(std::string tab) {
  if (plugin_workspace_tab_ == tab) return;
  plugin_workspace_tab_ = std::move(tab);
  persistUiPrefsJsonAsync();
}

void AppController::setPluginWorkspaceSelection(std::string key) {
  if (plugin_workspace_selection_ == key) return;
  plugin_workspace_selection_ = std::move(key);
  persistUiPrefsJsonAsync();
}

void AppController::setPluginWorkspaceSidebarWidth(float width, bool persist) {
  const float next = std::clamp(std::round(width), 228.f, 320.f);
  if (plugin_workspace_sidebar_width_ != next) {
    plugin_workspace_sidebar_width_ = next;
    notifyUiChanged();
  }
  // 拖动期间只改内存宽度；松手时即使宽度与开始时相同也要落盘（否则拖回原位会丢失最终宽度）
  if (persist && !splitterLiveDraggingFlag()) persistUiPrefsJsonAsync();
}

// 凭据重置提示在确认前跨重启保留；重复的 --credentials-reset 或单实例转发不会叠加多条。
void AppController::announceCredentialsReset() {
  const std::string notice = "credentials-reset";
  if (welcome_notice_ == notice) return;
  welcome_notice_ = notice;
  notifyUiChanged();
  persistUiPrefsJsonAsync();
}

void AppController::acknowledgeWelcomeNotice() {
  if (welcome_notice_.empty()) return;
  welcome_notice_.clear();
  notifyUiChanged();
  persistUiPrefsJsonAsync();
}

std::wstring AppController::welcomeNoticeMessage() const {
  std::string primary;
  for (const char ch : config_.language) {
    if (ch == '-' || ch == '_') break;
    primary.push_back(static_cast<char>((ch >= 'A' && ch <= 'Z') ? ch - 'A' + 'a' : ch));
  }
  if (primary == "zh") return L"凭据已重置，请重新登录或添加 API Key";
  if (primary == "ja") return L"認証情報をリセットしました。ログインするかAPIキーを追加してください。";
  if (primary == "es") return L"Las credenciales se restablecieron. Inicie sesión o agregue una clave API para continuar.";
  if (primary == "fr") return L"Les identifiants ont été réinitialisés. Connectez-vous ou ajoutez une clé API pour continuer.";
  if (primary == "de") return L"Die Anmeldedaten wurden zurückgesetzt. Melden Sie sich an oder fügen Sie einen API-Schlüssel hinzu, um fortzufahren.";
  if (primary == "ru") return L"Учетные данные сброшены. Войдите или добавьте ключ API, чтобы продолжить.";
  if (primary == "pt") return L"As credenciais foram redefinidas. Faça login ou adicione uma chave API para continuar.";
  return L"Credentials were reset. Sign in or add an API key to continue.";
}

void AppController::loadPersistedUiState() {
  last_saved_chat_enabled_ = config_.chat_enabled;
  last_saved_legacy_enabled_ = config_.legacy_enabled;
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
    if (j.contains("welcomeNotice") && j["welcomeNotice"].is_string()) {
      const auto notice = j["welcomeNotice"].get<std::string>();
      welcome_notice_ = (notice == "credentials-reset") ? notice : std::string();
    }
    if (j.contains("pluginWorkspace") && j["pluginWorkspace"].is_object()) {
      const auto& pw = j["pluginWorkspace"];
      if (pw.contains("tab") && pw["tab"].is_string()) plugin_workspace_tab_ = pw["tab"].get<std::string>();
      if (pw.contains("selection") && pw["selection"].is_string()) {
        plugin_workspace_selection_ = pw["selection"].get<std::string>();
      }
      if (pw.contains("sidebarWidth") && pw["sidebarWidth"].is_number()) {
        const double width = pw["sidebarWidth"].get<double>();
        if (std::isfinite(width)) plugin_workspace_sidebar_width_ = std::clamp(std::round(static_cast<float>(width)), 228.f, 320.f);
      }
    }
    if (j.contains("drafts") && j["drafts"].is_object()) {
      for (const auto& [k, v] : j["drafts"].items()) {
        if (!v.is_object()) continue;
        SessionDraftState st;
        st.draft = utf::utf8ToWide(safeJsonStr(v, "text"));
        if (v.contains("attachments") && v["attachments"].is_array()) {
          for (const auto& a : v["attachments"]) {
            if (a.is_string()) st.attachments.push_back(utf::utf8ToWide(a.get<std::string>()));
          }
        }
        if (v.contains("quote") && v["quote"].is_object()) {
          const auto& qj = v["quote"];
          PendingQuoteChip qc;
          qc.label = utf::utf8ToWide(safeJsonStr(qj, "label", safeJsonStr(qj, "preview")));
          qc.content = utf::utf8ToWide(safeJsonStr(qj, "content", safeJsonStr(qj, "fullText")));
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
  root["welcomeNotice"] = welcome_notice_;
  root["pluginWorkspace"] = {{"tab", plugin_workspace_tab_},
                              {"selection", plugin_workspace_selection_},
                              {"sidebarWidth", plugin_workspace_sidebar_width_}};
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
