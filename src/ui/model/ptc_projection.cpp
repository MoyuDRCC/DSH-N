#include "ui/model/ptc_projection.h"

#include "base/utf.h"
#include "compat/attachments.h"
#include "ui/model/session_projector.h"
#include "ui/model/tool_card_projector.h"
#include "ui/model/tool_card_projector_internal.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <cwchar>
#include <filesystem>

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

std::wstring formatTimestampLabel(int64_t epoch_ms, bool english, const TrFn& tr) {
  (void)tr;  // 时间戳仅数字格式，非中英沿用英文日历顺序，不涉及英文文案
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

struct SubCallSummaryData {
  std::string summary;
  std::string file_path;
  std::wstring suffix;
  std::vector<ToolPatchFileLink> patch_files;
  bool file_link = false;
};

// 仅取第一个换行前的原文，不折叠空白，由渲染层按宽度省略。
std::string firstLineUtf8(std::string_view s) {
  const size_t nl = s.find('\n');
  return std::string(nl == std::string_view::npos ? s : s.substr(0, nl));
}

bool isAbsoluteUtf8Path(std::string_view raw) {
  // 记录的工作区路径可能来自 Windows 本地或 Linux/macOS 远端，不能依赖宿主平台的 path::is_absolute
  if (raw.empty()) return false;
  if (raw.front() == '/' || raw.front() == '\\') return true;
  return raw.size() >= 3 && std::isalpha(static_cast<unsigned char>(raw[0])) != 0 && raw[1] == ':' &&
         (raw[2] == '/' || raw[2] == '\\');
}

bool patchHasAbsolutePath(std::string_view patch) {
  size_t pos = 0;
  while (pos <= patch.size()) {
    const size_t nl = patch.find('\n', pos);
    std::string_view line = patch.substr(pos, nl == std::string_view::npos ? std::string_view::npos : nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    for (std::string_view prefix : {"*** Update File: ", "*** Add File: ", "*** Delete File: ", "*** Move to: "}) {
      if (line.starts_with(prefix) && isAbsoluteUtf8Path(line.substr(prefix.size()))) return true;
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  return false;
}

std::string pickFirstLineField(const nlohmann::json& args, std::initializer_list<const char*> keys) {
  if (!args.is_object()) return {};
  for (const char* key : keys) {
    auto it = args.find(key);
    if (it != args.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
      return firstLineUtf8(it->get_ref<const std::string&>());
    }
  }
  return {};
}

std::string patchSummaryText(const std::vector<ToolPatchFileLink>& links) {
  std::wstring joined;
  for (size_t i = 0; i < links.size(); ++i) {
    if (i > 0) joined += L", ";
    if (!links[i].moved_from.empty()) joined += links[i].moved_from + L" → ";
    joined += links[i].path;
  }
  return utf::wideToUtf8(joined);
}

void summarizeSubCallArgs(const std::string& name,
                          const nlohmann::json& args,
                          std::string_view workspace_utf8,
                          SubCallSummaryData& out) {
  out = SubCallSummaryData{};
  if (args.is_string()) {
    out.summary = firstLineUtf8(args.get_ref<const std::string&>());
    return;
  }
  if (!args.is_object()) return;

  auto bind_file = [&](bool with_summary) -> bool {
    for (const char* fk : {"file_path", "path"}) {
      auto it = args.find(fk);
      if (it == args.end() || !it->is_string()) continue;
      const std::string raw = it->get<std::string>();
      if (raw.empty()) continue;
      out.file_path = stripWorkspacePrefixUtf8(raw, workspace_utf8);
      out.file_link = isAbsoluteUtf8Path(raw);
      if (with_summary) out.summary = out.file_path;
      return true;
    }
    return false;
  };

  if (name == "apply_patch") {
    auto it = args.find("input");
    if (it != args.end() && it->is_string()) {
      const std::string& patch = it->get_ref<const std::string&>();
      parseApplyPatchFileLinks(patch, workspace_utf8, out.patch_files);
      out.summary = patchSummaryText(out.patch_files);
      out.file_link = patchHasAbsolutePath(patch);
      const bool single_plain = out.patch_files.size() == 1 && out.patch_files.front().moved_from.empty() &&
                                out.patch_files.front().op != 'D';
      if (single_plain) out.file_path = utf::wideToUtf8(out.patch_files.front().path);
    }
    return;
  }

  if (name == "read" || name == "read_file" || name == "view_file" || name == "read_image" ||
      name == "view_image") {
    if (bind_file(true)) return;
    out.summary = pickFirstLineField(args, {"url"});
    return;
  }
  if (name == "write" || name == "write_file" || name == "edit" || name == "edit_file") {
    bind_file(true);
    out.suffix = fileMutationSizeSuffix(args);
    return;
  }
  if (name == "bash" || name == "pwsh" || name == "powershell") {
    out.summary = pickFirstLineField(args, {"description", "command", "cmd"});
    return;
  }
  if (name == "grep" || name == "glob" || name == "list_dir" || name == "web_search" || name == "web_fetch" ||
      name == "fetch_url") {
    out.summary = pickFirstLineField(args, {"query", "pattern", "url", "path"});
    if (out.summary.empty()) bind_file(true);
    return;
  }
  if (name == "run_code" || name == "cua_run_code") {
    out.summary = pickFirstLineField(args, {"description"});
    if (out.summary.empty()) {
      auto it = args.find("code");
      if (it != args.end() && it->is_string()) out.summary = firstLineUtf8(it->get_ref<const std::string&>());
    }
    return;
  }
  // others 变体：按参数值顺序取首个非空字符串的首行
  for (auto it = args.begin(); it != args.end(); ++it) {
    if (it.value().is_string() && !it.value().get_ref<const std::string&>().empty()) {
      out.summary = firstLineUtf8(it.value().get_ref<const std::string&>());
      return;
    }
  }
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
    SubCallSummaryData sum;
    summarizeSubCallArgs(name, args, workspace_utf8, sum);
    e.summary = std::move(sum.summary);
    e.file_path = std::move(sum.file_path);
    e.summary_suffix = std::move(sum.suffix);
    e.patch_files = std::move(sum.patch_files);
    e.file_link = sum.file_link;
    e.running = true;
    std::string raw_args;
    try {
      raw_args = args.is_string()
                     ? args.get<std::string>()
                     : args.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
    }
    e.args_utf8 = std::move(raw_args);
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
  std::string image_extra;
  bool image_all_rendered = true;
  bool image_has_envelope = false;
  auto is_image_envelope = [](std::string_view text) {
    return text.starts_with("<path>") && text.find("</path>\n<type>image</type>\n<content>\n") != std::string_view::npos &&
           text.ends_with("\n</content>");
  };
  if (ev.data.contains("content") && ev.data["content"].is_array()) {
    for (const auto& blk : ev.data["content"]) {
      if (!blk.is_object() || !blk.contains("type") || !blk["type"].is_string()) {
        image_all_rendered = false;
        continue;
      }
      const std::string block_type = blk["type"].get<std::string>();
      if (block_type == "text" && blk.contains("text") && blk["text"].is_string()) {
        const std::string text = blk["text"].get<std::string>();
        if (out_full.empty()) {
          out_full = text;
          res_preview = collapsePreviewUtf8(out_full, 48);
        }
        if (is_image_envelope(text)) image_has_envelope = true;
        else {
          if (!image_extra.empty()) image_extra.push_back('\n');
          image_extra.append(text);
        }
      } else if (block_type != "image") {
        image_all_rendered = false;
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
  std::string image_meta_path;
  std::vector<ToolImageRef> image_refs;
  if (meta_opt.has_value()) {
    if (auto it = meta_opt->find("cardType"); it != meta_opt->end() && it->is_string()) {
      card_type = it->get<std::string>();
    }
    if (auto it = meta_opt->find("attachmentId"); it != meta_opt->end() && it->is_string()) {
      img_att_id = it->get<std::string>();
    }
    if (auto it = meta_opt->find("path"); it != meta_opt->end() && it->is_string()) {
      image_meta_path = it->get<std::string>();
    }
  }
  if (ev.data.contains("content") && ev.data["content"].is_array()) {
    for (const auto& blk : ev.data["content"]) {
      if (!blk.is_object() || !blk.contains("type") || !blk["type"].is_string() ||
          blk["type"].get<std::string>() != "image") {
        continue;
      }
      // 每个 image 块需带完整 attachment 对象；缺少附件或原尺寸对畸形时整卡回退
      const nlohmann::json* att = (blk.contains("attachment") && blk["attachment"].is_object())
                                      ? &blk["attachment"]
                                      : nullptr;
      std::string id;
      if (att) {
        if (att->contains("attachmentId") && (*att)["attachmentId"].is_string()) id = (*att)["attachmentId"].get<std::string>();
        else if (att->contains("sha256") && (*att)["sha256"].is_string()) id = (*att)["sha256"].get<std::string>();
      }
      ToolImageRef ref;
      ref.path = image_meta_path;
      if (att && !id.empty()) {
        if (img_att_id.empty()) img_att_id = id;
        ref.attachment_id = compat::canonicalAttachmentId(id);
        if (att->contains("mediaType") && (*att)["mediaType"].is_string()) ref.media_type = (*att)["mediaType"].get<std::string>();
        if (att->contains("bytes") && (*att)["bytes"].is_number_integer()) ref.bytes = (*att)["bytes"].get<int64_t>();
        if (att->contains("width") && (*att)["width"].is_number_integer()) ref.width = (*att)["width"].get<int>();
        if (att->contains("height") && (*att)["height"].is_number_integer()) ref.height = (*att)["height"].get<int>();
        if (att->contains("originalDimensions")) {
          const auto& original = (*att)["originalDimensions"];
          if (original.is_object() &&
              original.contains("width") && original["width"].is_number_integer() &&
              original.contains("height") && original["height"].is_number_integer() &&
              original["width"].get<int>() > 0 && original["height"].get<int>() > 0) {
            ref.original_width = original["width"].get<int>();
            ref.original_height = original["height"].get<int>();
          } else {
            ref.original_width = -1;
            ref.original_height = -1;
          }
        }
      }
      ref.extra_text = image_extra.empty() ? std::wstring{} : utf::utf8ToWide(image_extra);
      image_refs.push_back(std::move(ref));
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
      if (!out_full.empty()) entry.output_utf8 = out_full;
      if (meta_opt.has_value() && meta_opt->is_object() && !meta_opt->empty()) {
        entry.tool_meta_json = meta_opt->dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
      }
      if (!card_type.empty()) entry.card_type = card_type;
      if (!img_att_id.empty()) entry.image_attachment_id = img_att_id;
      if (!image_refs.empty()) {
        if (image_meta_path.empty()) {
          for (auto& ref : image_refs) ref.path = entry.file_path;
        }
        entry.tool_images = image_refs;
        entry.image_card_valid = image_all_rendered && image_has_envelope &&
                                (!image_meta_path.empty() || !entry.file_path.empty());
      }
      if (!tl_sum.empty()) entry.summary = tl_sum;
      if (traj && entry.traj_idx != SIZE_MAX) {
        traj->settleSubToolCall(entry.traj_idx, ev.seq, ev.time_ms, is_err, out_full, res_preview);
      }
    }
  } else {
    SubCallEntry e;
    e.sub_call_id = sub_id;
    e.name = name;
    SubCallSummaryData sum;
    summarizeSubCallArgs(name, args, workspace_utf8, sum);
    e.summary = std::move(sum.summary);
    e.file_path = std::move(sum.file_path);
    e.summary_suffix = std::move(sum.suffix);
    e.patch_files = std::move(sum.patch_files);
    e.file_link = sum.file_link;
    if (!tl_sum.empty()) e.summary = tl_sum;
    if (meta_opt.has_value() && meta_opt->is_object() && !meta_opt->empty()) {
      e.tool_meta_json = meta_opt->dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    }
    e.card_type = card_type;
    e.image_attachment_id = img_att_id;
    if (!image_refs.empty()) {
      if (image_meta_path.empty()) {
        for (auto& ref : image_refs) ref.path = e.file_path;
      }
      e.tool_images = image_refs;
      e.image_card_valid = image_all_rendered && image_has_envelope &&
                           (!image_meta_path.empty() || !e.file_path.empty());
    }
    std::string raw_args;
    try {
      raw_args = args.is_string()
                     ? args.get<std::string>()
                     : args.dump(2, ' ', false, nlohmann::json::error_handler_t::replace);
    } catch (...) {
    }
    e.args_utf8 = std::move(raw_args);
    if (!out_full.empty()) e.output_utf8 = out_full;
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
                                               ChatDisplayItem& item,
                                               const TrFn& tr) const {
  nlohmann::json parsed = nlohmann::json::object();
  try {
    if (!raw_args.empty()) parsed = nlohmann::json::parse(raw_args);
  } catch (...) {
  }
  const std::string code = jsonStrOrEmpty(parsed, "code");
  const std::string desc = jsonStrOrEmpty(parsed, "description");

  item.title = trText(tr, english, L"源代码", L"Source code");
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
    item.sub_calls.reserve(total_sub);
    for (const auto& sc : pit->second) {
      if (sc.running) ++running_sub;
      if (sc.is_error) ++err_sub;
      ToolVariant variant = ProcessActivityCounts::classifyToolVariant(sc.name);
      bool sub_background = false;
      if (variant == ToolVariant::Bash) {
        const nlohmann::json sub_meta = parseCompactJsonObject(sc.tool_meta_json);
        nlohmann::json args = nlohmann::json::object();
        bool args_valid = true;
        if (!sc.args_utf8.empty()) {
          args = nlohmann::json::parse(sc.args_utf8, nullptr, false);
          if (args.is_discarded()) {
            args = nlohmann::json::object();
            args_valid = false;
          }
        }
        // 后台事实来自 args.run_in_background 与结果 meta，供子调用界面显示后台状态
        sub_background = args_valid && args.is_object() && args.contains("run_in_background") &&
                         args["run_in_background"].is_boolean() && args["run_in_background"].get<bool>();
        sub_background = sub_background || metaBool(sub_meta.is_object() ? &sub_meta : nullptr, "background") ||
                         metaBool(sub_meta.is_object() ? &sub_meta : nullptr, "runInBackground");
        // PTC 事件的 arguments 是完整 JSON（未做 32KB 预览截断），解析失败即参数畸形而非截断
        const ShellCardInput card_input{sc.name, &args, true, !sc.running, sc.is_error, sub_background,
                                        sub_meta.is_object() ? &sub_meta : nullptr, sc.output_utf8};
        const ShellCardDecision decision = classifyShellCard(card_input);
        variant = decision.terminal ? ToolVariant::Bash : ToolVariant::Generic;
      }
      item.sub_calls.push_back({
          sc.sub_call_id,
          utf::utf8ToWide(sc.name),
          utf::utf8ToWide(sc.summary),
          utf::utf8ToWide(sc.file_path),
          variant,
          sc.args_utf8,
          sc.output_utf8,
          sc.running,
          sc.is_error,
          sc.interrupted,
          sc.tool_meta_json,
          sc.image_attachment_id,
          sc.tool_images,
          sc.image_card_valid,
          sc.card_type,
          sc.summary_suffix,
          sc.patch_files,
          sc.file_link,
          sub_background,
      });
    }
  }
  if (total_sub == 0 && meta.contains("subCallCount") && meta["subCallCount"].is_number_integer()) {
    total_sub = static_cast<size_t>(std::max<int64_t>(0, meta["subCallCount"].get<int64_t>()));
  }
  meta["totalSubCalls"] = total_sub;
  meta["runningSubCalls"] = running_sub;
  meta["errorSubCalls"] = err_sub;

  std::wstring summary_w = utf::utf8ToWide(desc.empty() ? code : desc);
  item.tool_summary = std::move(summary_w);
  item.setToolMeta(meta);
}

}  // namespace dsh::ui
