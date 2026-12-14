#include "plugin/builtins/timeline_store.h"

#include "base/crypto.h"
#include "base/utf.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace dsh::plugin {
namespace {

constexpr size_t kCheckpointMaxBytes = 2u * 1024u * 1024u;

// 解析检查点 JSON 的树对象与任务数组，校验体积、结构与上限
bool parseCheckpointObject(std::string_view json_content,
                           nlohmann::json& out_root,
                           const nlohmann::json*& out_tree,
                           std::string& out_err) {
  if (json_content.size() > kCheckpointMaxBytes) {
    out_err = "Timeline checkpoint exceeds 2 MiB";
    return false;
  }
  out_root = nlohmann::json::parse(json_content, nullptr, false);
  if (out_root.is_discarded() || !out_root.is_object()) {
    out_err = "Invalid JSON checkpoint";
    return false;
  }
  if (out_root.contains("tree") && out_root["tree"].is_object()) {
    out_tree = &out_root["tree"];
  } else if (out_root.contains("trees") && out_root["trees"].is_array() && !out_root["trees"].empty()) {
    out_tree = &out_root["trees"].front();
  } else {
    out_tree = &out_root;
  }
  if (!out_tree->is_object() || !out_tree->contains("tasks") || !(*out_tree)["tasks"].is_array()) {
    out_err = "Missing tasks array in checkpoint";
    return false;
  }
  if ((*out_tree)["tasks"].size() > 1000) {
    out_err = "At most 1000 tasks per tree";
    return false;
  }
  return true;
}

}  // namespace

TimelineCheckpointPreview previewTimelineCheckpointJson(std::string_view json_content) {
  TimelineCheckpointPreview out;
  nlohmann::json root;
  const nlohmann::json* src_tree = nullptr;
  if (!parseCheckpointObject(json_content, root, src_tree, out.error)) return out;

  TimelineTreeView tmp;
  tmp.title = timeline_detail::trimAscii(src_tree->value("title", std::string{}));
  if (tmp.title.empty()) tmp.title = "Imported Plan";
  for (const auto& tj : (*src_tree)["tasks"]) {
    if (!tj.is_object() || tj.value("id", std::string{}).empty()) continue;
    tmp.tasks.push_back(timeline_detail::parseTaskJson(tj, 0));
  }
  timeline_detail::recomputeTreeMetrics(tmp);

  int non_retired = 0;
  for (const auto& t : tmp.tasks) {
    if (t.status != "retired") ++non_retired;
  }
  out.ok = true;
  out.title = std::move(tmp.title);
  out.task_count = non_retired;
  out.progress = tmp.overall_progress;
  return out;
}

namespace timeline_detail {

PreparedCheckpointImport prepareCheckpointImport(std::string_view session_id,
                                                 std::string_view json_content,
                                                 bool copy_as_new,
                                                 int64_t now_ts) {
  PreparedCheckpointImport out;
  nlohmann::json cj;
  const nlohmann::json* src_ptr = nullptr;
  if (!parseCheckpointObject(json_content, cj, src_ptr, out.error)) return out;
  const nlohmann::json& src_tree = *src_ptr;

  const std::string title = trimAscii(src_tree.value("title", std::string{"Imported Plan"}));
  const std::string desc = src_tree.value("description", std::string{});
  const int64_t elapsed_ms = std::max<int64_t>(0, src_tree.value("elapsedMs", int64_t{0}));

  // 基于规范化检查点内容计算确定性树 ID（重复导入幂等复用，勾选副本时分配新 ID）
  const nlohmann::json canon = {{"title", title}, {"description", desc}, {"tasks", src_tree["tasks"]}};
  const std::string digest = crypto::sha256Hex(canon.dump());
  out.tree_id = copy_as_new
                    ? ("tree-" + crypto::sha256Hex(crypto::randomUuidV4()).substr(0, 12))
                    : ("tree-" + digest.substr(0, 12));
  out.title = title.empty() ? "Imported Plan" : title;

  // 导入时将原本 active 的叶任务重置为 paused，等待显式续作（对齐原版 checkpoint.ts restore）
  std::unordered_set<std::string> parent_ids;
  for (const auto& tj : src_tree["tasks"]) {
    if (tj.is_object() && normalizeStatus(tj.value("status", std::string{"pending"})) != "retired" &&
        tj.contains("parent") && tj["parent"].is_string() && !tj["parent"].get<std::string>().empty()) {
      parent_ids.insert(tj["parent"].get<std::string>());
    }
  }
  nlohmann::json normalized_tasks = nlohmann::json::array();
  for (const auto& tj : src_tree["tasks"]) {
    if (!tj.is_object() || tj.value("id", std::string{}).empty()) continue;
    nlohmann::json copy_t = tj;
    const std::string id = copy_t["id"].get<std::string>();
    const std::string st = normalizeStatus(copy_t.value("status", std::string{"pending"}));
    if (!parent_ids.contains(id) && st == "active") {
      out.resume_task_ids.push_back(id);
      copy_t["status"] = "paused";
      if (trimAscii(copy_t.value("note", std::string{})).empty()) {
        copy_t["note"] = "Imported checkpoint; awaiting continuation.";
      }
    }
    normalized_tasks.push_back(std::move(copy_t));
  }

  std::unordered_set<std::string> valid_task_ids;
  for (const auto& nt : normalized_tasks) {
    if (nt.is_object() && nt.contains("id") && nt["id"].is_string()) {
      valid_task_ids.insert(nt["id"].get<std::string>());
    }
  }

  nlohmann::json imp_anns = nlohmann::json::array();
  const nlohmann::json* raw_anns = nullptr;
  if (cj.contains("discussions") && cj["discussions"].is_array()) raw_anns = &cj["discussions"];
  else if (cj.contains("annotations") && cj["annotations"].is_array()) raw_anns = &cj["annotations"];
  if (raw_anns) {
    for (const auto& aj : *raw_anns) {
      // 对齐原版 importRecordSchema：单次导入批注总数上限 512，且 task 目标必须在 imported_tree.tasks 中存在
      if (imp_anns.size() >= 512) break;
      if (!aj.is_object() || aj.contains("control")) continue;
      const std::string atxt = utf::capUtf8Prefix(trimAscii(aj.value("text", std::string{})), 4000);
      if (atxt.empty()) continue;
      std::string task_ref;
      if (aj.contains("task") && aj["task"].is_string()) {
        task_ref = utf::capUtf8Prefix(trimAscii(aj["task"].get<std::string>()), 80);
      } else if (aj.contains("target") && aj["target"].is_object() &&
                 aj["target"].value("kind", std::string{}) == "task" &&
                 aj["target"].contains("task") && aj["target"]["task"].is_string()) {
        task_ref = utf::capUtf8Prefix(trimAscii(aj["target"]["task"].get<std::string>()), 80);
      }
      const bool valid_task_ref = !task_ref.empty() && valid_task_ids.contains(task_ref);
      nlohmann::json tg = valid_task_ref
                              ? nlohmann::json{{"kind", "task"}, {"tree", out.tree_id}, {"task", task_ref}}
                              : nlohmann::json{{"kind", "tree"}, {"tree", out.tree_id}};
      nlohmann::json clean_reply = nullptr;
      if (aj.contains("reply") && aj["reply"].is_object()) {
        const std::string rtxt = utf::capUtf8Prefix(trimAscii(aj["reply"].value("text", std::string{})), 4000);
        if (!rtxt.empty()) {
          clean_reply = {
              {"text", rtxt},
              {"createdAt", std::max<int64_t>(0, aj["reply"].value("createdAt", now_ts))},
          };
        }
      }
      imp_anns.push_back({
          {"id", "note-" + crypto::sha256Hex(crypto::randomUuidV4()).substr(0, 16)},
          {"target", std::move(tg)},
          {"text", atxt},
          {"createdAt", std::max<int64_t>(0, aj.value("createdAt", now_ts))},
          {"reply", std::move(clean_reply)},
      });
    }
  }

  // 构建完整标准化 TimelineTreeView 并按原版 importRecordSchema 序列化为嵌套 tree + annotations
  TimelineTreeView imported_tree;
  imported_tree.id = out.tree_id;
  imported_tree.title = out.title;
  imported_tree.description = desc;
  imported_tree.created_ms = std::max<int64_t>(0, now_ts - elapsed_ms);
  imported_tree.updated_ms = now_ts;
  for (const auto& nt : normalized_tasks) {
    imported_tree.tasks.push_back(parseTaskJson(nt, now_ts));
  }
  recomputeTreeMetrics(imported_tree);

  out.import_payload = {
      {"version", 1},
      {"sessionId", std::string(session_id)},
      {"callId", "import-" + out.tree_id},
      {"tree", serializeTreeJson(imported_tree)},
      {"annotations", std::move(imp_anns)},
  };
  out.ok = true;
  return out;
}

std::string formatCheckpointExport(const SessionTimelineView& view,
                                   const TimelineTreeView& tree,
                                   int64_t now_ts) {
  int64_t last_upd = tree.created_ms;
  bool all_done = true;
  for (const auto& t : tree.tasks) {
    if (t.updated_ms > last_upd) last_upd = t.updated_ms;
    if (t.status != "done" && t.status != "retired") all_done = false;
  }
  const int64_t elapsed_ms = std::max<int64_t>(0, (all_done ? last_upd : now_ts) - tree.created_ms);

  nlohmann::json tasks_j = nlohmann::json::array();
  for (const auto& t : tree.tasks) {
    nlohmann::json tj = {{"id", t.id}, {"title", t.title}};
    if (!t.parent.empty()) tj["parent"] = t.parent;
    if (!t.description.empty()) tj["description"] = t.description;
    if (!t.is_group && t.status != "pending") tj["status"] = t.status;
    if (!t.is_group && !(std::abs(t.done_units) < 1e-6 && std::abs(t.total_units - 1.0) < 1e-6)) {
      tj["done"] = {t.done_units, t.total_units};
    }
    if (std::abs(t.weight - 1.0) > 1e-6) tj["weight"] = t.weight;
    if (!t.note.empty()) tj["note"] = t.note;
    if (!t.detail.empty()) tj["details"] = t.detail;
    if (!t.priority.empty()) tj["priority"] = t.priority;
    if (!t.history.empty()) tj["history"] = serializeTaskJson(t)["history"];
    tasks_j.push_back(std::move(tj));
  }

  nlohmann::json disc_j = nlohmann::json::array();
  for (const auto& a : view.annotations) {
    if (!a.control_action.empty() || a.target_kind == "report" || a.tree_id != tree.id) continue;
    nlohmann::json dj = {{"text", a.text}, {"createdAt", a.created_ms}};
    if (a.target_kind == "task") dj["task"] = a.target_id;
    if (!a.reply.empty()) dj["reply"] = {{"text", a.reply}, {"createdAt", a.replied_ms}};
    disc_j.push_back(std::move(dj));
  }

  nlohmann::json root = {
      {"format", "dsh-timeline-tree"},
      {"version", 1},
      {"title", tree.title},
      {"tasks", std::move(tasks_j)},
      {"metadata", {
          {"plugin", "@deepseek-ai/dsh-timeline"},
          {"exportedAt", now_ts},
          {"sourceSessionId", view.session_id},
          {"sourceTreeId", tree.id},
          {"treeCreatedAt", tree.created_ms},
          {"lastTaskUpdatedAt", last_upd},
      }},
  };
  if (!tree.description.empty()) root["description"] = tree.description;
  if (elapsed_ms > 0) root["elapsedMs"] = elapsed_ms;
  if (!disc_j.empty()) root["discussions"] = std::move(disc_j);
  std::string out = root.dump(2) + "\n";
  return out.size() <= kCheckpointMaxBytes ? out : std::string{};
}

}  // namespace timeline_detail
}  // namespace dsh::plugin
