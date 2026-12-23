#include "ui/views/plugins/cua_cast_window_internal.h"

namespace dsh::ui {

bool CuaLocalCastManager::syncWithController(const std::shared_ptr<AppController>& ctrl,
                                             const std::shared_ptr<plugin::CuaAccessService>& svc,
                                             bool block_preview) {
  if (!impl_->app || !ctrl || !svc) {
    impl_->unbindAvoidService();
    closeAll();
    return false;
  }
  // 每次同步确认当前服务实例；插件重载换实例时解绑旧回调并重报现有窗口矩形
  impl_->bindAvoidService(svc);

  if (block_preview) {
    closeAll();
    return false;
  }

  const int64_t now_ms = epochNowMs();
  const std::string active_sid = ctrl->activeSessionId();
  if (active_sid.empty()) {
    // 空白新会话页严禁展示其他历史会话的本地投屏窗（空串传入 listLocalCastTargets 会关闭会话过滤）
    closeAll();
    return false;
  }
  auto targets = svc->listLocalCastTargets(active_sid);
  std::vector<plugin::CuaCastTarget> live_targets;
  for (auto& t : targets) {
    if (t.hwnd_val == 0) continue;
    const int64_t exp_ms = (t.expires_at_ms > 0) ? t.expires_at_ms : (t.last_active_ms + kPreviewIdleTimeoutMs);
    if (exp_ms > 0 && now_ms > exp_ms) continue;
#ifdef _WIN32
    if (!IsWindow(reinterpret_cast<HWND>(t.hwnd_val))) continue;
#endif
    t.expires_at_ms = exp_ms;
    live_targets.push_back(std::move(t));
    if (live_targets.size() >= kMaxCastWindows) break;
  }

  // Retry 后由本槽独立延续空闲时限；服务端目标已滑出活跃列表时，仍在本地时限内保留错误恢复机会
  auto locallyRetained = [&](const std::shared_ptr<Impl::CastSlot>& s) {
    if (!s || s->session_id != active_sid) return false;
    bool retained = false;
    {
      std::scoped_lock fk(s->frame_mu);
      retained = !s->closed && s->retry_extended && s->expires_at_ms > now_ms;
    }
    if (!retained) return false;
#ifdef _WIN32
    return IsWindow(reinterpret_cast<HWND>(s->target_hwnd)) != 0;
#else
    return true;
#endif
  };
  if (live_targets.empty()) {
    bool has_local = false;
    {
      std::scoped_lock lk(impl_->slots_mu);
      for (const auto& s : impl_->slots) {
        if (locallyRetained(s)) {
          has_local = true;
          break;
        }
      }
    }
    if (!has_local) {
      closeAll();
      return false;
    }
  }

  std::vector<std::shared_ptr<Impl::CastSlot>> to_close;
  {
    std::scoped_lock lk(impl_->slots_mu);
    for (auto it = impl_->slots.begin(); it != impl_->slots.end();) {
      const uintptr_t hv = (*it)->target_hwnd;
      const std::string& sid = (*it)->session_id;
      const bool keep_live = std::any_of(live_targets.begin(), live_targets.end(),
                                         [&](const plugin::CuaCastTarget& t) {
                                           return t.hwnd_val == hv && t.session_id == sid;
                                         });
      const bool keep = keep_live || locallyRetained(*it);
      if (!keep) {
        to_close.push_back(*it);
        it = impl_->slots.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& s : to_close) impl_->closeSlot(s);

  for (size_t idx = 0; idx < live_targets.size(); ++idx) {
    const auto& t = live_targets[idx];
    std::shared_ptr<Impl::CastSlot> existing;
    {
      std::scoped_lock lk(impl_->slots_mu);
      for (const auto& s : impl_->slots) {
        if (s->target_hwnd == t.hwnd_val && s->session_id == t.session_id) {
          existing = s;
          break;
        }
      }
    }
    if (existing) {
      existing->app_name = t.app_name;
      existing->title = t.title;
      existing->slot_index = static_cast<int>(idx);
      {
        std::scoped_lock fk(existing->frame_mu);
        existing->bound_svc = svc;
        existing->last_active_ms = t.last_active_ms;
        // 服务端时限只在发生变化时覆盖本地倒计时；Retry 延长的计时不被普通同步回滚
        const bool deadline_changed = t.expires_at_ms != existing->service_expires_at_ms;
        existing->service_expires_at_ms = t.expires_at_ms;
        if (deadline_changed || !existing->retry_extended) {
          existing->expires_at_ms = t.expires_at_ms;
          existing->retry_extended = false;
          existing->retry_timer_pending = false;
        }
      }
      continue;
    }

    auto slot = std::make_shared<Impl::CastSlot>();
    slot->session_id = t.session_id;
    slot->target_hwnd = t.hwnd_val;
    slot->window_id = t.window_id;
    slot->app_name = t.app_name;
    slot->title = t.title;
    slot->aspect = computeClampedAspect(t.width, t.height);
    slot->slot_index = static_cast<int>(idx);
    slot->bound_svc = svc;
    slot->last_active_ms = t.last_active_ms;
    slot->expires_at_ms = t.expires_at_ms;
    slot->service_expires_at_ms = t.expires_at_ms;

    impl_->openSlotWindow(slot, ctrl);
    if (!slot->win) continue;
    {
      std::scoped_lock lk(impl_->slots_mu);
      impl_->slots.push_back(std::move(slot));
    }
    impl_->reportAvoidBounds();
  }

  impl_->reportAvoidBounds();
  bool has_slots = false;
  {
    std::scoped_lock lk(impl_->slots_mu);
    has_slots = !impl_->slots.empty();
  }
  impl_->wakeWorker(has_slots);
  return has_slots;
}

}  // namespace dsh::ui
