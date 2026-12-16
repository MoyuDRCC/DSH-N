#include "agent/multi/async_agents.h"

#include "agent/surface.h"
#include "base/utf.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <unordered_set>

namespace dsh::agent {

AsyncAgentRegistry::AsyncAgentRegistry(std::weak_ptr<SessionManager> session_mgr)
    : smgr_(std::move(session_mgr)) {}

AsyncAgentRegistry::~AsyncAgentRegistry() {
  shutdownAll();
}

void AsyncAgentRegistry::bindSessionManager(std::weak_ptr<SessionManager> session_mgr) {
  std::scoped_lock lk(mu_);
  smgr_ = std::move(session_mgr);
}

void AsyncAgentRegistry::shutdownAll() {
  std::vector<std::thread> workers;
  std::vector<std::shared_ptr<AgentLoop>> loops_to_cancel;
  {
    std::scoped_lock lk(mu_);
    shutting_down_ = true;
    workers.reserve(slots_.size());
    for (auto& [_, s] : slots_) {
      if (s->running) {
        s->cancel_pending = true;
        s->run_stop_src.request_stop();
        if (s->loop) loops_to_cancel.push_back(s->loop);
      }
      if (s->worker.joinable()) {
        workers.push_back(std::move(s->worker));
      }
    }
  }
  for (auto& lp : loops_to_cancel) {
    lp->cancel({AgentCancelCause::Kind::Disposed, "registry shutdown"});
  }
  cv_.notify_all();
  for (auto& w : workers) {
    if (w.joinable()) {
      if (w.get_id() == std::this_thread::get_id()) w.detach();
      else w.join();
    }
  }
  const auto self_tid = std::this_thread::get_id();
  std::unique_lock lk(mu_);
  cv_.wait(lk, [&]() {
    for (const auto& [_, s] : slots_) {
      if (s->running && s->runner_tid != self_tid) return false;
    }
    return true;
  });
}

bool AsyncAgentRegistry::isSiblingNameTakenLocked(std::string_view parent_session_id,
                                                  std::string_view name) const {
  for (const auto& [_, s] : slots_) {
    if (s->parent_session_id == parent_session_id && s->name == name) return true;
  }
  if (auto it = reserved_names_.find(std::string(parent_session_id)); it != reserved_names_.end()) {
    if (it->second.contains(std::string(name))) return true;
  }
  return false;
}

void AsyncAgentRegistry::releaseReservedMemberNameLocked(std::string_view parent_session_id,
                                                         std::string_view name) {
  auto it = reserved_names_.find(std::string(parent_session_id));
  if (it == reserved_names_.end()) return;
  it->second.erase(std::string(name));
  if (it->second.empty()) reserved_names_.erase(it);
}

bool AsyncAgentRegistry::hasSiblingName(std::string_view parent_session_id, std::string_view name) const {
  if (name.empty()) return false;
  hydrateSubagentTreeFromLogs(parent_session_id);
  std::scoped_lock lk(mu_);
  return isSiblingNameTakenLocked(parent_session_id, name);
}

Result<std::string> AsyncAgentRegistry::reserveUniqueMemberName(std::string_view parent_session_id,
                                                                std::string_view preferred_name) {
  if (!parent_session_id.empty()) {
    hydrateSubagentTreeFromLogs(parent_session_id);
  }
  std::scoped_lock lk(mu_);
  const std::string pkey(parent_session_id);
  if (!preferred_name.empty()) {
    if (isSiblingNameTakenLocked(parent_session_id, preferred_name)) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_NAME_CONFLICT",
                         "A child subagent named '" + std::string(preferred_name) +
                             "' already exists in this session");
    }
    reserved_names_[pkey].insert(std::string(preferred_name));
    return std::string(preferred_name);
  }
  for (uint64_t ord = 1;; ++ord) {
    std::string cand = "agent-" + std::to_string(ord);
    if (!isSiblingNameTakenLocked(parent_session_id, cand)) {
      reserved_names_[pkey].insert(cand);
      return cand;
    }
  }
}

void AsyncAgentRegistry::releaseReservedMemberName(std::string_view parent_session_id,
                                                   std::string_view name) {
  if (name.empty()) return;
  std::scoped_lock lk(mu_);
  releaseReservedMemberNameLocked(parent_session_id, name);
}

size_t AsyncAgentRegistry::countRunningInTreeLocked(std::string_view root_session_id) const {
  if (root_session_id.empty()) {
    size_t running = 0;
    for (const auto& [_, s] : slots_) {
      if (s->running) ++running;
    }
    return running;
  }
  std::unordered_set<std::string> tree_parents{std::string(root_session_id)};
  bool progressed = true;
  while (progressed) {
    progressed = false;
    for (const auto& [_, s] : slots_) {
      if (!s->child_session_id.empty() && tree_parents.contains(s->parent_session_id) &&
          !tree_parents.contains(s->child_session_id)) {
        tree_parents.insert(s->child_session_id);
        progressed = true;
      }
    }
  }
  size_t running = 0;
  for (const auto& [_, s] : slots_) {
    if (s->running && tree_parents.contains(s->parent_session_id)) {
      ++running;
    }
  }
  return running;
}

void AsyncAgentRegistry::releaseActiveSlotLocked(std::string_view root_session_id) {
  auto it = reserved_active_.find(std::string(root_session_id));
  if (it == reserved_active_.end()) return;
  if (it->second <= 1) reserved_active_.erase(it);
  else --it->second;
}

size_t AsyncAgentRegistry::countActiveInTree(std::string_view root_session_id) const {
  if (!root_session_id.empty()) {
    hydrateSubagentTreeFromLogs(root_session_id);
  }
  std::scoped_lock lk(mu_);
  size_t count = countRunningInTreeLocked(root_session_id);
  if (auto it = reserved_active_.find(std::string(root_session_id)); it != reserved_active_.end()) {
    count += it->second;
  }
  return count;
}

bool AsyncAgentRegistry::tryAcquireActiveSlot(std::string_view root_session_id, size_t max_active) {
  if (!root_session_id.empty()) {
    hydrateSubagentTreeFromLogs(root_session_id);
  }
  std::scoped_lock lk(mu_);
  const size_t running = countRunningInTreeLocked(root_session_id);
  const std::string key(root_session_id);
  const size_t reserved = reserved_active_[key];
  if (running + reserved >= max_active) return false;
  reserved_active_[key] = reserved + 1;
  return true;
}

void AsyncAgentRegistry::releaseActiveSlot(std::string_view root_session_id) {
  std::scoped_lock lk(mu_);
  releaseActiveSlotLocked(root_session_id);
}

// 从持久化会话日志按需水合历史 subagent/spawn 后代树，确保重启后仍可按名称发现、分配与恢复追问
void AsyncAgentRegistry::hydrateSubagentTreeFromLogs(std::string_view root_or_parent_id) const {
  if (root_or_parent_id.empty()) return;
  std::shared_ptr<SessionManager> sm;
  {
    std::scoped_lock lk(mu_);
    sm = smgr_.lock();
  }
  if (!sm) return;

  std::string start_id = sm->resolveRootSessionId(root_or_parent_id);
  if (start_id.empty()) start_id = std::string(root_or_parent_id);

  struct DiscoveredChild {
    std::string parent_id;
    std::string child_id;
    std::string name;
    std::string role;
    bool forked = false;
    bool failed = false;
    std::string summary;
  };
  std::vector<DiscoveredChild> discovered;
  std::unordered_set<std::string> visited;
  std::deque<std::string> queue{start_id};

  while (!queue.empty() && visited.size() < 64) {
    const std::string pid = std::move(queue.front());
    queue.pop_front();
    if (!visited.insert(pid).second) continue;

    const auto evs = sm->readKnownSessionEvents(pid);
    std::unordered_map<std::string, size_t> child_idx;
    for (const auto& ev : evs) {
      if (!ev.data.is_object()) continue;
      if (ev.type == "subagent/catalog" || ev.type == "subagent/spawn") {
        const std::string cid = ev.data.value("childId", ev.data.value("childSessionId", std::string{}));
        if (cid.empty()) continue;
        DiscoveredChild dc;
        dc.parent_id = pid;
        dc.child_id = cid;
        dc.name = ev.data.value("name", std::string{});
        dc.role = ev.data.value("label", ev.data.value("role", std::string{"Subagent"}));
        dc.forked = (ev.data.value("agentType", std::string{}) == "fork") || cid.starts_with("fork-");
        child_idx[cid] = discovered.size();
        discovered.push_back(std::move(dc));
        queue.push_back(cid);
      } else if (ev.type == "subagent/end") {
        const std::string cid = ev.data.value("childSessionId", std::string{});
        if (auto it = child_idx.find(cid); it != child_idx.end()) {
          discovered[it->second].failed = ev.data.value("isError", false);
          discovered[it->second].summary = ev.data.value("summary", std::string{});
        }
      } else if (ev.type == "user/message" && ev.data.contains("source") && ev.data["source"].is_object()) {
        const auto& src = ev.data["source"];
        const std::string sk = src.value("kind", std::string{});
        if (sk == "subagent-settled" || sk == "subagent-notification") {
          const std::string cid = src.value("senderSessionId", std::string{});
          if (auto it = child_idx.find(cid); it != child_idx.end()) {
            discovered[it->second].failed = (src.value("stopReason", std::string{}) == "error");
            discovered[it->second].summary = src.value("summary", std::string{});
          }
        }
      }
    }
  }
  if (discovered.empty()) return;

  std::scoped_lock lk(mu_);
  for (auto& dc : discovered) {
    bool exists = false;
    for (const auto& [_, s] : slots_) {
      if (s->child_session_id == dc.child_id) {
        exists = true;
        break;
      }
    }
    if (exists) continue;
    auto slot = std::make_shared<AgentSlot>();
    const uint64_t seq = next_seq_++;
    slot->agent_id = "agent_" + std::to_string(seq);
    slot->name = dc.name.empty() ? ("agent-" + std::to_string(seq)) : std::move(dc.name);
    slot->child_session_id = std::move(dc.child_id);
    slot->parent_session_id = std::move(dc.parent_id);
    slot->role = std::move(dc.role);
    slot->forked = dc.forked;
    slot->failed = dc.failed;
    slot->completed_turns = 1;
    if (dc.failed) slot->last_error = std::move(dc.summary);
    else slot->last_reply = std::move(dc.summary);
    slots_[slot->agent_id] = std::move(slot);
  }
}

std::string AsyncAgentRegistry::extractLastAssistantReply(const std::shared_ptr<AgentLoop>& loop) {
  if (!loop) return {};
  const auto msgs = loop->deriveMessagesSnapshot();
  for (auto it = msgs.rbegin(); it != msgs.rend(); ++it) {
    if (it->role == llm::Message::Role::Assistant) {
      std::string reply;
      for (const auto& blk : it->content) {
        if (blk.type == llm::ContentBlock::Type::Text && !blk.text.empty()) {
          if (!reply.empty()) reply.push_back('\n');
          reply += blk.text;
        }
      }
      if (!reply.empty()) return reply;
    }
  }
  return "(subagent completed with empty text output)";
}

std::string AsyncAgentRegistry::computeFullPathLocked(std::string_view root_session_id,
                                                      const AgentSlot& slot) const {
  std::vector<std::string> segs;
  const AgentSlot* cur = &slot;
  for (int guard = 0; guard < 32 && cur != nullptr; ++guard) {
    segs.push_back(cur->name.empty() ? cur->agent_id : cur->name);
    if (root_session_id.empty() || cur->parent_session_id == root_session_id) break;
    const AgentSlot* parent_slot = nullptr;
    for (const auto& [_, cand] : slots_) {
      if (!cand->child_session_id.empty() && cand->child_session_id == cur->parent_session_id) {
        parent_slot = cand.get();
        break;
      }
    }
    if (!parent_slot) break;
    cur = parent_slot;
  }
  std::reverse(segs.begin(), segs.end());
  std::string joined;
  for (size_t i = 0; i < segs.size(); ++i) {
    if (i > 0) joined.push_back('/');
    joined += segs[i];
  }
  return joined;
}

ManagedAgentView AsyncAgentRegistry::toViewLocked(const AgentSlot& s,
                                                  std::string_view root_session_id) const {
  return ManagedAgentView{
      s.agent_id,
      s.name,
      computeFullPathLocked(root_session_id, s),
      s.child_session_id,
      s.parent_session_id,
      s.role,
      s.forked,
      s.running,
      s.failed,
      s.completed_turns,
      s.last_reply,
      s.last_error,
  };
}

std::shared_ptr<AsyncAgentRegistry::AgentSlot> AsyncAgentRegistry::findSlotFlexibleLocked(
    std::string_view token) const {
  if (token.empty()) return nullptr;
  if (auto it = slots_.find(std::string(token)); it != slots_.end()) {
    return it->second;
  }
  for (const auto& [_, s] : slots_) {
    if (s->name == token || (!s->child_session_id.empty() && s->child_session_id == token)) {
      return s;
    }
  }
  for (const auto& [_, s] : slots_) {
    if (computeFullPathLocked({}, *s) == token) {
      return s;
    }
  }
  return nullptr;
}

void AsyncAgentRegistry::launchWorkerLocked(const std::shared_ptr<AgentSlot>& slot,
                                            std::weak_ptr<AgentLoop> parent_loop,
                                            std::string prompt,
                                            bool emit_spawn_end) {
  if (slot->running) {
    slot->loop->enqueueMessage(std::move(prompt), InboxTarget::Steering);
    return;
  }
  // 先占位 running=true 并建立独立轮次取消源，再解锁回收旧工作线程，防止无锁窗口内并发派发或丢失取消信号
  slot->running = true;
  slot->cancel_pending = shutting_down_;
  slot->omit_closing_text = false;
  slot->run_stop_src = std::stop_source{};
  if (shutting_down_) slot->run_stop_src.request_stop();
  slot->runner_tid = {};
  slot->failed = false;
  slot->last_error.clear();
  if (slot->worker.joinable()) {
    std::thread old_worker = std::move(slot->worker);
    struct ScopedUnlock {
      std::mutex& m;
      explicit ScopedUnlock(std::mutex& mu) : m(mu) { m.unlock(); }
      ~ScopedUnlock() { m.lock(); }
    } unlock_guard(mu_);
    if (old_worker.get_id() == std::this_thread::get_id()) {
      old_worker.detach();
    } else {
      old_worker.join();
    }
  }
  std::stop_token run_tok = slot->run_stop_src.get_token();
  slot->loop->enqueueMessage(std::move(prompt), InboxTarget::NextTurn);

  slot->worker = std::thread([this, slot, parent_loop, emit_spawn_end, run_tok = std::move(run_tok)]() {
    bool pre_cancelled = false;
    {
      std::scoped_lock lk(mu_);
      slot->runner_tid = std::this_thread::get_id();
      pre_cancelled = slot->cancel_pending || run_tok.stop_requested();
    }
    Result<void> res = pre_cancelled
                           ? Result<void>(Error::make(ErrorDomain::Cancelled, "CANCELLED",
                                                      "interrupted by parent agent"))
                           : slot->loop->runPendingTurns(run_tok);
    std::string summary = extractLastAssistantReply(slot->loop);
    std::string notice;
    bool is_err = false;
    std::string err_msg;
    std::string display_id;
    std::shared_ptr<SessionManager> sm;
    bool shutting = false;
    {
      std::scoped_lock lk(mu_);
      shutting = shutting_down_;
      sm = smgr_.lock();
      if (sm && !slot->parent_session_id.empty()) {
        const std::string root_id = sm->resolveRootSessionId(slot->parent_session_id);
        display_id = computeFullPathLocked(root_id, *slot);
      }
      if (display_id.empty()) display_id = slot->name.empty() ? slot->agent_id : slot->name;
      slot->running = false;
      slot->cancel_pending = false;
      slot->runner_tid = {};
      if (!res) {
        is_err = true;
        err_msg = res.error().message;
        slot->failed = true;
        slot->last_error = err_msg;
        // 后台子代理结算时直接附带错误或最终回答，免去父会话额外调用 wait_agent 轮询
        notice = "Background subagent " + display_id + " (" + slot->role +
                 ") failed before it finished: " + slot->last_error;
      } else {
        ++slot->completed_turns;
        slot->last_reply = summary;
        if (slot->omit_closing_text) {
          notice = "Background subagent " + display_id + " (" + slot->role +
                   ") finished (results already sent via send_message).";
        } else {
          notice = "Background subagent " + display_id + " (" + slot->role +
                   ") finished and will do no further work unless you send it more.\n\n"
                   "Its closing message:\n" +
                   summary;
        }
      }
      cv_.notify_all();
    }
    if (!shutting) {
      std::shared_ptr<AgentLoop> p = parent_loop.lock();
      if (!p && sm && !slot->parent_session_id.empty()) {
        if (auto reattached = sm->attachSessionById(slot->parent_session_id)) {
          p = reattached.value();
        }
      }
      (void)emit_spawn_end;
      // 对齐原版 @deepseek-ai/dsh-subagent/continuation-messages：后台子代理结束统一通过 subagent-settled 通知父会话
      nlohmann::json src_meta = {
          {"kind", "subagent-settled"},
          {"form", "notice"},
          {"senderSessionId", slot->child_session_id},
          {"stopReason", is_err ? "error" : "completed"},
          {"summary", utf::truncateUtf8Safe(
                          "Background subagent " + display_id + (is_err ? " failed." : " finished."), 120, "…")},
      };
      const auto driver = sm ? sm->wakeupDriver() : nullptr;
      if (driver && !slot->parent_session_id.empty()) {
        const InboxTarget tgt =
            (p && p->status() == AgentStatus::Running) ? InboxTarget::Steering : InboxTarget::NextTurn;
        // 唤醒父会话前主动释放栈上强引用，防止父会话若刚被淘汰时在 LeaseFence 处自锁
        p.reset();
        (void)driver->wakeSession(slot->parent_session_id, std::move(notice), std::move(src_meta), tgt);
      } else if (p) {
        p->enqueueMessageWithSource(std::move(notice), std::move(src_meta), InboxTarget::Steering);
      }
    }
  });
  slot->runner_tid = slot->worker.get_id();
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
  launchWorkerLocked(slot, std::move(parent_loop), std::move(initial_prompt), true);
  // 后台线程已标记 slot->running = true，原地释放预占名额，确保无空窗也无重复计数
  if (!release_reserved_root_id.empty()) {
    releaseActiveSlotLocked(release_reserved_root_id);
  }
  return slot->agent_id;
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
  slot->loop = std::move(child_loop);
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
    if (m.full_path == token || m.name == token || m.agent_id == token || m.child_session_id == token) {
      return std::make_pair(m.child_session_id, m.full_path);
    }
  }
  const ManagedAgentView* unique_role = nullptr;
  int role_matches = 0;
  for (const auto& m : tree) {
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

Result<ManagedAgentView> AsyncAgentRegistry::sendMessage(std::string_view agent_id,
                                                         std::string message,
                                                         bool run_in_background,
                                                         std::weak_ptr<AgentLoop> parent_loop,
                                                         std::stop_token stop,
                                                         size_t max_active) {
  if (message.empty()) {
    return Error::make(ErrorDomain::Tool, "EMPTY_MESSAGE", "Message cannot be empty");
  }
  std::string caller_root;
  if (auto p = parent_loop.lock()) {
    if (auto sm_tmp = smgr_.lock()) {
      caller_root = sm_tmp->resolveRootSessionId(p->sessionId());
    }
    if (caller_root.empty()) caller_root = p->sessionId();
    hydrateSubagentTreeFromLogs(caller_root);
  }

  std::shared_ptr<AgentSlot> slot;
  std::string cold_cid;
  std::string slot_parent_id;
  bool was_running = false;
  std::shared_ptr<SessionManager> sm;
  {
    std::scoped_lock lk(mu_);
    if (!caller_root.empty()) {
      // 严格限定在同一根会话后代树内寻址，阻断跨根会话的同名子代理串扰
      std::unordered_set<std::string> tree_parents{caller_root};
      bool progressed = true;
      while (progressed) {
        progressed = false;
        for (const auto& [_, s] : slots_) {
          if (s->child_session_id.empty()) continue;
          if (tree_parents.contains(s->parent_session_id) &&
              !tree_parents.contains(s->child_session_id)) {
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
    } else {
      slot = findSlotFlexibleLocked(agent_id);
    }
    if (!slot) {
      return Error::make(ErrorDomain::Tool, "AGENT_NOT_FOUND",
                         "Unknown agent_id: " + std::string(agent_id));
    }
    slot_parent_id = slot->parent_session_id;
    was_running = slot->running;
    sm = smgr_.lock();
    if (!slot->loop && !slot->child_session_id.empty()) {
      cold_cid = slot->child_session_id;
    }
  }

  std::string eff_root = caller_root;
  if (eff_root.empty() && !slot_parent_id.empty()) {
    if (sm) eff_root = sm->resolveRootSessionId(slot_parent_id);
    if (eff_root.empty()) eff_root = slot_parent_id;
  }

  // 唤醒空闲子代理前原子预占活跃并发槽位，阻断通过 send_message 绕过 max_active 上限
  const size_t eff_max = max_active > 0 ? max_active : max_active_.load(std::memory_order_relaxed);
  struct WakeSlotGuard {
    AsyncAgentRegistry* reg = nullptr;
    std::string root_id;
    bool active = false;
    ~WakeSlotGuard() {
      if (active && reg) reg->releaseActiveSlot(root_id);
    }
  } slot_guard{this, eff_root, false};

  if (!was_running && eff_max > 0) {
    if (!tryAcquireActiveSlot(eff_root, eff_max)) {
      return Error::make(
          ErrorDomain::Tool, "MAX_ACTIVE_SUBAGENTS",
          "Active subagent limit (" + std::to_string(eff_max) +
              ") reached for this session. Wait for running subagents before waking another.");
    }
    slot_guard.active = true;
  }

  // 冷水合的历史子代理在收到后续追问时按需重挂写句柄以延续原会话 KV Cache
  if (!cold_cid.empty() && sm) {
    auto path = sm->findKnownLogPath(cold_cid);
    if (!path.has_value()) {
      return Error::make(ErrorDomain::Io, "SUBAGENT_LOG_MISSING",
                         "Persisted log not found for subagent " + cold_cid);
    }
    AgentOptions child_opts;
    if (auto p = parent_loop.lock()) {
      child_opts = p->options();
    } else if (auto hdr = sm->findKnownHeader(cold_cid)) {
      if (hdr->cwd.has_value()) child_opts.workspace_root = *hdr->cwd;
      if (hdr->agent_preset.has_value()) child_opts.preset = *hdr->agent_preset;
    }
    // 对齐原版 child-agent.ts：委派子智能体审批策略固定为 never，显式锁死并绝不透传交互式审批回调
    child_opts.approval_policy = "never";
    child_opts.pin_approval_never = true;
    child_opts.interaction_gate = nullptr;
    auto attached = sm->attachForWrite(*path, child_opts);
    if (!attached) return attached.error();
    std::scoped_lock lk(mu_);
    if (!slot->loop) slot->loop = attached.value();
  }

  std::string canonical_id;
  bool should_wait = false;
  std::thread old_worker;
  std::stop_token run_tok;
  {
    std::scoped_lock lk(mu_);
    if (!slot->loop) {
      return Error::make(ErrorDomain::Tool, "SUBAGENT_OFFLINE",
                         "Subagent session is not attached: " + std::string(agent_id));
    }
    canonical_id = slot->agent_id;
    if (slot->running) {
      if (slot_guard.active) {
        releaseActiveSlotLocked(eff_root);
        slot_guard.active = false;
      }
      slot->loop->enqueueMessage(std::move(message), InboxTarget::Steering);
      if (run_in_background) {
        return toViewLocked(*slot, caller_root);
      }
      should_wait = true;
    } else {
      if (!slot_guard.active && eff_max > 0) {
        const size_t active_now = countRunningInTreeLocked(eff_root) + reserved_active_[eff_root];
        if (active_now >= eff_max) {
          return Error::make(
              ErrorDomain::Tool, "MAX_ACTIVE_SUBAGENTS",
              "Active subagent limit (" + std::to_string(eff_max) +
                  ") reached for this session. Wait for running subagents before waking another.");
        }
      }
      if (slot_guard.active) {
        releaseActiveSlotLocked(eff_root);
        slot_guard.active = false;
      }
      if (run_in_background) {
        launchWorkerLocked(slot, std::move(parent_loop), std::move(message), false);
        return toViewLocked(*slot, caller_root);
      }
      // 前台路径在持锁期间原地切换 running=true、分配独立轮次取消源并记录执行线程 ID
      slot->running = true;
      slot->cancel_pending = shutting_down_;
      slot->run_stop_src = std::stop_source{};
      if (shutting_down_) slot->run_stop_src.request_stop();
      run_tok = slot->run_stop_src.get_token();
      slot->runner_tid = std::this_thread::get_id();
      slot->failed = false;
      slot->last_error.clear();
      if (slot->worker.joinable()) {
        old_worker = std::move(slot->worker);
      }
    }
  }

  if (should_wait) {
    auto waited = waitAgents({canonical_id}, false, 300'000, stop);
    if (!waited) return waited.error();
    return waited.value().front();
  }

  // RAII 守卫确保前台执行提前或异常退出时在持锁内复位状态并通知等待者
  struct RunningGuard {
    std::mutex& mu;
    std::condition_variable& cv;
    AgentSlot& slot;
    bool active = true;
    ~RunningGuard() {
      if (active) {
        std::scoped_lock lk(mu);
        slot.running = false;
        slot.cancel_pending = false;
        slot.runner_tid = {};
        cv.notify_all();
      }
    }
  } running_guard{mu_, cv_, *slot};

  if (old_worker.joinable()) {
    if (old_worker.get_id() == std::this_thread::get_id()) old_worker.detach();
    else old_worker.join();
  }

  std::stop_callback fwd_stop(stop, [this, slot]() {
    std::scoped_lock lk(mu_);
    slot->run_stop_src.request_stop();
  });

  bool pre_cancelled = false;
  {
    std::scoped_lock lk(mu_);
    pre_cancelled = slot->cancel_pending || run_tok.stop_requested() || stop.stop_requested();
  }
  Result<void> res = Result<void>::success();
  if (pre_cancelled) {
    res = Error::make(ErrorDomain::Cancelled, "CANCELLED", "interrupted by parent agent");
  } else {
    slot->loop->enqueueMessage(std::move(message), InboxTarget::NextTurn);
    res = slot->loop->runPendingTurns(run_tok);
  }
  std::string reply = extractLastAssistantReply(slot->loop);

  std::scoped_lock lk(mu_);
  slot->running = false;
  slot->cancel_pending = false;
  slot->runner_tid = {};
  running_guard.active = false;
  if (!res) {
    slot->failed = true;
    slot->last_error = res.error().message;
    cv_.notify_all();
    return res.error();
  }
  ++slot->completed_turns;
  slot->last_reply = std::move(reply);
  cv_.notify_all();
  return toViewLocked(*slot, caller_root);
}

void AsyncAgentRegistry::markSentToParent(std::string_view child_session_id) {
  if (child_session_id.empty()) return;
  std::scoped_lock lk(mu_);
  for (auto& [_, s] : slots_) {
    if (s->child_session_id == child_session_id) {
      s->omit_closing_text = true;
      return;
    }
  }
}

Result<ManagedAgentView> AsyncAgentRegistry::interruptAgent(std::string_view agent_id) {
  std::shared_ptr<AgentSlot> slot_ptr;
  std::shared_ptr<AgentLoop> loop_to_cancel;
  std::thread worker_to_join;
  std::thread::id runner_tid{};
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
    runner_tid = slot_ptr->runner_tid;
    if (slot_ptr->worker.joinable() &&
        slot_ptr->worker.get_id() != std::this_thread::get_id()) {
      worker_to_join = std::move(slot_ptr->worker);
    }
  }

  if (loop_to_cancel) {
    // 对齐原版 manager.ts：父级中断仅停止当前执行轮次并保留子智能体已排队消息
    loop_to_cancel->cancel({AgentCancelCause::Kind::Parent, "interrupted by parent agent"}, /*keep_inbox=*/true);
  }

  if (worker_to_join.joinable()) {
    worker_to_join.join();
  } else if (loop_to_cancel && runner_tid != std::this_thread::get_id()) {
    // 前台 sendMessage 执行中（或并发中断下 worker 已由另一线程接管 join）：等待执行栈自然排空清零 running
    std::unique_lock lk(mu_);
    cv_.wait(lk, [&]() { return !slot_ptr->running; });
    return toViewLocked(*slot_ptr);
  }

  std::scoped_lock lk(mu_);
  return toViewLocked(*slot_ptr);
}

}  // namespace dsh::agent
