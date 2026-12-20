#include "agent/agent_inbox.h"

#include "base/crypto.h"

#include <algorithm>

namespace dsh::agent {

namespace {

// 构造严格对齐原版 @deepseek-ai/dsh-agent SessionEventMap['agent/inbox/spliced'] 的持久化事件
compat::SessionEvent makeSpliceEvent(const char* target,
                                     size_t start,
                                     size_t removed_count,
                                     nlohmann::json inserted,
                                     bool canceled,
                                     int64_t now_ms) {
  compat::SessionEvent ev;
  ev.type = "agent/inbox/spliced";
  ev.time_ms = now_ms;
  ev.data = {
      {"target", target},
      {"start", start},
      {"inserted", std::move(inserted)},
  };
  if (removed_count > 0) {
    ev.data["removedCount"] = removed_count;
    if (canceled) {
      ev.data["outcome"] = "canceled";
    }
  }
  return ev;
}

bool eraseMessageById(std::deque<llm::Message>& q, std::string_view id) {
  if (id.empty()) return false;
  for (auto it = q.begin(); it != q.end(); ++it) {
    if (it->id == id) {
      q.erase(it);
      return true;
    }
  }
  return false;
}

// 对齐 rc.4 canceled splice 的 discarded 语义：removed 中未被重新插入的 id 同时移出 pending/interrupted claim
void discardFromClaims(std::deque<llm::Message>& pending,
                       std::deque<llm::Message>& interrupted,
                       std::string_view id) {
  eraseMessageById(pending, id);
  eraseMessageById(interrupted, id);
}

// 将 claims 中尚未在任一待执行队列（next-turn 与 next-step 并集）出现的消息按原顺序整体插到 next-turn 队首，
// 返回 splice 事件的 inserted 载荷（对齐原版 inbox.ts returnClaim 的 queued 并集去重）
nlohmann::json prependClaims(std::deque<llm::Message>& next_turn,
                             const std::deque<llm::Message>& next_step,
                             const std::deque<llm::Message>& claims) {
  nlohmann::json inserted = nlohmann::json::array();
  std::vector<llm::Message> missing;
  auto queued = [&](std::string_view id) {
    auto inQueue = [&](const std::deque<llm::Message>& q) {
      return std::any_of(q.begin(), q.end(), [&](const llm::Message& m) { return m.id == id; });
    };
    return inQueue(next_turn) || inQueue(next_step);
  };
  for (const auto& m : claims) {
    if (!queued(m.id)) missing.push_back(m);
  }
  for (const auto& m : missing) inserted.push_back(llm::messageToJson(m));
  for (auto it = missing.rbegin(); it != missing.rend(); ++it) next_turn.push_front(std::move(*it));
  return inserted;
}

}  // namespace

std::string AgentInbox::enqueue(llm::Message msg, InboxQueueKind queue) {
  if (msg.id.empty()) {
    msg.id = "msg-" + crypto::randomUuidV4();
  }
  msg.role = llm::Message::Role::User;
  if (!msg.source.is_object()) {
    msg.source = (queue == InboxQueueKind::NextStep)
                     ? nlohmann::json{{"kind", "steering"}}
                     : nlohmann::json{{"kind", "user"}};
  }
  std::string id = msg.id;
  if (queue == InboxQueueKind::NextStep) {
    next_step_.push_back(std::move(msg));
  } else {
    next_turn_.push_back(std::move(msg));
  }
  return id;
}

std::pair<std::string, compat::SessionEvent> AgentInbox::enqueueWithEvent(
    llm::Message msg, InboxQueueKind queue, int64_t now_ms) {
  if (msg.id.empty()) {
    msg.id = "msg-" + crypto::randomUuidV4();
  }
  msg.role = llm::Message::Role::User;
  if (!msg.source.is_object()) {
    msg.source = (queue == InboxQueueKind::NextStep)
                     ? nlohmann::json{{"kind", "steering"}}
                     : nlohmann::json{{"kind", "user"}};
  }
  const nlohmann::json serialized = llm::messageToJson(msg);
  const std::string id = msg.id;
  const char* target = (queue == InboxQueueKind::NextStep) ? "next-step" : "next-turn";
  const size_t insert_idx = (queue == InboxQueueKind::NextStep) ? next_step_.size() : next_turn_.size();
  if (queue == InboxQueueKind::NextStep) {
    next_step_.push_back(std::move(msg));
  } else {
    next_turn_.push_back(std::move(msg));
  }
  return {id, makeSpliceEvent(target, insert_idx, 0, nlohmann::json::array({serialized}), false, now_ms)};
}

std::vector<compat::SessionEvent> AgentInbox::clear(int64_t now_ms) {
  claim_discarded_ = true;
  std::vector<compat::SessionEvent> out;
  auto drainQueue = [&](std::deque<llm::Message>& q, const char* target) {
    if (q.empty()) return;
    const size_t n = q.size();
    for (const auto& m : q) discardFromClaims(claim_pending_, claim_interrupted_, m.id);
    q.clear();
    out.push_back(makeSpliceEvent(target, 0, n, nlohmann::json::array(), /*canceled=*/true, now_ms));
  };
  // 对齐原版 ReactLoopInbox::clear()：先清空 next-step 再清空 next-turn
  drainQueue(next_step_, "next-step");
  drainQueue(next_turn_, "next-turn");
  return out;
}

void AgentInbox::hydrateFromEvents(const std::vector<compat::SessionEvent>& events) {
  next_turn_.clear();
  next_step_.clear();
  claim_pending_.clear();
  claim_interrupted_.clear();
  claim_discarded_ = false;

  // 规范 splice：按 rc.4 foldInboxSplice 同步队列与 claim 投影
  auto applyCanonicalSplice = [&](std::deque<llm::Message>& q, const nlohmann::json& data) {
    const size_t start = std::min(data.value("start", size_t{0}), q.size());
    const size_t removed = std::min(data.value("removedCount", size_t{0}), q.size() - start);
    std::vector<llm::Message> removed_msgs;
    removed_msgs.reserve(removed);
    for (size_t i = 0; i < removed; ++i) removed_msgs.push_back(q[start + i]);
    if (removed > 0) {
      q.erase(q.begin() + static_cast<std::ptrdiff_t>(start),
              q.begin() + static_cast<std::ptrdiff_t>(start + removed));
    }
    std::vector<std::string> inserted_ids;
    if (data.contains("inserted") && data["inserted"].is_array()) {
      size_t pos = std::min(start, q.size());
      for (const auto& item : data["inserted"]) {
        if (!item.is_object()) continue;
        llm::Message m = llm::messageFromJson(item);
        m.role = llm::Message::Role::User;
        inserted_ids.push_back(m.id);
        q.insert(q.begin() + static_cast<std::ptrdiff_t>(pos), std::move(m));
        ++pos;
      }
    }
    if (removed_msgs.empty()) return;
    const std::string outcome = (data.contains("outcome") && data["outcome"].is_string())
                                    ? data["outcome"].get<std::string>()
                                    : std::string{};
    if (outcome != "canceled") {
      // 没有 outcome 的移除即为认领：消息进入未结算 claim，等待 step/start 或 turn/end 结算
      for (auto& m : removed_msgs) claim_pending_.push_back(std::move(m));
      return;
    }
    for (const auto& m : removed_msgs) {
      if (std::find(inserted_ids.begin(), inserted_ids.end(), m.id) == inserted_ids.end()) {
        discardFromClaims(claim_pending_, claim_interrupted_, m.id);
      }
    }
  };

  // 兼容读取历史旧格式（queue / index / deleteCount / removedIds），仅还原队列
  auto applyLegacySplice = [](std::deque<llm::Message>& q, const nlohmann::json& data) {
    bool removed_by_id = false;
    if (data.contains("removedIds") && data["removedIds"].is_array() && !data["removedIds"].empty()) {
      removed_by_id = true;
      for (const auto& rid : data["removedIds"]) {
        if (!rid.is_string()) continue;
        const std::string& target_id = rid.get_ref<const std::string&>();
        for (auto it = q.begin(); it != q.end(); ++it) {
          if (it->id == target_id) {
            q.erase(it);
            break;
          }
        }
      }
    }
    const size_t idx = std::min(data.value("index", size_t{0}), q.size());
    if (!removed_by_id) {
      const size_t del_cnt = std::min(data.value("deleteCount", size_t{0}), q.size() - idx);
      if (del_cnt > 0) {
        q.erase(q.begin() + static_cast<std::ptrdiff_t>(idx),
                q.begin() + static_cast<std::ptrdiff_t>(idx + del_cnt));
      }
    }
    if (data.contains("inserted") && data["inserted"].is_array()) {
      size_t pos = idx;
      for (const auto& item : data["inserted"]) {
        if (!item.is_object()) continue;
        llm::Message m = llm::messageFromJson(item);
        m.role = llm::Message::Role::User;
        q.insert(q.begin() + static_cast<std::ptrdiff_t>(pos), std::move(m));
        ++pos;
      }
    }
  };

  for (const auto& ev : events) {
    if (!ev.data.is_object()) continue;
    if (ev.type == "agent/inbox/spliced") {
      const bool canonical = ev.data.contains("target");
      const std::string qname = canonical ? ev.data.value("target", std::string{})
                                          : ev.data.value("queue", std::string{});
      if (qname != "next-turn" && qname != "next-step") continue;
      auto& q = (qname == "next-turn") ? next_turn_ : next_step_;
      if (canonical) applyCanonicalSplice(q, ev.data);
      else applyLegacySplice(q, ev.data);
    } else if (ev.type == "step/start") {
      // step 已打开：此前认领的批次已随 user/message 提交，pending claim 结算
      claim_pending_.clear();
    } else if (ev.type == "turn/end") {
      std::string kind;
      if (ev.data.contains("reason") && ev.data["reason"].is_object() &&
          ev.data["reason"].contains("kind") && ev.data["reason"]["kind"].is_string()) {
        kind = ev.data["reason"]["kind"].get<std::string>();
      }
      // 仅中断轮次保留未打开 step 的 claim 等待 restoreInterrupted；其余结束原因丢弃
      claim_interrupted_ = (kind == "interrupted") ? claim_pending_ : std::deque<llm::Message>{};
      claim_pending_.clear();
    } else if (ev.type == "session/end-seed") {
      // 分叉种子继承父队列但绝不继承父轮次遗留的未结算 claim
      if (ev.data.contains("inherited") && ev.data["inherited"].is_boolean() &&
          ev.data["inherited"].get<bool>()) {
        claim_pending_.clear();
        claim_interrupted_.clear();
      }
    } else if (ev.type == "user/message") {
      const std::string mid = ev.data.value("id", std::string{});
      eraseMessageById(next_turn_, mid);
      eraseMessageById(next_step_, mid);
    }
  }
}

InboxClaimResult AgentInbox::claimNextTurnWithEvents(int64_t now_ms) {
  InboxClaimResult res = claimNextStepWithEvents(now_ms);
  if (!next_turn_.empty()) {
    claim_pending_.push_back(next_turn_.front());
    res.messages.push_back(std::move(next_turn_.front()));
    next_turn_.pop_front();
    res.events.push_back(
        makeSpliceEvent("next-turn", 0, 1, nlohmann::json::array(), /*canceled=*/false, now_ms));
  }
  return res;
}

InboxClaimResult AgentInbox::claimNextStepWithEvents(int64_t now_ms) {
  claim_discarded_ = false;
  InboxClaimResult res;
  if (next_step_.empty()) return res;
  const size_t n = next_step_.size();
  while (!next_step_.empty()) {
    claim_pending_.push_back(next_step_.front());
    res.messages.push_back(std::move(next_step_.front()));
    next_step_.pop_front();
  }
  res.events.push_back(
      makeSpliceEvent("next-step", 0, n, nlohmann::json::array(), /*canceled=*/false, now_ms));
  return res;
}

std::vector<llm::Message> AgentInbox::claimNextTurn() {
  return claimNextTurnWithEvents(0).messages;
}

std::vector<llm::Message> AgentInbox::claimNextStep() {
  return claimNextStepWithEvents(0).messages;
}

std::vector<compat::SessionEvent> AgentInbox::returnPendingClaims(int64_t now_ms) {
  // 对应原版 returnClaims：clear() 丢弃过本批次时不再归还；否则按原顺序回到 next-turn 队首
  if (claim_discarded_) return {};
  nlohmann::json inserted = prependClaims(next_turn_, next_step_, claim_pending_);
  if (inserted.empty()) return {};
  return {makeSpliceEvent("next-turn", 0, 0, std::move(inserted), /*canceled=*/false, now_ms)};
}

std::vector<compat::SessionEvent> AgentInbox::restoreInterruptedClaims(int64_t now_ms) {
  nlohmann::json inserted = prependClaims(next_turn_, next_step_, claim_interrupted_);
  if (inserted.empty()) return {};
  return {makeSpliceEvent("next-turn", 0, 0, std::move(inserted), /*canceled=*/false, now_ms)};
}

void AgentInbox::markTurnEnded(std::string_view reason_kind) {
  // 对应原版 inbox 投影 turn/end：interrupted 把 pending 转为待恢复 claim，其余原因直接丢弃
  claim_interrupted_ = (reason_kind == "interrupted") ? claim_pending_ : std::deque<llm::Message>{};
  claim_pending_.clear();
}

void AgentInbox::undoUnpersistedClaims() {
  // claim 事件从未落盘：只恢复内存队列，绝不能追加“归还”事件（否则回放时重复插入同一 id）
  (void)prependClaims(next_turn_, next_step_, claim_pending_);
  claim_pending_.clear();
}

std::optional<compat::SessionEvent> AgentInbox::removeById(std::string_view message_id, int64_t now_ms) {
  auto tryRemove = [&](std::deque<llm::Message>& q, const char* target) -> std::optional<compat::SessionEvent> {
    for (size_t i = 0; i < q.size(); ++i) {
      if (q[i].id == message_id) {
        q.erase(q.begin() + static_cast<std::ptrdiff_t>(i));
        discardFromClaims(claim_pending_, claim_interrupted_, message_id);
        return makeSpliceEvent(target, i, 1, nlohmann::json::array(), /*canceled=*/true, now_ms);
      }
    }
    return std::nullopt;
  };
  if (auto r = tryRemove(next_turn_, "next-turn")) return r;
  return tryRemove(next_step_, "next-step");
}

std::optional<compat::SessionEvent> AgentInbox::replaceById(std::string_view message_id,
                                                            llm::Message replacement,
                                                            int64_t now_ms) {
  auto tryReplace = [&](std::deque<llm::Message>& q, const char* target) -> std::optional<compat::SessionEvent> {
    for (size_t i = 0; i < q.size(); ++i) {
      if (q[i].id == message_id) {
        if (replacement.id.empty()) replacement.id = std::string(message_id);
        replacement.role = llm::Message::Role::User;
        if (!replacement.source.is_object()) replacement.source = q[i].source;
        const nlohmann::json serialized = llm::messageToJson(replacement);
        if (replacement.id != message_id) {
          discardFromClaims(claim_pending_, claim_interrupted_, message_id);
        }
        q[i] = std::move(replacement);
        return makeSpliceEvent(target, i, 1, nlohmann::json::array({serialized}), /*canceled=*/true, now_ms);
      }
    }
    return std::nullopt;
  };
  if (auto r = tryReplace(next_turn_, "next-turn")) return r;
  return tryReplace(next_step_, "next-step");
}

std::vector<compat::SessionEvent> AgentInbox::steerById(std::string_view message_id, int64_t now_ms) {
  std::vector<compat::SessionEvent> out;
  for (size_t i = 0; i < next_turn_.size(); ++i) {
    if (next_turn_[i].id == message_id) {
      llm::Message msg = std::move(next_turn_[i]);
      next_turn_.erase(next_turn_.begin() + static_cast<std::ptrdiff_t>(i));
      msg.role = llm::Message::Role::User;
      msg.source = nlohmann::json{{"kind", "steering"}};
      const nlohmann::json serialized = llm::messageToJson(msg);
      const size_t insert_idx = next_step_.size();
      next_step_.push_back(std::move(msg));
      out.push_back(makeSpliceEvent("next-turn", i, 1, nlohmann::json::array(), /*canceled=*/true, now_ms));
      out.push_back(makeSpliceEvent("next-step", insert_idx, 0, nlohmann::json::array({serialized}), false, now_ms));
      return out;
    }
  }
  return out;
}

}  // namespace dsh::agent
