#include "ui/model/session_panel_budget.h"

#include <algorithm>
#include <cmath>

namespace dsh::ui {

namespace {

constexpr size_t kFoldActiveLimit = 4;
constexpr size_t kMinFoldHidden = 2;

}  // namespace

bool computeSectionFoldSplit(const std::vector<SessionPanelBudgetItem>& items,
                             size_t& out_shown_count,
                             size_t& out_hidden_count) noexcept {
  size_t active_cnt = 0;
  for (const auto& it : items) {
    if (it.active) ++active_cnt;
  }
  const size_t shown = std::min(active_cnt, kFoldActiveLimit);
  const size_t hidden = items.size() - shown;
  if (hidden < kMinFoldHidden) {
    out_shown_count = items.size();
    out_hidden_count = 0;
    return false;
  }
  out_shown_count = shown;
  out_hidden_count = hidden;
  return true;
}

std::unordered_set<std::string> selectAutoCollapsedPanelSections(
    const std::vector<SessionPanelBudgetSection>& sections,
    size_t max_visible) {
  struct Candidate {
    std::string id;
    size_t index = 0;
    double hidden_weight = 0.0;
    size_t hidden_count = 0;
  };

  size_t total_visible = 0;
  std::vector<Candidate> candidates;

  for (size_t idx = 0; idx < sections.size(); ++idx) {
    const auto& sec = sections[idx];
    total_visible += sec.items.size();

    std::vector<const SessionPanelBudgetItem*> ongoing;
    std::vector<const SessionPanelBudgetItem*> settled;
    ongoing.reserve(sec.items.size());
    for (const auto& it : sec.items) {
      if (it.active) ongoing.push_back(&it);
      else settled.push_back(&it);
    }

    // 活跃组按 attention -> running -> waiting、同档最新时间戳倒序排列
    std::stable_sort(ongoing.begin(), ongoing.end(), [](const auto* a, const auto* b) {
      if (a->active_tier != b->active_tier) return a->active_tier < b->active_tier;
      return a->time_ms > b->time_ms;
    });

    const size_t default_shown = std::min(ongoing.size(), kFoldActiveLimit);
    const size_t hidden_count = sec.items.size() - default_shown;
    if (hidden_count < kMinFoldHidden) continue;

    double w = 0.0;
    for (size_t i = default_shown; i < ongoing.size(); ++i) {
      w += ongoing[i]->weight;
    }
    for (const auto* s : settled) {
      w += s->weight;
    }
    candidates.push_back({sec.id, idx, w, hidden_count});
  }

  std::unordered_set<std::string> collapsed;
  if (total_visible <= max_visible) return collapsed;

  std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
    if (std::fabs(a.hidden_weight - b.hidden_weight) > 1e-9) {
      return a.hidden_weight < b.hidden_weight;
    }
    return a.index > b.index;  // 同权重优先折叠靠下的分栏
  });

  for (const auto& cand : candidates) {
    if (total_visible <= max_visible) break;
    collapsed.insert(cand.id);
    total_visible -= cand.hidden_count;
  }
  return collapsed;
}

}  // namespace dsh::ui
