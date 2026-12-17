#include "ui/model/ptc_projection.h"

#include "base/utf.h"
#include "compat/attachments.h"
#include "ui/model/session_projector.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <cwchar>

namespace dsh::ui {

std::wstring guessEditorLanguage(std::wstring_view path) {
  auto ends = [&](std::wstring_view ext) {
    return path.size() >= ext.size() && path.substr(path.size() - ext.size()) == ext;
  };
  if (ends(L".cpp") || ends(L".cc") || ends(L".h") || ends(L".hpp") || ends(L".c")) return L"cpp";
  if (ends(L".ts") || ends(L".tsx")) return L"ts";
  if (ends(L".js") || ends(L".jsx") || ends(L".mjs")) return L"js";
  if (ends(L".py")) return L"python";
  if (ends(L".go")) return L"go";
  if (ends(L".rs")) return L"rust";
  if (ends(L".json")) return L"json";
  if (ends(L".yaml") || ends(L".yml")) return L"yaml";
  if (ends(L".md") || ends(L".markdown")) return L"markdown";
  if (ends(L".cmake") || ends(L"CMakeLists.txt")) return L"cmake";
  if (ends(L".html") || ends(L".htm")) return L"html";
  if (ends(L".css")) return L"css";
  if (ends(L".sh") || ends(L".ps1")) return L"sh";
  return L"text";
}

void computeLineDiffCounts(std::string_view old_s, std::string_view new_s, int& added, int& removed) {
  auto splitLines = [](std::string_view s) {
    std::vector<std::string_view> lines;
    if (s.empty()) return lines;
    size_t pos = 0;
    while (pos < s.size()) {
      size_t nl = s.find('\n', pos);
      if (nl == std::string_view::npos) {
        lines.push_back(s.substr(pos));
        break;
      }
      std::string_view ln = s.substr(pos, nl - pos);
      if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1);
      lines.push_back(ln);
      pos = nl + 1;
    }
    return lines;
  };
  const auto a = splitLines(old_s);
  const auto b = splitLines(new_s);
  size_t pre = 0;
  while (pre < a.size() && pre < b.size() && a[pre] == b[pre]) ++pre;
  size_t suf = 0;
  while (suf < (a.size() - pre) && suf < (b.size() - pre) &&
         a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) {
    ++suf;
  }
  const size_t mid_a = a.size() - pre - suf;
  const size_t mid_b = b.size() - pre - suf;
  if (mid_a == 0 || mid_b == 0) {
    removed = static_cast<int>(mid_a);
    added = static_cast<int>(mid_b);
    return;
  }

  // 对中间变更区间做有界双行滚动 LCS，避免两处分散小修改把中间未改动行全部计入增删
  if (mid_a <= 2048 && mid_b <= 2048 && (mid_a * mid_b) <= 1'048'576) {
    std::vector<int> prev_row(mid_b + 1, 0);
    std::vector<int> cur_row(mid_b + 1, 0);
    for (size_t i = 0; i < mid_a; ++i) {
      const std::string_view la = a[pre + i];
      for (size_t j = 0; j < mid_b; ++j) {
        if (la == b[pre + j]) {
          cur_row[j + 1] = prev_row[j] + 1;
        } else {
          cur_row[j + 1] = std::max(prev_row[j + 1], cur_row[j]);
        }
      }
      std::swap(prev_row, cur_row);
    }
    const int common = prev_row[mid_b];
    removed = static_cast<int>(mid_a) - common;
    added = static_cast<int>(mid_b) - common;
    return;
  }

  removed = static_cast<int>(mid_a);
  added = static_cast<int>(mid_b);
}

std::wstring formatTimestampLabel(int64_t epoch_ms, bool english) {
  if (epoch_ms <= 0) return {};
  const std::time_t sec = static_cast<std::time_t>(epoch_ms / 1000);
  const std::time_t now_sec = std::time(nullptr);
  std::tm tm_val{};
  std::tm tm_now{};
#ifdef _WIN32
  localtime_s(&tm_val, &sec);
  localtime_s(&tm_now, &now_sec);
#else
  localtime_r(&sec, &tm_val);
  localtime_r(&now_sec, &tm_now);
#endif
  wchar_t buf[64]{};
  const bool same_year = (tm_val.tm_year == tm_now.tm_year);
  const bool same_day = same_year && (tm_val.tm_yday == tm_now.tm_yday);
  if (same_day) {
    std::swprintf(buf, 64, L"%02d:%02d", tm_val.tm_hour, tm_val.tm_min);
  } else if (same_year) {
    if (english) {
      std::swprintf(buf, 64, L"%d/%d %02d:%02d",
                    tm_val.tm_mon + 1, tm_val.tm_mday, tm_val.tm_hour, tm_val.tm_min);
    } else {
      std::swprintf(buf, 64, L"%d月%d日 %02d:%02d",
                    tm_val.tm_mon + 1, tm_val.tm_mday, tm_val.tm_hour, tm_val.tm_min);
    }
  } else {
    if (english) {
      std::swprintf(buf, 64, L"%d/%d/%d %02d:%02d",
                    tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                    tm_val.tm_hour, tm_val.tm_min);
    } else {
      std::swprintf(buf, 64, L"%d年%d月%d日 %02d:%02d",
                    tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                    tm_val.tm_hour, tm_val.tm_min);
    }
  }
  return buf;
}

namespace {

void summarizeSubCallArgs(const std::string& name,
                          const nlohmann::json& args,
                          std::string_view workspace_utf8,
                          std::string& out_summary,
                          std::string& out_rel_file) {
  out_summary.clear();
  out_rel_file.clear();
  if (!args.is_object()) return;

  for (const char* fk : {"file_path", "path"}) {
    if (args.contains(fk) && args[fk].is_string()) {
      const std::string raw = args[fk].get<std::string>();
      if (!raw.empty()) {
        out_rel_file = stripWorkspacePrefixUtf8(raw, workspace_utf8);
        if (name == "read" || name == "write" || name == "edit" || name == "read_image") {
          out_summary = out_rel_file;
          return;
        }
      }
    }
  }
  for (const char* k : {"action", "pattern", "command", "description", "url", "query", "selector", "title", "name", "prompt", "tree", "task"}) {
    if (args.contains(k) && args[k].is_string()) {
      const std::string v = collapsePreviewUtf8(args[k].get_ref<const std::string&>(), 64);
      if (!v.empty()) {
        out_summary = v;
        return;
      }
    }
  }
  if (!out_rel_file.empty()) out_summary = out_rel_file;
}

std::string jsonStrOrEmpty(const nlohmann::json& obj, const char* key) {
  if (!obj.is_object()) return {};
  if (auto it = obj.find(key); it != obj.end() && it->is_string()) return it->get<std::string>();
  return {};
}

double jsonDoubleOr(const nlohmann::json& obj, const char* key, double def) {
  if (!obj.is_object()) return def;
  if (auto it = obj.find(key); it != obj.end() && it->is_number()) return it->get<double>();
  return def;
}

bool jsonBoolOr(const nlohmann::json& obj, const char* key, bool def) {
  if (!obj.is_object()) return def;
  if (auto it = obj.find(key); it != obj.end() && it->is_boolean()) return it->get<bool>();
  return def;
}

std::string formatTimelineMetaSummary(const nlohmann::json& meta) {
  if (!meta.is_object() || !meta.contains("timeline") || !meta["timeline"].is_object()) return {};
  const auto& tl = meta["timeline"];
  const std::string title = jsonStrOrEmpty(tl, "title");
  const double before = std::clamp(jsonDoubleOr(tl, "before", 0.0), 0.0, 1.0);
  const double after = std::clamp(jsonDoubleOr(tl, "after", 0.0), 0.0, 1.0);
  auto fmtPct = [](double v) -> std::string {
    const double p = std::min(v * 100.0, v < 1.0 ? 99.99 : 100.0);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%.2f%%", p);
    return buf;
  };
  const std::string bs = fmtPct(before);
  const std::string as = fmtPct(after);
  const std::string delta = (bs == as) ? as : (bs + " → " + as);
  return title.empty() ? delta : (title + "  " + delta);
}

}  // namespace

bool PtcSubCallAggregator::feed(const compat::SessionEvent& ev,
                                std::string_view workspace_utf8,
                                bool english,
                                int cur_turn,
                                int cur_step,
                                TrajectoryProjector* traj,
                                std::vector<TodoItemView>& todos) {
  if (!ev.data.is_object()) return false;
  if (ev.type != "tool/ptc-dispatch-start" && ev.type != "tool/ptc-dispatch") return false;

  // 优先按非空 rootCallId 归属至顶层 run_code/cua_run_code，缺失或为空时回退 parentCallId
  std::string parent_id = jsonStrOrEmpty(ev.data, "rootCallId");
  if (parent_id.empty()) parent_id = jsonStrOrEmpty(ev.data, "parentCallId");
  const std::string sub_id = jsonStrOrEmpty(ev.data, "subCallId");
  const std::string name = jsonStrOrEmpty(ev.data, "name");
  const nlohmann::json args =
      ev.data.contains("arguments") ? ev.data["arguments"] : nlohmann::json::object();
  if (parent_id.empty() || sub_id.empty()) return true;

  if (ev.type == "tool/ptc-dispatch-start") {
    SubCallEntry e;
    e.sub_call_id = sub_id;
    e.name = name;
    summarizeSubCallArgs(name, args, workspace_utf8, e.summary, e.file_path);
    e.running = true;
    std::string raw_args;
    try {
      raw_args = args.is_string()
                     ? args.get<std::string>()
                     : args.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
    }
    e.args_utf8 = utf::capUtf8Prefix(raw_args, 4096);
    if (traj) {
      e.traj_idx = traj->appendSubToolCall(ev.seq, ev.time_ms, cur_turn, cur_step,
                                           sub_id, name, e.summary, raw_args);
    }

    auto& vec = by_parent_[parent_id];
    index_by_sub_id_[sub_id] = {parent_id, vec.size()};
    vec.push_back(std::move(e));
    return true;
  }

  const bool is_err = jsonBoolOr(ev.data, "isError", false);
  std::string out_full;
  std::string res_preview;
  if (ev.data.contains("content") && ev.data["content"].is_array()) {
    for (const auto& blk : ev.data["content"]) {
      if (!blk.is_object()) continue;
      if (blk.contains("text") && blk["text"].is_string()) {
        out_full = blk["text"].get<std::string>();
        res_preview = collapsePreviewUtf8(out_full, 48);
        break;
      }
    }
  }
  if (out_full.empty() && ev.data.contains("output") && ev.data["output"].is_string()) {
    out_full = ev.data["output"].get<std::string>();
    res_preview = collapsePreviewUtf8(out_full, 48);
  }

  std::optional<nlohmann::json> meta_opt;
  if (ev.data.contains("meta") && ev.data["meta"].is_object()) {
    meta_opt = ev.data["meta"];
  }
  std::string card_type;
  std::string img_att_id;
  if (meta_opt.has_value()) {
    if (auto it = meta_opt->find("cardType"); it != meta_opt->end() && it->is_string()) {
      card_type = it->get<std::string>();
    }
    if (auto it = meta_opt->find("attachmentId"); it != meta_opt->end() && it->is_string()) {
      img_att_id = it->get<std::string>();
    }
  }
  if (img_att_id.empty() && ev.data.contains("content") && ev.data["content"].is_array()) {
    for (const auto& blk : ev.data["content"]) {
      if (!blk.is_object() || !blk.contains("type") || !blk["type"].is_string() ||
          blk["type"].get<std::string>() != "image") {
        continue;
      }
      // 优先读取规范 attachment.attachmentId / attachment.sha256，兼容顶层 attachmentId（绝不误将 inline base64 当附件 ID）
      if (blk.contains("attachment") && blk["attachment"].is_object()) {
        const auto& att = blk["attachment"];
        if (att.contains("attachmentId") && att["attachmentId"].is_string()) {
          img_att_id = att["attachmentId"].get<std::string>();
        } else if (att.contains("sha256") && att["sha256"].is_string()) {
          img_att_id = att["sha256"].get<std::string>();
        }
      }
      if (img_att_id.empty() && blk.contains("attachmentId") && blk["attachmentId"].is_string()) {
        img_att_id = blk["attachmentId"].get<std::string>();
      }
      if (!img_att_id.empty()) break;
    }
  }
  if (!img_att_id.empty()) {
    img_att_id = compat::canonicalAttachmentId(img_att_id);
  }
  const std::string tl_sum = meta_opt.has_value() ? formatTimelineMetaSummary(*meta_opt) : std::string{};

  auto iit = index_by_sub_id_.find(sub_id);
  if (iit != index_by_sub_id_.end()) {
    auto& vec = by_parent_[iit->second.first];
    if (iit->second.second < vec.size()) {
      auto& entry = vec[iit->second.second];
      entry.running = false;
      entry.is_error = is_err;
      if (!out_full.empty()) entry.output_utf8 = utf::capUtf8Prefix(out_full, 6144);
      if (meta_opt.has_value() && meta_opt->is_object() && !meta_opt->empty()) {
        entry.tool_meta_json = meta_opt->dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      }
      if (!card_type.empty()) entry.card_type = card_type;
      if (!img_att_id.empty()) entry.image_attachment_id = img_att_id;
      if (!tl_sum.empty()) entry.summary = tl_sum;
      if (traj && entry.traj_idx != SIZE_MAX) {
        traj->settleSubToolCall(entry.traj_idx, ev.seq, ev.time_ms, is_err, out_full, res_preview);
      }
    }
  } else {
    SubCallEntry e;
    e.sub_call_id = sub_id;
    e.name = name;
    summarizeSubCallArgs(name, args, workspace_utf8, e.summary, e.file_path);
    if (!tl_sum.empty()) e.summary = tl_sum;
    if (meta_opt.has_value() && meta_opt->is_object() && !meta_opt->empty()) {
      e.tool_meta_json = meta_opt->dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }
    e.card_type = card_type;
    e.image_attachment_id = img_att_id;
    std::string raw_args;
    try {
      raw_args = args.is_string()
                     ? args.get<std::string>()
                     : args.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
    }
    e.args_utf8 = utf::capUtf8Prefix(raw_args, 4096);
    if (!out_full.empty()) e.output_utf8 = utf::capUtf8Prefix(out_full, 6144);
    e.running = false;
    e.is_error = is_err;
    if (traj) {
      e.traj_idx = traj->appendSubToolCall(ev.seq, ev.time_ms, cur_turn, cur_step,
                                           sub_id, name, e.summary, raw_args);
      traj->settleSubToolCall(e.traj_idx, ev.seq, ev.time_ms, is_err, out_full, res_preview);
    }
    auto& vec = by_parent_[parent_id];
    index_by_sub_id_[sub_id] = {parent_id, vec.size()};
    vec.push_back(std::move(e));
  }

  if (name == "todo_write" && ev.data.contains("meta") && ev.data["meta"].is_object()) {
    const auto& m = ev.data["meta"];
    if (m.contains("todos") && m["todos"].is_array()) {
      todos.clear();
      for (const auto& td : m["todos"]) {
        if (!td.is_object()) continue;
        std::string status = jsonStrOrEmpty(td, "status");
        if (status.empty()) status = "pending";
        todos.push_back({
            utf::utf8ToWide(jsonStrOrEmpty(td, "content")),
            utf::utf8ToWide(status),
        });
      }
      latest_ptc_todos_ = todos;
    }
  }
  (void)english;
  return true;
}

void PtcSubCallAggregator::settleParent(const std::string& root_call_id) {
  auto it = by_parent_.find(root_call_id);
  if (it == by_parent_.end()) return;
  for (auto& sc : it->second) {
    if (sc.running) {
      sc.running = false;
      sc.interrupted = true;
    }
  }
}

void PtcSubCallAggregator::settleAllRunning() {
  for (auto& [_, vec] : by_parent_) {
    for (auto& sc : vec) {
      if (sc.running) {
        sc.running = false;
        sc.interrupted = true;
      }
    }
  }
}

void PtcSubCallAggregator::eraseParent(const std::string& root_call_id) {
  auto it = by_parent_.find(root_call_id);
  if (it == by_parent_.end()) return;
  for (const auto& sc : it->second) {
    index_by_sub_id_.erase(sc.sub_call_id);
  }
  by_parent_.erase(it);
}

void PtcSubCallAggregator::clear() {
  by_parent_.clear();
  index_by_sub_id_.clear();
  latest_ptc_todos_.clear();
}

void PtcSubCallAggregator::attachToRunCodeItem(const std::string& call_id,
                                               const std::string& raw_args,
                                               bool english,
                                               ChatDisplayItem& item) const {
  nlohmann::json parsed = nlohmann::json::object();
  try {
    if (!raw_args.empty()) parsed = nlohmann::json::parse(raw_args);
  } catch (...) {
  }
  const std::string code = jsonStrOrEmpty(parsed, "code");
  const std::string desc = jsonStrOrEmpty(parsed, "description");

  item.title = english ? L"Run program" : L"执行程序";
  item.tool_variant = ToolVariant::Code;
  if (!code.empty()) {
    item.tool_args_utf8 = utf::capUtf8Prefix(code, 32768);
  }

  nlohmann::json meta = item.hasToolMeta() ? item.parseToolMeta() : nlohmann::json::object();
  meta["cardType"] = "ptc";
  meta["description"] = desc;
  item.tool_description = utf::utf8ToWide(desc);

  size_t total_sub = 0;
  size_t running_sub = 0;
  size_t err_sub = 0;
  item.sub_calls.clear();
  if (auto pit = by_parent_.find(call_id); pit != by_parent_.end()) {
    total_sub = pit->second.size();
    item.sub_calls.reserve(std::min<size_t>(total_sub, 128));
    for (size_t i = 0; i < pit->second.size(); ++i) {
      const auto& sc = pit->second[i];
      if (sc.running) ++running_sub;
      if (sc.is_error) ++err_sub;
      if (item.sub_calls.size() < 128) {
        item.sub_calls.push_back({
            sc.sub_call_id,
            utf::utf8ToWide(sc.name),
            utf::utf8ToWide(sc.summary),
            utf::utf8ToWide(sc.file_path),
            ProcessActivityCounts::classifyToolVariant(sc.name),
            sc.args_utf8,
            sc.output_utf8,
            sc.running,
            sc.is_error,
            sc.interrupted,
            sc.tool_meta_json,
            sc.image_attachment_id,
            sc.card_type,
        });
      }
    }
  }
  if (total_sub == 0 && meta.contains("subCallCount") && meta["subCallCount"].is_number_integer()) {
    total_sub = static_cast<size_t>(std::max<int64_t>(0, meta["subCallCount"].get<int64_t>()));
  }
  meta["totalSubCalls"] = total_sub;
  meta["runningSubCalls"] = running_sub;
  meta["errorSubCalls"] = err_sub;

  std::wstring summary_w = utf::utf8ToWide(utf::truncateUtf8Safe(desc.empty() ? code : desc, 72, "…"));
  if (total_sub > 0) {
    summary_w += english ? (L"  (" + std::to_wstring(total_sub) + L" tool calls)")
                         : (L"  （" + std::to_wstring(total_sub) + L" 次工具调用）");
  }
  item.tool_summary = std::move(summary_w);
  item.setToolMeta(meta);
}

}  // namespace dsh::ui
