#include "plugin/builtins/timeline_internal.h"
#include "plugin/builtins/timeline_store.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>

namespace dsh::plugin::timeline_detail {

namespace {

int priorityRank(std::string_view p) noexcept {
  if (p == "P0") return 0;
  if (p == "P1") return 1;
  if (p == "P2") return 2;
  if (p == "P3") return 3;
  return 4;
}

const TimelineTreeView* findTargetTree(const SessionTimelineView* view,
                                       bool explicit_tree,
                                       std::string_view req_tid) noexcept {
  if (!view) return nullptr;
  const std::string_view target_id = explicit_tree ? req_tid : std::string_view(view->active_tree_id);
  if (target_id.empty()) return nullptr;
  for (const auto& tr : view->trees) {
    if (tr.id == target_id) return &tr;
  }
  return nullptr;
}

nlohmann::json serializeAnnotationForRead(const TimelineAnnotationEntry& a) {
  nlohmann::json target;
  if (a.target_kind == "report") {
    target = {{"kind", "report"}, {"report", a.target_id}};
  } else if (a.target_kind == "task") {
    target = {{"kind", "task"}, {"tree", a.tree_id}, {"task", a.target_id}};
  } else {
    target = {{"kind", "tree"}, {"tree", a.tree_id}};
  }
  nlohmann::json j = {
      {"id", a.id},
      {"target", std::move(target)},
      {"text", a.text},
      {"createdAt", a.created_ms},
      {"reply", a.reply.empty() ? nlohmann::json(nullptr) : nlohmann::json{{"text", a.reply}, {"createdAt", a.replied_ms}}},
  };
  if (!a.control_action.empty()) {
    j["control"] = {
        {"action", a.control_action},
        {"delivery", a.control_delivery.empty() ? "sending" : a.control_delivery},
        {"outcome", a.control_outcome.empty() ? nlohmann::json(nullptr) : nlohmann::json(a.control_outcome)},
    };
  }
  return j;
}

nlohmann::json serializeReportForRead(const TimelineReportEntry& r) {
  return {
      {"id", r.id},
      {"level", r.level},
      {"start", r.start_ms},
      {"end", r.end_ms},
      {"timestampMs", r.timestamp_ms},
      {"source", r.source},
      {"toolCount", r.tool_count},
      {"covered", r.covered},
      {"workMs", r.work_ms},
      {"summary", r.summary},
      {"highlights", r.highlights},
      {"uncertainties", r.uncertainties},
      {"userActions", r.user_actions},
  };
}

nlohmann::json serializeTaskForRead(const TimelineTaskNode& t) {
  return {
      {"id", t.id},
      {"parent", t.parent.empty() ? nlohmann::json(nullptr) : nlohmann::json(t.parent)},
      {"title", t.title},
      {"description", t.description},
      {"kind", t.is_group ? "group" : "leaf"},
      {"status", t.status},
      {"priority", t.priority.empty() ? nlohmann::json(nullptr) : nlohmann::json(t.priority)},
      {"effectivePriority", t.effective_priority.empty() ? nlohmann::json(nullptr) : nlohmann::json(t.effective_priority)},
      {"progress", t.progress},
      {"progressPercent", t.progress_percent},
      {"done", nlohmann::json::array({t.done_units, t.total_units})},
      {"weight", t.weight},
      {"note", t.note},
      {"details", t.detail},
  };
}

nlohmann::json serializeTreeSummary(const TimelineTreeView& tr) {
  return {
      {"id", tr.id},
      {"title", tr.title},
      {"overallPercent", tr.overall_percent},
      {"progress", {{"progress", tr.overall_progress}, {"status", tr.overall_status}}},
  };
}

nlohmann::json serializeReadableTree(const TimelineTreeView& tr) {
  nlohmann::json tasks_j = nlohmann::json::array();
  for (const auto& t : tr.tasks) tasks_j.push_back(serializeTaskForRead(t));
  nlohmann::json j = serializeTreeSummary(tr);
  j["description"] = tr.description;
  j["tasks"] = std::move(tasks_j);
  return j;
}

// 时间线 5 个规划与查询工具的统一实现（timeline_tree / tasks / pull / read / reply）
class TimelineTool final : public agent::ITool {
public:
  enum class Op : uint8_t { Tree, Tasks, Pull, Read, Reply };

  TimelineTool(std::shared_ptr<TimelineToolService> svc, Op op) : svc_(std::move(svc)), op_(op) {}

  bool isMutating() const noexcept override { return op_ != Op::Pull && op_ != Op::Read; }

  llm::ToolSchema schema() const override {
    auto objSchema = [](nlohmann::json props, nlohmann::json req = nlohmann::json::array()) {
      nlohmann::json s = {{"type", "object"}, {"properties", std::move(props)}};
      if (!req.empty()) s["required"] = std::move(req);
      return s;
    };
    switch (op_) {
      case Op::Tree:
        return {"timeline_tree",
                "Start and select a new task tree, or select an existing tree for the goal. Add or edit tasks with timeline_tasks.",
                objSchema({{"action", {{"type", "string"}, {"enum", {"start", "select"}}}},
                           {"id", {{"type", "string"}}}, {"title", {{"type", "string"}}}, {"description", {{"type", "string"}}}},
                          {"action"})};
      case Op::Tasks: {
        std::string desc = "Patch tasks in one tree atomically. Groups derive status and progress from weighted leaves.";
        if (const std::string tp = svc_->taskPrompt(); !tp.empty()) desc += "\n" + tp;
        return {"timeline_tasks",
                std::move(desc),
                objSchema({{"tree", {{"type", "string"}}},
                           {"tasks", {{"type", "array"}, {"items", objSchema({
                               {"id", {{"type", "string"}}}, {"parent", {{"type", {"string", "null"}}}},
                               {"title", {{"type", "string"}}}, {"description", {{"type", "string"}}},
                               {"status", {{"type", "string"}, {"enum", {"pending", "active", "paused", "blocked", "done", "retired"}}}},
                               {"done", {{"type", "array"}, {"items", {{"type", "number"}}}}}, {"weight", {{"type", "number"}}},
                               {"note", {{"type", "string"}}}, {"details", {{"type", "string"}}}, {"subtree", {{"type", "boolean"}}}}, {"id"})}}}},
                          {"tasks"})};
      }
      case Op::Pull:
        return {"timeline_pull",
                "Check what remains before closing the current goal. Returns active or pending leaves in order, or blocked leaves.",
                objSchema({{"tree", {{"type", "string"}}}, {"limit", {{"type", "integer"}}}})};
      case Op::Read:
        return {"timeline_read",
                "Read the selected plan, its discussions, and up to three recent reports.",
                objSchema({{"tree", {{"type", "string"}}}, {"task", {{"type", "string"}}}, {"report", {{"type", "string"}}},
                           {"annotation", {{"type", "string"}}}, {"status", {{"type", "string"}}}, {"limit", {{"type", "integer"}}}})};
      case Op::Reply:
        return {"timeline_reply", "Save one reply after addressing a Timeline discussion.",
                objSchema({{"id", {{"type", "string"}}}, {"text", {{"type", "string"}}}}, {"id", "text"})};
    }
    return {};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    svc_->ensureHydratedFromLive(ctx.session_id);
    const std::string call_id = ctx.call_id.empty() ? ("call-" + std::to_string(nowEpochMs())) : ctx.call_id;
    auto emitOrApply = [&](std::string_view ev_name, const nlohmann::json& payload) {
      const std::string full = "plugin:timeline/" + std::string(ev_name);
      if (ctx.emit_session_event) ctx.emit_session_event(full, payload);
      else svc_->applyLiveEvent(ctx.session_id, full, payload, nowEpochMs());
    };

    switch (op_) {
      case Op::Tree:  return executeTree(args, ctx, call_id, emitOrApply);
      case Op::Tasks: return executeTasks(args, ctx, call_id, emitOrApply);
      case Op::Pull:  return executePull(args, ctx);
      case Op::Read:  return executeRead(args, ctx);
      case Op::Reply: return executeReply(args, ctx, emitOrApply);
    }
    return {};
  }

private:
  template <typename EmitFn>
  agent::ToolResult executeTree(const nlohmann::json& args,
                                const agent::ToolExecutionContext& ctx,
                                const std::string& call_id,
                                EmitFn&& emitOrApply) {
    const std::string action = llm::jsonStrOr(args, "action", "start");
    if (action == "start") {
      const std::string title = trimAscii(llm::jsonStrOr(args, "title"));
      if (title.empty()) return {"timeline_tree start requires non-empty title", true, std::nullopt};
      const int64_t at_ms = nowEpochMs();
      TimelineTreeView new_tree;
      new_tree.id = "tree-" + crypto::sha256Hex(ctx.session_id + ":" + call_id + ":" + title).substr(0, 16);
      new_tree.title = title;
      new_tree.description = llm::jsonStrOr(args, "description");
      new_tree.created_ms = at_ms;
      new_tree.updated_ms = at_ms;
      emitOrApply("tree", {{"version", 1}, {"sessionId", ctx.session_id},
                           {"callId", call_id}, {"tree", serializeTreeJson(new_tree)}});
    } else {
      const std::string tid = utf::capUtf8Prefix(trimAscii(llm::jsonStrOr(args, "id")), 80);
      if (tid.empty()) return {"timeline_tree select requires id", true, std::nullopt};
      bool exists = false;
      const auto pre = svc_->snapshot();
      if (auto pit = pre->by_session.find(ctx.session_id); pit != pre->by_session.end()) {
        for (const auto& tr : pit->second.trees) {
          if (tr.id == tid) { exists = true; break; }
        }
      }
      if (!exists) return {"timeline_tree select: unknown tree id '" + tid + "'", true, std::nullopt};
      emitOrApply("select", {{"version", 1}, {"sessionId", ctx.session_id},
                             {"callId", call_id}, {"treeId", tid}});
    }
    const auto snap = svc_->snapshot();
    nlohmann::json trees_j = nlohmann::json::array();
    std::string active_id;
    if (auto it = snap->by_session.find(ctx.session_id); it != snap->by_session.end()) {
      active_id = it->second.active_tree_id;
      for (const auto& tr : it->second.trees) trees_j.push_back({{"id", tr.id}, {"title", tr.title}});
    }
    return {nlohmann::json{{"activeTree", active_id}, {"trees", std::move(trees_j)}}.dump(), false, std::nullopt};
  }

  template <typename EmitFn>
  agent::ToolResult executeTasks(const nlohmann::json& args,
                                 const agent::ToolExecutionContext& ctx,
                                 const std::string& call_id,
                                 EmitFn&& emitOrApply) {
    if (!args.contains("tasks") || !args["tasks"].is_array() || args["tasks"].empty()) {
      return {"timeline_tasks requires a non-empty tasks array", true, std::nullopt};
    }
    // 在目标树副本上应用局部 patch 并产出完整 Tree 快照，落盘为 plugin:timeline/tree
    const int64_t at_ms = nowEpochMs();
    const bool explicit_tree = args.is_object() && args.contains("tree") && !args["tree"].is_null();
    const std::string req_tid_raw = explicit_tree ? trimAscii(llm::jsonStrOr(args, "tree")) : std::string{};
    TimelineTreeView working_tree;
    bool found_tree = false;
    {
      const auto pre = svc_->snapshot();
      if (auto pit = pre->by_session.find(ctx.session_id); pit != pre->by_session.end()) {
        if (explicit_tree) {
          if (const auto* matched = findTargetTree(&pit->second, true, req_tid_raw)) {
            working_tree = *matched;
            found_tree = true;
          }
        } else {
          if (const auto* matched = findTargetTree(&pit->second, false, {})) {
            working_tree = *matched;
            found_tree = true;
          } else if (!pit->second.trees.empty()) {
            working_tree = pit->second.trees.back();
            found_tree = true;
          }
        }
      }
    }
    if (explicit_tree && !found_tree) {
      return {"Unknown task tree: " + req_tid_raw, true, std::nullopt};
    }
    if (!found_tree) {
      working_tree.id = "tree-main";
      working_tree.title = "Main Plan";
      working_tree.created_ms = at_ms;
      working_tree.updated_ms = at_ms;
    }
    // 预先统计有效 patch 数量，拒绝全空或无有效 id 的噪声更新
    size_t valid_patch_count = 0;
    for (const auto& pj : args["tasks"]) {
      if (pj.is_object() && !trimAscii(llm::jsonStrOr(pj, "id")).empty()) ++valid_patch_count;
    }
    if (valid_patch_count == 0) {
      return {"timeline_tasks requires at least one task object with a non-empty id", true, std::nullopt};
    }

    const double before_overall = working_tree.overall_progress;
    const int64_t prev_update_ms = working_tree.last_task_update_ms;
    std::unordered_map<std::string, double> before_task_prog;
    for (const auto& t : working_tree.tasks) before_task_prog[t.id] = t.progress;

    applyTaskPatchesToTree(working_tree, args["tasks"], at_ms);

    const int pct = working_tree.overall_percent;
    const double after_overall = working_tree.overall_progress;
    const std::string active_id = utf::capUtf8Prefix(trimAscii(working_tree.id), 80);
    const std::string raw_tree_title = trimAscii(working_tree.title);
    const std::string tree_title = raw_tree_title.empty() ? "Task Plan" : utf::capUtf8Prefix(raw_tree_title, 120);

    nlohmann::json receipt_tasks = nlohmann::json::array();
    std::unordered_map<std::string, const TimelineTaskNode*> cur_map;
    for (const auto& t : working_tree.tasks) cur_map[t.id] = &t;

    // 计算所有被更新任务的共同父节点标题作为 receipt.branch
    std::optional<std::string> common_parent_id;
    bool common_parent_valid = true;
    for (const auto& pj : args["tasks"]) {
      if (!pj.is_object()) continue;
      const std::string id = trimAscii(llm::jsonStrOr(pj, "id"));
      if (id.empty()) continue;
      if (auto cit = cur_map.find(id); cit != cur_map.end()) {
        const auto* tn = cit->second;
        const std::string p_id = trimAscii(tn->parent);
        if (!common_parent_id.has_value()) common_parent_id = p_id;
        else if (*common_parent_id != p_id) common_parent_valid = false;

        if (receipt_tasks.size() < 6) {
          const std::string clean_tid = utf::capUtf8Prefix(trimAscii(tn->id), 80);
          if (!clean_tid.empty()) {
            const std::string clean_ttitle = trimAscii(tn->title);
            const double bp = before_task_prog.contains(id) ? before_task_prog[id] : 0.0;
            receipt_tasks.push_back({
                {"id", clean_tid},
                {"title", clean_ttitle.empty() ? clean_tid : utf::capUtf8Prefix(clean_ttitle, 120)},
                {"note", utf::capUtf8Prefix(tn->note, 400)},
                {"status", normalizeStatus(tn->status)},
                {"before", std::clamp(bp, 0.0, 1.0)},
                {"after", std::clamp(tn->progress, 0.0, 1.0)},
            });
          }
        }
      }
    }
    if (receipt_tasks.empty()) {
      return {"timeline_tasks did not match any valid task id", true, std::nullopt};
    }

    nlohmann::json branch_val = nullptr;
    if (common_parent_valid && common_parent_id.has_value() && !common_parent_id->empty()) {
      if (auto pit = cur_map.find(*common_parent_id); pit != cur_map.end()) {
        const std::string pt = trimAscii(pit->second->title);
        if (!pt.empty()) branch_val = utf::capUtf8Prefix(pt, 120);
      }
    }
    const size_t safe_total =
        std::clamp<size_t>(std::max<size_t>(valid_patch_count, std::max<size_t>(1, receipt_tasks.size())), 1, 1000);
    nlohmann::json receipt = {
        {"version", 1},
        {"tree", active_id.empty() ? "tree-main" : active_id},
        {"title", tree_title},
        {"branch", std::move(branch_val)},
        {"at", at_ms},
        {"previousAt", prev_update_ms > 0 ? nlohmann::json(prev_update_ms) : nlohmann::json(nullptr)},
        {"before", std::clamp(before_overall, 0.0, 1.0)},
        {"after", std::clamp(after_overall, 0.0, 1.0)},
        {"total", safe_total},
        {"tasks", receipt_tasks},
    };
    nlohmann::json tree_record = {
        {"version", 1},
        {"sessionId", ctx.session_id},
        {"callId", call_id},
        {"tree", serializeTreeJson(working_tree)},
        {"receipt", receipt},
    };
    emitOrApply("tree", tree_record);

    return {nlohmann::json{{"tree", active_id}, {"overallPercent", pct}, {"updated", valid_patch_count}}.dump(),
            false, nlohmann::json{{"cardType", "timeline"}, {"timeline", std::move(receipt)}, {"tasks", args["tasks"]}}};
  }

  agent::ToolResult executePull(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
    const auto snap = svc_->snapshot();
    const int limit = std::clamp(llm::jsonIntOr(args, "limit", 12), 1, 100);
    const bool explicit_tree = args.is_object() && args.contains("tree") && !args["tree"].is_null();
    const std::string req_tid = explicit_tree ? trimAscii(llm::jsonStrOr(args, "tree")) : std::string{};
    const auto it = snap->by_session.find(ctx.session_id);
    const SessionTimelineView* view = (it != snap->by_session.end()) ? &it->second : nullptr;
    const TimelineTreeView* tree = findTargetTree(view, explicit_tree, req_tid);
    if (explicit_tree && !tree) {
      return {"Unknown task tree: " + req_tid, true, std::nullopt};
    }
    if (!tree) {
      return {nlohmann::json{
                  {"tree", nullptr},
                  {"next", "plan"},
                  {"counts", {{"active", 0}, {"pending", 0}, {"blocked", 0}, {"paused", 0}, {"done", 0}}},
                  {"tasks", nlohmann::json::array()},
                  {"total", 0},
                  {"hasMore", false}}
                  .dump(),
              false, std::nullopt};
    }

    int active_c = 0, pending_c = 0, blocked_c = 0, paused_c = 0, done_c = 0, leaf_c = 0;
    std::vector<const TimelineTaskNode*> work, blocked;
    for (const auto& t : tree->tasks) {
      if (t.is_group || t.status == "retired") continue;
      ++leaf_c;
      if (t.status == "done") ++done_c;
      else if (t.status == "paused") ++paused_c;
      else if (t.status == "blocked") {
        ++blocked_c;
        blocked.push_back(&t);
      } else {
        if (t.status == "active") ++active_c;
        else ++pending_c;
        work.push_back(&t);
      }
    }
    // 拉取下一任务：优先按继承优先级 P0..P3 排序，同优先级 active 优先于 pending
    auto& candidates = work.empty() ? blocked : work;
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const TimelineTaskNode* a, const TimelineTaskNode* b) {
                       const int pa = priorityRank(a->effective_priority);
                       const int pb = priorityRank(b->effective_priority);
                       if (pa != pb) return pa < pb;
                       return (a->status == "active") && (b->status != "active");
                     });

    nlohmann::json tasks_j = nlohmann::json::array();
    const size_t cap = std::min(candidates.size(), static_cast<size_t>(limit));
    for (size_t i = 0; i < cap; ++i) {
      const auto* t = candidates[i];
      tasks_j.push_back({
          {"id", t->id},
          {"parent", t->parent.empty() ? nlohmann::json(nullptr) : nlohmann::json(t->parent)},
          {"title", t->title},
          {"status", t->status},
          {"done", nlohmann::json::array({t->done_units, t->total_units})},
          {"note", t->note},
          {"priority", t->effective_priority.empty() ? nlohmann::json(nullptr) : nlohmann::json(t->effective_priority)},
      });
    }
    const std::string next_st = !work.empty()
                                    ? "work"
                                    : (!blocked.empty() ? "recheck-blocked"
                                                        : (paused_c > 0 ? "paused" : (leaf_c > 0 ? "done" : "plan")));
    nlohmann::json payload = {
        {"tree", serializeTreeSummary(*tree)},
        {"next", next_st},
        {"counts", {{"active", active_c}, {"pending", pending_c}, {"blocked", blocked_c}, {"paused", paused_c}, {"done", done_c}}},
        {"tasks", std::move(tasks_j)},
        {"total", candidates.size()},
        {"hasMore", candidates.size() > static_cast<size_t>(limit)},
    };
    if (view && !view->error.empty()) payload["error"] = view->error;
    return {payload.dump(), false, std::nullopt};
  }

  agent::ToolResult executeRead(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) {
    const auto snap = svc_->snapshot();
    const auto it = snap->by_session.find(ctx.session_id);
    const SessionTimelineView* view = (it != snap->by_session.end()) ? &it->second : nullptr;

    const bool has_tree = args.is_object() && args.contains("tree") && !args["tree"].is_null();
    const bool has_task = args.is_object() && args.contains("task") && !args["task"].is_null();
    const bool has_report = args.is_object() && args.contains("report") && !args["report"].is_null();
    const bool has_annotation = args.is_object() && args.contains("annotation") && !args["annotation"].is_null();
    const bool has_status = args.is_object() && args.contains("status") && !args["status"].is_null();
    const bool has_limit = args.is_object() && args.contains("limit") && !args["limit"].is_null();

    // 1) 单条批注或单份报告直查模式（不可与其他过滤参数混用）
    if (has_annotation || has_report) {
      if (has_tree || has_task || has_status || has_limit || (has_annotation && has_report)) {
        return {"Read one report or annotation without other filters", true, std::nullopt};
      }
      if (has_annotation) {
        const std::string want_ann = trimAscii(llm::jsonStrOr(args, "annotation"));
        const TimelineAnnotationEntry* found_ann = nullptr;
        if (view) {
          for (const auto& a : view->annotations) {
            if (a.id == want_ann) { found_ann = &a; break; }
          }
        }
        if (!found_ann) return {"Unknown user annotation: " + want_ann, true, std::nullopt};
        nlohmann::json context = nullptr;
        if (found_ann->target_kind == "report") {
          for (const auto& r : view->reports) {
            if (r.id == found_ann->target_id) { context = serializeReportForRead(r); break; }
          }
        } else if (const auto* target_tree = findTargetTree(view, true, found_ann->tree_id)) {
          if (found_ann->target_kind == "tree") {
            context = serializeReadableTree(*target_tree);
          } else {
            for (const auto& t : target_tree->tasks) {
              if (t.id == found_ann->target_id) { context = serializeTaskForRead(t); break; }
            }
          }
        }
        return {nlohmann::json{{"annotation", serializeAnnotationForRead(*found_ann)}, {"context", std::move(context)}}.dump(),
                false, std::nullopt};
      }
      const std::string want_rep = trimAscii(llm::jsonStrOr(args, "report"));
      const TimelineReportEntry* found_rep = nullptr;
      if (view) {
        for (const auto& r : view->reports) {
          if (r.id == want_rep) { found_rep = &r; break; }
        }
      }
      if (!found_rep) return {"Unknown Timeline report: " + want_rep, true, std::nullopt};
      nlohmann::json anns_j = nlohmann::json::array();
      for (const auto& a : view->annotations) {
        if (a.target_kind == "report" && a.target_id == found_rep->id) {
          anns_j.push_back(serializeAnnotationForRead(a));
        }
      }
      return {nlohmann::json{{"report", serializeReportForRead(*found_rep)}, {"annotations", std::move(anns_j)}}.dump(),
              false, std::nullopt};
    }

    // 2) 解析目标任务树（显式传入未知 tree 直接报错）
    const std::string req_tid = has_tree ? trimAscii(llm::jsonStrOr(args, "tree")) : std::string{};
    const TimelineTreeView* tree = findTargetTree(view, has_tree, req_tid);
    if (has_tree && !tree) {
      return {"Unknown task tree: " + req_tid, true, std::nullopt};
    }

    // 3) 按状态或条数筛选叶子任务列表
    if (has_status || has_limit) {
      if (has_task) return {"Use either task or a status query", true, std::nullopt};
      const std::string want_status = has_status ? trimAscii(llm::jsonStrOr(args, "status")) : std::string{"unfinished"};
      const int limit = std::clamp(llm::jsonIntOr(args, "limit", 12), 1, 50);
      std::vector<const TimelineTaskNode*> matched;
      if (tree) {
        for (const auto& t : tree->tasks) {
          if (t.is_group) continue;
          const bool ok = (want_status == "unfinished")
                              ? (t.status != "done" && t.status != "retired")
                              : (t.status == want_status);
          if (ok) matched.push_back(&t);
        }
      }
      std::stable_sort(matched.begin(), matched.end(), [](const TimelineTaskNode* a, const TimelineTaskNode* b) {
        return priorityRank(a->effective_priority) < priorityRank(b->effective_priority);
      });
      nlohmann::json tasks_j = nlohmann::json::array();
      const size_t cap = std::min(matched.size(), static_cast<size_t>(limit));
      for (size_t i = 0; i < cap; ++i) {
        const auto* t = matched[i];
        int open_anns = 0;
        if (view && tree) {
          for (const auto& a : view->annotations) {
            if (a.reply.empty() && a.target_kind == "task" && a.tree_id == tree->id && a.target_id == t->id) {
              ++open_anns;
            }
          }
        }
        tasks_j.push_back({
            {"id", t->id},
            {"parent", t->parent.empty() ? nlohmann::json(nullptr) : nlohmann::json(t->parent)},
            {"title", t->title},
            {"status", t->status},
            {"done", nlohmann::json::array({t->done_units, t->total_units})},
            {"note", t->note},
            {"priority", t->priority.empty() ? nlohmann::json(nullptr) : nlohmann::json(t->priority)},
            {"effectivePriority", t->effective_priority.empty() ? nlohmann::json(nullptr) : nlohmann::json(t->effective_priority)},
            {"openAnnotations", open_anns},
        });
      }
      return {nlohmann::json{
                  {"tree", tree ? serializeTreeSummary(*tree) : nlohmann::json(nullptr)},
                  {"tasks", std::move(tasks_j)},
                  {"total", matched.size()},
                  {"hasMore", matched.size() > static_cast<size_t>(limit)}}
                  .dump(),
              false, std::nullopt};
    }

    // 4) 默认全量视图或单任务详情，含任务树列表、近期 3 份报告与对应讨论批注
    const std::string want_task = has_task ? trimAscii(llm::jsonStrOr(args, "task")) : std::string{};
    const TimelineTaskNode* found_task = nullptr;
    if (has_task) {
      if (tree) {
        for (const auto& t : tree->tasks) {
          if (t.id == want_task) { found_task = &t; break; }
        }
      }
      if (!found_task) return {"Unknown task: " + want_task, true, std::nullopt};
    }

    nlohmann::json trees_j = nlohmann::json::array();
    nlohmann::json recent_reps = nlohmann::json::array();
    nlohmann::json anns_j = nlohmann::json::array();
    size_t total_reps = 0;
    if (view) {
      for (const auto& tr : view->trees) trees_j.push_back({{"id", tr.id}, {"title", tr.title}});
      total_reps = view->reports.size();
      for (size_t i = total_reps > 3 ? (total_reps - 3) : 0; i < total_reps; ++i) {
        recent_reps.push_back(serializeReportForRead(view->reports[i]));
      }
      if (tree) {
        for (const auto& a : view->annotations) {
          if (a.target_kind == "report" || a.tree_id != tree->id) continue;
          if (has_task && (a.target_kind != "task" || a.target_id != want_task)) continue;
          anns_j.push_back(serializeAnnotationForRead(a));
        }
      }
    }

    nlohmann::json out = {
        {"tree", !tree ? nlohmann::json(nullptr) : (found_task ? serializeTreeSummary(*tree) : serializeReadableTree(*tree))},
        {"trees", std::move(trees_j)},
        {"reports", {{"total", total_reps}, {"recent", std::move(recent_reps)}}},
        {"annotations", std::move(anns_j)},
        {"error", (view && !view->error.empty()) ? nlohmann::json(view->error) : nlohmann::json(nullptr)},
    };
    if (found_task) out["task"] = serializeTaskForRead(*found_task);
    return {out.dump(), false, std::nullopt};
  }

  template <typename EmitFn>
  agent::ToolResult executeReply(const nlohmann::json& args,
                                 const agent::ToolExecutionContext& ctx,
                                 EmitFn&& emitOrApply) {
    const std::string aid = trimAscii(llm::jsonStrOr(args, "id"));
    const std::string txt = utf::capUtf8Prefix(trimAscii(llm::jsonStrOr(args, "text")), 4000);
    if (!isValidAnnotationId(aid) || txt.empty()) {
      return {"timeline_reply requires a valid annotation id and non-empty text", true, std::nullopt};
    }
    emitOrApply("reply", {{"version", 1}, {"sessionId", ctx.session_id},
                          {"id", aid}, {"text", txt}, {"createdAt", nowEpochMs()}});
    return {nlohmann::json{{"annotation", aid}, {"resolved", true}}.dump(), false, std::nullopt};
  }

  std::shared_ptr<TimelineToolService> svc_;
  Op op_;
};

}  // namespace

void registerTimelineTools(PluginContext& ctx, const std::shared_ptr<TimelineToolService>& svc) {
  for (auto op : {TimelineTool::Op::Tree, TimelineTool::Op::Tasks, TimelineTool::Op::Pull,
                  TimelineTool::Op::Read, TimelineTool::Op::Reply}) {
    ctx.registerTool(std::make_shared<TimelineTool>(svc, op));
  }
}

void registerTimelineSlashCommand(PluginContext& ctx, const std::shared_ptr<TimelineToolService>& svc) {
  agent::SlashCommandSpec cmd{"timeline", {}, "查看时间线进度或从 @file.json 导入检查点",
                              "Open Timeline or import a task-tree checkpoint",
                              "/timeline [@plan.timeline.json] [--continue] [--copy]"};
  ctx.registerSlashCommand(std::move(cmd), [svc](const agent::SlashCommandInvocation& inv) -> Result<agent::SlashCommandOutcome> {
    using Kind = agent::SlashCommandOutcome::Kind;
    const std::string raw = trimAscii(inv.raw_args);
    if (raw.empty()) {
      const auto snap = svc->snapshot();
      auto it = snap->by_session.find(inv.session.session_id);
      if (it == snap->by_session.end() || it->second.tasks.empty()) {
        return agent::SlashCommandOutcome{Kind::HandledLocally, "当前会话暂无时间线记录。用法: /timeline @plan.timeline.json [--continue] [--copy]"};
      }
      return agent::SlashCommandOutcome{Kind::HandledLocally,
                                        "时间线总进度: " + std::to_string(it->second.overall_percent) + "% (" +
                                            std::to_string(it->second.tasks.size()) + " 项任务, " + std::to_string(it->second.reports.size()) + " 份阶段报告)"};
    }
    if (!raw.starts_with('@')) return Error::make(ErrorDomain::Internal, "TIMELINE_USAGE", "用法: /timeline @plan.timeline.json [--continue] [--copy]");
    std::string path_tok;
    size_t rest_off = 0;
    if (raw.size() >= 3 && raw[1] == '"') {
      const size_t qend = raw.find('"', 2);
      if (qend == std::string::npos) return Error::make(ErrorDomain::Internal, "TIMELINE_USAGE", "未闭合的引号路径");
      path_tok = raw.substr(2, qend - 2);
      rest_off = qend + 1;
    } else {
      const size_t sp = raw.find_first_of(" \t", 1);
      path_tok = (sp == std::string::npos) ? raw.substr(1) : raw.substr(1, sp - 1);
      rest_off = (sp == std::string::npos) ? raw.size() : sp;
    }
    bool want_continue = false, want_copy = false;
    for (std::istringstream iss(raw.substr(rest_off));;) {
      std::string flag;
      if (!(iss >> flag)) break;
      if (flag == "--continue") want_continue = true;
      else if (flag == "--copy") want_copy = true;
      else return Error::make(ErrorDomain::Internal, "TIMELINE_USAGE", "未知参数: " + flag);
    }
    // 运行态门禁：禁止在会话仍有活跃轮次执行时导入检查点，避免并发覆盖状态
    if (svc->isSessionRunning(inv.session.session_id)) {
      return Error::make(ErrorDomain::Internal, "TIMELINE_SESSION_RUNNING",
                         "当前会话正在运行中，请等待当前轮次结束或停止后再导入时间线检查点。");
    }

    std::filesystem::path fp(utf::utf8ToWide(path_tok));
    if (fp.is_relative() && !inv.session.workspace_uri.empty() && !inv.session.workspace_uri.starts_with("ssh://")) {
      fp = std::filesystem::path(utf::utf8ToWide(inv.session.workspace_uri)) / fp;
    }
    constexpr uint64_t kMaxCheckpointFileBytes = 256u * 1024u;
    const auto native_fp = compat::toNativeLongPath(fp);
    std::error_code ec;
    const uint64_t fsz = std::filesystem::file_size(native_fp, ec);
    if (!ec && fsz > kMaxCheckpointFileBytes) {
      return Error::make(ErrorDomain::Format, "TIMELINE_FILE_TOO_LARGE",
                         "检查点文件体积超过 256 KiB 上限: " + path_tok);
    }
    std::ifstream in(native_fp, std::ios::binary);
    if (!in.is_open()) return Error::make(ErrorDomain::Io, "TIMELINE_OPEN_FAILED", "无法读取检查点文件: " + path_tok);
    std::string content(kMaxCheckpointFileBytes + 1, '\0');
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
    const auto nread = static_cast<size_t>(in.gcount());
    if (nread > kMaxCheckpointFileBytes) {
      return Error::make(ErrorDomain::Format, "TIMELINE_FILE_TOO_LARGE",
                         "检查点文件体积超过 256 KiB 上限: " + path_tok);
    }
    content.resize(nread);
    auto imp = svc->importTreeJson(inv.session.session_id, content, want_copy, want_continue);
    if (!imp.error.empty()) return Error::make(ErrorDomain::Format, "TIMELINE_IMPORT_FAILED", imp.error);
    if (want_continue && !imp.continuation_prompt.empty()) {
      return agent::SlashCommandOutcome{Kind::SubmitPrompt, std::move(imp.continuation_prompt)};
    }
    return agent::SlashCommandOutcome{Kind::HandledLocally, "已导入时间线任务树 [" + imp.tree_id + "]"};
  });
}

}  // namespace dsh::plugin::timeline_detail
