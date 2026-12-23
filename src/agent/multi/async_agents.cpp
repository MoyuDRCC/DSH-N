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

AsyncAgentRegistry::AsyncAgentRegistry(std::weak_ptr<SessionManager> session_mgr)
    : smgr_(std::move(session_mgr)) {
  g_live_async_registries.fetch_add(1, std::memory_order_relaxed);
}

AsyncAgentRegistry::~AsyncAgentRegistry() {
  shutdownAll();
  g_live_async_registries.fetch_sub(1, std::memory_order_relaxed);
}

bool AsyncAgentRegistry::unifiedRuntimeActive() {
  return g_live_async_registries.load(std::memory_order_relaxed) > 0;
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

int AsyncAgentRegistry::countDirectRunningChildrenLocked(std::string_view parent_session_id) const {
  int running = 0;
  for (const auto& [_, s] : slots_) {
    if (s->running && s->parent_session_id == parent_session_id) ++running;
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
    std::string mode = "continuable";
    std::string diagnostic;
    bool forked = false;
    bool failed = false;
    std::string summary;
  };
  std::vector<DiscoveredChild> discovered;
  std::unordered_map<std::string, size_t> child_pos;
  std::unordered_set<std::string> visited;
  std::deque<std::string> queue{start_id};
  auto classify_read_error = [](const Error& err) {
    const std::string code = [&]() {
      std::string c = err.code;
      for (auto& ch : c) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
      return c;
    }();
    if (err.domain == ErrorDomain::Format || code.find("CORRUPT") != std::string::npos ||
        code.find("NON_CONTIGUOUS") != std::string::npos || code.find("UNKNOWN_REQUIRED_EVENT") != std::string::npos ||
        code.find("SOURCE_CONFLICT") != std::string::npos || code.find("EMPTY_LOG") != std::string::npos) {
      return std::string("corrupt");
    }
    return std::string("unavailable");
  };
  auto known_mode = [](std::string_view m) {
    return m == "continuable" || m == "one-shot" || m == "external" || m == "unknown";
  };

  while (!queue.empty() && visited.size() < 64) {
    const std::string pid = std::move(queue.front());
    queue.pop_front();
    if (!visited.insert(pid).second) continue;

    auto read = sm->readKnownSessionEventsChecked(pid);
    if (!read) {
      if (pid == start_id) break;
      auto dit = child_pos.find(pid);
      if (dit != child_pos.end()) {
        auto& child = discovered[dit->second];
        if (child.diagnostic.empty()) child.diagnostic = classify_read_error(read.error());
      }
      continue;
    }
    const auto& evs = read.value();
    if (pid != start_id) {
      auto dit = child_pos.find(pid);
      if (dit != child_pos.end()) {
        auto& child = discovered[dit->second];
        // 未知版本/形态的目录项：仍尝试读取其子目录，但自身作为 unsupported 诊断行保留
        if (child.mode == "unknown" && child.diagnostic.empty()) child.diagnostic = "unsupported";
      }
    }
    std::unordered_map<std::string, size_t> child_idx;
    // fork 种子会复制父会话的 subagent/catalog，只采纳最后一个继承标记之后的自身目录事实
    size_t own_start = 0;
    for (size_t i = 0; i < evs.size(); ++i) {
      if (evs[i].type == "session/end-seed" && evs[i].data.is_object() &&
          evs[i].data.value("inherited", false)) {
        own_start = i + 1;
      }
    }
    for (size_t i = own_start; i < evs.size(); ++i) {
      const auto& ev = evs[i];
      if (!ev.data.is_object()) continue;
      if (ev.type == "subagent/catalog" || ev.type == "subagent/spawn") {
        const std::string cid = ev.data.value("childId", ev.data.value("childSessionId", std::string{}));
        if (cid.empty()) continue;
        if (child_pos.contains(cid)) continue;
        std::string mode = "continuable";
        std::string pre_diagnostic;
        if (ev.type == "subagent/catalog") {
          if (!ev.data.contains("mode") || !ev.data["mode"].is_string()) {
            mode = "corrupt";
            pre_diagnostic = "corrupt";
          } else {
            mode = ev.data["mode"].get<std::string>();
            if (!known_mode(mode)) {
              mode = "unknown";
            }
          }
        } else {
          // 兼容历史 subagent/spawn：旧格式没有 mode 时按 continuable 处理
          const std::string legacy_mode = ev.data.value("mode", std::string("continuable"));
          mode = known_mode(legacy_mode) ? legacy_mode : "unknown";
        }
        DiscoveredChild dc;
        dc.parent_id = pid;
        dc.child_id = cid;
        dc.name = ev.data.value("name", std::string{});
        dc.role = ev.data.value("label", ev.data.value("role", std::string{"Subagent"}));
        dc.mode = mode;
        dc.diagnostic = std::move(pre_diagnostic);
        dc.forked = (ev.data.value("agentType", std::string{}) == "fork") || cid.starts_with("fork-");
        const size_t idx = discovered.size();
        child_idx[cid] = idx;
        child_pos[cid] = idx;
        discovered.push_back(std::move(dc));
        // external 不拥有本地会话，不尝试读日志；corrupt 项已经带诊断不继续下钻
        if (discovered[idx].diagnostic.empty() && discovered[idx].mode != "external") queue.push_back(cid);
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
            discovered[it->second].failed = (src.value("stopReason", std::string("completed")) != "completed");
            discovered[it->second].summary = src.value("summary", std::string{});
          }
        }
      }
    }
  }
  if (discovered.empty()) return;

  std::scoped_lock lk(mu_);
  for (auto& dc : discovered) {
    std::shared_ptr<AgentSlot> existing;
    for (const auto& [_, s] : slots_) {
      if (s->child_session_id == dc.child_id) {
        existing = s;
        break;
      }
    }
    if (existing) {
      // 既有内存槽位可能先于日志水合创建；补上迟到的诊断事实
      if (existing->diagnostic.empty() && !dc.diagnostic.empty()) {
        existing->diagnostic = dc.diagnostic;
        if (existing->mode.empty() || existing->mode == "continuable") existing->mode = dc.mode;
      }
      continue;
    }
    auto slot = std::make_shared<AgentSlot>();
    const uint64_t seq = next_seq_++;
    slot->agent_id = "agent_" + std::to_string(seq);
    const bool hidden_or_diag = dc.mode != "continuable" || !dc.diagnostic.empty();
    slot->name = dc.name.empty() ? (hidden_or_diag ? dc.child_id : ("agent-" + std::to_string(seq))) : std::move(dc.name);
    slot->child_session_id = std::move(dc.child_id);
    slot->parent_session_id = std::move(dc.parent_id);
    slot->role = std::move(dc.role);
    slot->mode = std::move(dc.mode);
    slot->diagnostic = std::move(dc.diagnostic);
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
      s.mode,
      s.diagnostic,
      s.external ? s.external_provider : std::string{},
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

std::string AsyncAgentRegistry::launchWorkerLocked(const std::shared_ptr<AgentSlot>& slot,
                                                   std::weak_ptr<AgentLoop> parent_loop,
                                                   std::string prompt,
                                                   bool emit_spawn_end,
                                                   std::string sender_name,
                                                   std::string sender_session_id,
                                                   bool agent_message,
                                                   InboxTarget target,
                                                   bool include_delivery_guidance) {
  if (!slot || !slot->loop) return {};
  std::shared_ptr<AgentLoop> child_loop = slot->loop;
  const InboxTarget effective_target = slot->running ? InboxTarget::Steering : target;
  std::string text;
  nlohmann::json source;
  if (agent_message) {
    text = "Agent " + sender_name + " sent a message: " + prompt;
    source = {{"kind", "agent-message"}, {"form", "relay"}, {"senderSessionId", sender_session_id}};
  } else {
    text = std::move(prompt);
    source = effective_target == InboxTarget::Steering ? nlohmann::json{{"kind", "steering"}}
                                                       : nlohmann::json{{"kind", "user"}};
  }
  if (include_delivery_guidance) {
    text += "\n\nYour final answer is delivered automatically if your parent is still online. Include the result "
            "and relevant evidence in that answer; the parent does not receive your full transcript, tool output, or "
            "reasoning. If your last action is a message to your parent, the completion notice omits your final answer; "
            "include the result and relevant evidence in that message.";
  }
  if (slot->running) {
    // 运行中的子代理：插入下一步队列等待当前步/轮次边界消费，不另起 worker
    slot->omit_closing_text = false;
    return child_loop->enqueueMessageWithSource(std::move(text), std::move(source), InboxTarget::Steering);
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
  slot->run_id = "run_" + std::to_string(next_seq_++);
  const std::string run_id = slot->run_id;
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
  const std::string message_id = child_loop->enqueueMessageWithSource(std::move(text), std::move(source), effective_target);

  slot->worker = std::thread([this, slot, child_loop, parent_loop, emit_spawn_end, run_id, run_tok = std::move(run_tok)]() mutable {
    bool pre_cancelled = false;
    std::shared_ptr<EventBus> bus;
    int start_running_children = 0;
    uint64_t start_seq = 0;
    {
      std::scoped_lock lk(mu_);
      slot->runner_tid = std::this_thread::get_id();
      pre_cancelled = slot->cancel_pending || run_tok.stop_requested();
      if (auto sm = smgr_.lock()) bus = sm->eventBus();
      start_running_children = countDirectRunningChildrenLocked(slot->parent_session_id);
      start_seq = ++lifecycle_seq_;
      if (bus) {
        SubagentLifecycleNotice ev;
        ev.start = true;
        ev.seq = start_seq;
        ev.run_id = run_id;
        ev.provider = slot->forked ? "fork" : "spawn";
        ev.parent_session_id = slot->parent_session_id;
        ev.id = slot->child_session_id;
        ev.running_children = start_running_children;
        lifecycle_outbox_.push_back({std::move(ev), bus});
      }
    }
    drainLifecycleEvents();
    // 记录本轮开始前的事件数：stopReason 只看本轮自己新增的最后一条 turn/end
    size_t events_before_run = 0;
    compat::SessionSeq events_before_seq = 0;
    child_loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
      events_before_run = evs.size();
      for (const auto& ev : evs) events_before_seq = std::max(events_before_seq, ev.seq);
    });
    Result<void> res = pre_cancelled
                           ? Result<void>(Error::make(ErrorDomain::Cancelled, "CANCELLED",
                                                      "interrupted by parent agent"))
                           : child_loop->runPendingTurns(run_tok);
    // AgentLoop 可能在外部 stop 的入口/轮间直接成功返回；取消必须结算为 aborted，不能冒充 completed。
    if (res && run_tok.stop_requested()) {
      res = Result<void>(Error::make(ErrorDomain::Cancelled, "CANCELLED", "interrupted by parent agent"));
    }
    const std::string stop_reason = resolveStopReason(child_loop, res, events_before_seq, events_before_run);
    const bool is_err = stop_reason != "completed";
    std::string err_msg;
    if (!res) err_msg = res.error().message;
    const std::string summary = extractLastAssistantReply(child_loop);
    std::string notice;
    std::string display_id;
    std::shared_ptr<SessionManager> sm;
    bool shutting = false;
    bool omit_closing = false;
    int end_running_children = 0;
    uint64_t end_seq = 0;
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
      omit_closing = slot->omit_closing_text;
      if (omit_closing && child_loop) {
        // 上游：只有“刚给直接父代理发消息”才是最后动作；之后任何顶层 tool/call，
        // 或 PTC 内发出的下一条 tool/ptc-dispatch-start，都让 closing text 重新附带。
        // 嵌套 send_message 自己的 tool/ptc-dispatch 完成事件不算“之后还有工具调用”。
        child_loop->withEventsRead([&](const std::vector<compat::SessionEvent>& evs) {
          for (const auto& ev : evs) {
            if (ev.seq > slot->omit_mark_seq &&
                (ev.type == "tool/call" || ev.type == "tool/ptc-dispatch-start")) {
              omit_closing = false;
              break;
            }
          }
        });
      }
      if (is_err) {
        slot->failed = true;
        slot->last_error = err_msg;
      } else {
        ++slot->completed_turns;
        slot->last_reply = summary;
      }
      // 释放本地激活引用：槽位从此仅保留持久化子会话记录，后续消息走冷恢复路径
      slot->loop.reset();
      cv_.notify_all();
      const std::string line = settlementSummaryLine(display_id, stop_reason);
      notice = line;
      const std::string closing = (summary == kEmptyFinalReply) ? std::string{} : summary;
      if (!omit_closing) {
        if (closing.empty()) notice += "\n\nIt left no closing message.";
        else notice += "\n\nIts closing message:\n" + closing;
      } else {
        notice += "\n\nIt sent you a message just before finishing, so its closing message is omitted.";
      }
      if (is_err && !err_msg.empty()) notice += "\n\n" + err_msg;
    }
    if (!shutting) {
      // 通知始终投给直接父会话；sender 可能是兄弟/祖先，不能用 sender 的状态决定目标队列。
      std::shared_ptr<AgentLoop> p;
      if (sm && !slot->parent_session_id.empty()) {
        p = sm->findLiveSession(slot->parent_session_id);
        if (!p) {
          if (auto reattached = sm->attachSessionById(slot->parent_session_id)) {
            p = reattached.value();
          }
        }
      }
      if (!p) {
        auto cand = parent_loop.lock();
        if (cand && cand->sessionId() == slot->parent_session_id) p = std::move(cand);
      }
      (void)emit_spawn_end;
      // 对齐原版 @deepseek-ai/dsh-subagent/continuation-messages：结算统一通过 subagent-settled 通知父会话
      std::string src_stop_reason = stop_reason;
      std::string src_summary = settlementSummaryLine(display_id, stop_reason);
      nlohmann::json src_meta = {
          {"kind", "subagent-settled"},
          {"form", "notice"},
          {"senderSessionId", slot->child_session_id},
          {"stopReason", std::move(src_stop_reason)},
          {"summary", utf::truncateUtf8Safe(src_summary, 120, "…")},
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
    // SessionManager 若仍独占持有该空闲子会话 loop，则在结算后、end 之前立即摘除，避免滞留到下一次 LRU 淘汰
    if (sm && !slot->child_session_id.empty()) {
      AgentLoop* settled_loop = child_loop.get();
      child_loop.reset();
      if (settled_loop) sm->releaseSettledSubagent(slot->child_session_id, settled_loop);
    }
    // observe-only：结算通知已投递、本地 loop 已释放后才分配 seq 并按序发 end，不写会话日志。
    {
      std::scoped_lock lk(mu_);
      if (bus) {
        end_running_children = countDirectRunningChildrenLocked(slot->parent_session_id);
        end_seq = ++lifecycle_seq_;
        SubagentLifecycleNotice ev;
        ev.start = false;
        ev.seq = end_seq;
        ev.run_id = run_id;
        ev.provider = slot->forked ? "fork" : "spawn";
        ev.parent_session_id = slot->parent_session_id;
        ev.id = slot->child_session_id;
        ev.stop_reason = stop_reason;
        ev.last_assistant_message = (summary == kEmptyFinalReply) ? std::string{} : summary;
        ev.running_children = end_running_children;
        lifecycle_outbox_.push_back({std::move(ev), bus});
      }
    }
    drainLifecycleEvents();
  });
  slot->runner_tid = slot->worker.get_id();
  return message_id;
}


}  // namespace dsh::agent
