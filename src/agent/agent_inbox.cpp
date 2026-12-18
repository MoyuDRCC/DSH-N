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
  std::vector<compat::SessionEvent> out;
  auto drainQueue = [&](std::deque<llm::Message>& q, const char* target) {
    if (q.empty()) return;
    const size_t n = q.size();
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

  auto applySplice = [](std::deque<llm::Message>& q, const nlohmann::json& data) {
    const bool canonical = data.contains("target");
    if (canonical) {
      const size_t start = std::min(data.value("start", size_t{0}), q.size());
      const size_t removed = std::min(data.value("removedCount", size_t{0}), q.size() - start);
      if (removed > 0) {
        q.erase(q.begin() + static_cast<std::ptrdiff_t>(start),
                q.begin() + static_cast<std::ptrdiff_t>(start + removed));
      }
      if (data.contains("inserted") && data["inserted"].is_array()) {
        size_t pos = start;
        for (const auto& item : data["inserted"]) {
          if (!item.is_object()) continue;
          llm::Message m = llm::messageFromJson(item);
          m.role = llm::Message::Role::User;
          q.insert(q.begin() + static_cast<std::ptrdiff_t>(pos), std::move(m));
          ++pos;
        }
      }
      return;
    }

    // 兼容读取历史旧格式（queue / index / deleteCount / removedIds）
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

  auto eraseById = [](std::deque<llm::Message>& q, std::string_view id) {
    if (id.empty()) return;
    for (auto it = q.begin(); it != q.end(); ++it) {
      if (it->id == id) {
        q.erase(it);
        return;
      }
    }
  };

  for (const auto& ev : events) {
    if (!ev.data.is_object()) continue;
    if (ev.type == "agent/inbox/spliced") {
      const std::string qname = ev.data.contains("target")
                                    ? ev.data.value("target", std::string{})
                                    : ev.data.value("queue", std::string{});
      if (qname == "next-turn") applySplice(next_turn_, ev.data);
      else if (qname == "next-step") applySplice(next_step_, ev.data);
    } else if (ev.type == "user/message") {
      const std::string mid = ev.data.value("id", std::string{});
      eraseById(next_turn_, mid);
      eraseById(next_step_, mid);
    }
  }
}

InboxClaimResult AgentInbox::claimNextTurnWithEvents(int64_t now_ms) {
  InboxClaimResult res = claimNextStepWithEvents(now_ms);
  if (!next_turn_.empty()) {
    res.messages.push_back(std::move(next_turn_.front()));
    next_turn_.pop_front();
    res.events.push_back(
        makeSpliceEvent("next-turn", 0, 1, nlohmann::json::array(), /*canceled=*/false, now_ms));
  }
  return res;
}

InboxClaimResult AgentInbox::claimNextStepWithEvents(int64_t now_ms) {
  InboxClaimResult res;
  if (next_step_.empty()) return res;
  const size_t n = next_step_.size();
  while (!next_step_.empty()) {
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

std::optional<compat::SessionEvent> AgentInbox::removeById(std::string_view message_id, int64_t now_ms) {
  auto tryRemove = [&](std::deque<llm::Message>& q, const char* target) -> std::optional<compat::SessionEvent> {
    for (size_t i = 0; i < q.size(); ++i) {
      if (q[i].id == message_id) {
        q.erase(q.begin() + static_cast<std::ptrdiff_t>(i));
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
