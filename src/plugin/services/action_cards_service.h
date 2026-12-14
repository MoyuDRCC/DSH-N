#pragma once

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace dsh::plugin {

struct ActionCardProposal {
  std::string card_id;
  std::string action;   // "enable_official_plugin" | "create_personalized_page"
  std::string title;
  std::string brief;
  nlohmann::json details = nlohmann::json::object();
};

struct ActionCardDecision {
  std::string card_id;
  std::string action;
  std::string phase;    // "enabled" | "already-enabled" | "dismissed" | "creating" | "installed" | "failed" | "cancelled"
  nlohmann::json data = nlohmann::json::object();
  uint64_t decision_seq = 0;
  std::string title;
  bool pending_persist = false;  // 显式区分尚未落盘的乐观点击态与磁盘恢复态
};

struct PendingActionCardNotice {
  std::string text;
  uint64_t through_seq = 0;
};

struct ExtractedActionCards {
  std::string cleaned_markdown;
  std::vector<ActionCardProposal> proposals;
};

// 纯内存卡片在途执行状态（绝不落盘 JSONL，避免重启后残留伪 installing 状态）
struct ActionCardInFlight {
  std::string verb;
  std::shared_ptr<std::stop_source> stop;
};

// 解析回答正文中的 ```action-card 顶层围栏块（流式未闭合时自动隐藏尾部半截围栏）
ExtractedActionCards extractActionCardFences(std::string_view markdown,
                                             std::string_view base_card_id,
                                             bool hide_unclosed_tail = false);

class ActionCardsService {
public:
  explicit ActionCardsService(bool initial_enabled = true);

  void setEnabled(bool enabled) noexcept;
  bool isEnabled() const noexcept;

  void setUiNotify(std::function<void()> fn);
  void setOnEnabledChanged(std::function<void()> fn);

  void restoreSessionRecords(
      std::string_view session_id,
      const std::vector<std::pair<std::string, nlohmann::json>>& records);

  std::optional<ActionCardDecision> findDecision(std::string_view session_id,
                                                 std::string_view card_id) const;

  void recordDecision(std::string_view session_id,
                      ActionCardDecision decision,
                      bool mark_pending_for_model = true);
  void markDecisionPending(std::string_view session_id,
                           std::string_view card_id,
                           uint64_t seq);
  void clearDecisionPending(std::string_view session_id,
                            std::string_view card_id);
  void updatePendingDecisionSeq(std::string_view session_id,
                                std::string_view card_id,
                                uint64_t seq);

  std::optional<PendingActionCardNotice> consumePendingModelStatusNotice(
      std::string_view session_id,
      bool require_persisted_seq = false);
  void clearSession(std::string_view session_id);

  // 纯内存 in_flight_ 管理：保证同一卡片单次仅运行一个异步安装/启用任务，停机时统一中断
  bool tryBeginInFlight(std::string_view session_id,
                        std::string_view card_id,
                        std::string verb,
                        std::shared_ptr<std::stop_source>* out_stop = nullptr) {
    if (session_id.empty() || card_id.empty()) return false;
    {
      std::scoped_lock lk(mu_);
      auto& sess_map = in_flight_[std::string(session_id)];
      if (sess_map.contains(std::string(card_id))) return false;
      auto stop = std::make_shared<std::stop_source>();
      if (out_stop != nullptr) *out_stop = stop;
      sess_map.emplace(std::string(card_id), ActionCardInFlight{std::move(verb), std::move(stop)});
    }
    notifyUi();
    return true;
  }

  void finishInFlight(std::string_view session_id, std::string_view card_id) {
    if (session_id.empty() || card_id.empty()) return;
    bool removed = false;
    {
      std::scoped_lock lk(mu_);
      auto sit = in_flight_.find(std::string(session_id));
      if (sit != in_flight_.end()) {
        removed = (sit->second.erase(std::string(card_id)) > 0);
        if (sit->second.empty()) in_flight_.erase(sit);
      }
    }
    if (removed) notifyUi();
  }

  std::optional<std::string> findInFlightVerb(std::string_view session_id,
                                              std::string_view card_id) const {
    if (session_id.empty() || card_id.empty()) return std::nullopt;
    std::scoped_lock lk(mu_);
    auto sit = in_flight_.find(std::string(session_id));
    if (sit == in_flight_.end()) return std::nullopt;
    auto cit = sit->second.find(std::string(card_id));
    if (cit == sit->second.end()) return std::nullopt;
    return cit->second.verb;
  }

  void cancelAllInFlight() {
    std::vector<std::shared_ptr<std::stop_source>> stops;
    {
      std::scoped_lock lk(mu_);
      for (auto& [_, sess_map] : in_flight_) {
        for (auto& [__, entry] : sess_map) {
          if (entry.stop) stops.push_back(std::move(entry.stop));
        }
      }
      in_flight_.clear();
    }
    for (const auto& s : stops) {
      s->request_stop();
    }
    if (!stops.empty()) notifyUi();
  }

private:
  void notifyUi() const;

  mutable std::mutex mu_;
  bool enabled_ = true;
  std::function<void()> ui_notify_;
  std::function<void()> on_enabled_changed_;
  std::unordered_map<std::string, std::unordered_map<std::string, ActionCardDecision>> by_session_;
  std::unordered_map<std::string, std::vector<ActionCardDecision>> pending_notices_;
  std::unordered_map<std::string, std::unordered_map<std::string, ActionCardInFlight>> in_flight_;
};

}  // namespace dsh::plugin
