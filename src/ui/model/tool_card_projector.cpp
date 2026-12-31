#include "ui/model/tool_card_projector.h"

#include "base/utf.h"
#include "ui/model/session_projector.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <sstream>

#include "ui/model/tool_card_projector_internal.h"

namespace dsh::ui {

namespace {

std::wstring toLowerWideAscii(std::wstring_view s) {
  std::wstring out;
  out.reserve(s.size());
  for (wchar_t ch : s) {
    out.push_back((ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch);
  }
  return out;
}

std::wstring doneCategoryLabel(ProcessActivityCategory cat, bool english, const TrFn& tr) {
  switch (cat) {
    case ProcessActivityCategory::Thinking:  return trText(tr, english, L"已完成分析", L"Analysis completed");
    case ProcessActivityCategory::Read:      return trText(tr, english, L"已读取文件", L"Read files");
    case ProcessActivityCategory::ReadImage: return trText(tr, english, L"已读取图片", L"Read images");
    case ProcessActivityCategory::Search:    return trText(tr, english, L"已搜索代码", L"Searched code");
    case ProcessActivityCategory::Write:     return trText(tr, english, L"已写入文件", L"Wrote files");
    case ProcessActivityCategory::Edit:      return trText(tr, english, L"修改了文件", L"Edited files");
    case ProcessActivityCategory::Commands:  return trText(tr, english, L"执行了命令", L"Ran commands");
    case ProcessActivityCategory::Code:      return trText(tr, english, L"运行了代码", L"Ran code");
    case ProcessActivityCategory::WebSearch: return trText(tr, english, L"已搜索网页", L"Searched the web");
    case ProcessActivityCategory::WebFetch:  return trText(tr, english, L"已访问网页", L"Visited web pages");
    case ProcessActivityCategory::Subagents: return trText(tr, english, L"已协调子智能体", L"Coordinated subagents");
    case ProcessActivityCategory::Plan:      return trText(tr, english, L"更新了计划", L"Updated the plan");
    case ProcessActivityCategory::Questions: return trText(tr, english, L"向用户提出了问题", L"Asked questions");
    case ProcessActivityCategory::Tools:     return trText(tr, english, L"已调用工具", L"Called tools");
    case ProcessActivityCategory::Context:   return trText(tr, english, L"已注入上下文", L"Injected context");
  }
  return trText(tr, english, L"已完成分析", L"Analysis completed");
}

std::wstring lowercaseFirstAscii(std::wstring s) {
  if (!s.empty() && s[0] >= L'A' && s[0] <= L'Z') {
    s[0] = static_cast<wchar_t>(s[0] - L'A' + L'a');
  }
  return s;
}

}  // namespace

ProcessActivityCategory ProcessActivityCounts::classifyTool(std::wstring_view tool_name) {
  const std::wstring n = toLowerWideAscii(tool_name);
  // 只按内置精确工具名归类，其余一律归入 tools
  if (n == L"read") return ProcessActivityCategory::Read;
  if (n == L"read_image") return ProcessActivityCategory::ReadImage;
  if (n == L"grep" || n == L"glob" || n.ends_with(L"_inspect")) return ProcessActivityCategory::Search;
  if (n == L"write") return ProcessActivityCategory::Write;
  if (n == L"edit" || n == L"apply_patch") return ProcessActivityCategory::Edit;
  if (n == L"bash" || n == L"pwsh" || n == L"exec_command" || n == L"write_stdin" ||
      n.starts_with(L"terminal_")) {
    return ProcessActivityCategory::Commands;
  }
  if (n == L"run_code" || n == L"cua_run_code") return ProcessActivityCategory::Code;
  if (n == L"web_search") return ProcessActivityCategory::WebSearch;
  if (n == L"web_fetch") return ProcessActivityCategory::WebFetch;
  if (n == L"subagent" || n.starts_with(L"subagent_")) return ProcessActivityCategory::Subagents;
  if (n == L"todo_write" || n == L"create_goal" || n == L"update_goal" || n == L"get_goal") {
    return ProcessActivityCategory::Plan;
  }
  if (n == L"ask_user_question" || n == L"request_user_input") return ProcessActivityCategory::Questions;
  return ProcessActivityCategory::Tools;
}

ToolVariant ProcessActivityCounts::classifyToolVariant(std::string_view tool_name) {
  std::string n(tool_name);
  for (char& c : n) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  if (n == "read" || n == "read_file" || n == "view_file" ||
      n == "document_render" || n == "office_render") return ToolVariant::Read;
  if (n == "read_image" || n == "view_image") return ToolVariant::Image;
  if (n == "grep" || n == "grep_search" || n == "glob" || n == "glob_files" || n == "list_dir" ||
      n.ends_with("_inspect")) {
    return ToolVariant::Search;
  }
  if (n == "write" || n == "write_file") return ToolVariant::Write;
  if (n == "edit" || n == "edit_file") return ToolVariant::Edit;
  if (n == "apply_patch") return ToolVariant::Patch;
  if (n == "bash" || n == "pwsh" || n == "powershell" || n == "run_shell" || n == "run_command" ||
      n == "exec_command" || n == "write_stdin") {
    return ToolVariant::Bash;
  }
  if (n == "run_code" || n == "cua_run_code") return ToolVariant::Code;
  if (n == "web_search" || n == "search_web" || n == "web_fetch" || n == "fetch_url") return ToolVariant::Web;
  if (n == "subagent" || n == "spawn_subagent" || n == "fork_subagent" || n == "invoke_subagent" ||
      n == "task" || n == "delegate" || n.starts_with("subagent_")) {
    return ToolVariant::Subagent;
  }
  if (n == "todo_write" || n == "update_todos" || n == "create_goal" || n == "update_goal" || n == "get_goal" ||
      n == "timeline_tree" || n == "timeline_tasks" || n == "timeline_pull" || n == "timeline_read" || n == "timeline_reply") {
    return ToolVariant::Todo;
  }
  if (n == "ask_user_question" || n == "ask_question" || n == "user_question" || n == "request_user_input") {
    return ToolVariant::Question;
  }
  return ToolVariant::Generic;
}

std::wstring ProcessActivityCounts::formatLiveVerb(ProcessActivityCategory cat, bool english, const TrFn& tr) {
  switch (cat) {
    case ProcessActivityCategory::Thinking:  return trText(tr, english, L"正在分析请求", L"Analyzing the request");
    case ProcessActivityCategory::Read:      return trText(tr, english, L"正在读取文件", L"Reading files");
    case ProcessActivityCategory::ReadImage: return trText(tr, english, L"正在读取图片", L"Reading images");
    case ProcessActivityCategory::Search:    return trText(tr, english, L"正在搜索代码", L"Searching code");
    case ProcessActivityCategory::Write:     return trText(tr, english, L"正在写入文件", L"Writing files");
    case ProcessActivityCategory::Edit:      return trText(tr, english, L"正在编辑文件", L"Editing files");
    case ProcessActivityCategory::Commands:  return trText(tr, english, L"正在运行命令", L"Running commands");
    case ProcessActivityCategory::Code:      return trText(tr, english, L"正在运行代码", L"Running code");
    case ProcessActivityCategory::WebSearch: return trText(tr, english, L"正在搜索网页", L"Searching the web");
    case ProcessActivityCategory::WebFetch:  return trText(tr, english, L"正在访问网页", L"Visiting web pages");
    case ProcessActivityCategory::Subagents: return trText(tr, english, L"正在协调子智能体", L"Coordinating subagents");
    case ProcessActivityCategory::Plan:      return trText(tr, english, L"正在更新计划", L"Updating the plan");
    case ProcessActivityCategory::Questions: return trText(tr, english, L"等待你的操作", L"Waiting for your action");
    case ProcessActivityCategory::Tools:
    case ProcessActivityCategory::Context:   return trText(tr, english, L"正在调用工具", L"Calling tools");
  }
  return trText(tr, english, L"正在分析请求", L"Analyzing the request");
}

std::wstring ProcessActivityCounts::formatPrepareVerb(ProcessActivityCategory cat, bool english, const TrFn& tr) {
  switch (cat) {
    case ProcessActivityCategory::Read:      return trText(tr, english, L"准备读取文件", L"Preparing to read files");
    case ProcessActivityCategory::ReadImage: return trText(tr, english, L"准备读取图片", L"Preparing to read images");
    case ProcessActivityCategory::Search:    return trText(tr, english, L"准备搜索代码", L"Preparing to search code");
    case ProcessActivityCategory::Write:     return trText(tr, english, L"准备写入文件", L"Preparing to write files");
    case ProcessActivityCategory::Edit:      return trText(tr, english, L"准备编辑文件", L"Preparing to edit files");
    case ProcessActivityCategory::Commands:  return trText(tr, english, L"准备运行命令", L"Preparing to run commands");
    case ProcessActivityCategory::Code:      return trText(tr, english, L"准备运行代码", L"Preparing to run code");
    case ProcessActivityCategory::WebSearch: return trText(tr, english, L"准备搜索网页", L"Preparing to search the web");
    case ProcessActivityCategory::WebFetch:  return trText(tr, english, L"准备访问网页", L"Preparing to visit web pages");
    case ProcessActivityCategory::Subagents: return trText(tr, english, L"准备协调子智能体", L"Preparing to coordinate subagents");
    case ProcessActivityCategory::Plan:      return trText(tr, english, L"准备更新计划", L"Preparing to update the plan");
    case ProcessActivityCategory::Questions: return trText(tr, english, L"准备提问", L"Preparing questions");
    case ProcessActivityCategory::Tools:     return trText(tr, english, L"准备调用工具", L"Preparing to call tools");
    case ProcessActivityCategory::Thinking:
    case ProcessActivityCategory::Context:   return trText(tr, english, L"正在分析请求", L"Analyzing the request");
  }
  return trText(tr, english, L"正在分析请求", L"Analyzing the request");
}

std::wstring ProcessActivityCounts::formatThinkingNext(bool english, const TrFn& tr) const {
  if (non_context_blocks <= 0) {
    return formatLiveVerb(ProcessActivityCategory::Thinking, english, tr);
  }
  const std::wstring done = formatSummary(english, tr);
  if (tr) {
    return trTextSub(tr, english, L"{title}，正在思考下一步", L"{title}, thinking about the next step",
                     L"{title}", done);
  }
  return english ? (done + L", thinking about the next step") : (done + L"，正在思考下一步");
}

void ProcessActivityCounts::addThinking() {
  ++non_context_blocks;
}

void ProcessActivityCounts::addContext() {
  ++context_blocks;
}

bool ProcessActivityCounts::recordCategory(ProcessActivityCategory cat, std::string_view call_id) {
  if (!call_id.empty()) {
    if (!seen_call_ids.emplace(call_id).second) return false;
  }
  const size_t idx = static_cast<size_t>(cat);
  if (idx >= kCategoryCount) return false;
  if (counts[idx] == 0) first_order[idx] = next_order++;
  ++counts[idx];
  ++non_context_blocks;
  return true;
}

void ProcessActivityCounts::addToolCall(const ChatDisplayItem& item) {
  if (!recordCategory(classifyTool(item.tool_name), item.call_id)) return;
  for (const auto& sc : item.sub_calls) {
    addSubCall(sc);
  }
}

void ProcessActivityCounts::addSubCall(const ToolSubCallView& sc) {
  (void)recordCategory(classifyTool(sc.name), sc.call_id);
}

ProcessActivityCategory ProcessActivityCounts::primaryCategory() const {
  int best_count = 0;
  int best_order = INT_MAX;
  ProcessActivityCategory best = ProcessActivityCategory::Thinking;
  for (size_t i = 1; i < static_cast<size_t>(ProcessActivityCategory::Context); ++i) {
    if (counts[i] > best_count || (counts[i] == best_count && counts[i] > 0 && first_order[i] < best_order)) {
      best_count = counts[i];
      best_order = first_order[i];
      best = static_cast<ProcessActivityCategory>(i);
    }
  }
  if (best_count > 0) return best;
  if (context_blocks > 0 && non_context_blocks == 0) return ProcessActivityCategory::Context;
  return ProcessActivityCategory::Thinking;
}

std::wstring ProcessActivityCounts::formatSummary(bool english, const TrFn& tr) const {
  // 不展示数字计数，按频次降序取前 3 类自然语言合并
  std::vector<ProcessActivityCategory> ranked;
  for (size_t i = 1; i < static_cast<size_t>(ProcessActivityCategory::Context); ++i) {
    if (counts[i] > 0) ranked.push_back(static_cast<ProcessActivityCategory>(i));
  }
  if (ranked.empty()) {
    if (context_blocks > 0 && non_context_blocks == 0) {
      return doneCategoryLabel(ProcessActivityCategory::Context, english, tr);
    }
    return doneCategoryLabel(ProcessActivityCategory::Thinking, english, tr);
  }
  std::sort(ranked.begin(), ranked.end(), [&](ProcessActivityCategory a, ProcessActivityCategory b) {
    const int ca = counts[static_cast<size_t>(a)];
    const int cb = counts[static_cast<size_t>(b)];
    if (ca != cb) return ca > cb;
    return first_order[static_cast<size_t>(a)] < first_order[static_cast<size_t>(b)];
  });

  if (ranked.size() == 1) {
    return doneCategoryLabel(ranked[0], english, tr);
  }
  if (ranked.size() == 2) {
    const std::wstring first = doneCategoryLabel(ranked[0], english, tr);
    std::wstring second = doneCategoryLabel(ranked[1], english, tr);
    if (tr) {
      const std::wstring join_tpl = tr(L"{first}并{second}", L"{first} and {second}");
      if (join_tpl != L"{first}并{second}" && join_tpl != L"{first} and {second}") {
        return replaceWideToken(replaceWideToken(join_tpl, L"{first}", first), L"{second}", second);
      }
    }
    if (english) {
      return first + L" and " + lowercaseFirstAscii(std::move(second));
    }
    if (!first.empty() && first[0] == L'已' && second.size() > 1 && second[0] == L'已') {
      second.erase(0, 1);
    }
    return first + L"并" + second;
  }

  std::wstring joined = doneCategoryLabel(ranked[0], english, tr);
  const size_t cap = std::min<size_t>(ranked.size(), 3);
  const std::wstring comma_tpl = tr ? tr(L"，", L", ") : std::wstring();
  for (size_t i = 1; i < cap; ++i) {
    std::wstring lbl = doneCategoryLabel(ranked[i], english, tr);
    if (!comma_tpl.empty() && comma_tpl != L"，" && comma_tpl != L", ") {
      joined += comma_tpl + lbl;
    } else if (english) {
      joined += L", " + lowercaseFirstAscii(std::move(lbl));
    } else {
      joined += L"，" + lbl;
    }
  }
  if (ranked.size() > 3) {
    const std::wstring more_tpl = tr ? tr(L"{title}等", L"{title}, etc.") : std::wstring();
    if (!more_tpl.empty() && more_tpl != L"{title}等" && more_tpl != L"{title}, etc.") {
      joined = replaceWideToken(more_tpl, L"{title}", joined);
    } else {
      joined += english ? L", etc." : L"等";
    }
  }
  return joined;
}

namespace {

// 解析 apply_patch 补丁正文，提取多文件增删改重命名列表并重建对比前后文本
void parseApplyPatchText(std::string_view patch_text,
                         std::string_view workspace_utf8,
                         std::vector<ToolPatchFileLink>& out_links,
                         std::string& out_before,
                         std::string& out_after,
                         int& total_add,
                         int& total_rem) {
  out_links.clear();
  out_before.clear();
  out_after.clear();
  total_add = 0;
  total_rem = 0;

  ToolPatchFileLink* cur = nullptr;
  std::istringstream iss{std::string(patch_text)};
  std::string line;
  while (std::getline(iss, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();

    auto startFile = [&](std::string_view raw_p, char op) {
      const std::string rel = stripWorkspacePrefixUtf8(raw_p, workspace_utf8);
      ToolPatchFileLink link;
      link.path = utf::utf8ToWide(rel);
      link.op = op;
      out_links.push_back(std::move(link));
      cur = &out_links.back();
      if (!out_before.empty() || !out_after.empty()) {
        out_before += "\n";
        out_after += "\n";
      }
      out_before += "// --- " + rel + "\n";
      out_after += "// +++ " + rel + "\n";
    };

    if (line.starts_with("*** Update File: ")) {
      startFile(std::string_view(line).substr(17), 'M');
    } else if (line.starts_with("*** Add File: ")) {
      startFile(std::string_view(line).substr(14), 'A');
    } else if (line.starts_with("*** Delete File: ")) {
      startFile(std::string_view(line).substr(17), 'D');
    } else if (line.starts_with("*** Move to: ") && cur) {
      cur->moved_from = cur->path;
      cur->path = utf::utf8ToWide(stripWorkspacePrefixUtf8(std::string_view(line).substr(13), workspace_utf8));
      cur->op = 'R';
    } else if (line.starts_with("*** Begin Patch") || line.starts_with("*** End Patch") ||
               line.starts_with("*** End of File")) {
      continue;
    } else if (line.starts_with("@@")) {
      // 解析 @@ -old,len +new,len @@ 提取首个变更行号
      const size_t plus = line.find('+');
      if (cur && cur->first_line == 1 && plus != std::string::npos) {
        const long ln = std::strtol(line.c_str() + plus + 1, nullptr, 10);
        if (ln > 0) cur->first_line = static_cast<size_t>(ln);
      }
    } else if (cur) {
      if (line.starts_with("+")) {
        ++cur->added;
        ++total_add;
        out_after.append(line.substr(1)).push_back('\n');
      } else if (line.starts_with("-")) {
        ++cur->removed;
        ++total_rem;
        out_before.append(line.substr(1)).push_back('\n');
      } else if (line.starts_with(" ")) {
        const std::string ctx = line.substr(1);
        out_before.append(ctx).push_back('\n');
        out_after.append(ctx).push_back('\n');
      } else if (cur->op == 'A') {
        ++cur->added;
        ++total_add;
        out_after.append(line).push_back('\n');
      }
    }
  }
}

void mergeChangedFile(std::map<std::wstring, ChangedFileEntry>& table,
                      const std::wstring& rel_path,
                      int added,
                      int removed,
                      bool is_new,
                      bool is_deleted,
                      const std::wstring& moved_from,
                      std::string_view before_utf8,
                      std::string_view after_utf8) {
  if (rel_path.empty()) return;
  auto& entry = table[rel_path];
  entry.rel_path = rel_path;
  entry.language = guessEditorLanguage(rel_path);
  entry.added += added;
  entry.removed += removed;
  if (is_new) entry.is_new = true;
  if (is_deleted) entry.is_deleted = true;
  if (!moved_from.empty()) entry.moved_from = moved_from;
  if (!entry.has_diff_baseline && entry.diff_before_utf8.empty() && !before_utf8.empty()) {
    entry.diff_before_utf8 = utf::capUtf8Prefix(before_utf8, 65536);
  }
  if (!after_utf8.empty()) {
    entry.diff_after_utf8 = utf::capUtf8Prefix(after_utf8, 65536);
  }
}

}  // namespace

void parseApplyPatchFileLinks(std::string_view patch_text,
                              std::string_view workspace_utf8,
                              std::vector<ToolPatchFileLink>& out_links) {
  std::string before;
  std::string after;
  int added = 0;
  int removed = 0;
  parseApplyPatchText(patch_text, workspace_utf8, out_links, before, after, added, removed);
}

void ToolCardProjector::populateToolItem(const std::string& name,
                                         const std::string& raw_args,
                                         const std::string& call_id,
                                         std::string_view workspace_utf8,
                                         bool english,
                                         const agent::ToolRegistry* registry,
                                         const std::vector<ToolDiffRecord>* recorded_diffs,
                                         const nlohmann::json* recorded_meta,
                                         ChatDisplayItem& item,
                                        std::vector<TodoItemView>& session_todos,
                                        std::vector<DeliverableFileItem>& turn_deliverables,
                                        std::map<std::wstring, ChangedFileEntry>& turn_changed_files,
                                        const TrFn& tr) {
  item.call_id = call_id;
  item.tool_name = utf::utf8ToWide(name);
  // 仅保留 UTF-8 入参，展开态按需转换，不再预分配冗余 UTF-16 item.body
  item.tool_args_utf8 = utf::capUtf8Prefix(raw_args, 32768);
  item.tool_args_complete = item.tool_args_utf8.size() == raw_args.size();
  if (recorded_meta && recorded_meta->is_object()) {
    item.setToolMeta(*recorded_meta);
  }

  nlohmann::json a = nlohmann::json::object();
  if (!raw_args.empty()) {
    try {
      a = nlohmann::json::parse(raw_args);
    } catch (...) {
    }
  }
  auto getStr = [&](const char* k) -> std::string {
    return (a.is_object() && a.contains(k) && a[k].is_string()) ? a[k].get<std::string>() : std::string{};
  };
  auto getInt = [&](const char* k, int fallback = 0) -> int {
    return (a.is_object() && a.contains(k) && a[k].is_number_integer()) ? a[k].get<int>() : fallback;
  };
  auto firstLine = [](std::string s) {
    if (const size_t nl = s.find('\n'); nl != std::string::npos) s.resize(nl);
    return s;
  };
  auto bindRelFile = [&]() {
    std::string fp = getStr("file_path");
    if (fp.empty()) fp = getStr("path");
    if (fp.empty()) fp = getStr("Path");
    item.tool_file_path = utf::utf8ToWide(stripWorkspacePrefixUtf8(fp, workspace_utf8));
    item.tool_summary = item.tool_file_path;
  };

  if (name == "read" || name == "read_file" || name == "view_file") {
    item.tool_variant = ToolVariant::Read;
    item.title = trText(tr, english, L"读取", L"Read");
    bindRelFile();
    item.diff_lang = guessEditorLanguage(item.tool_file_path);
    const int offset = getInt("offset", getInt("start_line", getInt("StartLine", 0)));
    const int limit = getInt("limit", 0);
    const int end_ln = getInt("end_line", getInt("EndLine", 0));
    if (offset > 0) {
      item.tool_line_start = static_cast<size_t>(offset);
      if (end_ln >= offset) item.tool_line_end = static_cast<size_t>(end_ln);
      else if (limit > 0) item.tool_line_end = static_cast<size_t>(offset + limit - 1);
    }
  } else if (name == "apply_patch") {
    item.tool_variant = ToolVariant::Patch;
    item.title = trText(tr, english, L"编辑", L"Edit");
    std::string patch_src = getStr("patch");
    if (patch_src.empty()) patch_src = getStr("input");
    if (patch_src.empty() && a.is_string()) patch_src = a.get<std::string>();
    if (patch_src.empty() && !raw_args.empty() && raw_args.front() != '{') patch_src = raw_args;

    parseApplyPatchText(patch_src, workspace_utf8, item.patch_files,
                        item.diff_before_utf8, item.diff_after_utf8,
                        item.diff_added, item.diff_removed);

    if (recorded_diffs && !recorded_diffs->empty()) {
      item.diff_before_utf8 = (*recorded_diffs)[0].old_text;
      item.diff_after_utf8 = (*recorded_diffs)[0].new_text;
      int total_added = 0;
      int total_removed = 0;
      for (const auto& rec : *recorded_diffs) {
        int a_cnt = 0;
        int r_cnt = 0;
        computeLineDiffCounts(rec.old_text, rec.new_text, a_cnt, r_cnt);
        total_added += a_cnt;
        total_removed += r_cnt;
        if (!rec.file_path.empty()) {
          const std::wstring rel_w = utf::utf8ToWide(stripWorkspacePrefixUtf8(rec.file_path, workspace_utf8));
          for (auto& pf : item.patch_files) {
            if (pf.path == rel_w) {
              pf.added = a_cnt;
              pf.removed = r_cnt;
              break;
            }
          }
        }
      }
      item.diff_added = total_added;
      item.diff_removed = total_removed;
    }

    if (!item.patch_files.empty()) {
      item.tool_line_start = item.patch_files.front().first_line;
      item.diff_lang = guessEditorLanguage(item.patch_files.front().path);
      std::wstring joined;
      for (size_t pi = 0; pi < item.patch_files.size(); ++pi) {
        if (pi > 0) joined += L", ";
        if (!item.patch_files[pi].moved_from.empty()) {
          joined += item.patch_files[pi].moved_from + L" → ";
        }
        joined += item.patch_files[pi].path;
      }
      item.tool_summary = std::move(joined);
      const auto& only = item.patch_files.front();
      if (item.patch_files.size() == 1 && only.moved_from.empty() && only.op != 'D') {
        item.tool_file_path = only.path;
      }
      for (size_t pi = 0; pi < item.patch_files.size(); ++pi) {
        const auto& pf = item.patch_files[pi];
        std::string_view before_sv;
        std::string_view after_sv;
        if (recorded_diffs && !recorded_diffs->empty()) {
          for (const auto& rec : *recorded_diffs) {
            if (!rec.file_path.empty() &&
                utf::utf8ToWide(stripWorkspacePrefixUtf8(rec.file_path, workspace_utf8)) == pf.path) {
              before_sv = rec.old_text;
              after_sv = rec.new_text;
              break;
            }
          }
          if (before_sv.empty() && after_sv.empty() && pi < recorded_diffs->size()) {
            before_sv = (*recorded_diffs)[pi].old_text;
            after_sv = (*recorded_diffs)[pi].new_text;
          }
        } else if (item.patch_files.size() == 1) {
          before_sv = item.diff_before_utf8;
          after_sv = item.diff_after_utf8;
        }
        mergeChangedFile(turn_changed_files, pf.path, pf.added, pf.removed,
                         pf.op == 'A', pf.op == 'D', pf.moved_from, before_sv, after_sv);
      }
    }
  } else if (name == "edit" || name == "edit_file") {
    item.tool_variant = ToolVariant::Edit;
    item.title = trText(tr, english, L"编辑", L"Edit");
    bindRelFile();
    item.diff_lang = guessEditorLanguage(item.tool_file_path);
    item.diff_before_utf8 = utf::capUtf8Prefix(getStr("old_string").empty() ? getStr("Target") : getStr("old_string"), 65536);
    item.diff_after_utf8 = utf::capUtf8Prefix(getStr("new_string").empty() ? getStr("Replacement") : getStr("new_string"), 65536);
    if (recorded_diffs && !recorded_diffs->empty()) {
      if (!(*recorded_diffs)[0].old_text.empty()) item.diff_before_utf8 = (*recorded_diffs)[0].old_text;
      if (!(*recorded_diffs)[0].new_text.empty()) item.diff_after_utf8 = (*recorded_diffs)[0].new_text;
    }
    computeLineDiffCounts(item.diff_before_utf8, item.diff_after_utf8, item.diff_added, item.diff_removed);
    item.tool_summary_suffix = fileMutationSizeSuffix(a);
    mergeChangedFile(turn_changed_files, item.tool_file_path, item.diff_added, item.diff_removed,
                     false, false, {}, item.diff_before_utf8, item.diff_after_utf8);
  } else if (name == "write" || name == "write_file") {
    item.tool_variant = ToolVariant::Write;
    item.title = trText(tr, english, L"写入", L"Write");
    bindRelFile();
    item.diff_lang = guessEditorLanguage(item.tool_file_path);
    std::string content = getStr("content");
    if (content.empty()) content = getStr("Content");
    item.tool_summary_suffix = fileMutationSizeSuffix(a);
    item.diff_after_utf8 = utf::capUtf8Prefix(content, 65536);
    if (recorded_diffs && !recorded_diffs->empty()) {
      item.diff_before_utf8 = (*recorded_diffs)[0].old_text;
      if (!(*recorded_diffs)[0].new_text.empty()) item.diff_after_utf8 = (*recorded_diffs)[0].new_text;
      computeLineDiffCounts(item.diff_before_utf8, item.diff_after_utf8, item.diff_added, item.diff_removed);
    } else {
      const int nl_cnt = static_cast<int>(std::count(content.begin(), content.end(), '\n'));
      item.diff_added = content.empty() ? 0 : ((content.back() == '\n') ? std::max(1, nl_cnt) : (nl_cnt + 1));
      item.diff_removed = 0;
    }
    mergeChangedFile(turn_changed_files, item.tool_file_path, item.diff_added, item.diff_removed,
                     item.diff_before_utf8.empty(), false, {}, item.diff_before_utf8, item.diff_after_utf8);
  } else if (name == "list_dir" || name == "glob" || name == "glob_files" || name == "glob_search" ||
             name == "grep" || name == "grep_search") {
    item.tool_variant = ToolVariant::Search;
    const bool is_grep = (name.find("grep") != std::string::npos);
    if (is_grep) item.title = trText(tr, english, L"搜索文件内容", L"Grep");
    else if (name == "list_dir") item.title = trText(tr, english, L"检索文件", L"Find files");
    else item.title = trText(tr, english, L"查找文件", L"Glob");
    std::string q = getStr("pattern");
    if (q.empty()) q = getStr("query");
    if (q.empty()) q = stripWorkspacePrefixUtf8(getStr("path"), workspace_utf8);
    item.tool_summary = utf::utf8ToWide(firstLine(std::move(q)));
  } else if (name == "bash" || name == "pwsh" || name == "powershell" || name == "run_shell" || name == "run_command") {
    // 运行态同样走共享纯判定：合法 bash/pwsh 与带显式 description 的历史别名保留终端卡
    item.run_in_background = safeJsonBool(a, "run_in_background", false);
    // 记住完整参数上的 description 省略事实：tool_args_utf8 预览截断后结算仍要据此要求绝对 cwd
    item.shell_description_omitted = a.is_object() && !a.contains("description");
    const ShellCardInput card_input{name, &a, true, false, false, item.run_in_background, nullptr, {}};
    item.shell_started_terminal = classifyShellCard(card_input).terminal;
    item.tool_variant = item.shell_started_terminal ? ToolVariant::Bash : ToolVariant::Generic;
    const bool is_pwsh = (name == "pwsh" || name == "powershell");
    item.title = trText(tr, english, L"运行命令", is_pwsh ? L"Pwsh" : L"Bash");
    std::string cmd = getStr("command");
    if (cmd.empty()) cmd = getStr("cmd");
    if (cmd.empty()) cmd = getStr("CommandLine");
    const std::string desc = getStr("description");
    item.tool_summary = utf::utf8ToWide(firstLine(desc.empty() ? std::move(cmd) : std::move(desc)));
  } else if (name == "run_code" || name == "cua_run_code") {
    item.tool_variant = ToolVariant::Code;
    item.title = trText(tr, english, L"源代码", L"Source code");
    const std::string desc = getStr("description");
    const std::string code = getStr("code");
    item.tool_summary = utf::utf8ToWide(firstLine(desc.empty() ? code : desc));
  } else if (name == "read_image" || name == "view_image") {
    item.tool_variant = ToolVariant::Image;
    item.title = trText(tr, english, L"读取图片", L"Read image");
    bindRelFile();
  } else if (name == "web_search" || name == "search_web" || name == "web_fetch" || name == "fetch_url") {
    item.tool_variant = ToolVariant::Web;
    item.title = (name.find("fetch") != std::string::npos)
                     ? trText(tr, english, L"网页获取", L"Fetch")
                     : trText(tr, english, L"网页搜索", L"Search");
    std::string q = getStr("query");
    if (q.empty() && a.is_object() && a.contains("queries") && a["queries"].is_array()) {
      for (const auto& elem : a["queries"]) {
        if (!elem.is_string()) continue;
        if (!q.empty()) q += ", ";
        q += elem.get_ref<const std::string&>();
      }
    }
    const std::string arg_url = getStr("url");
    if (!arg_url.empty()) {
      item.tool_web_url = utf::utf8ToWide(arg_url);
    }
    if (q.empty()) q = arg_url;
    item.tool_summary = utf::utf8ToWide(firstLine(std::move(q)));
  } else if (name == "subagent" || name == "spawn_subagent" || name == "subagent_fork" ||
             name == "fork_subagent" || name == "invoke_subagent" || name == "task" || name == "delegate") {
    item.tool_variant = ToolVariant::Subagent;
    const bool is_fork = (name == "subagent_fork" || name == "fork_subagent");
    item.title = is_fork ? trText(tr, english, L"派生子智能体", L"Fork subagent")
                         : trText(tr, english, L"创建子智能体", L"Create subagent");
    std::string role = getStr("role");
    if (role.empty()) role = getStr("name");
    if (role.empty()) role = getStr("agent_type");
    if (role.empty()) role = getStr("description");
    if (role.empty()) role = getStr("subagent_type");
    if (role.empty()) role = getStr("prompt");
    item.tool_summary = utf::utf8ToWide(firstLine(std::move(role)));
  } else if (name == "team_task_create" || name == "team_task_list" ||
             name == "team_task_get" || name == "team_task_update") {
    item.tool_variant = ToolVariant::Todo;
    if (name == "team_task_create") {
      item.title = trText(tr, english, L"创建共享任务", L"Create shared task");
      item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(getStr("subject"), 84, "…"));
    } else if (name == "team_task_list") {
      item.title = trText(tr, english, L"查看共享任务板", L"List shared tasks");
      item.tool_summary = utf::utf8ToWide(getStr("status"));
    } else if (name == "team_task_get") {
      item.title = trText(tr, english, L"读取共享任务", L"Read shared task");
      item.tool_summary = utf::utf8ToWide(getStr("task_id"));
    } else {
      const std::string act = getStr("action");
      if (act == "claim") item.title = trText(tr, english, L"认领共享任务", L"Claim shared task");
      else if (act == "complete") item.title = trText(tr, english, L"完成共享任务", L"Complete shared task");
      else if (act == "reassign") item.title = trText(tr, english, L"分配共享任务", L"Reassign shared task");
      else if (act == "release") item.title = trText(tr, english, L"释放共享任务", L"Release shared task");
      else if (act == "reopen") item.title = trText(tr, english, L"重开共享任务", L"Reopen shared task");
      else if (act == "delete") item.title = trText(tr, english, L"删除共享任务", L"Delete shared task");
      else item.title = trText(tr, english, L"更新共享任务", L"Update shared task");
      item.tool_summary = utf::utf8ToWide(getStr("task_id"));
    }
  } else if (name == "ask_question" || name == "ask_user_question" || name == "user_question") {
    item.tool_variant = ToolVariant::Question;
    item.title = trText(tr, english, L"提问", L"Ask question");
    if (a.is_object() && a.contains("questions") && a["questions"].is_array()) {
      for (const auto& qj : a["questions"]) {
        if (!qj.is_object()) continue;
        AskQuestionEntryView qe;
        qe.header = utf::utf8ToWide(safeJsonStr(qj, "header"));
        qe.question = utf::utf8ToWide(safeJsonStr(qj, "question"));
        qe.multi_select = safeJsonBool(qj, "multiSelect", safeJsonBool(qj, "is_multi_select", false));
        if (qj.contains("options") && qj["options"].is_array()) {
          for (const auto& oj : qj["options"]) {
            AskQuestionOptionView opt;
            if (oj.is_string()) {
              opt.label = utf::utf8ToWide(oj.get<std::string>());
            } else if (oj.is_object()) {
              opt.label = utf::utf8ToWide(safeJsonStr(oj, "label"));
              opt.description = utf::utf8ToWide(safeJsonStr(oj, "description"));
            }
            if (!opt.label.empty()) qe.options.push_back(std::move(opt));
          }
        }
        if (!qe.question.empty()) item.questions.push_back(std::move(qe));
      }
    }
    if (!item.questions.empty()) {
      item.tool_summary = item.questions.front().question;
      item.collapsed = false;
    }
  } else if (name == "timeline_tasks") {
    item.tool_variant = ToolVariant::Todo;
    item.title = trText(tr, english, L"任务进度更新", L"Task update");
  } else if (name == "timeline_tree") {
    item.tool_variant = ToolVariant::Todo;
    item.title = trText(tr, english, L"任务树", L"Task tree");
    if (a.is_object() && a.contains("title") && a["title"].is_string()) {
      item.tool_summary = utf::utf8ToWide(a["title"].get<std::string>());
    }
  } else if (name == "timeline_pull" || name == "timeline_read" || name == "timeline_reply") {
    item.tool_variant = ToolVariant::Todo;
    item.title = (name == "timeline_reply")
                     ? trText(tr, english, L"回复讨论", L"Reply discussion")
                     : trText(tr, english, L"查看时间线", L"Read timeline");
  } else if (name == "todo_write" || name == "update_todos") {
    item.tool_variant = ToolVariant::Todo;
    item.title = trText(tr, english, L"更新任务清单", L"Update to-do list");
    if (a.is_object() && a.contains("todos") && a["todos"].is_array()) {
      const auto prev_todos = session_todos;
      session_todos.clear();
      int done_cnt = 0;
      std::wstring active_label;
      for (const auto& td : a["todos"]) {
        if (!td.is_object()) continue;
        TodoItemView tv{
            utf::utf8ToWide(safeJsonStr(td, "content")),
            utf::utf8ToWide(safeJsonStr(td, "status", "pending")),
        };
        if (tv.status == L"completed") ++done_cnt;
        else if (tv.status == L"in_progress" && active_label.empty()) active_label = tv.content;
        item.tool_todos.push_back(tv);
        session_todos.push_back(std::move(tv));
      }
      // 展示完成进度 + 当前进行中项，并在后缀标出新增与新完成数
      const size_t tot = item.tool_todos.size();
      std::wstring prog = trTextSub(tr, english, L"{done}/{total} 已完成", L"{done}/{total} completed",
                                    L"{done}/{total}",
                                    std::to_wstring(done_cnt) + L"/" + std::to_wstring(tot));
      if (!active_label.empty()) {
        prog += L" · " + utf::utf8ToWide(utf::truncateUtf8Safe(utf::wideToUtf8(active_label), 48, "…"));
      }
      item.tool_summary = std::move(prog);

      std::unordered_map<std::wstring, std::wstring> prev_map;
      for (const auto& pt : prev_todos) prev_map[pt.content] = pt.status;
      int added_cnt = 0;
      int newly_done_cnt = 0;
      for (const auto& nt : item.tool_todos) {
        auto pit = prev_map.find(nt.content);
        if (pit == prev_map.end()) ++added_cnt;
        if (nt.status == L"completed" && (pit == prev_map.end() || pit->second != L"completed")) {
          ++newly_done_cnt;
        }
      }
      if (added_cnt > 0 && newly_done_cnt > 0) {
        item.tool_summary_suffix = L"+" + std::to_wstring(added_cnt) + L" / ✓" + std::to_wstring(newly_done_cnt);
      } else if (added_cnt > 0) {
        item.tool_summary_suffix = L"+" + std::to_wstring(added_cnt);
      } else if (newly_done_cnt > 0) {
        item.tool_summary_suffix = L"✓" + std::to_wstring(newly_done_cnt);
      }
    }
  } else if (name == "present") {
    item.title = trText(tr, english, L"交付文件", L"Present files");
    std::wstring joined_paths;
    if (a.is_object() && a.contains("files") && a["files"].is_array()) {
      for (const auto& f : a["files"]) {
        if (!f.is_object()) continue;
        const std::string rp = stripWorkspacePrefixUtf8(safeJsonStr(f, "path"), workspace_utf8);
        if (rp.empty()) continue;
        const std::wstring rpw = utf::utf8ToWide(rp);
        if (!joined_paths.empty()) joined_paths += L", ";
        joined_paths += rpw;
        if (turn_deliverables.empty() ||
            std::none_of(turn_deliverables.begin(), turn_deliverables.end(),
                         [&](const DeliverableFileItem& d) { return d.path == rpw; })) {
          DeliverableFileItem dfi;
          dfi.path = rpw;
          const std::string custom_title = safeJsonStr(f, "title");
          if (!custom_title.empty()) {
            dfi.filename = utf::utf8ToWide(custom_title);
          } else {
            std::filesystem::path fp(dfi.path);
            dfi.filename = fp.filename().wstring();
            if (dfi.filename.empty()) dfi.filename = dfi.path;
          }
          dfi.description = utf::utf8ToWide(safeJsonStr(f, "description"));
          turn_deliverables.push_back(std::move(dfi));
        }
      }
    }
    item.tool_summary = !joined_paths.empty()
                            ? utf::utf8ToWide(utf::truncateUtf8Safe(utf::wideToUtf8(joined_paths), 88, "…"))
                            : trTextSub(tr, english, L"{count} 个文件", L"{count} files", L"{count}", L"0");
  } else if (name.find("__") != std::string::npos) {
    const std::string_view rest = name.starts_with("mcp__") ? std::string_view(name).substr(5) : std::string_view(name);
    const size_t pos = rest.find("__");
    if (pos != std::string_view::npos) {
      item.title = L"MCP · " + utf::utf8ToWide(rest.substr(0, pos));
      item.tool_summary = utf::utf8ToWide(rest.substr(pos + 2));
    } else {
      item.title = L"MCP";
      item.tool_summary = utf::utf8ToWide(rest);
    }
  } else if (const auto pres = registry ? registry->presentToolCall(name, a, workspace_utf8) : std::nullopt) {
    item.title = utf::utf8ToWide(pres->title);
    item.tool_summary = utf::utf8ToWide(pres->subtitle);
    if (!pres->file_path.empty()) item.tool_file_path = utf::utf8ToWide(pres->file_path);
  } else {
    item.title = trTextSub(tr, english, L"工具 · {name}", L"Tool · {name}", L"{name}", utf::utf8ToWide(name));
    item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(collapsePreviewUtf8(raw_args, 68), 68, "…"));
  }
}


}  // namespace dsh::ui
