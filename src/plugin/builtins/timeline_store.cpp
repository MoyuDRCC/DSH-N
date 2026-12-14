#include "plugin/builtins/timeline_store.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "llm/types.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>

namespace dsh::plugin::timeline_detail {

namespace {

// 将非 done 叶子剩余工作归入对应状态分项（paused 归入 pending，对齐原版 tasks.ts remainderState）
TimelineProgressPart& remainderBucket(TimelineProgressParts& parts, std::string_view status) noexcept {
  if (status == "active") return parts.active;
  if (status == "blocked") return parts.blocked;
  return parts.pending;
}

void mergeChildParts(TimelineProgressParts& dst, const TimelineProgressParts& src, double ratio) {
  auto addPart = [ratio](TimelineProgressPart& d, const TimelineProgressPart& s) {
    d.fraction += s.fraction * ratio;
    d.leaves += s.leaves;
    for (const auto& ttl : s.titles) {
      if (d.titles.size() >= 6) break;
      d.titles.push_back(ttl);
    }
  };
  addPart(dst.done, src.done);
  addPart(dst.active, src.active);
  addPart(dst.pending, src.pending);
  addPart(dst.blocked, src.blocked);
}

// 钳位非 done 组节点进度至 0.9999 后，按比例归一化剩余三态占比，保持四态总和为 1.0
void normalizeGroupParts(TimelineProgressParts& parts, double progress, std::string_view status) {
  parts.done.fraction = progress;
  const double rem = std::max(0.0, 1.0 - progress);
  const double rest = parts.active.fraction + parts.pending.fraction + parts.blocked.fraction;
  if (rest > 1e-12) {
    const double scale = rem / rest;
    parts.active.fraction *= scale;
    parts.pending.fraction *= scale;
    parts.blocked.fraction *= scale;
  } else {
    parts.active.fraction = 0.0;
    parts.pending.fraction = 0.0;
    parts.blocked.fraction = 0.0;
    if (status != "done") remainderBucket(parts, status).fraction = rem;
  }
}

void reconcileTreeControls(SessionTimelineView& view, std::string_view tree_id, int64_t at_ms) {
  for (auto& a : view.annotations) {
    if (!a.control_action.empty() && a.target_kind != "report" && a.tree_id == tree_id) {
      reconcileControlEntry(a, view.trees, at_ms);
    }
  }
}

}  // namespace

std::string trimAscii(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

bool isValidAnnotationId(std::string_view id) noexcept {
  auto isLowerHex = [](char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  };
  auto isHex = [](char c) noexcept {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  };
  // 对齐原版 records.ts annotationId: z.union([z.uuid(), z.string().regex(/^note-[0-9a-f]{16}$/)])
  if (id.size() == 21 && id.starts_with("note-")) {
    for (size_t i = 5; i < 21; ++i) {
      if (!isLowerHex(id[i])) return false;
    }
    return true;
  }
  if (id.size() == 36) {
    for (size_t i = 0; i < 36; ++i) {
      if (i == 8 || i == 13 || i == 18 || i == 23) {
        if (id[i] != '-') return false;
      } else if (!isHex(id[i])) {
        return false;
      }
    }
    // 对齐 Zod v4 z.uuid()：校验 RFC 4122/9562 版本位（1..8）与变体位（8/9/a/b）
    const char ver = id[14];
    const char var = id[19];
    if (ver < '1' || ver > '8') return false;
    if (!(var == '8' || var == '9' || var == 'a' || var == 'b' || var == 'A' || var == 'B')) return false;
    return true;
  }
  return false;
}

std::string normalizeStatus(std::string_view raw) {
  if (raw == "completed" || raw == "done") return "done";
  if (raw == "in_progress" || raw == "active") return "active";
  if (raw == "blocked") return "blocked";
  if (raw == "paused") return "paused";
  if (raw == "retired" || raw == "skipped") return "retired";
  return "pending";
}

void recomputeTreeMetrics(TimelineTreeView& tree) {
  std::unordered_map<std::string, size_t> id_to_idx;
  id_to_idx.reserve(tree.tasks.size());
  for (size_t i = 0; i < tree.tasks.size(); ++i) {
    tree.tasks[i].status = normalizeStatus(tree.tasks[i].status);
    tree.tasks[i].effective_priority.clear();
    tree.tasks[i].parts = {};
    id_to_idx[tree.tasks[i].id] = i;
  }

  // 1) 计算每个节点的子树继承优先级（子节点显式优先级覆盖祖先）
  std::vector<uint8_t> prio_done(tree.tasks.size(), 0);
  auto resolvePriority = [&](auto&& self_fn, size_t idx, int depth) -> const std::string& {
    auto& n = tree.tasks[idx];
    if (prio_done[idx]) return n.effective_priority;
    prio_done[idx] = 1;
    if (!n.priority.empty()) {
      n.effective_priority = n.priority;
    } else if (!n.parent.empty() && n.parent != n.id && depth < 16) {
      if (auto pit = id_to_idx.find(n.parent); pit != id_to_idx.end()) {
        n.effective_priority = self_fn(self_fn, pit->second, depth + 1);
      }
    }
    return n.effective_priority;
  };
  for (size_t i = 0; i < tree.tasks.size(); ++i) {
    (void)resolvePriority(resolvePriority, i, 0);
  }

  // 2) 构建非 retired 节点的父子关系（排除已移出计划的任务）
  std::unordered_map<std::string, std::vector<size_t>> children;
  std::vector<size_t> roots;
  for (size_t i = 0; i < tree.tasks.size(); ++i) {
    auto& t = tree.tasks[i];
    if (t.status == "retired") {
      t.is_group = false;
      t.progress = 0.0;
      t.progress_percent = 0;
      t.parts = {};
      continue;
    }
    auto pit = (!t.parent.empty() && t.parent != t.id) ? id_to_idx.find(t.parent) : id_to_idx.end();
    if (pit == id_to_idx.end() || tree.tasks[pit->second].status == "retired") {
      roots.push_back(i);
    } else {
      children[t.parent].push_back(i);
    }
  }

  // 3) 自底向上递归聚合加权进度、状态与四态分项（对齐原版 tasks.ts measureAll）
  std::unordered_set<size_t> visiting;
  auto evalNode = [&](auto&& self_fn, size_t idx) -> double {
    auto& n = tree.tasks[idx];
    if (n.status == "retired" || !visiting.insert(idx).second) {
      n.is_group = false;
      n.progress = 0.0;
      n.progress_percent = 0;
      n.parts = {};
      return 0.0;
    }

    auto cit = children.find(n.id);
    if (cit != children.end() && !cit->second.empty()) {
      n.is_group = true;
      const auto& kids = cit->second;
      double largest = 0.001;
      for (size_t k : kids) {
        (void)self_fn(self_fn, k);
        largest = std::max(largest, std::max(0.001, tree.tasks[k].weight));
      }
      double norm_w_sum = 0.0;
      for (size_t k : kids) norm_w_sum += std::max(0.001, tree.tasks[k].weight) / largest;

      bool all_done = true, any_active = false, any_blocked = false, any_paused = false;
      double wp_sum = 0.0;
      TimelineProgressParts agg_parts;
      for (size_t k : kids) {
        const auto& child = tree.tasks[k];
        const double ratio = (std::max(0.001, child.weight) / largest) / std::max(1e-12, norm_w_sum);
        wp_sum += ratio * child.progress;
        mergeChildParts(agg_parts, child.parts, ratio);
        if (child.status != "done") all_done = false;
        if (child.status == "active") any_active = true;
        if (child.status == "blocked") any_blocked = true;
        if (child.status == "paused") any_paused = true;
      }

      n.status = all_done ? "done"
                          : (any_active ? "active"
                                        : (any_blocked ? "blocked" : (any_paused ? "paused" : "pending")));
      const double prog = (n.status == "done") ? 1.0 : std::min(0.9999, std::clamp(wp_sum, 0.0, 1.0));
      normalizeGroupParts(agg_parts, prog, n.status);
      n.progress = prog;
      n.progress_percent = static_cast<int>(std::llround(prog * 100.0));
      n.parts = std::move(agg_parts);
    } else {
      n.is_group = false;
      double prog = 0.0;
      if (n.status == "done") {
        prog = 1.0;
        n.done_units = std::max(n.done_units, n.total_units);
      } else if (n.total_units > 0.0 && n.done_units > 0.0) {
        prog = std::clamp(n.done_units / n.total_units, 0.0, 1.0);
      } else if (n.progress > 0.0) {
        prog = std::clamp(n.progress, 0.0, 1.0);
      } else if (n.progress_percent > 0) {
        prog = std::clamp(n.progress_percent / 100.0, 0.0, 1.0);
      }
      n.progress = prog;
      n.progress_percent = static_cast<int>(std::llround(prog * 100.0));
      n.parts = {};
      n.parts.done.fraction = prog;
      remainderBucket(n.parts, n.status).fraction = std::max(0.0, 1.0 - prog);
      auto& leaf_bucket = (n.status == "done") ? n.parts.done : remainderBucket(n.parts, n.status);
      leaf_bucket.leaves = 1;
      leaf_bucket.titles = {n.title};
    }

    visiting.erase(idx);
    return n.progress;
  };

  // 4) 虚拟根节点聚合（整棵任务树总进度、总状态、四态分项与叶任务计数）
  tree.overall_parts = {};
  tree.leaf_total = 0;
  tree.leaf_done = 0;
  if (roots.empty()) {
    tree.overall_progress = 0.0;
    tree.overall_percent = 0;
    tree.overall_status = "pending";
    return;
  }

  double largest = 0.001;
  for (size_t r : roots) {
    (void)evalNode(evalNode, r);
    largest = std::max(largest, std::max(0.001, tree.tasks[r].weight));
  }
  double norm_w_sum = 0.0;
  for (size_t r : roots) norm_w_sum += std::max(0.001, tree.tasks[r].weight) / largest;

  bool all_done = true, any_active = false, any_blocked = false, any_paused = false;
  double root_wp = 0.0;
  TimelineProgressParts root_parts;
  for (size_t r : roots) {
    const auto& rn = tree.tasks[r];
    const double ratio = (std::max(0.001, rn.weight) / largest) / std::max(1e-12, norm_w_sum);
    root_wp += ratio * rn.progress;
    mergeChildParts(root_parts, rn.parts, ratio);
    if (rn.status != "done") all_done = false;
    if (rn.status == "active") any_active = true;
    if (rn.status == "blocked") any_blocked = true;
    if (rn.status == "paused") any_paused = true;
  }

  tree.overall_status = all_done ? "done"
                                 : (any_active ? "active"
                                               : (any_blocked ? "blocked" : (any_paused ? "paused" : "pending")));
  tree.overall_progress =
      (tree.overall_status == "done") ? 1.0 : std::min(0.9999, std::clamp(root_wp, 0.0, 1.0));
  tree.overall_percent = static_cast<int>(std::llround(tree.overall_progress * 100.0));
  normalizeGroupParts(root_parts, tree.overall_progress, tree.overall_status);
  tree.leaf_done = root_parts.done.leaves;
  tree.leaf_total =
      root_parts.done.leaves + root_parts.active.leaves + root_parts.pending.leaves + root_parts.blocked.leaves;
  tree.overall_parts = std::move(root_parts);
}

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

TimelineTaskNode parseTaskJson(const nlohmann::json& j, int64_t fallback_ts) {
  TimelineTaskNode n;
  n.id = trimAscii(llm::jsonStrOr(j, "id"));
  n.parent = trimAscii(llm::jsonStrOr(j, "parent"));
  n.title = llm::jsonStrOr(j, "title", n.id);
  n.description = llm::jsonStrOr(j, "description");
  n.status = normalizeStatus(llm::jsonStrOr(j, "status", "pending"));
  if (j.contains("timeShare") && j["timeShare"].is_number()) n.weight = std::max(0.001, j["timeShare"].get<double>());
  else if (j.contains("weight") && j["weight"].is_number()) n.weight = std::max(0.001, j["weight"].get<double>());
  if (j.contains("done") && j["done"].is_array() && j["done"].size() == 2 &&
      j["done"][0].is_number() && j["done"][1].is_number()) {
    n.done_units = std::max(0.0, j["done"][0].get<double>());
    n.total_units = std::max(0.001, j["done"][1].get<double>());
  }
  n.note = llm::jsonStrOr(j, "note");
  n.detail = llm::jsonStrOr(j, "details");
  n.priority = llm::jsonStrOr(j, "priority");
  n.created_ms = (j.contains("createdAt") && j["createdAt"].is_number_integer()) ? j["createdAt"].get<int64_t>() : fallback_ts;
  n.updated_ms = (j.contains("updatedAt") && j["updatedAt"].is_number_integer()) ? j["updatedAt"].get<int64_t>() : fallback_ts;
  if (j.contains("history") && j["history"].is_array()) {
    for (const auto& hj : j["history"]) {
      if (!hj.is_object()) continue;
      TimelineTaskRevision rev;
      rev.at_ms = hj.value("at", fallback_ts);
      rev.title = hj.value("title", std::string{});
      rev.description = hj.value("description", std::string{});
      rev.status = normalizeStatus(hj.value("status", std::string{"pending"}));
      rev.progress = std::clamp(hj.value("progress", 0.0), 0.0, 1.0);
      rev.previous_progress = (hj.contains("previousProgress") && hj["previousProgress"].is_number())
                                  ? std::clamp(hj["previousProgress"].get<double>(), 0.0, 1.0)
                                  : -1.0;
      if (hj.contains("done") && hj["done"].is_array() && hj["done"].size() == 2 &&
          hj["done"][0].is_number() && hj["done"][1].is_number()) {
        rev.done_units = hj["done"][0].get<double>();
        rev.total_units = std::max(0.001, hj["done"][1].get<double>());
      }
      rev.weight = std::max(0.001, hj.value("weight", 1.0));
      rev.note = hj.value("note", std::string{});
      rev.details_preview = hj.value("details", std::string{});
      if (hj.contains("priority") && hj["priority"].is_string()) rev.priority = hj["priority"].get<std::string>();
      n.history.push_back(std::move(rev));
    }
  }
  return n;
}

TimelineAnnotationEntry parseAnnotationJson(const nlohmann::json& aj, int64_t fallback_ts) {
  TimelineAnnotationEntry a;
  a.id = aj.value("id", std::string{});
  a.text = aj.value("text", std::string{});
  a.created_ms = aj.value("createdAt", fallback_ts);
  if (aj.contains("target") && aj["target"].is_object()) {
    const auto& tg = aj["target"];
    a.target_kind = tg.value("kind", std::string{"tree"});
    if (a.target_kind == "task") {
      a.tree_id = tg.value("tree", std::string{});
      a.target_id = tg.value("task", std::string{});
    } else if (a.target_kind == "report") {
      a.target_id = tg.value("report", std::string{});
    } else {
      a.tree_id = tg.value("tree", std::string{});
      a.target_id = a.tree_id;
    }
  } else {
    a.target_kind = aj.value("targetKind", std::string{"tree"});
    a.tree_id = aj.value("treeId", std::string{});
    a.target_id = aj.value("targetId", a.tree_id);
  }
  if (aj.contains("reply") && aj["reply"].is_object()) {
    a.reply = aj["reply"].value("text", std::string{});
    a.replied_ms = aj["reply"].value("createdAt", int64_t{0});
  } else if (aj.contains("reply") && aj["reply"].is_string()) {
    a.reply = aj["reply"].get<std::string>();
    a.replied_ms = aj.value("repliedMs", int64_t{0});
  }
  if (aj.contains("control") && aj["control"].is_object()) {
    const auto& c = aj["control"];
    a.control_action = c.value("action", std::string{});
    a.control_delivery = c.value("delivery", std::string{"accepted"});
    if (c.contains("outcome") && c["outcome"].is_object()) {
      a.control_outcome = c["outcome"].value("status", std::string{});
      a.control_outcome_at_ms = c["outcome"].value("at", int64_t{0});
    }
  }
  return a;
}

nlohmann::json serializeTaskJson(const TimelineTaskNode& n) {
  auto validPrio = [](const std::string& p) -> nlohmann::json {
    if (p == "P0" || p == "P1" || p == "P2" || p == "P3") return p;
    return nullptr;
  };
  const std::string clean_id = utf::capUtf8Prefix(trimAscii(n.id), 80);
  const std::string clean_parent = utf::capUtf8Prefix(trimAscii(n.parent), 80);
  const std::string base_title = trimAscii(n.title);
  const std::string title = utf::capUtf8Prefix(base_title.empty() ? clean_id : base_title, 120);
  // 对齐原版 timeline/tools.ts：落盘 plugin:timeline/tree 时剥离 history 为空数组，由折叠回放重建修订历史，避免原版首帧产生重复历史条目
  return {
      {"id", clean_id},
      {"parent", clean_parent.empty() ? nlohmann::json(nullptr) : nlohmann::json(clean_parent)},
      {"title", title},
      {"description", utf::capUtf8Prefix(n.description, 320)},
      {"status", normalizeStatus(n.status)},
      {"done", {std::max(0.0, n.done_units), std::max(0.001, n.total_units)}},
      {"timeShare", std::max(0.001, n.weight)},
      {"remaining", nullptr},
      {"mode", "serial"},
      {"note", utf::capUtf8Prefix(n.note, 400)},
      {"details", utf::capUtf8Prefix(n.detail, 4000)},
      {"priority", validPrio(n.priority)},
      {"createdAt", std::max<int64_t>(0, n.created_ms)},
      {"updatedAt", std::max<int64_t>(0, n.updated_ms)},
      {"history", nlohmann::json::array()},
  };
}

nlohmann::json serializeTreeJson(const TimelineTreeView& tr) {
  nlohmann::json tasks = nlohmann::json::array();
  for (const auto& t : tr.tasks) {
    if (!trimAscii(t.id).empty()) tasks.push_back(serializeTaskJson(t));
  }
  const std::string raw_title = trimAscii(tr.title);
  const std::string title = raw_title.empty() ? "Task Plan" : utf::capUtf8Prefix(raw_title, 120);
  const std::string clean_id = utf::capUtf8Prefix(trimAscii(tr.id), 80);
  nlohmann::json j = {
      {"id", clean_id.empty() ? "tree-main" : clean_id},
      {"title", title},
      {"description", utf::capUtf8Prefix(tr.description, 320)},
      {"tasks", std::move(tasks)},
      {"createdAt", std::max<int64_t>(0, tr.created_ms)},
  };
  if (tr.last_task_update_ms > 0) {
    j["lastTaskUpdate"] = tr.last_task_update_ms;
  }
  return j;
}

void applyTaskPatchesToTree(TimelineTreeView& tr, const nlohmann::json& patches, int64_t now_ts) {
  const std::vector<TimelineTaskNode> before_tasks = tr.tasks;
  if (patches.is_array()) {
    for (const auto& patch : patches) {
      if (!patch.is_object()) continue;
      const std::string id = trimAscii(llm::jsonStrOr(patch, "id"));
      if (id.empty()) continue;
      TimelineTaskNode* ex = nullptr;
      for (auto& n : tr.tasks) if (n.id == id) { ex = &n; break; }
      if (!ex) {
        tr.tasks.push_back(parseTaskJson(patch, now_ts));
        ex = &tr.tasks.back();
      } else {
        if (patch.contains("parent")) ex->parent = patch["parent"].is_string() ? trimAscii(patch["parent"].get<std::string>()) : std::string{};
        if (patch.contains("title") && patch["title"].is_string()) ex->title = patch["title"].get<std::string>();
        if (patch.contains("description") && patch["description"].is_string()) ex->description = patch["description"].get<std::string>();
        if (patch.contains("status") && patch["status"].is_string()) ex->status = normalizeStatus(patch["status"].get<std::string>());
        if (patch.contains("timeShare") && patch["timeShare"].is_number()) ex->weight = std::max(0.001, patch["timeShare"].get<double>());
        else if (patch.contains("weight") && patch["weight"].is_number()) ex->weight = std::max(0.001, patch["weight"].get<double>());
        if (patch.contains("note") && patch["note"].is_string()) ex->note = patch["note"].get<std::string>();
        if (patch.contains("details") && patch["details"].is_string()) ex->detail = patch["details"].get<std::string>();
        if (patch.contains("priority")) ex->priority = patch["priority"].is_string() ? patch["priority"].get<std::string>() : std::string{};
        if (patch.contains("done") && patch["done"].is_array() && patch["done"].size() == 2 &&
            patch["done"][0].is_number() && patch["done"][1].is_number()) {
          ex->done_units = std::max(0.0, patch["done"][0].get<double>());
          ex->total_units = std::max(0.001, patch["done"][1].get<double>());
          if (!patch.contains("status")) {
            ex->status = ex->done_units >= ex->total_units ? "done" : (ex->done_units > 0.0 ? "active" : "pending");
          }
        }
        ex->updated_ms = now_ts;
      }
      if (patch.contains("subtree") && patch["subtree"].is_boolean() && patch["subtree"].get<bool>() &&
          ex->status == "retired") {
        std::unordered_set<std::string> retire_set{ex->id};
        for (bool grew = true; grew;) {
          grew = false;
          for (auto& cand : tr.tasks) {
            if (!cand.parent.empty() && retire_set.contains(cand.parent) && retire_set.insert(cand.id).second) {
              cand.status = "retired";
              cand.updated_ms = now_ts;
              grew = true;
            }
          }
        }
      }
    }
  }
  tr.updated_ms = now_ts;
  tr.last_task_update_ms = now_ts;
  recomputeTreeMetrics(tr);
  recordRevisionsDiff(before_tasks, tr.tasks, now_ts);
}

void recordRevisionsDiff(const std::vector<TimelineTaskNode>& before_tasks,
                         std::vector<TimelineTaskNode>& after_tasks,
                         int64_t at_ms) {
  std::unordered_map<std::string, const TimelineTaskNode*> before_map;
  for (const auto& t : before_tasks) before_map[t.id] = &t;
  for (auto& cur : after_tasks) {
    const TimelineTaskNode* prev = nullptr;
    if (auto it = before_map.find(cur.id); it != before_map.end()) prev = it->second;
    const bool changed = !prev || prev->status != cur.status || prev->title != cur.title ||
                         prev->note != cur.note || prev->detail != cur.detail ||
                         prev->priority != cur.priority ||
                         std::abs(prev->progress - cur.progress) > 1e-4 ||
                         std::abs(prev->weight - cur.weight) > 1e-4;
    if (!changed) continue;
    TimelineTaskRevision rev;
    rev.at_ms = at_ms;
    rev.title = cur.title;
    rev.description = cur.description;
    rev.status = cur.status;
    rev.progress = cur.progress;
    rev.previous_progress = prev ? prev->progress : -1.0;
    rev.done_units = cur.done_units;
    rev.total_units = cur.total_units;
    rev.weight = cur.weight;
    rev.note = cur.note;
    if (!prev || prev->detail != cur.detail) {
      rev.details_preview = utf::capUtf8Prefix(cur.detail, 400);
    }
    rev.priority = cur.priority;
    cur.history.push_back(std::move(rev));
    if (cur.history.size() > 64) {
      cur.history.erase(cur.history.begin(), cur.history.begin() + static_cast<ptrdiff_t>(cur.history.size() - 64));
    }
  }
}

void applyTimelineRecord(SessionTimelineView& view,
                         std::string_view etype,
                         const nlohmann::json& data,
                         int64_t ts_ms) {
  if (!data.is_object()) return;
  const int64_t now_ts = ts_ms > 0 ? ts_ms : nowEpochMs();
  auto ensureDefaultTree = [&](std::string_view req_id = {}) -> TimelineTreeView& {
    for (std::string_view cand : {req_id, std::string_view(view.active_tree_id)}) {
      if (cand.empty()) continue;
      for (auto& tr : view.trees) if (tr.id == cand) return tr;
    }
    if (view.trees.empty()) {
      std::string id = req_id.empty() ? "tree-main" : std::string(req_id);
      view.active_tree_id = id;
      TimelineTreeView tr;
      tr.id = std::move(id);
      tr.title = "Main Plan";
      tr.created_ms = now_ts;
      tr.updated_ms = now_ts;
      view.trees.push_back(std::move(tr));
    }
    return view.trees.back();
  };

  if (etype == "plugin:timeline:tree" || etype == "plugin:timeline/tree") {
    const nlohmann::json& src = (data.contains("tree") && data["tree"].is_object()) ? data["tree"] : data;
    const std::string tid = llm::jsonStrOr(src, "id", "tree-" + crypto::sha256Hex(std::to_string(now_ts)).substr(0, 8));
    TimelineTreeView* target = nullptr;
    for (auto& tr : view.trees) if (tr.id == tid) { target = &tr; break; }
    if (!target) {
      TimelineTreeView tr;
      tr.id = tid;
      tr.title = llm::jsonStrOr(src, "title", "Task Plan");
      tr.description = llm::jsonStrOr(src, "description");
      tr.created_ms = (src.contains("createdAt") && src["createdAt"].is_number_integer()) ? src["createdAt"].get<int64_t>() : now_ts;
      tr.updated_ms = now_ts;
      tr.last_task_update_ms =
          (src.contains("lastTaskUpdate") && src["lastTaskUpdate"].is_number_integer())
              ? src["lastTaskUpdate"].get<int64_t>()
              : int64_t{0};
      view.trees.push_back(std::move(tr));
      target = &view.trees.back();
    } else {
      if (src.contains("title") && src["title"].is_string()) target->title = src["title"].get<std::string>();
      if (src.contains("description") && src["description"].is_string()) target->description = src["description"].get<std::string>();
      if (src.contains("lastTaskUpdate") && src["lastTaskUpdate"].is_number_integer()) {
        target->last_task_update_ms = src["lastTaskUpdate"].get<int64_t>();
      }
    }
    if (src.contains("tasks") && src["tasks"].is_array()) {
      const std::vector<TimelineTaskNode> before_tasks = target->tasks;
      std::unordered_map<std::string, const TimelineTaskNode*> prev_by_id;
      for (const auto& bt : before_tasks) prev_by_id[bt.id] = &bt;
      std::vector<std::pair<std::string, std::vector<TimelineTaskRevision>>> explicit_histories;
      target->tasks.clear();
      for (const auto& tj : src["tasks"]) {
        if (tj.is_object() && !trimAscii(llm::jsonStrOr(tj, "id")).empty()) {
          auto parsed = parseTaskJson(tj, now_ts);
          if (!parsed.history.empty()) {
            explicit_histories.emplace_back(parsed.id, parsed.history);
          } else if (auto pit = prev_by_id.find(parsed.id); pit != prev_by_id.end()) {
            parsed.history = pit->second->history;
          }
          target->tasks.push_back(std::move(parsed));
        }
      }
      target->updated_ms = now_ts;
      recomputeTreeMetrics(*target);
      // 对齐原版 timeline/tasks.ts：按任务粒度补全修订历史，仅对未携带显式 history 的节点执行前后 diff
      if (!target->tasks.empty()) {
        recordRevisionsDiff(before_tasks, target->tasks, now_ts);
        if (!explicit_histories.empty()) {
          std::unordered_map<std::string, std::vector<TimelineTaskRevision>> exp_map;
          for (auto& [id, h] : explicit_histories) exp_map.emplace(id, std::move(h));
          for (auto& t : target->tasks) {
            if (auto it = exp_map.find(t.id); it != exp_map.end()) {
              t.history = std::move(it->second);
            }
          }
        }
      }
      reconcileTreeControls(view, target->id, now_ts);
    }
    view.active_tree_id = target->id;
    syncActiveTreeToSessionView(view);
    return;
  }

  if (etype == "plugin:timeline:select" || etype == "plugin:timeline/select") {
    const std::string tid = data.value("treeId", data.value("tree", data.value("id", std::string{})));
    for (const auto& tr : view.trees) if (tr.id == tid) { view.active_tree_id = tid; break; }
    syncActiveTreeToSessionView(view);
    return;
  }

  if (etype == "plugin:timeline:remove" || etype == "plugin:timeline/remove") {
    const std::string tid = data.value("treeId", data.value("tree", data.value("id", std::string{})));
    size_t removed_idx = view.trees.size();
    for (size_t i = 0; i < view.trees.size(); ++i) {
      if (view.trees[i].id == tid) { removed_idx = i; break; }
    }
    if (removed_idx < view.trees.size()) {
      view.trees.erase(view.trees.begin() + static_cast<ptrdiff_t>(removed_idx));
    }
    view.annotations.erase(std::remove_if(view.annotations.begin(), view.annotations.end(),
                                          [&](const TimelineAnnotationEntry& a) {
                                            return a.target_kind != "report" && a.tree_id == tid;
                                          }),
                           view.annotations.end());
    if (view.active_tree_id == tid) {
      if (view.trees.empty()) {
        view.active_tree_id.clear();
      } else if (removed_idx < view.trees.size()) {
        view.active_tree_id = view.trees[removed_idx].id;
      } else {
        view.active_tree_id = view.trees.back().id;
      }
    }
    syncActiveTreeToSessionView(view);
    return;
  }

  if (etype == "session/end-seed") {
    if (data.value("inherited", false)) {
      view.pending_import.reset();
    }
    return;
  }

  if (etype == "plugin:timeline/import-ready" || etype == "plugin:timeline:import-ready") {
    const std::string cid = data.value("callId", std::string{});
    if (view.pending_import.has_value() && view.pending_import->first == cid) {
      nlohmann::json ready_data = std::move(view.pending_import->second);
      view.pending_import.reset();
      ready_data["prepared"] = false;
      applyTimelineRecord(view, "plugin:timeline/import", ready_data, now_ts);
    }
    return;
  }

  if (etype == "plugin:timeline:tasks" || etype == "plugin:timeline/tasks" ||
      etype == "plugin:timeline:import" || etype == "plugin:timeline/import") {
    const bool is_import = (etype == "plugin:timeline:import" || etype == "plugin:timeline/import");
    if (is_import && data.contains("prepared") && data["prepared"].is_boolean() && data["prepared"].get<bool>()) {
      const std::string cid = llm::jsonStrOr(data, "callId");
      if (!cid.empty()) view.pending_import = std::make_pair(cid, data);
      return;
    }
    const nlohmann::json& src = (is_import && data.contains("tree") && data["tree"].is_object()) ? data["tree"] : data;
    const std::string req_tid = trimAscii(
        (src.contains("id") && src["id"].is_string())
            ? src["id"].get<std::string>()
            : llm::jsonStrOr(data, "tree"));
    TimelineTreeView* target = nullptr;
    if (is_import) {
      const std::string tid = req_tid.empty() ? ("tree-" + crypto::sha256Hex(std::to_string(now_ts)).substr(0, 12)) : req_tid;
      for (auto& existing : view.trees) {
        if (existing.id == tid) { target = &existing; break; }
      }
      if (!target) {
        TimelineTreeView created;
        created.id = tid;
        created.title = llm::jsonStrOr(src, "title", "Imported Plan");
        created.description = llm::jsonStrOr(src, "description");
        created.created_ms = (src.contains("createdAt") && src["createdAt"].is_number_integer())
                                 ? src["createdAt"].get<int64_t>()
                                 : now_ts;
        created.updated_ms = now_ts;
        view.trees.push_back(std::move(created));
        target = &view.trees.back();
      }
    } else {
      target = &ensureDefaultTree(req_tid);
    }
    auto& tr = *target;
    if (is_import) {
      if (src.contains("title") && src["title"].is_string()) tr.title = src["title"].get<std::string>();
      if (src.contains("description") && src["description"].is_string()) tr.description = src["description"].get<std::string>();
      if (src.contains("createdAt") && src["createdAt"].is_number_integer()) tr.created_ms = src["createdAt"].get<int64_t>();
      if (src.contains("lastTaskUpdate") && src["lastTaskUpdate"].is_number_integer()) {
        tr.last_task_update_ms = src["lastTaskUpdate"].get<int64_t>();
      }
      if (!data.contains("replace") || !data["replace"].is_boolean() || data["replace"].get<bool>()) tr.tasks.clear();
    }
    view.active_tree_id = tr.id;
    if (src.contains("tasks") && src["tasks"].is_array()) {
      if (is_import) {
        for (const auto& tj : src["tasks"]) {
          if (tj.is_object() && !trimAscii(llm::jsonStrOr(tj, "id")).empty()) {
            tr.tasks.push_back(parseTaskJson(tj, now_ts));
          }
        }
        tr.updated_ms = now_ts;
        recomputeTreeMetrics(tr);
      } else {
        applyTaskPatchesToTree(tr, src["tasks"], now_ts);
      }
    }
    if (is_import && data.contains("annotations") && data["annotations"].is_array()) {
      for (const auto& aj : data["annotations"]) {
        if (aj.is_object()) {
          auto a = parseAnnotationJson(aj, now_ts);
          if (!a.id.empty()) {
            if (a.tree_id.empty()) a.tree_id = tr.id;
            bool updated_existing = false;
            for (auto& ex : view.annotations) {
              if (ex.id == a.id) {
                ex = std::move(a);
                updated_existing = true;
                break;
              }
            }
            if (!updated_existing) view.annotations.push_back(std::move(a));
          }
        }
      }
    }
    reconcileTreeControls(view, tr.id, now_ts);
    syncActiveTreeToSessionView(view);
    return;
  }

  if (etype == "plugin:timeline:priority" || etype == "plugin:timeline/priority") {
    const std::string tid = data.value("treeId", view.active_tree_id);
    const std::string task_id = data.value("taskId", std::string{});
    const std::string prio = (data.contains("priority") && data["priority"].is_string())
                                 ? data["priority"].get<std::string>()
                                 : std::string{};
    for (auto& tr : view.trees) {
      if (tr.id != tid) continue;
      const auto before = tr.tasks;
      for (auto& t : tr.tasks) {
        if (t.id == task_id) {
          t.priority = prio;
          t.updated_ms = now_ts;
          break;
        }
      }
      recomputeTreeMetrics(tr);
      recordRevisionsDiff(before, tr.tasks, now_ts);
      tr.updated_ms = now_ts;
      break;
    }
    syncActiveTreeToSessionView(view);
    return;
  }

  if (etype == "plugin:timeline:report" || etype == "plugin:timeline/report") {
    const nlohmann::json& rj = (data.contains("report") && data["report"].is_object()) ? data["report"] : data;
    TimelineReportEntry rep;
    rep.id = rj.value("id", "rep-" + std::to_string(view.reports.size() + 1));
    rep.level = std::clamp(rj.value("level", 0), 0, 4);
    rep.end_ms = std::max<int64_t>(1, rj.value("end", rj.value("timestampMs", now_ts)));
    rep.start_ms = rj.value("start", std::max<int64_t>(1, rep.end_ms - 300000));
    if (rep.start_ms >= rep.end_ms) rep.start_ms = std::max<int64_t>(1, rep.end_ms - 60000);
    rep.timestamp_ms = rep.end_ms;
    rep.source = rj.value("source", std::string{"model"});
    rep.tool_count = std::max(0, rj.value("toolCount", 0));
    rep.covered = std::max(0, rj.value("covered", 0));
    rep.work_ms = std::max<int64_t>(0, rj.value("workMs", rep.end_ms - rep.start_ms));
    rep.period_ms = std::max<int64_t>(0, rj.value("periodMs", rep.end_ms - rep.start_ms));
    rep.policy = rj.value("policy", std::string{});
    if (rj.contains("children") && rj["children"].is_array()) {
      for (const auto& ch : rj["children"]) if (ch.is_string()) rep.children.push_back(ch.get<std::string>());
    }
    const nlohmann::json& sum_obj = (rj.contains("summary") && rj["summary"].is_object()) ? rj["summary"] : rj;
    if (rj.contains("summary") && rj["summary"].is_string()) rep.summary = rj["summary"].get<std::string>();
    auto readArr = [&](const nlohmann::json& obj, const char* key, std::vector<std::string>& dst) {
      if (obj.contains(key) && obj[key].is_array()) {
        for (const auto& item : obj[key]) if (item.is_string()) dst.push_back(item.get<std::string>());
      }
    };
    readArr(sum_obj, "highlights", rep.highlights);
    readArr(sum_obj, "progress", rep.highlights);
    readArr(sum_obj, "uncertainties", rep.uncertainties);
    readArr(sum_obj, "userActions", rep.user_actions);
    if (rep.summary.empty() && !rep.highlights.empty()) rep.summary = rep.highlights.front();

    bool replaced = false;
    for (auto& existing : view.reports) {
      if (existing.id == rep.id) { existing = std::move(rep); replaced = true; break; }
    }
    if (!replaced) view.reports.push_back(std::move(rep));
    // 成功落盘阶段报告后清除之前的失败告警
    view.error.clear();
    return;
  }

  if (etype == "plugin:timeline:failure" || etype == "plugin:timeline/failure") {
    view.error = data.value("message", std::string{"Report failed"});
    return;
  }

  if (etype == "plugin:timeline:annotation" || etype == "plugin:timeline/annotation") {
    const nlohmann::json& aj = (data.contains("annotation") && data["annotation"].is_object()) ? data["annotation"] : data;
    auto a = parseAnnotationJson(aj, now_ts);
    if (a.id.empty()) a.id = "note-" + crypto::sha256Hex(std::to_string(now_ts) + a.text).substr(0, 16);
    if (a.tree_id.empty() && a.target_kind != "report") a.tree_id = view.active_tree_id;
    for (auto& ex : view.annotations) {
      if (ex.id == a.id) { ex = std::move(a); return; }
    }
    // 新控制请求先立即对账，并将同分支未决或 answered 的旧请求标记为 superseded
    if (!a.control_action.empty()) {
      reconcileControlEntry(a, view.trees, a.created_ms);
      for (auto& ex : view.annotations) {
        if (ex.control_action.empty()) continue;
        if (!ex.control_outcome.empty() && ex.control_outcome != "answered") continue;
        if (controlTargetsOverlap(ex.target_kind, ex.tree_id, ex.target_id,
                                  a.target_kind, a.tree_id, a.target_id, view.trees)) {
          ex.control_outcome = "superseded";
          ex.control_outcome_at_ms = a.created_ms;
        }
      }
    }
    view.annotations.push_back(std::move(a));
    return;
  }

  if (etype == "plugin:timeline:delivery" || etype == "plugin:timeline/delivery") {
    const std::string aid = data.value("id", std::string{});
    for (auto& a : view.annotations) {
      if (a.id == aid) {
        if (a.control_delivery == "sending") {
          a.control_delivery = data.value("delivery", std::string{"accepted"});
        }
        return;
      }
    }
    return;
  }

  if (etype == "plugin:timeline:reply" || etype == "plugin:timeline/reply") {
    const std::string aid = data.value("id", std::string{}), txt = data.value("text", std::string{});
    if (aid.empty()) return;
    for (auto& a : view.annotations) {
      if (a.id == aid) {
        a.reply = txt;
        a.replied_ms = data.value("createdAt", now_ts);
        if (!a.control_action.empty()) {
          if (a.control_outcome.empty()) {
            a.control_outcome = "answered";
            a.control_outcome_at_ms = a.replied_ms;
          }
          reconcileControlEntry(a, view.trees, a.replied_ms);
        }
        return;
      }
    }
    TimelineAnnotationEntry a;
    a.id = aid;
    a.target_kind = "tree";
    a.tree_id = view.active_tree_id;
    a.target_id = view.active_tree_id;
    a.reply = txt;
    a.created_ms = now_ts;
    a.replied_ms = now_ts;
    view.annotations.push_back(std::move(a));
  }
}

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
