#include "agent/multi/async_agents.h"

#include "agent/subagent_events.h"
#include "agent/surface.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <unordered_set>
#include "agent/multi/async_agents_internal.h"

namespace dsh::agent {

using namespace async_agent_detail;

void AsyncAgentRegistry::drainLifecycleEvents() {
  std::unique_lock<std::mutex> lk(mu_);
  if (draining_lifecycle_) return;
  draining_lifecycle_ = true;
  while (!lifecycle_outbox_.empty()) {
    PendingLifecycleEvent item = std::move(lifecycle_outbox_.front());
    lifecycle_outbox_.pop_front();
    lk.unlock();
    item.bus->publish(item.notice);
    lk.lock();
  }
  draining_lifecycle_ = false;
}

std::string AsyncAgentRegistry::startBackground(std::string parent_session_id,
                                                std::string role,
                                                bool forked,
                                                std::shared_ptr<AgentLoop> child_loop,
                                                std::weak_ptr<AgentLoop> parent_loop,
                                                std::string initial_prompt,
                                                std::string preferred_name,
                                                std::string spawn_call_id,
                                                std::string release_reserved_root_id) {
  // 上游 createAgentMessage：初始任务以父代理名义投递（root 为 lead，其余为成员完整路径名）
  std::string sender_name = "lead";
  if (auto sm = smgr_.lock(); sm && !parent_session_id.empty()) {
    const std::string root_id = sm->resolveRootSessionId(parent_session_id);
    if (!root_id.empty() && root_id != parent_session_id) sender_name = memberNameOf(root_id, parent_session_id);
  }
  std::scoped_lock lk(mu_);
  auto slot = std::make_shared<AgentSlot>();
  const uint64_t seq = next_seq_++;
  slot->agent_id = "agent_" + std::to_string(seq);
  if (preferred_name.empty()) {
    for (uint64_t ord = 1;; ++ord) {
      std::string cand = "agent-" + std::to_string(ord);
      if (!isSiblingNameTakenLocked(parent_session_id, cand)) {
        slot->name = std::move(cand);
        break;
      }
    }
  } else {
    slot->name = std::move(preferred_name);
  }
  slot->child_session_id = child_loop ? child_loop->sessionId() : std::string{};
  slot->spawn_call_id = std::move(spawn_call_id);
  slot->parent_session_id = std::move(parent_session_id);
  slot->role = role.empty() ? "Subagent" : std::move(role);
  slot->forked = forked;
  slot->loop = std::move(child_loop);
  slots_[slot->agent_id] = slot;
  releaseReservedMemberNameLocked(slot->parent_session_id, slot->name);
  (void)launchWorkerLocked(slot, std::move(parent_loop), std::move(initial_prompt), true, std::move(sender_name),
                           slot->parent_session_id, /*agent_message=*/true, InboxTarget::NextTurn,
                           /*include_delivery_guidance=*/true);
  // 后台线程已标记 slot->running = true，原地释放预占名额，确保无空窗也无重复计数
  if (!release_reserved_root_id.empty()) {
    releaseActiveSlotLocked(release_reserved_root_id);
  }
  return slot->agent_id;
}

Result<ManagedAgentView> AsyncAgentRegistry::startExternal(
    std::string parent_session_id,
    std::string root_session_id,
    std::string role,
    std::string preferred_name,
    std::string provider,
    std::string prompt,
    std::string model,
    std::weak_ptr<AgentLoop> parent_loop,
    std::string workspace_root,
    std::filesystem::path dsh_home,
    std::string call_id,
    std::string release_reserved_root_id) {
  auto spec = ExternalSubagentProviderRegistry::instance().find(provider);
  if (!spec || !spec->run || spec->token == 0) {
    return Error::make(ErrorDomain::Tool, "EXTERNAL_PROVIDER_NOT_INSTALLED",
                       "External provider '" + provider + "' is not installed.");
  }
  auto sm = smgr_.lock();
  auto parent = parent_loop.lock();
  if (!sm || !parent) {
    return Error::make(ErrorDomain::Tool, "SUBAGENT_RUNTIME_UNAVAILABLE",
                       "External subagent runtime is unavailable.");
  }

  auto slot = std::make_shared<AgentSlot>();
  {
    std::scoped_lock lk(mu_);
    if (shutting_down_) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_SHUTTING_DOWN",
                         "External subagent runtime is shutting down.");
    }
    const uint64_t seq = next_seq_++;
    slot->agent_id = "agent_" + std::to_string(seq);
    if (!preferred_name.empty()) {
      slot->name = std::move(preferred_name);
    } else {
      for (uint64_t ord = 1;; ++ord) {
        std::string cand = "agent-" + std::to_string(ord);
        if (!isSiblingNameTakenLocked(parent_session_id, cand)) {
          slot->name = std::move(cand);
          break;
        }
      }
    }
    slot->child_session_id = "external-" + spec->id + "-" + crypto::randomUuidV4();
    slot->parent_session_id = parent_session_id;
    slot->role = role.empty() ? "External Subagent" : std::move(role);
    slot->mode = "external";
    slot->external = true;
    slot->external_provider = spec->id;
    slot->spawn_call_id = std::move(call_id);
    slot->running = true;
    slot->cancel_pending = false;
    slot->run_stop_src = std::stop_source{};
    slot->run_id = "run_" + std::to_string(next_seq_++);
    // 在写父日志前先登记运行槽，目录发布失败时可回滚，且并发水合不会把进行中的 external 当历史副本。
    slots_[slot->agent_id] = slot;
  }
  const std::string external_id = slot->child_session_id;
  const std::string catalog_name = slot->name;
  const std::string label = slot->role;
  // 在真正提交（写 catalog 或启动线程）前再次核对 token；插件重载/停用后返回可重试失败且不写父日志。
  if (auto current = ExternalSubagentProviderRegistry::instance().find(provider);
      !current || current->token != spec->token || !current->run) {
    std::scoped_lock lk(mu_);
    slots_.erase(slot->agent_id);
    return Error::make(ErrorDomain::Tool, "EXTERNAL_PROVIDER_CHANGED",
                       "External provider '" + provider +
                           "' changed or was unloaded before the run committed; retry the subagent call.",
                       /*retry=*/true);
  }
  auto appended = parent->appendDomainEvent("subagent/catalog", {
      {"version", 3},
      {"childId", external_id},
      {"childCreatedAt", nowEpochMs()},
      {"name", catalog_name},
      {"mode", "external"},
      {"label", label},
  });
  if (!appended) {
    std::scoped_lock lk(mu_);
    slots_.erase(slot->agent_id);
    return Error::make(ErrorDomain::Io, "EXTERNAL_SUBAGENT_CATALOG_FAILED",
                       "Failed to record external subagent catalog entry: " + appended.error().message);
  }

  ExternalSubagentRunRequest req;
  req.prompt = std::move(prompt);
  req.description = label;
  req.provider = spec->id;
  req.model = std::move(model);
  req.session_id = parent_session_id;
  req.call_id = slot->spawn_call_id;
  req.workspace_root = std::move(workspace_root);
  req.dsh_home = std::move(dsh_home);
  const ExternalSubagentProvider runner = *spec;
  const std::string run_id = slot->run_id;
  const std::stop_token run_tok = slot->run_stop_src.get_token();
  auto record_failed_start = [&](std::string_view summary) {
    // 线程未创建时 catalog 已经落盘：补落一条 error 的 subagent/end，保证重启/水合后是已结算失败而非幽灵运行。
    (void)parent->appendDomainEvent("subagent/end", {
        {"childSessionId", external_id},
        {"isError", true},
        {"stopReason", "error"},
        {"summary", std::string(summary)},
    });
  };
  ManagedAgentView view;
  {
    std::unique_lock<std::mutex> lk(mu_);
    view = toViewLocked(*slot, root_session_id);
    bool gate_token_ok = false;
    bool thread_create_failed = false;
    try {
      gate_token_ok = ExternalSubagentProviderRegistry::instance().runStartGate(
          provider, spec->token, [&]() {
            slot->worker = std::thread([this, slot, runner, req, run_tok, run_id, parent_loop, root_session_id]() mutable {
        bool pre_cancelled = false;
        std::shared_ptr<EventBus> bus;
        int start_running_children = 0;
        uint64_t start_seq = 0;
        {
          std::scoped_lock lk(mu_);
          slot->runner_tid = std::this_thread::get_id();
          pre_cancelled = slot->cancel_pending || run_tok.stop_requested();
          if (auto s = smgr_.lock()) bus = s->eventBus();
          start_running_children = countDirectRunningChildrenLocked(slot->parent_session_id);
          start_seq = ++lifecycle_seq_;
          if (bus) {
            SubagentLifecycleNotice ev;
            ev.start = true;
            ev.seq = start_seq;
            ev.run_id = run_id;
            ev.provider = runner.id;
            ev.parent_session_id = slot->parent_session_id;
            ev.id = slot->child_session_id;
            ev.local = false;
            ev.running_children = start_running_children;
            lifecycle_outbox_.push_back({std::move(ev), bus});
          }
        }
        drainLifecycleEvents();
        ExternalSubagentRunResult out;
        if (pre_cancelled) {
          out.ok = false;
          out.stop_reason = "aborted";
          out.diagnostic = "External subagent was interrupted before it started.";
        } else {
          try {
            out = runner.run(req, run_tok);
          } catch (const std::exception& e) {
            out.ok = false;
            out.stop_reason = "error";
            out.diagnostic = std::string("External provider threw: ") + e.what();
          } catch (...) {
            out.ok = false;
            out.stop_reason = "error";
            out.diagnostic = "External provider threw an unknown exception.";
          }
        }
        std::string stop_reason = out.stop_reason.empty() ? (out.ok ? "completed" : "error") : out.stop_reason;
        if (stop_reason == "cancelled") stop_reason = "aborted";
        if (!out.ok && stop_reason == "completed") stop_reason = "error";
        if (run_tok.stop_requested() && stop_reason != "completed" && stop_reason != "max-tokens") {
          stop_reason = "aborted";
          if (out.diagnostic.empty()) out.diagnostic = "External subagent was interrupted by its parent.";
        }
        const bool is_err = !out.ok || stop_reason != "completed";
        if (out.output.empty() && out.ok) out.output = std::string(kEmptyFinalReply);
        const std::string summary = out.output;
        std::string notice;
        std::string display_id;
        std::shared_ptr<SessionManager> sm2;
        bool shutting = false;
        int end_running_children = 0;
        uint64_t end_seq = 0;
        {
          std::scoped_lock lk(mu_);
          shutting = shutting_down_;
          sm2 = smgr_.lock();
          display_id = computeFullPathLocked(root_session_id, *slot);
          if (display_id.empty()) display_id = slot->name.empty() ? slot->agent_id : slot->name;
          slot->running = false;
          slot->cancel_pending = false;
          slot->runner_tid = {};
          if (is_err) {
            slot->failed = true;
            slot->last_error = out.diagnostic;
          } else {
            ++slot->completed_turns;
            slot->last_reply = summary;
          }
          cv_.notify_all();
          notice = settlementSummaryLine(display_id, stop_reason);
          if (!summary.empty() && summary != kEmptyFinalReply) notice += "\n\nIts closing message:\n" + summary;
          if (is_err && !out.diagnostic.empty()) notice += "\n\n" + out.diagnostic;
        }
        if (!shutting && sm2 && !slot->parent_session_id.empty()) {
          std::shared_ptr<AgentLoop> p = sm2->findLiveSession(slot->parent_session_id);
          if (!p) {
            if (auto reattached = sm2->attachSessionById(slot->parent_session_id)) p = reattached.value();
          }
          if (!p) {
            if (auto cand = parent_loop.lock(); cand && cand->sessionId() == slot->parent_session_id) p = std::move(cand);
          }
          nlohmann::json src_meta = {
              {"kind", "subagent-settled"},
              {"form", "notice"},
              {"senderSessionId", slot->child_session_id},
              {"stopReason", stop_reason},
              {"summary", utf::truncateUtf8Safe(settlementSummaryLine(display_id, stop_reason), 120, "…")},
              {"provider", runner.id},
          };
          const auto driver = sm2->wakeupDriver();
          if (driver) {
            const InboxTarget tgt =
                (p && p->status() == AgentStatus::Running) ? InboxTarget::Steering : InboxTarget::NextTurn;
            p.reset();
            (void)driver->wakeSession(slot->parent_session_id, std::move(notice), std::move(src_meta), tgt);
          } else if (p) {
            p->enqueueMessageWithSource(std::move(notice), std::move(src_meta), InboxTarget::Steering);
          }
        }
        {
          std::scoped_lock lk(mu_);
          if (bus) {
            end_running_children = countDirectRunningChildrenLocked(slot->parent_session_id);
            end_seq = ++lifecycle_seq_;
            SubagentLifecycleNotice ev;
            ev.start = false;
            ev.seq = end_seq;
            ev.run_id = run_id;
            ev.provider = runner.id;
            ev.parent_session_id = slot->parent_session_id;
            ev.id = slot->child_session_id;
            ev.local = false;
            ev.stop_reason = stop_reason;
            ev.last_assistant_message = (summary == kEmptyFinalReply) ? std::string{} : summary;
            ev.running_children = end_running_children;
            lifecycle_outbox_.push_back({std::move(ev), bus});
          }
        }
        drainLifecycleEvents();
        // 线程即将结束：把 slot->worker 移出并 detach，避免可 join 的 std::thread 一直留到 shutdown
        {
          std::thread self;
          {
            std::scoped_lock lk(mu_);
            if (slot->worker.joinable() && slot->worker.get_id() == std::this_thread::get_id()) {
              self = std::move(slot->worker);
            }
          }
          if (self.joinable()) self.detach();
        }
            });
          });
    } catch (...) {
      thread_create_failed = true;
    }
    if (!gate_token_ok || thread_create_failed) {
      // 回滚槽位；调用方 guard 仍持有名称/名额，由其析构统一释放。先解锁再写父日志，避免锁序耦合。
      slots_.erase(slot->agent_id);
      cv_.notify_all();
      lk.unlock();
      if (thread_create_failed) {
        record_failed_start("Failed to start external provider worker thread.");
        return Error::make(ErrorDomain::Internal, "EXTERNAL_SUBAGENT_START_FAILED",
                           "Failed to start external provider worker thread.");
      }
      record_failed_start("External provider registration changed before worker start.");
      return Error::make(ErrorDomain::Tool, "EXTERNAL_PROVIDER_CHANGED",
                         "External provider '" + provider +
                             "' changed or was unloaded before its worker started; retry the subagent call.",
                         /*retry=*/true);
    }
    slot->runner_tid = slot->worker.get_id();
    // 只有槽位和 worker 真正提交成功后才把名称/名额所有权转交给运行槽。
    releaseReservedMemberNameLocked(slot->parent_session_id, slot->name);
    if (!release_reserved_root_id.empty()) releaseActiveSlotLocked(release_reserved_root_id);
  }
  return view;
}

std::string AsyncAgentRegistry::registerCompleted(std::string parent_session_id,
                                                  std::string role,
                                                  bool forked,
                                                  std::shared_ptr<AgentLoop> child_loop,
                                                  std::string final_reply,
                                                  std::string preferred_name) {
  std::scoped_lock lk(mu_);
  auto slot = std::make_shared<AgentSlot>();
  const uint64_t seq = next_seq_++;
  slot->agent_id = "agent_" + std::to_string(seq);
  if (preferred_name.empty()) {
    for (uint64_t ord = 1;; ++ord) {
      std::string cand = "agent-" + std::to_string(ord);
      if (!isSiblingNameTakenLocked(parent_session_id, cand)) {
        slot->name = std::move(cand);
        break;
      }
    }
  } else {
    slot->name = std::move(preferred_name);
  }
  slot->child_session_id = child_loop ? child_loop->sessionId() : std::string{};
  slot->parent_session_id = std::move(parent_session_id);
  slot->role = role.empty() ? "Subagent" : std::move(role);
  slot->forked = forked;
  // 结算后的子会话只保留持久记录；本地 AgentLoop 由 SessionManager 按 LRU 管理，后续消息冷恢复
  slot->loop.reset();
  slot->running = false;
  slot->completed_turns = 1;
  slot->last_reply = std::move(final_reply);
  slots_[slot->agent_id] = slot;
  releaseReservedMemberNameLocked(slot->parent_session_id, slot->name);
  return slot->agent_id;
}

std::vector<ManagedAgentView> AsyncAgentRegistry::listForParent(std::string_view parent_session_id) const {
  if (!parent_session_id.empty()) hydrateSubagentTreeFromLogs(parent_session_id);
  std::scoped_lock lk(mu_);
  std::vector<ManagedAgentView> out;
  for (const auto& [_, s] : slots_) {
    if (parent_session_id.empty() || s->parent_session_id == parent_session_id) {
      out.push_back(toViewLocked(*s, parent_session_id));
    }
  }
  std::sort(out.begin(), out.end(),
            [](const ManagedAgentView& a, const ManagedAgentView& b) { return a.agent_id < b.agent_id; });
  return out;
}

std::vector<ManagedAgentView> AsyncAgentRegistry::listTreeForRoot(std::string_view root_session_id) const {
  if (root_session_id.empty()) return {};
  hydrateSubagentTreeFromLogs(root_session_id);
  std::scoped_lock lk(mu_);
  std::vector<ManagedAgentView> out;

  std::unordered_set<std::string> tree_parents{std::string(root_session_id)};
  bool progressed = true;
  while (progressed) {
    progressed = false;
    for (const auto& [_, s] : slots_) {
      if (s->child_session_id.empty()) continue;
      if (tree_parents.contains(s->parent_session_id) && !tree_parents.contains(s->child_session_id)) {
        tree_parents.insert(s->child_session_id);
        out.push_back(toViewLocked(*s, root_session_id));
        progressed = true;
      }
    }
  }
  std::sort(out.begin(), out.end(),
            [](const ManagedAgentView& a, const ManagedAgentView& b) { return a.agent_id < b.agent_id; });
  return out;
}

std::string AsyncAgentRegistry::memberNameOf(std::string_view root_session_id,
                                             std::string_view session_id) const {
  if (!root_session_id.empty() && session_id == root_session_id) return "lead";
  if (!root_session_id.empty()) hydrateSubagentTreeFromLogs(root_session_id);
  std::scoped_lock lk(mu_);
  for (const auto& [_, s] : slots_) {
    if (!s->child_session_id.empty() && s->child_session_id == session_id) {
      return computeFullPathLocked(root_session_id, *s);
    }
  }
  return std::string(session_id);
}

Result<std::pair<std::string, std::string>> AsyncAgentRegistry::resolveMemberInTree(
    std::string_view root_session_id,
    std::string_view token) const {
  if (token == "lead" || (!root_session_id.empty() && token == root_session_id)) {
    return std::make_pair(std::string(root_session_id), std::string("lead"));
  }
  const auto tree = listTreeForRoot(root_session_id);
  for (const auto& m : tree) {
    if (m.diagnostic.empty() && (m.mode == "one-shot" || m.mode == "unknown")) continue;
    if (m.full_path == token || m.name == token || m.agent_id == token || m.child_session_id == token) {
      return std::make_pair(m.child_session_id, m.full_path);
    }
  }
  const ManagedAgentView* unique_role = nullptr;
  int role_matches = 0;
  for (const auto& m : tree) {
    if (m.diagnostic.empty() && (m.mode == "one-shot" || m.mode == "unknown")) continue;
    if (m.role == token) {
      unique_role = &m;
      ++role_matches;
    }
  }
  if (role_matches == 1 && unique_role != nullptr) {
    return std::make_pair(unique_role->child_session_id, unique_role->full_path);
  }
  return Error::make(
      ErrorDomain::Tool, "TEAM_MEMBER_NOT_FOUND",
      "agent \"" + std::string(token) + "\" is not a continuable descendant of this task board's root");
}

Result<std::vector<ManagedAgentView>> AsyncAgentRegistry::waitAgents(
    const std::vector<std::string>& agent_ids,
    bool wait_any,
    int64_t timeout_ms,
    std::stop_token stop) {
  if (agent_ids.empty()) {
    return Error::make(ErrorDomain::Tool, "EMPTY_AGENT_IDS", "agent_ids must not be empty");
  }

  std::stop_callback stop_cb(stop, [this]() {
    {
      std::scoped_lock slk(mu_);
    }
    cv_.notify_all();
  });
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 50));

  std::unique_lock lk(mu_);
  std::vector<std::shared_ptr<AgentSlot>> resolved_slots;
  resolved_slots.reserve(agent_ids.size());
  for (const auto& id : agent_ids) {
    auto s = findSlotFlexibleLocked(id);
    if (!s) {
      return Error::make(ErrorDomain::Tool, "AGENT_NOT_FOUND", "Unknown agent_id: " + id);
    }
    resolved_slots.push_back(std::move(s));
  }

  auto conditionMet = [&]() {
    if (stop.stop_requested() || shutting_down_) return true;
    size_t finished = 0;
    for (const auto& s : resolved_slots) {
      if (!s->running) ++finished;
    }
    return wait_any ? (finished > 0) : (finished == resolved_slots.size());
  };

  cv_.wait_until(lk, deadline, conditionMet);

  std::vector<ManagedAgentView> views;
  views.reserve(resolved_slots.size());
  for (const auto& s : resolved_slots) {
    views.push_back(toViewLocked(*s));
  }
  return views;
}

Result<std::string> AsyncAgentRegistry::sendMessage(std::string_view agent_id,
                                                    std::string message,
                                                    std::weak_ptr<AgentLoop> sender_loop,
                                                    std::stop_token stop,
                                                    size_t max_active) {
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "send_message cancelled");
  }
  if (message.empty()) {
    return Error::make(ErrorDomain::Tool, "EMPTY_MESSAGE", "Message cannot be empty");
  }
  auto sender = sender_loop.lock();
  if (!sender) {
    return Error::make(ErrorDomain::Tool, "SENDER_NOT_LIVE", "send_message requires a live calling agent");
  }
  auto sm = smgr_.lock();
  if (!sm) {
    return Error::make(ErrorDomain::Tool, "SESSION_MANAGER_UNAVAILABLE", "SessionManager unavailable");
  }
  const std::string sender_id = sender->sessionId();
  std::string caller_root = sm->resolveRootSessionId(sender_id);
  if (caller_root.empty()) caller_root = sender_id;
  hydrateSubagentTreeFromLogs(caller_root);
  const std::string sender_name = memberNameOf(caller_root, sender_id);

  std::shared_ptr<AgentSlot> slot;
  std::string cold_cid;
  {
    std::scoped_lock lk(mu_);
    // 严格限定在同一根会话后代树内寻址，阻断跨根会话的同名子代理串扰
    std::unordered_set<std::string> tree_parents{caller_root};
    bool progressed = true;
    while (progressed) {
      progressed = false;
      for (const auto& [_, s] : slots_) {
        if (s->child_session_id.empty()) continue;
        if (tree_parents.contains(s->parent_session_id) && !tree_parents.contains(s->child_session_id)) {
          tree_parents.insert(s->child_session_id);
          progressed = true;
        }
      }
    }
    for (const auto& [_, s] : slots_) {
      if (!tree_parents.contains(s->parent_session_id)) continue;
      if (s->agent_id == agent_id || s->name == agent_id ||
          (!s->child_session_id.empty() && s->child_session_id == agent_id) ||
          computeFullPathLocked(caller_root, *s) == agent_id) {
        slot = s;
        break;
      }
    }
    if (!slot && findSlotFlexibleLocked(agent_id)) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_OUT_OF_LINEAGE",
                         "Target subagent '" + std::string(agent_id) +
                             "' does not belong to the current session tree");
    }
    if (!slot) {
      return Error::make(ErrorDomain::Tool, "AGENT_NOT_FOUND",
                         "Unknown agent_id: " + std::string(agent_id));
    }
    if (!slot->child_session_id.empty() && slot->child_session_id == sender_id) {
      return Error::make(ErrorDomain::Tool, "CANNOT_MESSAGE_SELF", "Cannot send_message to current session");
    }
    if (!slot->loop && !slot->child_session_id.empty()) {
      cold_cid = slot->child_session_id;
    }
    if (slot->mode == "external") {
      return Error::make(ErrorDomain::Tool, "NOT_CONTINUABLE",
                         "External subagent '" + std::string(agent_id) +
                             "' is one-shot and does not accept follow-up messages; start a new subagent instead.");
    }
  }

  // 冷水合/已结算的子代理在收到后续消息时按需重挂写句柄，按子会话持久化状态冷恢复
  if (!cold_cid.empty()) {
    auto path = sm->findKnownLogPath(cold_cid);
    if (!path.has_value()) {
      return Error::make(ErrorDomain::Io, "SUBAGENT_LOG_MISSING",
                         "Persisted log not found for subagent " + cold_cid);
    }
    AgentOptions child_opts = buildColdChildOptions(*sm, cold_cid, *sender);
    auto attached = sm->attachForWrite(*path, child_opts);
    if (!attached) return attached.error();
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "CANCELLED", "send_message cancelled");
    }
    std::scoped_lock lk(mu_);
    if (!slot->loop) {
      slot->loop = attached.value();
      slot->failed = false;
      slot->last_error.clear();
    }
  }

  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "send_message cancelled");
  }
  {
    std::scoped_lock lk(mu_);
    if (!slot->loop) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_OFFLINE",
                         "Subagent session is not attached: " + std::string(agent_id));
    }
    const std::string text = "Agent " + sender_name + " sent a message: " + message;
    const nlohmann::json source = {
        {"kind", "agent-message"}, {"form", "relay"}, {"senderSessionId", sender_id}};
    if (slot->running) {
      const std::string message_id = slot->loop->enqueueMessageWithSource(text, source, InboxTarget::Steering);
      // 收到新消息意味着子代理之前的最后动作不再是给父代理发消息；后续结算需重新附带 closing text
      slot->omit_closing_text = false;
      return message_id;
    }
    // 空闲目标：按上游语义投递后立即返回；由后台 worker 唤醒新一轮并接管结算通知
    const size_t eff_max = max_active > 0 ? max_active : max_active_.load(std::memory_order_relaxed);
    if (eff_max > 0) {
      const size_t active_now = countRunningInTreeLocked(caller_root) + reserved_active_[caller_root];
      if (active_now >= eff_max) {
        return Error::make(
            ErrorDomain::Tool, "MAX_ACTIVE_SUBAGENTS",
            "Active subagent limit (" + std::to_string(eff_max) +
                ") reached for this session. Wait for running subagents before waking another.");
      }
    }
    return launchWorkerLocked(slot, sender, std::move(message), false, sender_name, sender_id, true,
                                  InboxTarget::Steering, false);
  }
}

void AsyncAgentRegistry::markSentToParent(std::string_view child_session_id, std::string_view call_id) {
  if (child_session_id.empty()) return;
  std::scoped_lock lk(mu_);
  for (auto& [_, s] : slots_) {
    if (s->child_session_id == child_session_id) {
      s->omit_closing_text = true;
      if (s->loop) {
        s->loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          s->omit_mark_seq = evs.empty() ? 0 : evs.back().seq;
          if (!call_id.empty()) {
            // 以本次 send_message 自己的调用开始事件为界，而不是最后一条事件：
            // 同一 PTC 并发波次中排在其后的工具开始事件可能已先落盘，仍需视为“之后还有工具调用”。
            for (auto it = evs.rbegin(); it != evs.rend(); ++it) {
              if (!it->data.is_object()) continue;
              bool matches = false;
              if (it->type == "tool/ptc-dispatch-start") {
                matches = it->data.value("subCallId", std::string{}) == call_id;
              } else if (it->type == "tool/call") {
                matches = it->data.value("callId", std::string{}) == call_id;
              }
              if (matches) {
                s->omit_mark_seq = it->seq;
                break;
              }
            }
          }
        });
      }
      return;
    }
  }
}

Result<ManagedAgentView> AsyncAgentRegistry::interruptAgent(std::string_view agent_id) {
  std::shared_ptr<AgentSlot> slot_ptr;
  std::shared_ptr<AgentLoop> loop_to_cancel;
  ManagedAgentView view;
  {
    std::scoped_lock lk(mu_);
    slot_ptr = findSlotFlexibleLocked(agent_id);
    if (!slot_ptr) {
      return Error::make(ErrorDomain::Tool, "AGENT_NOT_FOUND",
                         "Unknown agent_id: " + std::string(agent_id));
    }
    if (slot_ptr->running) {
      slot_ptr->cancel_pending = true;
      slot_ptr->run_stop_src.request_stop();
      loop_to_cancel = slot_ptr->loop;
    }
    view = toViewLocked(*slot_ptr);
  }

  if (loop_to_cancel) {
    // 对齐原版 manager.ts interrupt()：只投递取消并立即返回，不等待子代理退出；保留已排队消息
    loop_to_cancel->cancel({AgentCancelCause::Kind::Parent, "interrupted by parent agent"}, /*keep_inbox=*/true);
  }
  return view;
}

}  // namespace dsh::agent
