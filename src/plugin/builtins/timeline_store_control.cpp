#include "plugin/builtins/timeline_store.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dsh::plugin::timeline_detail {

bool sameControlTarget(const TimelineAnnotationEntry& a,
                       std::string_view kind,
                       std::string_view tree_id,
                       std::string_view task_id) {
  if (a.target_kind != kind || a.target_kind == "report" || kind == "report") return false;
  if (a.tree_id != tree_id) return false;
  return kind != "task" || a.target_id == task_id;
}

bool controlTargetsOverlap(std::string_view left_kind,
                           std::string_view left_tree,
                           std::string_view left_task,
                           std::string_view right_kind,
                           std::string_view right_tree,
                           std::string_view right_task,
                           const std::vector<TimelineTreeView>& trees) {
  if (left_kind == "report" || right_kind == "report" || left_tree != right_tree) return false;
  if (left_kind == "tree" || right_kind == "tree") return true;
  const TimelineTreeView* tree = nullptr;
  for (const auto& tr : trees) {
    if (tr.id == left_tree) { tree = &tr; break; }
  }
  if (!tree) return left_task == right_task;

  auto contains = [&](std::string_view parent_id, std::string_view child_id) -> bool {
    std::unordered_set<std::string> seen;
    std::string cur(child_id);
    while (!cur.empty() && seen.insert(cur).second) {
      if (cur == parent_id) return true;
      std::string next;
      for (const auto& t : tree->tasks) {
        if (t.id == cur) { next = t.parent; break; }
      }
      cur = std::move(next);
    }
    return false;
  };
  return contains(left_task, right_task) || contains(right_task, left_task);
}

const TimelineAnnotationEntry* findLatestControl(const std::vector<TimelineAnnotationEntry>& annotations,
                                                 std::string_view kind,
                                                 std::string_view tree_id,
                                                 std::string_view task_id) {
  for (auto it = annotations.rbegin(); it != annotations.rend(); ++it) {
    if (!it->control_action.empty() && sameControlTarget(*it, kind, tree_id, task_id)) {
      return &(*it);
    }
  }
  return nullptr;
}

const TimelineAnnotationEntry* findPendingControl(const std::vector<TimelineAnnotationEntry>& annotations,
                                                  std::string_view kind,
                                                  std::string_view tree_id,
                                                  std::string_view task_id,
                                                  const std::vector<TimelineTreeView>& trees,
                                                  int64_t now_ms) {
  for (auto it = annotations.rbegin(); it != annotations.rend(); ++it) {
    if (it->control_action.empty() || !it->control_outcome.empty()) continue;
    if (now_ms - it->created_ms >= kControlWaitMs) continue;
    if (controlTargetsOverlap(it->target_kind, it->tree_id, it->target_id, kind, tree_id, task_id, trees)) {
      return &(*it);
    }
  }
  return nullptr;
}

void reconcileControlEntry(TimelineAnnotationEntry& ann,
                           const std::vector<TimelineTreeView>& trees,
                           int64_t at_ms) {
  if (ann.control_action.empty() || ann.target_kind == "report") return;
  if (!ann.control_outcome.empty() && ann.control_outcome != "answered") return;

  const TimelineTreeView* tree = nullptr;
  for (const auto& tr : trees) {
    if (tr.id == ann.tree_id) { tree = &tr; break; }
  }
  if (!tree) {
    ann.control_outcome = "unavailable";
    ann.control_outcome_at_ms = std::max(ann.created_ms, at_ms);
    return;
  }

  // 解析控制目标覆盖的全部非 retired 叶子任务（避免把汇总态误判为整棵子树已停稳）
  if (ann.target_kind == "task") {
    bool found_live = false;
    for (const auto& t : tree->tasks) {
      if (t.id == ann.target_id && normalizeStatus(t.status) != "retired") {
        found_live = true;
        break;
      }
    }
    if (!found_live) {
      ann.control_outcome = "unavailable";
      ann.control_outcome_at_ms = std::max(ann.created_ms, at_ms);
      return;
    }
  }

  std::unordered_set<std::string> scoped_ids;
  if (ann.target_kind == "task") {
    scoped_ids.insert(ann.target_id);
    for (size_t prev = 0; prev != scoped_ids.size();) {
      prev = scoped_ids.size();
      for (const auto& t : tree->tasks) {
        if (!t.parent.empty() && scoped_ids.contains(t.parent)) scoped_ids.insert(t.id);
      }
    }
  }
  std::unordered_set<std::string> live_parents;
  for (const auto& t : tree->tasks) {
    if (normalizeStatus(t.status) != "retired" && !t.parent.empty()) live_parents.insert(t.parent);
  }

  std::vector<const TimelineTaskNode*> leaves;
  std::vector<const TimelineTaskNode*> unfinished;
  for (const auto& t : tree->tasks) {
    const std::string st = normalizeStatus(t.status);
    if (st == "retired" || live_parents.contains(t.id)) continue;
    if (ann.target_kind == "task" && !scoped_ids.contains(t.id)) continue;
    leaves.push_back(&t);
    if (st != "done") unfinished.push_back(&t);
  }

  std::string next_outcome;
  if (leaves.empty()) {
    next_outcome = "unavailable";
  } else if (unfinished.empty()) {
    next_outcome = "completed";
  } else if (ann.control_action == "pause") {
    const bool all_stopped = std::all_of(unfinished.begin(), unfinished.end(), [](const TimelineTaskNode* t) {
      const std::string st = normalizeStatus(t->status);
      return st == "paused" || st == "blocked";
    });
    if (all_stopped) next_outcome = "applied";
  } else if (ann.control_action == "resume") {
    const bool any_running = std::any_of(unfinished.begin(), unfinished.end(), [](const TimelineTaskNode* t) {
      return normalizeStatus(t->status) == "active";
    });
    if (any_running) next_outcome = "applied";
  }

  if (!next_outcome.empty()) {
    ann.control_outcome = std::move(next_outcome);
    ann.control_outcome_at_ms = std::max(ann.created_ms, at_ms);
  }
}

void syncActiveTreeToSessionView(SessionTimelineView& view) {
  if (view.trees.empty()) {
    view.active_tree_id.clear();
    view.active_tree_title.clear();
    view.tasks.clear();
    view.overall_percent = 0;
    view.overall_progress = 0.0;
    return;
  }
  const TimelineTreeView* active = nullptr;
  for (const auto& tr : view.trees) {
    if (tr.id == view.active_tree_id) { active = &tr; break; }
  }
  if (!active) {
    active = &view.trees.back();
    view.active_tree_id = active->id;
  }
  view.active_tree_title = active->title;
  view.overall_progress = active->overall_progress;
  view.overall_percent = active->overall_percent;
  view.tasks = active->tasks;
}

}  // namespace dsh::plugin::timeline_detail
