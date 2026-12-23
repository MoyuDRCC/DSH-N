#include "plugin/builtins/timeline_store.h"

#include "base/utf.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin::timeline_detail {

std::string buildTurnStateContextPayload(const SessionTimelineView& view) {
  constexpr size_t kContextItemLimit = 20;
  constexpr size_t kContextNoteLimit = 140;

  nlohmann::json trees_j = nlohmann::json::array();
  nlohmann::json prios_j = nlohmann::json::array();
  for (const auto& tr : view.trees) {
    std::unordered_map<std::string, const TimelineTaskNode*> by_id;
    for (const auto& t : tr.tasks) by_id[t.id] = &t;

    std::vector<const TimelineTaskNode*> unfinished;
    for (const auto& t : tr.tasks) {
      if (t.status == "retired") continue;
      if (!t.effective_priority.empty() && t.status != "done" && prios_j.size() < kContextItemLimit) {
        prios_j.push_back({{"tree", tr.id}, {"task", t.id}, {"title", t.title}, {"priority", t.effective_priority}});
      }
      if (!t.is_group && t.status != "done") unfinished.push_back(&t);
    }
    std::stable_sort(unfinished.begin(), unfinished.end(), [](const TimelineTaskNode* a, const TimelineTaskNode* b) {
      return (a->effective_priority.empty() ? std::string("P4") : a->effective_priority) <
             (b->effective_priority.empty() ? std::string("P4") : b->effective_priority);
    });

    nlohmann::json tj = {{"id", tr.id}, {"title", tr.title}, {"status", tr.overall_status}};
    if (!unfinished.empty()) tj["unfinished"] = unfinished.size();

    if (tr.id == view.active_tree_id) {
      const size_t lim = std::min(unfinished.size(), kContextItemLimit);
      std::unordered_set<std::string> group_ids;
      for (size_t i = 0; i < lim; ++i) {
        std::string pid = unfinished[i]->parent;
        while (!pid.empty() && !group_ids.contains(pid) && group_ids.size() < kContextItemLimit) {
          group_ids.insert(pid);
          auto it = by_id.find(pid);
          pid = (it != by_id.end() && it->second->parent != pid) ? it->second->parent : std::string{};
        }
      }
      if (!group_ids.empty()) {
        nlohmann::json gj = nlohmann::json::array();
        for (const auto& t : tr.tasks) {
          if (!group_ids.contains(t.id)) continue;
          nlohmann::json g = {{"id", t.id}, {"title", t.title}};
          if (!t.parent.empty()) g["parent"] = t.parent;
          gj.push_back(std::move(g));
        }
        tj["groups"] = std::move(gj);
      }
      nlohmann::json tasks_j = nlohmann::json::array();
      for (size_t i = 0; i < lim; ++i) {
        const auto* t = unfinished[i];
        nlohmann::json item = {{"id", t->id}, {"title", t->title}, {"status", t->status}};
        if (!t->parent.empty()) item["parent"] = t->parent;
        if (!(std::abs(t->done_units) < 1e-6 && std::abs(t->total_units - 1.0) < 1e-6)) {
          item["done"] = nlohmann::json::array({t->done_units, t->total_units});
        }
        if (!t->note.empty()) item["note"] = utf::truncateUtf8Safe(t->note, kContextNoteLimit, "…");
        if (!t->effective_priority.empty()) item["priority"] = t->effective_priority;
        tasks_j.push_back(std::move(item));
      }
      tj["tasks"] = std::move(tasks_j);
    }
    trees_j.push_back(std::move(tj));
  }

  nlohmann::json open_ann = nlohmann::json::array();
  for (const auto& a : view.annotations) {
    if (!a.reply.empty()) continue;
    if (!a.control_action.empty() && !a.control_outcome.empty()) continue;
    if (open_ann.size() >= kContextItemLimit) break;
    nlohmann::json aj = {
        {"id", a.id},
        {"target", {{"kind", a.target_kind}, {"tree", a.tree_id}, {"id", a.target_id}}},
    };
    if (!a.control_action.empty()) aj["requestedAction"] = a.control_action;
    open_ann.push_back(std::move(aj));
  }

  if (trees_j.empty() && open_ann.empty()) return {};
  nlohmann::json payload = {{"selectedTree", view.active_tree_id}, {"trees", std::move(trees_j)}};
  if (!prios_j.empty()) payload["priorities"] = std::move(prios_j);
  if (!open_ann.empty()) payload["openAnnotations"] = std::move(open_ann);
  std::string out = "Current Timeline plan (turn-start state, not a new request): " + payload.dump();
  if (payload.contains("openAnnotations")) {
    out += "\nAddress open discussions at a safe checkpoint. Use timeline_read with annotation set to the ID "
           "if you need the full message or context. Save replies with timeline_reply. Apply pause or continue "
           "to the requested scope before confirming it.";
  }
  return out;
}

}  // namespace dsh::plugin::timeline_detail
