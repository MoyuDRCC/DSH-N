#include "ui/model/tool_card_projector.h"

#include "base/utf.h"
#include "ui/model/session_projector.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdlib>
#include <filesystem>
#include <sstream>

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

std::wstring doneCategoryLabel(ProcessActivityCategory cat, bool english) {
  switch (cat) {
    case ProcessActivityCategory::Thinking:  return english ? L"Analysis completed" : L"已完成分析";
    case ProcessActivityCategory::Read:      return english ? L"Read files" : L"已读取文件";
    case ProcessActivityCategory::ReadImage: return english ? L"Read images" : L"已读取图片";
    case ProcessActivityCategory::Search:    return english ? L"Searched code" : L"已搜索代码";
    case ProcessActivityCategory::Write:     return english ? L"Wrote files" : L"已写入文件";
    case ProcessActivityCategory::Edit:      return english ? L"Edited files" : L"修改了文件";
    case ProcessActivityCategory::Commands:  return english ? L"Ran commands" : L"执行了命令";
    case ProcessActivityCategory::Code:      return english ? L"Ran code" : L"运行了代码";
    case ProcessActivityCategory::WebSearch: return english ? L"Searched the web" : L"已搜索网页";
    case ProcessActivityCategory::WebFetch:  return english ? L"Visited web pages" : L"已访问网页";
    case ProcessActivityCategory::Subagents: return english ? L"Coordinated subagents" : L"已协调子智能体";
    case ProcessActivityCategory::Plan:      return english ? L"Updated the plan" : L"更新了计划";
    case ProcessActivityCategory::Questions: return english ? L"Asked questions" : L"向用户提出了问题";
    case ProcessActivityCategory::Tools:     return english ? L"Called tools" : L"已调用工具";
    case ProcessActivityCategory::Context:   return english ? L"Injected context" : L"已注入上下文";
  }
  return english ? L"Analysis completed" : L"已完成分析";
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
  if (n == L"read" || n == L"read_file" || n == L"view_file" ||
      n == L"document_render" || n == L"office_render") return ProcessActivityCategory::Read;
  if (n == L"read_image" || n == L"view_image") return ProcessActivityCategory::ReadImage;
  if (n == L"grep" || n == L"grep_search" || n == L"glob" || n == L"glob_files" || n == L"list_dir" ||
      n.ends_with(L"_inspect")) {
    return ProcessActivityCategory::Search;
  }
  if (n == L"write" || n == L"write_file") return ProcessActivityCategory::Write;
  if (n == L"edit" || n == L"edit_file" || n == L"apply_patch") return ProcessActivityCategory::Edit;
  if (n == L"bash" || n == L"pwsh" || n == L"powershell" || n == L"run_shell" || n == L"run_command" ||
      n == L"exec_command" || n == L"write_stdin" || n.starts_with(L"terminal_")) {
    return ProcessActivityCategory::Commands;
  }
  if (n == L"run_code" || n == L"cua_run_code") return ProcessActivityCategory::Code;
  if (n == L"web_search" || n == L"search_web") return ProcessActivityCategory::WebSearch;
  if (n == L"web_fetch" || n == L"fetch_url") return ProcessActivityCategory::WebFetch;
  if (n == L"subagent" || n == L"spawn_subagent" || n == L"fork_subagent" || n == L"invoke_subagent" ||
      n == L"task" || n == L"delegate" || n.starts_with(L"subagent_")) {
    return ProcessActivityCategory::Subagents;
  }
  if (n == L"todo_write" || n == L"update_todos" || n == L"create_goal" || n == L"update_goal" || n == L"get_goal" ||
      n == L"timeline_tree" || n == L"timeline_tasks" || n == L"timeline_pull" || n == L"timeline_read" || n == L"timeline_reply") {
    return ProcessActivityCategory::Plan;
  }
  if (n == L"ask_user_question" || n == L"ask_question" || n == L"user_question" || n == L"request_user_input") {
    return ProcessActivityCategory::Questions;
  }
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

std::wstring ProcessActivityCounts::formatLiveVerb(ProcessActivityCategory cat, bool english) {
  switch (cat) {
    case ProcessActivityCategory::Thinking:  return english ? L"Analyzing the request" : L"正在分析请求";
    case ProcessActivityCategory::Read:      return english ? L"Reading files" : L"正在读取文件";
    case ProcessActivityCategory::ReadImage: return english ? L"Reading images" : L"正在读取图片";
    case ProcessActivityCategory::Search:    return english ? L"Searching code" : L"正在搜索代码";
    case ProcessActivityCategory::Write:     return english ? L"Writing files" : L"正在写入文件";
    case ProcessActivityCategory::Edit:      return english ? L"Editing files" : L"正在编辑文件";
    case ProcessActivityCategory::Commands:  return english ? L"Running commands" : L"正在运行命令";
    case ProcessActivityCategory::Code:      return english ? L"Running code" : L"正在运行代码";
    case ProcessActivityCategory::WebSearch: return english ? L"Searching the web" : L"正在搜索网页";
    case ProcessActivityCategory::WebFetch:  return english ? L"Visiting web pages" : L"正在访问网页";
    case ProcessActivityCategory::Subagents: return english ? L"Coordinating subagents" : L"正在协调子智能体";
    case ProcessActivityCategory::Plan:      return english ? L"Updating the plan" : L"正在更新计划";
    case ProcessActivityCategory::Questions: return english ? L"Waiting for your action" : L"等待你的操作";
    case ProcessActivityCategory::Tools:
    case ProcessActivityCategory::Context:   return english ? L"Calling tools" : L"正在调用工具";
  }
  return english ? L"Analyzing the request" : L"正在分析请求";
}

std::wstring ProcessActivityCounts::formatPrepareVerb(ProcessActivityCategory cat, bool english) {
  switch (cat) {
    case ProcessActivityCategory::Read:      return english ? L"Preparing to read files" : L"准备读取文件";
    case ProcessActivityCategory::ReadImage: return english ? L"Preparing to read images" : L"准备读取图片";
    case ProcessActivityCategory::Search:    return english ? L"Preparing to search code" : L"准备搜索代码";
    case ProcessActivityCategory::Write:     return english ? L"Preparing to write files" : L"准备写入文件";
    case ProcessActivityCategory::Edit:      return english ? L"Preparing to edit files" : L"准备编辑文件";
    case ProcessActivityCategory::Commands:  return english ? L"Preparing to run commands" : L"准备运行命令";
    case ProcessActivityCategory::Code:      return english ? L"Preparing to run code" : L"准备运行代码";
    case ProcessActivityCategory::WebSearch: return english ? L"Preparing to search the web" : L"准备搜索网页";
    case ProcessActivityCategory::WebFetch:  return english ? L"Preparing to visit web pages" : L"准备访问网页";
    case ProcessActivityCategory::Subagents: return english ? L"Preparing to coordinate subagents" : L"准备协调子智能体";
    case ProcessActivityCategory::Plan:      return english ? L"Preparing to update the plan" : L"准备更新计划";
    case ProcessActivityCategory::Questions: return english ? L"Preparing questions" : L"准备向你提问";
    case ProcessActivityCategory::Tools:     return english ? L"Preparing to call tools" : L"准备调用工具";
    case ProcessActivityCategory::Thinking:
    case ProcessActivityCategory::Context:   return english ? L"Analyzing the request" : L"正在分析请求";
  }
  return english ? L"Analyzing the request" : L"正在分析请求";
}

std::wstring ProcessActivityCounts::formatThinkingNext(bool english) const {
  if (non_context_blocks <= 0) {
    return formatLiveVerb(ProcessActivityCategory::Thinking, english);
  }
  const std::wstring done = formatSummary(english);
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

std::wstring ProcessActivityCounts::formatSummary(bool english) const {
  // 对齐原版 step-process.ts：绝不展示数字计数，按频次降序取前 3 类自然语言合并
  std::vector<ProcessActivityCategory> ranked;
  for (size_t i = 1; i < static_cast<size_t>(ProcessActivityCategory::Context); ++i) {
    if (counts[i] > 0) ranked.push_back(static_cast<ProcessActivityCategory>(i));
  }
  if (ranked.empty()) {
    if (context_blocks > 0 && non_context_blocks == 0) {
      return doneCategoryLabel(ProcessActivityCategory::Context, english);
    }
    return doneCategoryLabel(ProcessActivityCategory::Thinking, english);
  }
  std::sort(ranked.begin(), ranked.end(), [&](ProcessActivityCategory a, ProcessActivityCategory b) {
    const int ca = counts[static_cast<size_t>(a)];
    const int cb = counts[static_cast<size_t>(b)];
    if (ca != cb) return ca > cb;
    return first_order[static_cast<size_t>(a)] < first_order[static_cast<size_t>(b)];
  });

  if (ranked.size() == 1) {
    return doneCategoryLabel(ranked[0], english);
  }
  if (ranked.size() == 2) {
    const std::wstring first = doneCategoryLabel(ranked[0], english);
    std::wstring second = doneCategoryLabel(ranked[1], english);
    if (english) {
      return first + L" and " + lowercaseFirstAscii(std::move(second));
    }
    if (!first.empty() && first[0] == L'已' && second.size() > 1 && second[0] == L'已') {
      second.erase(0, 1);
    }
    return first + L"并" + second;
  }

  std::wstring joined = doneCategoryLabel(ranked[0], english);
  const size_t cap = std::min<size_t>(ranked.size(), 3);
  for (size_t i = 1; i < cap; ++i) {
    std::wstring lbl = doneCategoryLabel(ranked[i], english);
    if (english) {
      joined += L", " + lowercaseFirstAscii(std::move(lbl));
    } else {
      joined += L"，" + lbl;
    }
  }
  if (ranked.size() > 3) {
    joined += english ? L", etc." : L"等";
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

// 传入 description 时必须为非空白字符串；省略则有效，由结果元数据决定是否为一次性 Bash
bool bashArgsAllowTerminal(const nlohmann::json& args) {
  if (!args.is_object()) return false;
  const auto it = args.find("description");
  if (it == args.end()) return true;
  if (!it->is_string()) return false;
  const auto& text = it->get_ref<const std::string&>();
  return !std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isspace(c) != 0; });
}

// 记录的工作区路径可能来自 Windows 本地或 Linux/macOS 远端，不能依赖宿主平台的 path::is_absolute
bool isAbsoluteRecordedPath(std::string_view raw) {
  if (raw.empty()) return false;
  if (raw.front() == '/' || raw.front() == '\\') return true;
  return raw.size() >= 3 && std::isalpha(static_cast<unsigned char>(raw[0])) != 0 && raw[1] == ':' &&
         (raw[2] == '/' || raw[2] == '\\');
}

// 原版只把记录绝对 cwd 的一次性 Bash 展示为终端；DSH-N 持久 Shell 也记录 cwd，
// 因此再排除 kind=persistent，避免为持久 Shell 推断一次性退出状态。
bool isSettledOneShotBash(const ChatDisplayItem& item, const nlohmann::json& meta) {
  if (item.tool_name != L"bash" || !meta.is_object()) return false;
  const auto cwd_it = meta.find("cwd");
  if (cwd_it == meta.end() || !cwd_it->is_string() || cwd_it->get_ref<const std::string&>().empty()) return false;
  if (!isAbsoluteRecordedPath(cwd_it->get_ref<const std::string&>())) return false;
  const auto kind_it = meta.find("kind");
  return kind_it == meta.end() || !kind_it->is_string() || kind_it->get<std::string>() != "persistent";
}

}  // namespace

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
                                         std::map<std::wstring, ChangedFileEntry>& turn_changed_files) {
  item.call_id = call_id;
  item.tool_name = utf::utf8ToWide(name);
  // 仅保留 UTF-8 入参，展开态按需转换，不再预分配冗余 UTF-16 item.body
  item.tool_args_utf8 = utf::capUtf8Prefix(raw_args, 32768);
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
  auto bindRelFile = [&]() {
    std::string fp = getStr("file_path");
    if (fp.empty()) fp = getStr("path");
    if (fp.empty()) fp = getStr("Path");
    item.tool_file_path = utf::utf8ToWide(stripWorkspacePrefixUtf8(fp, workspace_utf8));
    item.tool_summary = item.tool_file_path;
  };

  if (name == "read" || name == "read_file" || name == "view_file") {
    item.tool_variant = ToolVariant::Read;
    item.title = english ? L"Read" : L"读取文件";
    bindRelFile();
    item.diff_lang = guessEditorLanguage(item.tool_file_path);
    const int offset = getInt("offset", getInt("start_line", getInt("StartLine", 0)));
    const int limit = getInt("limit", 0);
    const int end_ln = getInt("end_line", getInt("EndLine", 0));
    if (offset > 0) {
      item.tool_line_start = static_cast<size_t>(offset);
      if (end_ln >= offset) item.tool_line_end = static_cast<size_t>(end_ln);
      else if (limit > 0) item.tool_line_end = static_cast<size_t>(offset + limit - 1);
      std::wstring range_tag = L" L" + std::to_wstring(item.tool_line_start);
      if (item.tool_line_end > item.tool_line_start) {
        range_tag += L"–" + std::to_wstring(item.tool_line_end);
      }
      item.tool_summary += range_tag;
    }
  } else if (name == "apply_patch") {
    item.tool_variant = ToolVariant::Patch;
    item.title = english ? L"Apply patch" : L"应用补丁";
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
      item.tool_file_path = item.patch_files.front().path;
      item.tool_line_start = item.patch_files.front().first_line;
      item.diff_lang = guessEditorLanguage(item.tool_file_path);
      if (item.patch_files.size() == 1) {
        item.tool_summary = item.patch_files.front().path;
      } else {
        item.tool_summary = item.patch_files.front().path + L" +" +
                            std::to_wstring(item.patch_files.size() - 1) +
                            (english ? L" files" : L" 个文件");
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
    item.title = english ? L"Edit" : L"编辑文件";
    bindRelFile();
    item.diff_lang = guessEditorLanguage(item.tool_file_path);
    item.diff_before_utf8 = utf::capUtf8Prefix(getStr("old_string").empty() ? getStr("Target") : getStr("old_string"), 65536);
    item.diff_after_utf8 = utf::capUtf8Prefix(getStr("new_string").empty() ? getStr("Replacement") : getStr("new_string"), 65536);
    if (recorded_diffs && !recorded_diffs->empty()) {
      if (!(*recorded_diffs)[0].old_text.empty()) item.diff_before_utf8 = (*recorded_diffs)[0].old_text;
      if (!(*recorded_diffs)[0].new_text.empty()) item.diff_after_utf8 = (*recorded_diffs)[0].new_text;
    }
    computeLineDiffCounts(item.diff_before_utf8, item.diff_after_utf8, item.diff_added, item.diff_removed);
    if (item.diff_after_utf8.size() >= 1024) {
      const size_t kb = std::max<size_t>(1, (item.diff_after_utf8.size() + 512) / 1024);
      item.tool_summary_suffix = std::to_wstring(kb) + L"KB";
    }
    mergeChangedFile(turn_changed_files, item.tool_file_path, item.diff_added, item.diff_removed,
                     false, false, {}, item.diff_before_utf8, item.diff_after_utf8);
  } else if (name == "write" || name == "write_file") {
    item.tool_variant = ToolVariant::Write;
    item.title = english ? L"Write" : L"写入文件";
    bindRelFile();
    item.diff_lang = guessEditorLanguage(item.tool_file_path);
    std::string content = getStr("content");
    if (content.empty()) content = getStr("Content");
    if (content.size() >= 1024) {
      const size_t kb = std::max<size_t>(1, (content.size() + 512) / 1024);
      item.tool_summary_suffix = std::to_wstring(kb) + L"KB";
    }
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
    item.title = is_grep ? (english ? L"Search code" : L"搜索代码") : (english ? L"Find files" : L"检索文件");
    std::string q = getStr("pattern");
    if (q.empty()) q = getStr("query");
    if (q.empty()) q = stripWorkspacePrefixUtf8(getStr("path"), workspace_utf8);
    item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(q, 84, "…"));
  } else if (name == "bash" || name == "pwsh" || name == "powershell" || name == "run_shell" || name == "run_command") {
    item.tool_variant = bashArgsAllowTerminal(a) ? ToolVariant::Bash : ToolVariant::Generic;
    item.title = english ? L"Run command" : L"运行命令";
    std::string cmd = getStr("command");
    if (cmd.empty()) cmd = getStr("cmd");
    if (cmd.empty()) cmd = getStr("CommandLine");
    const std::string desc = getStr("description");
    item.run_in_background = safeJsonBool(a, "run_in_background", false);
    item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(desc.empty() ? cmd : desc, 88, "…"));
  } else if (name == "run_code" || name == "cua_run_code") {
    item.tool_variant = ToolVariant::Code;
    item.title = english ? L"Run program" : L"执行程序";
    const std::string desc = getStr("description");
    const std::string code = getStr("code");
    item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(desc.empty() ? code : desc, 84, "…"));
  } else if (name == "read_image" || name == "view_image") {
    item.tool_variant = ToolVariant::Image;
    item.title = english ? L"View image" : L"查看图片";
    bindRelFile();
  } else if (name == "web_search" || name == "search_web" || name == "web_fetch" || name == "fetch_url") {
    item.tool_variant = ToolVariant::Web;
    item.title = (name.find("fetch") != std::string::npos)
                     ? (english ? L"Fetch page" : L"读取网页")
                     : (english ? L"Search web" : L"搜索网页");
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
    item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(q, 88, "…"));
  } else if (name == "subagent" || name == "spawn_subagent" || name == "subagent_fork" ||
             name == "fork_subagent" || name == "invoke_subagent" || name == "task" || name == "delegate") {
    item.tool_variant = ToolVariant::Subagent;
    const bool is_fork = (name == "subagent_fork" || name == "fork_subagent");
    item.title = is_fork ? (english ? L"Fork subagent" : L"分叉子代理")
                         : (english ? L"Subagent" : L"委派子代理");
    std::string role = getStr("role");
    if (role.empty()) role = getStr("name");
    if (role.empty()) role = getStr("agent_type");
    if (role.empty()) role = getStr("description");
    if (role.empty()) role = getStr("subagent_type");
    if (role.empty()) role = getStr("prompt");
    item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(role, 84, "…"));
  } else if (name == "team_task_create" || name == "team_task_list" ||
             name == "team_task_get" || name == "team_task_update") {
    item.tool_variant = ToolVariant::Todo;
    if (name == "team_task_create") {
      item.title = english ? L"Create shared task" : L"创建共享任务";
      item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(getStr("subject"), 84, "…"));
    } else if (name == "team_task_list") {
      item.title = english ? L"List shared tasks" : L"查看共享任务板";
      item.tool_summary = utf::utf8ToWide(getStr("status"));
    } else if (name == "team_task_get") {
      item.title = english ? L"Read shared task" : L"读取共享任务";
      item.tool_summary = utf::utf8ToWide(getStr("task_id"));
    } else {
      const std::string act = getStr("action");
      if (act == "claim") item.title = english ? L"Claim shared task" : L"认领共享任务";
      else if (act == "complete") item.title = english ? L"Complete shared task" : L"完成共享任务";
      else if (act == "reassign") item.title = english ? L"Reassign shared task" : L"分配共享任务";
      else if (act == "release") item.title = english ? L"Release shared task" : L"释放共享任务";
      else if (act == "reopen") item.title = english ? L"Reopen shared task" : L"重开共享任务";
      else if (act == "delete") item.title = english ? L"Delete shared task" : L"删除共享任务";
      else item.title = english ? L"Update shared task" : L"更新共享任务";
      item.tool_summary = utf::utf8ToWide(getStr("task_id"));
    }
  } else if (name == "ask_question" || name == "ask_user_question" || name == "user_question") {
    item.tool_variant = ToolVariant::Question;
    item.title = english ? L"Ask question" : L"向用户提问";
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
    item.title = english ? L"Task update" : L"任务进度更新";
  } else if (name == "timeline_tree") {
    item.tool_variant = ToolVariant::Todo;
    item.title = english ? L"Task tree" : L"任务树";
    if (a.is_object() && a.contains("title") && a["title"].is_string()) {
      item.tool_summary = utf::utf8ToWide(a["title"].get<std::string>());
    }
  } else if (name == "timeline_pull" || name == "timeline_read" || name == "timeline_reply") {
    item.tool_variant = ToolVariant::Todo;
    item.title = (name == "timeline_reply")
                     ? (english ? L"Reply discussion" : L"回复讨论")
                     : (english ? L"Read timeline" : L"查看时间线");
  } else if (name == "todo_write" || name == "update_todos") {
    item.tool_variant = ToolVariant::Todo;
    item.title = english ? L"Update todos" : L"更新待办清单";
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
      // 对齐原版 todo-row.tsx：展示完成进度 + 当前进行中项，并在后缀标出新增与新完成数
      const size_t tot = item.tool_todos.size();
      std::wstring prog = std::to_wstring(done_cnt) + L"/" + std::to_wstring(tot) +
                          (english ? L" completed" : L" 已完成");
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
    item.title = english ? L"Present files" : L"交付文件";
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
                            : (english ? L"0 files" : L"0 个文件");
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
    item.title = (english ? L"Tool · " : L"工具 · ") + utf::utf8ToWide(name);
    item.tool_summary = utf::utf8ToWide(utf::truncateUtf8Safe(collapsePreviewUtf8(raw_args, 68), 68, "…"));
  }
}

void ToolCardProjector::attachToolResult(const std::string& output_utf8,
                                         bool is_error,
                                         const nlohmann::json* result_meta,
                                         std::string_view workspace_utf8,
                                         ChatDisplayItem& item) {
  item.tool_done = true;
  item.is_error = item.is_error || is_error;
  if (!output_utf8.empty()) {
    if (!item.tool_output_utf8.empty()) item.tool_output_utf8.push_back('\n');
    // 内联预览上限 64KB UTF-8，展开态按需解码，避免数千历史步骤同时常驻双份 UTF-16 输出
    if (item.tool_output_utf8.size() < 65536) {
      item.tool_output_utf8.append(utf::capUtf8Prefix(output_utf8, 65536 - item.tool_output_utf8.size()));
    }
  }

  if (result_meta && result_meta->is_object()) {
    const auto& m = *result_meta;
    // 省略 description 的 Bash 仅在结果记录绝对 cwd（且非持久 Shell）时保留终端卡片
    if (item.tool_variant == ToolVariant::Bash) {
      nlohmann::json args = nlohmann::json::object();
      try {
        if (!item.tool_args_utf8.empty()) args = nlohmann::json::parse(item.tool_args_utf8);
      } catch (...) {
      }
      const bool omitted = args.is_object() && !args.contains("description");
      if (!bashArgsAllowTerminal(args) || (omitted && !isSettledOneShotBash(item, m))) {
        item.tool_variant = ToolVariant::Generic;
      }
    }
    if (m.contains("exitCode")) {
      if (m["exitCode"].is_number_integer()) {
        item.exit_code = m["exitCode"].get<int>();
        item.has_exit_code = true;
      } else if (m["exitCode"].is_null()) {
        item.null_exit_code = true;
      }
    } else if (m.contains("exit_code") && m["exit_code"].is_number_integer()) {
      item.exit_code = m["exit_code"].get<int>();
      item.has_exit_code = true;
    }
    if (m.contains("signal") && m["signal"].is_string() && !m["signal"].get_ref<const std::string&>().empty()) {
      item.exit_signal = utf::utf8ToWide(m["signal"].get<std::string>());
    }
    if (safeJsonBool(m, "background", false) || safeJsonBool(m, "runInBackground", false)) {
      item.run_in_background = true;
    }
    if (m.contains("childSessionId") && m["childSessionId"].is_string()) {
      item.subagent_session_id = m["childSessionId"].get<std::string>();
    } else if (m.contains("sessionId") && m["sessionId"].is_string()) {
      item.subagent_session_id = m["sessionId"].get<std::string>();
    }
    // 完整保留原版与原生工具结果 meta（含 sources/files/paths/lines/totalLines/qa/cardType/planReview/timeline），
    // 若运行中工作流已投影出含成员对象的 phases，避免被扁平字符串数组覆盖
    {
      nlohmann::json merged = m;
      if (item.tool_card_type == "workflow" && item.hasToolMeta()) {
        const nlohmann::json prev = item.parseToolMeta();
        if (prev.contains("phases") && prev["phases"].is_array() &&
            !prev["phases"].empty() && prev["phases"].front().is_object()) {
          const bool incoming_obj = merged.contains("phases") && merged["phases"].is_array() &&
                                    !merged["phases"].empty() && merged["phases"].front().is_object();
          if (!incoming_obj) merged["phases"] = prev["phases"];
        }
      }
      // diffs 已拆入 item.diff_before_utf8/diff_after_utf8 与 TurnTail.changed_files，避免在 tool_meta_json 重复存储
      merged.erase("diffs");
      item.setToolMeta(merged);
      if (item.tool_variant == ToolVariant::Web && merged.contains("url") && merged["url"].is_string()) {
        item.tool_web_url = utf::utf8ToWide(merged["url"].get<std::string>());
      }
    }
    // 解析 DSH-N 原生 ask_user_question 结果（meta.qa 数组）
    if (item.tool_variant == ToolVariant::Question && !item.questions.empty() &&
        m.contains("qa") && m["qa"].is_array()) {
      for (size_t qi = 0; qi < m["qa"].size() && qi < item.questions.size(); ++qi) {
        const auto& qa = m["qa"][qi];
        if (!qa.is_object()) continue;
        auto& qe = item.questions[qi];
        auto applyChoice = [&](const std::wstring& c) {
          if (c.empty()) return;
          bool matched = false;
          for (auto& opt : qe.options) {
            if (opt.label == c) {
              opt.selected = true;
              matched = true;
            }
          }
          if (!matched) {
            if (!qe.custom_answer.empty()) qe.custom_answer += L", ";
            qe.custom_answer += c;
          }
        };
        if (qa.contains("selected") && qa["selected"].is_array()) {
          for (const auto& s : qa["selected"]) {
            if (s.is_string()) applyChoice(utf::utf8ToWide(s.get<std::string>()));
          }
        }
        if (qa.contains("answers") && qa["answers"].is_array()) {
          for (const auto& s : qa["answers"]) {
            if (s.is_string()) applyChoice(utf::utf8ToWide(s.get<std::string>()));
          }
        }
        if (qa.contains("answer") && qa["answer"].is_string()) {
          applyChoice(utf::utf8ToWide(qa["answer"].get<std::string>()));
        }
        if (qa.contains("custom") && qa["custom"].is_string() && !qa["custom"].get_ref<const std::string&>().empty()) {
          if (!qe.custom_answer.empty()) qe.custom_answer += L", ";
          qe.custom_answer += utf::utf8ToWide(qa["custom"].get<std::string>());
        }
      }
    }
    if (m.contains("timeline") && m["timeline"].is_object()) {
      const auto& tl = m["timeline"];
      const std::string t_title = safeJsonStr(tl, "title");
      const double b = std::clamp(safeJsonDouble(tl, "before", 0.0), 0.0, 1.0);
      const double a = std::clamp(safeJsonDouble(tl, "after", 0.0), 0.0, 1.0);
      auto fmtPct = [](double v) -> std::string {
        double p = std::min(v * 100.0, v < 1.0 ? 99.99 : 100.0);
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%.2f%%", p);
        return buf;
      };
      const std::string bs = fmtPct(b), as = fmtPct(a);
      const std::string delta = (bs == as) ? as : (bs + " → " + as);
      item.tool_summary = utf::utf8ToWide(t_title.empty() ? delta : (t_title + "  " + delta));
    }
  }

  // 解析原版 DSH ask_user_question tool/result JSON（{"answers":[{"id","selected","custom"}]} 或 object map）
  if (item.tool_variant == ToolVariant::Question && !item.questions.empty() && !output_utf8.empty()) {
    try {
      const auto pj = nlohmann::json::parse(output_utf8);
      if (pj.is_object() && pj.contains("answers")) {
        if (pj["answers"].is_object()) {
          attachQuestionAnswers(pj, item);
        } else if (pj["answers"].is_array()) {
          for (size_t i = 0; i < pj["answers"].size() && i < item.questions.size(); ++i) {
            const auto& aj = pj["answers"][i];
            if (!aj.is_object()) continue;
            auto& qe = item.questions[i];
            if (aj.contains("selected") && aj["selected"].is_array()) {
              for (const auto& s : aj["selected"]) {
                if (!s.is_string()) continue;
                const std::wstring sw = utf::utf8ToWide(s.get<std::string>());
                for (auto& opt : qe.options) {
                  if (opt.label == sw) opt.selected = true;
                }
              }
            }
            if (aj.contains("custom") && aj["custom"].is_string() && !aj["custom"].get_ref<const std::string&>().empty()) {
              qe.custom_answer = utf::utf8ToWide(aj["custom"].get<std::string>());
            }
          }
        }
      }
    } catch (...) {
    }
  }

  // 从终端输出文本提取退出码、信号中止标记（[killed by signal: SIGTERM]）与空退出码（[exit code: null]）
  if (item.tool_variant == ToolVariant::Bash && !item.tool_output_utf8.empty()) {
    if (item.exit_signal.empty()) {
      const size_t sp = item.tool_output_utf8.rfind("[killed by signal: ");
      if (sp != std::string::npos) {
        const size_t sb = sp + 19;
        const size_t se = item.tool_output_utf8.find(']', sb);
        if (se != std::string::npos && se > sb) {
          item.exit_signal = utf::utf8ToWide(item.tool_output_utf8.substr(sb, se - sb));
        }
      }
    }
    if (!item.has_exit_code && item.tool_output_utf8.rfind("[exit code: null]") != std::string::npos) {
      item.null_exit_code = true;
    }
    if (!item.has_exit_code && !item.null_exit_code) {
      for (const char* marker : {"Exit code: ", "exit code: ", "Exit Code: ", "[exit:"}) {
        const size_t pos = item.tool_output_utf8.rfind(marker);
        if (pos != std::string::npos) {
          char* end_p = nullptr;
          const long code = std::strtol(item.tool_output_utf8.c_str() + pos + std::strlen(marker), &end_p, 10);
          if (end_p != item.tool_output_utf8.c_str() + pos + std::strlen(marker)) {
            item.exit_code = static_cast<int>(code);
            item.has_exit_code = true;
            break;
          }
        }
      }
    }
  }

  // 失败工具首行错误摘要（对齐原版 ToolRow errorSummary：折叠态直接展示失败首行原因）
  if (item.is_error && !item.tool_output_utf8.empty()) {
    size_t pos = 0;
    while (pos < item.tool_output_utf8.size()) {
      size_t eol = item.tool_output_utf8.find('\n', pos);
      if (eol == std::string::npos) eol = item.tool_output_utf8.size();
      std::string_view sv(item.tool_output_utf8.data() + pos, eol - pos);
      while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) sv.remove_prefix(1);
      while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) sv.remove_suffix(1);
      if (!sv.empty()) {
        item.tool_error_summary = utf::utf8ToWide(utf::truncateUtf8Safe(sv, 120, "…"));
        break;
      }
      pos = (eol < item.tool_output_utf8.size()) ? (eol + 1) : item.tool_output_utf8.size();
    }
  }
  (void)workspace_utf8;
}

void ToolCardProjector::attachQuestionAnswers(const nlohmann::json& answer_data,
                                              ChatDisplayItem& item) {
  if (!answer_data.is_object() || item.questions.empty()) return;
  const nlohmann::json* ans_map = nullptr;
  if (answer_data.contains("answers") && answer_data["answers"].is_object()) {
    ans_map = &answer_data["answers"];
  }
  if (!ans_map) return;

  for (auto& qe : item.questions) {
    const std::string q_utf8 = utf::wideToUtf8(qe.question);
    const std::string h_utf8 = utf::wideToUtf8(qe.header);
    const nlohmann::json* val = nullptr;
    if (ans_map->contains(q_utf8)) val = &(*ans_map)[q_utf8];
    else if (!h_utf8.empty() && ans_map->contains(h_utf8)) val = &(*ans_map)[h_utf8];
    if (!val) continue;

    std::vector<std::wstring> chosen;
    if (val->is_string()) {
      chosen.push_back(utf::utf8ToWide(val->get<std::string>()));
    } else if (val->is_array()) {
      for (const auto& elem : *val) {
        if (elem.is_string()) chosen.push_back(utf::utf8ToWide(elem.get<std::string>()));
      }
    }
    for (const auto& c : chosen) {
      bool matched = false;
      for (auto& opt : qe.options) {
        if (opt.label == c) {
          opt.selected = true;
          matched = true;
        }
      }
      if (!matched && !c.empty()) {
        if (!qe.custom_answer.empty()) qe.custom_answer += L", ";
        qe.custom_answer += c;
      }
    }
  }
}

}  // namespace dsh::ui
