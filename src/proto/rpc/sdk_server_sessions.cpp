#include "proto/rpc/sdk_server_internal.h"

#include "base/time_utils.h"

namespace dsh::proto::rpc {

using namespace detail;

std::shared_ptr<HarnessSdkServer::OwnedSessionRecord> HarnessSdkServer::getOrCreateSession(
    const std::string& session_id) {
  std::shared_ptr<OwnedSessionRecord> rec;
  {
    std::scoped_lock lk(state_mu_);
    if (auto it = sessions_.find(session_id); it != sessions_.end()) {
      rec = it->second;
    }
  }
  if (rec) {
    if (rec->loop && rec->loop->writeHandleValid()) return rec;
    // 追加失败关闭写句柄后，沿用原选项重开日志并重绑流回调，使下一次 prompt/query 能重试
    if (!rec->loop) return openOrResumeSession(session_id, true);
    const auto old_opts = rec->loop->options();
    const auto old_log = rec->loop->logPath();
    if (rec->stream_sub_id != 0) {
      rec->loop->unsubscribeStream(rec->stream_sub_id);
      rec->stream_sub_id = 0;
    }
    rec->loop->setApprovalCallback(nullptr);
    rec->loop->setInteractionGate(nullptr);
    // 先释放旧实例引用，挂载路径才能回收其租约槽位并重新打开写句柄。
    rec->loop.reset();
    auto fresh = deps_.session_mgr->attachForWrite(old_log, old_opts);
    if (!fresh) throw JsonRpcErrorException::internalError(fresh.error().message);
    rec->loop = fresh.value();
    bindSessionCallbacks(rec);
    return rec;
  }
  const bool exists_on_disk = deps_.session_mgr && deps_.session_mgr->findKnownLogPath(session_id).has_value();
  return openOrResumeSession(session_id, exists_on_disk);
}

void HarnessSdkServer::bindSessionCallbacks(const std::shared_ptr<OwnedSessionRecord>& rec) {
  const std::string sid = rec->session_id;
  rec->stream_sub_id = rec->loop->subscribeStream([this, sid](const agent::StreamUpdate&) {
    // 流式输出期间确保上报 running 状态（含 Maintenance 阶段亦映射为 running）
    notifySessionStatus(sid, "running");
  });

  rec->loop->setApprovalCallback(
      [this, sid](const agent::ToolPreExecuteContext& pre, std::string& deny_reason) -> bool {
        bool ask_client = false;
        {
          std::scoped_lock lk(state_mu_);
          ask_client = approval_requests_ && !shutting_down_;
        }
        if (!ask_client) {
          return true;
        }
        if (!pre.is_mutating && pre.decision != agent::ApprovalDecision::AskUser) {
          return true;
        }
        nlohmann::json req = {
            {"sessionId", sid},
            {"toolName", pre.tool_name},
        };
        if (!pre.call_id.empty()) req["callId"] = pre.call_id;
        if (!pre.block_reason.empty()) req["reason"] = pre.block_reason;

        auto res = peer_.callClient("approval/request", std::move(req), lifetime_stop_.get_token());
        if (!res) {
          deny_reason = res.error().message;
          return false;
        }
        const std::string outcome =
            (res->is_object() && res->contains("outcome") && (*res)["outcome"].is_string())
                ? (*res)["outcome"].get<std::string>()
                : std::string{};
        if (outcome == "allowed-once") {
          return true;
        }
        deny_reason = outcome == "cancelled" ? "Approval cancelled by SDK client"
                                             : "Operation rejected by SDK client";
        return false;
      });
}

void HarnessSdkServer::scheduleTurnExecution(const std::shared_ptr<OwnedSessionRecord>& rec) {
  auto flushCompletedQueries = [this, rec]() {
    std::vector<std::string> done_cmds;
    {
      std::scoped_lock lk(state_mu_);
      if (shutting_down_ || rec->pending_query_cmd_ids.empty()) return;
      done_cmds.swap(rec->pending_query_cmd_ids);
    }
    std::string final_text;
    std::string finish_reason = "completed";
    // 直接从内存活跃事件逆序提取末轮终态与文本，避免全量历史快照拷贝和磁盘回读
    rec->loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
        if (finish_reason == "completed" && it->type == "turn/end" && it->data.contains("reason") &&
            it->data["reason"].is_object()) {
          finish_reason = it->data["reason"].value("kind", "completed");
        }
        if (final_text.empty() && it->type == "assistant/message" &&
            it->data.contains("message") && it->data["message"].contains("content") &&
            it->data["message"]["content"].is_array()) {
          for (const auto& b : it->data["message"]["content"]) {
            if (b.is_object() && b.value("type", "") == "text") {
              final_text += b.value("text", "");
            }
          }
        }
        if (!final_text.empty()) break;
      }
    });
    for (const auto& cid : done_cmds) {
      (void)peer_.notifyClient("session.query.completed", {
          {"sessionId", rec->session_id},
          {"commandId", cid},
          {"finalResponse", final_text},
          {"finishReason", finish_reason},
      });
    }
  };

  {
    std::scoped_lock lk(state_mu_);
    if (shutting_down_ || rec->turn_scheduled) return;
    rec->turn_scheduled = true;
    if (deps_.turn_pool) ++active_bg_tasks_;
  }
  notifySessionStatus(rec->session_id, "running");

  if (!deps_.turn_pool) {
    (void)rec->loop->runPendingTurns(lifetime_stop_.get_token());
    flushCompletedQueries();
    {
      std::scoped_lock lk(state_mu_);
      rec->turn_scheduled = false;
    }
    notifySessionStatus(rec->session_id, "idle");
    wait_cv_.notify_all();
    return;
  }

  std::shared_ptr<void> task_guard(nullptr, [this, rec](void*) noexcept {
    std::scoped_lock lk(state_mu_);
    rec->turn_scheduled = false;
    if (active_bg_tasks_ > 0) --active_bg_tasks_;
    wait_cv_.notify_all();
  });

  deps_.turn_pool->post([this, rec, flushCompletedQueries, guard = std::move(task_guard)]() {
    const auto tid = std::this_thread::get_id();
    {
      std::scoped_lock lk(state_mu_);
      bg_threads_.insert(tid);
    }
    for (;;) {
      (void)rec->loop->runPendingTurns(lifetime_stop_.get_token());
      flushCompletedQueries();
      std::scoped_lock lk(state_mu_);
      if (shutting_down_ || rec->loop->wasLastTurnCancelled() || !rec->loop->hasPendingTurnWork()) {
        rec->turn_scheduled = false;
        break;
      }
    }
    if (!rec->loop->isActivelyRunning()) {
      notifySessionStatus(rec->session_id, "idle");
    }
    {
      std::scoped_lock lk(state_mu_);
      if (auto it = bg_threads_.find(tid); it != bg_threads_.end()) {
        bg_threads_.erase(it);
      }
    }
  });
}

bool HarnessSdkServer::ownsOrDescendsFromOwned(std::string_view session_id) const {
  const std::string root_id = deps_.session_mgr
                                  ? deps_.session_mgr->resolveRootSessionId(session_id)
                                  : std::string(session_id);
  std::scoped_lock lk(state_mu_);
  return sessions_.contains(std::string(session_id)) || sessions_.contains(root_id);
}

bool HarnessSdkServer::hasActiveDescendantWork(std::string_view root_session_id) const {
  if (!deps_.session_mgr) return false;
  std::vector<std::string> child_ids;
  {
    std::scoped_lock lk(state_mu_);
    child_ids.assign(known_subagent_ids_.begin(), known_subagent_ids_.end());
  }
  for (const auto& cid : child_ids) {
    if (deps_.session_mgr->resolveRootSessionId(cid) != root_session_id) continue;
    if (auto live = deps_.session_mgr->findLiveSession(cid)) {
      if (live->isActivelyRunning()) {
        return true;
      }
    }
  }
  return false;
}

void HarnessSdkServer::shutdown() {
  std::vector<std::shared_ptr<OwnedSessionRecord>> owned;
  bool first_shutdown = false;
  {
    std::scoped_lock lk(state_mu_);
    if (!shutting_down_) {
      shutting_down_ = true;
      first_shutdown = true;
      for (auto& [_, rec] : sessions_) {
        owned.push_back(rec);
      }
      sessions_.clear();
    }
  }

  if (first_shutdown) {
    lifetime_stop_.request_stop();
    if (bus_guard_) {
      std::scoped_lock blk(bus_guard_->mu);
      bus_guard_->alive = false;
    }
    bus_subs_.clear();

    if (deps_.session_mgr) {
      deps_.session_mgr->setInteractionGate(nullptr);
      auto def_opts = deps_.session_mgr->defaultAgentOptions();
      def_opts.interaction_gate = nullptr;
      deps_.session_mgr->setDefaultAgentOptions(std::move(def_opts));
    }

    for (const auto& rec : owned) {
      if (rec->stream_sub_id != 0) {
        rec->loop->unsubscribeStream(rec->stream_sub_id);
        rec->stream_sub_id = 0;
      }
      rec->loop->setApprovalCallback(nullptr);
      rec->loop->setInteractionGate(nullptr);
      rec->loop->cancel({agent::AgentCancelCause::Kind::Disposed, "SDK server shutdown"});
      if (deps_.session_mgr) {
        deps_.session_mgr->unpinSession(rec->session_id);
      }
    }
    wait_cv_.notify_all();
  }

  const auto self_tid = std::this_thread::get_id();
  std::unique_lock lk(state_mu_);
  wait_cv_.wait(lk, [&]() {
    return active_bg_tasks_ == 0 || bg_threads_.contains(self_tid);
  });
}

}  // namespace dsh::proto::rpc
