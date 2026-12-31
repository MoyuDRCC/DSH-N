#include "ui/views/chat/tool_card_blocks.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/theme/motion_primitives.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <cstdlib>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace dsh::ui {

namespace {

// 轻量 ANSI SGR 终端着色段（将 \x1b[...m 转义序列映射至自适应亮暗主题的语义色 Token，自动剥离控制码）
struct AnsiSpan {
  std::wstring text;
  el::TokenId color_tok = el::Tk::kColorTextRegular;
  bool bold = false;
};

struct AnsiLine {
  std::vector<AnsiSpan> spans;
};

el::TokenId ansiSgrToken(int code) {
  switch (code) {
    case 31: case 91: return el::Tk::kColorDanger;
    case 32: case 92: return el::Tk::kColorSuccess;
    case 33: case 93: return el::Tk::kColorWarning;
    case 34: case 94: case 35: case 95: case 36: case 96: return el::Tk::kColorPrimary;
    case 90: return el::Tk::kColorTextPlaceholder;
    case 30: case 37: case 97: return el::Tk::kColorTextPrimary;
    default: return el::Tk::kColorTextRegular;
  }
}

struct AnsiReplayResult {
  std::vector<AnsiLine> lines;
  size_t total_lines = 0;
  std::wstring plain_text;
};

el::TokenId ansi256ColorToken(int idx) {
  if (idx < 8) return ansiSgrToken(30 + idx);
  if (idx < 16) return ansiSgrToken(90 + (idx - 8));
  if (idx >= 232) return (idx < 244) ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextPrimary;
  // 216 色 RGB 立方体（16..231）按主色调映射到主题语义色
  const int c = idx - 16;
  const int r = c / 36;
  const int g = (c / 6) % 6;
  const int b = c % 6;
  if (r >= 3 && g <= 1 && b <= 1) return el::Tk::kColorDanger;
  if (g >= 3 && r <= 2 && b <= 2) return el::Tk::kColorSuccess;
  if (r >= 3 && g >= 3 && b <= 2) return el::Tk::kColorWarning;
  if (b >= 3 || (g >= 3 && b >= 3)) return el::Tk::kColorPrimary;
  return (r + g + b <= 4) ? el::Tk::kColorTextPlaceholder : el::Tk::kColorTextRegular;
}

// 完整终端光标回放 ANSI 解析（支持 \r 覆盖、\b 退格、CSI K 擦除、OSC 剥离、标准/256 色/dim/粗体，保留尾部 400 行与干净纯文本）
AnsiReplayResult parseAnsiLines(const std::wstring& raw, size_t max_tail_lines = 400) {
  struct AnsiCell {
    wchar_t ch = L' ';
    el::TokenId tok = el::Tk::kColorTextRegular;
    bool bold = false;
    bool dim = false;
  };
  AnsiReplayResult res;
  std::deque<AnsiLine> tail_lines;
  std::vector<AnsiCell> cur_cells;
  size_t cursor = 0;
  el::TokenId cur_tok = el::Tk::kColorTextRegular;
  bool bold = false;
  bool dim = false;

  auto flushLine = [&]() {
    if (res.total_lines > 0) res.plain_text.push_back(L'\n');
    AnsiLine ln;
    for (const auto& cell : cur_cells) {
      res.plain_text.push_back(cell.ch);
      const el::TokenId eff_tok = cell.dim ? el::Tk::kColorTextPlaceholder : cell.tok;
      if (!ln.spans.empty() && ln.spans.back().color_tok == eff_tok && ln.spans.back().bold == cell.bold) {
        ln.spans.back().text.push_back(cell.ch);
      } else {
        ln.spans.push_back({std::wstring(1, cell.ch), eff_tok, cell.bold});
      }
    }
    ++res.total_lines;
    tail_lines.push_back(std::move(ln));
    if (tail_lines.size() > max_tail_lines) tail_lines.pop_front();
    cur_cells.clear();
    cursor = 0;
  };

  for (size_t i = 0; i < raw.size(); ++i) {
    const wchar_t ch = raw[i];
    if (ch == L'\r') {
      if (i + 1 < raw.size() && raw[i + 1] == L'\n') continue;
      cursor = 0;
      continue;
    }
    if (ch == L'\b') {
      if (cursor > 0) --cursor;
      continue;
    }
    if (ch == L'\n') {
      flushLine();
      continue;
    }
    if (ch == L'\x1b' && i + 1 < raw.size()) {
      // 剥离 OSC 序列（\x1b]...\x07 或 \x1b]...\x1b\）
      if (raw[i + 1] == L']') {
        size_t j = i + 2;
        while (j < raw.size()) {
          if (raw[j] == L'\x07') break;
          if (raw[j] == L'\x1b' && j + 1 < raw.size() && raw[j + 1] == L'\\') { ++j; break; }
          ++j;
        }
        i = j;
        continue;
      }
      if (raw[i + 1] == L'[') {
        size_t j = i + 2;
        while (j < raw.size() && !((raw[j] >= L'@' && raw[j] <= L'~'))) ++j;
        if (j < raw.size()) {
          const wchar_t cmd = raw[j];
          const std::wstring seq = raw.substr(i + 2, j - (i + 2));
          if (cmd == L'K') {
            int mode = 0;
            try { mode = seq.empty() ? 0 : std::stoi(seq); } catch (...) { mode = 0; }
            if (mode == 0 && cursor < cur_cells.size()) {
              cur_cells.resize(cursor);
            } else if (mode == 1) {
              const size_t end_k = std::min(cursor + 1, cur_cells.size());
              for (size_t k = 0; k < end_k; ++k) cur_cells[k] = AnsiCell{};
            } else if (mode == 2) {
              cur_cells.clear();
            }
          } else if (cmd == L'm') {
            if (seq.empty() || seq == L"0") {
              cur_tok = el::Tk::kColorTextRegular;
              bold = false;
              dim = false;
            } else {
              std::vector<int> codes;
              size_t pos = 0;
              while (pos <= seq.size()) {
                const size_t semi = seq.find(L';', pos);
                const std::wstring tok = seq.substr(pos, semi == std::wstring::npos ? semi : semi - pos);
                int code = 0;
                try { code = tok.empty() ? 0 : std::stoi(tok); } catch (...) { code = 0; }
                codes.push_back(code);
                if (semi == std::wstring::npos) break;
                pos = semi + 1;
              }
              for (size_t ci = 0; ci < codes.size(); ++ci) {
                const int code = codes[ci];
                if (code == 0) { cur_tok = el::Tk::kColorTextRegular; bold = false; dim = false; }
                else if (code == 1) { bold = true; }
                else if (code == 2) { dim = true; }
                else if (code == 22) { bold = false; dim = false; }
                else if (code == 39) { cur_tok = el::Tk::kColorTextRegular; }
                else if (code == 38 && ci + 2 < codes.size() && codes[ci + 1] == 5) {
                  cur_tok = ansi256ColorToken(codes[ci + 2]);
                  ci += 2;
                } else if (code == 38 && ci + 4 < codes.size() && codes[ci + 1] == 2) {
                  ci += 4;
                } else if (code == 48 && ci + 2 < codes.size() && codes[ci + 1] == 5) {
                  ci += 2;
                } else if (code == 48 && ci + 4 < codes.size() && codes[ci + 1] == 2) {
                  ci += 4;
                } else if ((code >= 30 && code <= 37) || (code >= 90 && code <= 97)) {
                  cur_tok = ansiSgrToken(code);
                }
              }
            }
          }
        }
        i = j;
        continue;
      }
    }
    if (cursor > cur_cells.size()) {
      cur_cells.resize(cursor, AnsiCell{});
    }
    if (cursor < cur_cells.size()) {
      cur_cells[cursor] = AnsiCell{ch, cur_tok, bold, dim};
    } else {
      cur_cells.push_back(AnsiCell{ch, cur_tok, bold, dim});
    }
    ++cursor;
  }
  if (!cur_cells.empty() || tail_lines.empty()) flushLine();
  res.lines.assign(std::make_move_iterator(tail_lines.begin()), std::make_move_iterator(tail_lines.end()));
  return res;
}

// 尝试从 JSON 字符串提取命令与 cwd
struct ParsedBashArgs {
  std::wstring command;
  std::wstring cwd_label;
};

ParsedBashArgs parseBashArgs(const std::string& args_utf8, const std::wstring& fallback_w) {
  ParsedBashArgs res;
  res.command = fallback_w;
  if (args_utf8.empty() || args_utf8.front() != '{') return res;
  try {
    const auto j = nlohmann::json::parse(args_utf8);
    if (j.is_object()) {
      if (j.contains("command") && j["command"].is_string()) {
        res.command = utf::utf8ToWide(j["command"].get<std::string>());
      } else if (j.contains("cmd") && j["cmd"].is_string()) {
        res.command = utf::utf8ToWide(j["cmd"].get<std::string>());
      } else if (j.contains("CommandLine") && j["CommandLine"].is_string()) {
        res.command = utf::utf8ToWide(j["CommandLine"].get<std::string>());
      }
      std::string cw;
      if (j.contains("cwd") && j["cwd"].is_string()) {
        cw = j["cwd"].get<std::string>();
      } else if (j.contains("workdir") && j["workdir"].is_string()) {
        cw = j["workdir"].get<std::string>();
      }
      if (!cw.empty()) {
        {
          // 跨平台工作目录折叠为目录名或 ~
          std::filesystem::path p(utf::utf8ToWide(cw));
          std::filesystem::path home_p;
#ifdef _WIN32
          if (const wchar_t* home_env = _wgetenv(L"USERPROFILE"); home_env && *home_env) {
            home_p = home_env;
          }
#else
          if (const char* home_env = std::getenv("HOME"); home_env && *home_env) {
            home_p = utf::utf8ToWide(home_env);
          }
#endif
          if (!home_p.empty() && home_p == p) {
            res.cwd_label = L"~";
          } else {
            const std::wstring leaf = p.filename().wstring();
            res.cwd_label = leaf.empty() ? p.wstring() : leaf;
          }
        }
      }
    }
  } catch (...) {}
  return res;
}

}  // namespace

std::optional<SubCallActivity> sharedSubCallActivity(const std::vector<ToolSubCallView>& sub_calls) {
  static const std::unordered_map<std::wstring_view, SubCallActivity> kMap = {
      {L"read", SubCallActivity::Read}, {L"read_image", SubCallActivity::Read},
      {L"grep", SubCallActivity::Search}, {L"glob", SubCallActivity::Search}, {L"lsp", SubCallActivity::Search},
      {L"write", SubCallActivity::Edit}, {L"edit", SubCallActivity::Edit},
      {L"apply_patch", SubCallActivity::Edit}, {L"str_replace_editor", SubCallActivity::Edit},
      {L"document_render", SubCallActivity::Edit}, {L"document_convert", SubCallActivity::Edit},
      {L"document_recalculate", SubCallActivity::Edit}, {L"office_render", SubCallActivity::Edit},
      {L"office_convert", SubCallActivity::Edit}, {L"office_recalculate", SubCallActivity::Edit},
      {L"bash", SubCallActivity::Commands}, {L"pwsh", SubCallActivity::Commands},
      {L"powershell", SubCallActivity::Commands}, {L"run_shell", SubCallActivity::Commands},
      {L"exec_command", SubCallActivity::Commands}, {L"write_stdin", SubCallActivity::Commands},
      {L"terminal_open", SubCallActivity::Commands}, {L"terminal_read", SubCallActivity::Commands},
      {L"terminal_send", SubCallActivity::Commands}, {L"terminal_list", SubCallActivity::Commands},
      {L"terminal_signal", SubCallActivity::Commands}, {L"terminal_close", SubCallActivity::Commands},
      {L"user_terminal_list", SubCallActivity::Commands}, {L"user_terminal_read", SubCallActivity::Commands},
      {L"run_code", SubCallActivity::Commands}, {L"cua_run_code", SubCallActivity::Commands},
      {L"web_search", SubCallActivity::Web}, {L"web_fetch", SubCallActivity::Web},
      {L"subagent", SubCallActivity::Agents}, {L"list_subagent_models", SubCallActivity::Agents},
      {L"list_agents", SubCallActivity::Agents}, {L"send_message", SubCallActivity::Agents},
      {L"session_send_message", SubCallActivity::Agents}, {L"interrupt_agent", SubCallActivity::Agents},
      {L"wait_agent", SubCallActivity::Agents}, {L"spawn_teammate", SubCallActivity::Agents},
      {L"todo_write", SubCallActivity::Plan}, {L"create_goal", SubCallActivity::Plan},
      {L"get_goal", SubCallActivity::Plan}, {L"update_goal", SubCallActivity::Plan},
      {L"exit_plan_mode", SubCallActivity::Plan}, {L"team_task_create", SubCallActivity::Plan},
      {L"team_task_get", SubCallActivity::Plan}, {L"team_task_update", SubCallActivity::Plan},
      {L"team_task_list", SubCallActivity::Plan}, {L"timeline_pull", SubCallActivity::Plan},
      {L"timeline_read", SubCallActivity::Plan}, {L"timeline_reply", SubCallActivity::Plan},
      {L"timeline_tasks", SubCallActivity::Plan}, {L"timeline_tree", SubCallActivity::Plan},
      {L"ask_user_question", SubCallActivity::Questions}, {L"request_user_input", SubCallActivity::Questions},
      {L"schedule_create", SubCallActivity::Tasks}, {L"schedule_list", SubCallActivity::Tasks},
      {L"schedule_view", SubCallActivity::Tasks}, {L"schedule_edit", SubCallActivity::Tasks},
      {L"schedule_delete", SubCallActivity::Tasks}, {L"schedule_update", SubCallActivity::Tasks},
      {L"job_list", SubCallActivity::Tasks}, {L"job_output", SubCallActivity::Tasks}, {L"job_kill", SubCallActivity::Tasks},
      {L"session_event_read", SubCallActivity::Sessions}, {L"session_event_search", SubCallActivity::Sessions},
      {L"session_event_trace", SubCallActivity::Sessions}, {L"session_search", SubCallActivity::Sessions},
      {L"session_trace", SubCallActivity::Sessions}, {L"list_session", SubCallActivity::Sessions},
      {L"list_workspace", SubCallActivity::Sessions},
      {L"cua", SubCallActivity::Computer}, {L"computer_use", SubCallActivity::Computer},
      {L"stagehand_act", SubCallActivity::Browser}, {L"stagehand_extract", SubCallActivity::Browser},
      {L"stagehand_navigate", SubCallActivity::Browser}, {L"stagehand_observe", SubCallActivity::Browser},
      {L"stagehand_screenshot", SubCallActivity::Browser}, {L"stagehand_tabs", SubCallActivity::Browser},
      {L"im_history", SubCallActivity::Messages}, {L"im_members", SubCallActivity::Messages},
      {L"im_read", SubCallActivity::Messages}, {L"im_read_file", SubCallActivity::Messages},
      {L"im_read_image", SubCallActivity::Messages}, {L"im_reply", SubCallActivity::Messages},
      {L"im_send", SubCallActivity::Messages}, {L"im_send_file", SubCallActivity::Messages},
      {L"skill", SubCallActivity::Skills},
      {L"present", SubCallActivity::Deliverables},
      {L"plugin_manager", SubCallActivity::Plugins}, {L"plugin_market", SubCallActivity::Plugins},
      {L"cordis_define", SubCallActivity::Plugins}, {L"cordis_run", SubCallActivity::Plugins},
      {L"cordis_stop", SubCallActivity::Plugins}, {L"cordis_undefine", SubCallActivity::Plugins},
      {L"cordis_inspect", SubCallActivity::Plugins}, {L"cordis_inspect_list", SubCallActivity::Plugins},
      {L"cordis_inspect_query", SubCallActivity::Plugins}, {L"cordis_inspect_self", SubCallActivity::Plugins},
      {L"cordis_package_inspect", SubCallActivity::Plugins}, {L"cordis_runtime_inspect", SubCallActivity::Plugins},
  };
  std::optional<SubCallActivity> shared;
  for (const auto& sc : sub_calls) {
    std::optional<SubCallActivity> act;
    if (auto it = kMap.find(sc.name); it != kMap.end()) act = it->second;
    else if (sc.name.starts_with(L"subagent_")) act = SubCallActivity::Agents;
    if (!act.has_value() || (shared.has_value() && *shared != *act)) return std::nullopt;
    shared = act;
  }
  return shared;
}

std::wstring localizeSubCallActivity(SubCallActivity act, bool english, const TrFn& tr) {
  switch (act) {
    case SubCallActivity::Read:         return trText(tr, english, L"读取文件", L"Read file");
    case SubCallActivity::Search:       return trText(tr, english, L"查找文本", L"Find text");
    case SubCallActivity::Edit:         return trText(tr, english, L"编辑文件", L"Edit file");
    case SubCallActivity::Commands:     return trText(tr, english, L"运行命令", L"Run command");
    case SubCallActivity::Web:          return trText(tr, english, L"联网", L"Web");
    case SubCallActivity::Agents:       return trText(tr, english, L"子智能体", L"Subagent");
    case SubCallActivity::Plan:         return trText(tr, english, L"计划", L"Plan");
    case SubCallActivity::Questions:    return trText(tr, english, L"提问", L"Ask question");
    case SubCallActivity::Tasks:        return trText(tr, english, L"管理任务", L"Manage tasks");
    case SubCallActivity::Sessions:     return trText(tr, english, L"读取会话", L"Read session");
    case SubCallActivity::Computer:     return trText(tr, english, L"操作电脑", L"Computer use");
    case SubCallActivity::Browser:      return trText(tr, english, L"操作浏览器", L"Browser use");
    case SubCallActivity::Messages:     return trText(tr, english, L"消息", L"Message");
    case SubCallActivity::Skills:       return trText(tr, english, L"加载技能", L"Load skill");
    case SubCallActivity::Deliverables: return trText(tr, english, L"交付文件", L"Present file");
    case SubCallActivity::Plugins:      return trText(tr, english, L"管理插件", L"Manage plugin");
  }
  return trText(tr, english, L"工具调用", L"Tool call");
}

void renderSubCallActivityIcon(SubCallActivity act, float size, el::Color color) {
  switch (act) {
    case SubCallActivity::Read:         renderDshIcon(DshIcon::BrowseDoc, size, color); return;
    case SubCallActivity::Search:
    case SubCallActivity::Sessions:     renderDshIcon(DshIcon::Search, size, color); return;
    case SubCallActivity::Edit:         renderDshIcon(DshIcon::EditPen, size, color); return;
    case SubCallActivity::Commands:     renderDshIcon(DshIcon::TerminalPrompt, size, color); return;
    case SubCallActivity::Web:          renderDshIcon(DshIcon::GlobeBrowser, size, color); return;
    case SubCallActivity::Agents:       renderDshIcon(DshIcon::UsersOutline, size, color); return;
    case SubCallActivity::Plan:         renderDshIcon(DshIcon::Checklist, size, color); return;
    case SubCallActivity::Questions:    renderDshIcon(DshIcon::HelpCircle, size, color); return;
    case SubCallActivity::Tasks:        renderDshIcon(DshIcon::CalendarClock, size, color); return;
    case SubCallActivity::Computer:
    case SubCallActivity::Browser:      renderDshIcon(DshIcon::CursorPointer, size, color); return;
    case SubCallActivity::Deliverables: renderDshIcon(DshIcon::DeliverDoc, size, color); return;
    case SubCallActivity::Plugins:      renderDshIcon(DshIcon::CordisPlugin, size, color); return;
    case SubCallActivity::Skills:       renderDshIcon(DshIcon::SkillDoc, size, color); return;
    case SubCallActivity::Messages:     renderDshIcon(DshIcon::Sparkle, size, color); return;
  }
}

std::wstring localizeSubCallTitle(std::wstring_view wire_name, bool english, const TrFn& tr) {
  if (wire_name == L"read") return trText(tr, english, L"读取", L"Read");
  if (wire_name == L"read_image") return trText(tr, english, L"读取图片", L"Read image");
  if (wire_name == L"grep") return trText(tr, english, L"搜索文件内容", L"Grep");
  if (wire_name == L"glob") return trText(tr, english, L"查找文件", L"Glob");
  if (wire_name == L"write") return trText(tr, english, L"写入", L"Write");
  if (wire_name == L"edit" || wire_name == L"apply_patch") return trText(tr, english, L"编辑", L"Edit");
  if (wire_name == L"bash" || wire_name == L"pwsh" || wire_name == L"powershell" ||
      wire_name == L"exec_command" || wire_name == L"run_shell") {
    return trText(tr, english, L"运行命令", L"Bash");
  }
  if (wire_name == L"web_search") return trText(tr, english, L"网页搜索", L"Search");
  if (wire_name == L"web_fetch") return trText(tr, english, L"网页获取", L"Fetch");
  if (wire_name == L"run_code" || wire_name == L"cua_run_code") return trText(tr, english, L"源代码", L"Source code");
  if (wire_name == L"timeline_tasks") return trText(tr, english, L"任务进度更新", L"Task progress");
  if (wire_name == L"timeline_tree") return trText(tr, english, L"任务树", L"Task tree");
  if (wire_name == L"timeline_pull" || wire_name == L"timeline_read") {
    return trText(tr, english, L"查看时间线", L"Read timeline");
  }
  if (wire_name == L"timeline_reply") return trText(tr, english, L"回复批注", L"Reply annotation");
  if (wire_name == L"todo_write") return trText(tr, english, L"更新待办", L"Update todos");
  return std::wstring(wire_name);
}

void renderStatusPillBadge(std::wstring_view text, el::Color dot_col, const DshPalette& pal) {
  el::FontSpec ef = el::Tok::font(el::Tk::kFontBase);
  ef.size = 11.f;
  ef.weight = 400;
  ef.lineHeight = 14.f;
  const bool has_dot = (dot_col.a() > 0);
  const float txt_w = std::ceil(el::measureText(std::wstring(text), ef, 1000.f, false).w);
  const float pill_w = txt_w + (has_dot ? 22.f : 14.f);
  el::ui::Row(
      el::Mod().fixedWidth(pill_w + 2.f).padding(2.f, 0.f, 0.f, 0.f).alignItems(el::Align::Center),
      [&]() {
        el::ui::Row(
            el::Mod()
                .fixedWidth(pill_w)
                .fixedHeight(18.f)
                .padding(6.f, 0.f)
                .gapSize(5.f)
                .background(pal.bg_hover)
                .radius(999.f)
                .alignItems(el::Align::Center)
                .justifyContent(has_dot ? el::Justify::Start : el::Justify::Center),
            [&]() {
              if (has_dot) {
                el::ui::Box(el::Mod().fixedWidth(4.f).fixedHeight(4.f).radius(2.f).background(dot_col));
              }
              el::ui::TextProps ep{text, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              ep.fontSpec = &ef;
              ep.wrap = false;
              el::ui::Text(ep);
            });
      });
}

void renderExitCodeBadge(int exit_code, const DshPalette& pal, bool english, const TrFn& tr) {
  const std::wstring ec_s = trTextSub(tr, english, L"退出码 {code}", L"exit code {code}",
                                       L"{code}", std::to_wstring(exit_code));
  renderStatusPillBadge(ec_s, pal.danger, pal);
}

void renderReadToolBlock(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const std::wstring& out_w,
                         const DshPalette& pal) {
  auto expanded_st = el::ui::UseState(false);
  auto wrap_st = el::ui::UseState(false);

  // 解析 read 工具输出：剥离每行前置 "  123\t" / "  123|" 行号与尾部 "[Showing lines ...]" 说明
  std::vector<std::wstring> clean_lines;
  std::wstring notice_line;
  size_t detected_start = item.tool_line_start > 0 ? item.tool_line_start : 1u;
  bool got_first_num = false;

  size_t pos = 0;
  while (pos <= out_w.size()) {
    const size_t nl = out_w.find(L'\n', pos);
    std::wstring line = out_w.substr(pos, nl == std::wstring::npos ? nl : nl - pos);
    if (!line.empty() && line.back() == L'\r') line.pop_back();
    const bool is_last = (nl == std::wstring::npos);

    // 检测尾部截断/范围提示行
    if (is_last && !line.empty() &&
        (line.starts_with(L"[Showing lines") || line.starts_with(L"(End of file") ||
         line.starts_with(L"[Truncated"))) {
      notice_line = line;
      break;
    }

    // 剥离前置行号 "^\s*\d+(\t|\| ?)"
    size_t k = 0;
    while (k < line.size() && line[k] == L' ') ++k;
    const size_t d0 = k;
    while (k < line.size() && std::iswdigit(line[k])) ++k;
    if (k > d0 && k < line.size() && (line[k] == L'\t' || line[k] == L'|')) {
      if (!got_first_num) {
        try {
          const size_t n = static_cast<size_t>(std::stoull(line.substr(d0, k - d0)));
          if (n > 0) detected_start = n;
        } catch (...) {}
        got_first_num = true;
      }
      size_t content_off = k + 1;
      if (line[k] == L'|' && content_off < line.size() && line[content_off] == L' ') ++content_off;
      clean_lines.push_back(line.substr(content_off));
    } else {
      clean_lines.push_back(std::move(line));
    }

    if (is_last) break;
    pos = nl + 1;
  }
  while (!clean_lines.empty() && clean_lines.back().empty() && !notice_line.empty()) {
    clean_lines.pop_back();
  }

  // 构建纯净全文用于复制
  std::wstring full_clean;
  for (size_t i = 0; i < clean_lines.size(); ++i) {
    if (i > 0) full_clean.push_back(L'\n');
    full_clean += clean_lines[i];
  }

  // CHAT_READ_MAX_LINES=8，折叠取头 4 + 尾 4
  constexpr size_t kFoldHead = 4;
  constexpr size_t kFoldTail = 4;
  const size_t total = clean_lines.size();
  const bool need_fold = (total > kFoldHead + kFoldTail);
  const bool is_expanded = !need_fold || expanded_st.get();
  const bool is_wrapped = wrap_st.get();
  const float code_fs = static_cast<float>(ctrl->codeFontSizePx());

  // 计算文件总行数（若 meta 携带，直接读取投影期提取的热字段）
  const int meta_total_lines = item.tool_total_lines;
  std::wstring window_hdr;
  if (meta_total_lines > 0 && static_cast<size_t>(meta_total_lines) > total) {
    std::wstring hdr = std::wstring(ctrl->tr(L"显示 {shown} / {total} 行",
                                              L"Showing {shown} of {total} lines"));
    hdr = replaceWideToken(std::move(hdr), L"{shown}", std::to_wstring(total));
    window_hdr = replaceWideToken(std::move(hdr), L"{total}", std::to_wstring(meta_total_lines));
  }

  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_l1, 0.5f).radius(16.f).clipContent(),
      [&]() {
        // 顶栏：路径 + 语言 + 仅窗口读取时的状态 + 折行 / 复制
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(14.f, 7.f).gapSize(8.f).alignItems(el::Align::Center),
            [&]() {
              el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
              hf.size = 12.f;
              hf.lineHeight = 18.f;
              const std::wstring hdr_lbl = !item.tool_file_path.empty() ? item.tool_file_path : std::wstring{};
              el::ui::TextProps hp{hdr_lbl, el::Tk::kFontBase, el::Tk::kColorTextSecondary};
              hp.fontSpec = &hf;
              hp.maxLines = 1;
              hp.ellipsis = true;
              el::ui::Text(hp, el::Mod().growWeight(1.f));

              if (!item.diff_lang.empty()) {
                el::FontSpec lf = el::Tok::font(el::Tk::kFontBase);
                lf.size = 11.f;
                el::ui::TextProps lp{item.diff_lang, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                lp.fontSpec = &lf;
                lp.wrap = false;
                el::ui::Text(lp);
              }

              if (!window_hdr.empty()) {
                el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                sf.size = 11.f;
                el::ui::TextProps sp{window_hdr, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                sp.fontSpec = &sf;
                sp.wrap = false;
                el::ui::Text(sp);
              }

              renderHoverSurface(
                  el::LayoutKind::Row,
                  el::Mod().fixedHeight(22.f).padding(6.f, 0.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
                  is_wrapped ? pal.bg_hover : el::Color(0u), pal.bg_hover, 6.f, el::Color(0u), 0.f,
                  el::ui::makeClickHandler([wrap_st]() mutable { wrap_st.set(!wrap_st.peek()); }),
                  [&]() {
                    el::FontSpec wf = el::Tok::font(el::Tk::kFontBase);
                    wf.size = 11.f;
                    el::ui::TextProps wp{ctrl->tr(L"折行", L"Wrap"), el::Tk::kFontBase,
                                         is_wrapped ? el::Tk::kColorPrimary : el::Tk::kColorTextPlaceholder};
                    wp.fontSpec = &wf;
                    el::ui::Text(wp);
                  });

              renderCopyWithFeedbackBtn(ctrl, pal, full_clean, ctrl->tr(L"复制代码", L"Copy code"));
            });

        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

        auto joinRange = [&](size_t from, size_t to) {
          std::wstring code;
          for (size_t i = from; i < to; ++i) {
            if (i > from) code.push_back(L'\n');
            code += clean_lines[i];
          }
          return code;
        };
        auto renderCodeBlock = [&](const std::wstring& code, int start_line, float max_h) {
          el::ui::CodeBlockProps cb;
          cb.code = code;
          cb.language = item.diff_lang.empty() ? L"text" : item.diff_lang.c_str();
          cb.fontSize = code_fs;
          cb.lineHeight = code_fs + 8.f;
          cb.showLineNumbers = true;
          cb.lineNumberStart = start_line;
          cb.showHeader = false;
          cb.framed = false;
          cb.maxHeight = max_h;
          el::ui::CodeBlock(cb, el::Mod().fillMaxWidth());
        };
        auto renderFoldToggle = [&]() {
          renderHoverSurface(
              el::LayoutKind::Row,
              el::Mod().fillMaxWidth().fixedHeight(26.f).padding(14.f, 0.f).alignItems(el::Align::Center)
                  .cursorShape(el::CursorShape::Hand),
              el::Color(0u), pal.bg_hover, 0.f, el::Color(0u), 0.f,
              el::ui::makeClickHandler([expanded_st]() mutable { expanded_st.set(!expanded_st.peek()); }),
              [&]() {
                const size_t hidden = total - kFoldHead - kFoldTail;
                std::wstring btn_lbl = is_expanded
                                           ? std::wstring(ctrl->tr(L"收起代码", L"Collapse"))
                                           : std::wstring(ctrl->tr(L"展开已折叠的 {count} 行",
                                                                   L"Show {count} hidden lines"));
                btn_lbl = replaceWideToken(std::move(btn_lbl), L"{count}", std::to_wstring(hidden));
                el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                bf.size = 11.5f;
                el::ui::TextProps bp{btn_lbl, el::Tk::kFontBase, el::Tk::kColorTextPlaceholder};
                bp.fontSpec = &bf;
                el::ui::Text(bp);
              });
        };

        if (is_wrapped) {
          std::wstring shown_code;
          if (is_expanded) {
            shown_code = full_clean;
          } else {
            shown_code = joinRange(0, kFoldHead);
            const size_t hidden = total - kFoldHead - kFoldTail;
            std::wstring fold_note = std::wstring(ctrl->tr(L"\n… 已折叠 {count} 行 …\n",
                                                              L"\n… {count} lines hidden …\n"));
            shown_code += replaceWideToken(std::move(fold_note), L"{count}", std::to_wstring(hidden));
            shown_code += joinRange(total - kFoldTail, total);
          }
          el::ui::Key(0x524541441ULL, [&]() {
            (void)renderBoundedScrollContainer(
                is_expanded ? 360.f : 320.f, false, pal.bg_subtle, 0.f, 0.f, 0.f,
                [&]() {
                  el::FontSpec mf = el::Tok::font(el::Tk::kFontMono);
                  mf.size = code_fs;
                  mf.lineHeight = code_fs + 8.f;
                  el::ui::TextProps mp{shown_code, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                  mp.fontSpec = &mf;
                  mp.selectable = true;
                  mp.wrap = true;
                  el::ui::Text(mp, el::Mod().fillMaxWidth().padding(14.f, 10.f));
                });
          });
          if (need_fold) {
            el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
            el::ui::Key(0x5245414446ULL, [&]() { renderFoldToggle(); });
          }
        } else if (need_fold && !is_expanded) {
          // 折叠态分段渲染，头尾各自携带真实行号
          el::ui::Key(0x5245414448ULL, [&]() {
            renderCodeBlock(joinRange(0, kFoldHead), static_cast<int>(detected_start), 320.f);
          });
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
          el::ui::Key(0x5245414446ULL, [&]() { renderFoldToggle(); });
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
          el::ui::Key(0x5245414454ULL, [&]() {
            renderCodeBlock(joinRange(total - kFoldTail, total),
                            static_cast<int>(detected_start + total - kFoldTail), 320.f);
          });
        } else {
          el::ui::Key(0x524541442ULL, [&]() {
            renderCodeBlock(full_clean, static_cast<int>(detected_start), is_expanded ? 360.f : 320.f);
          });
          if (need_fold) {
            el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));
            el::ui::Key(0x5245414446ULL, [&]() { renderFoldToggle(); });
          }
        }
      });
}

void renderInspectPill(const std::shared_ptr<AppController>& ctrl,
                       const DshPalette& pal,
                       std::function<void()> on_click) {
  renderHoverSurface(
      el::LayoutKind::Row,
      el::Mod().fixedHeight(20.f).padding(8.f, 0.f).gapSize(4.f).alignItems(el::Align::Center).cursorShape(el::CursorShape::Hand),
      pal.bg_canvas, pal.bg_hover, 999.f, pal.border_card, 0.5f,
      el::ui::makeClickHandler(std::move(on_click)),
      [&]() {
        renderDshIcon(DshIcon::Eye, 11.5f, pal.text_tertiary);
        el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
        bf.size = 11.f;
        bf.weight = 400;
        bf.lineHeight = 16.f;
        el::ui::TextProps bp{ctrl->tr(L"查看", L"Inspect"), el::Tk::kFontBase, el::Tk::kColorTextSecondary};
        bp.fontSpec = &bf;
        bp.wrap = false;
        el::ui::Text(bp);
      });
}

void renderCopyWithFeedbackBtn(const std::shared_ptr<AppController>& ctrl,
                               const DshPalette& pal,
                               std::wstring text_to_copy,
                               std::wstring_view tip_label) {
  renderCopyFeedbackIconBtn(ctrl, std::move(text_to_copy), tip_label,
                            ctrl->tr(L"已复制", L"Copied"), 24.f, 13.f,
                            pal.text_tertiary, pal.text_primary, pal.success, 1.0);
}

void renderBashToolBlock(const std::shared_ptr<AppController>& ctrl,
                         const ChatDisplayItem& item,
                         const std::wstring& args_w,
                         const std::wstring& out_w,
                         const DshPalette& pal) {
  const float code_fs = static_cast<float>(ctrl->codeFontSizePx());
  const auto parsed = parseBashArgs(item.tool_args_utf8, args_w);
  const bool has_standalone_cr = [&]() {
    for (size_t i = 0; i < out_w.size(); ++i) {
      if (out_w[i] == L'\r' && (i + 1 >= out_w.size() || out_w[i + 1] != L'\n')) return true;
    }
    return false;
  }();
  const bool has_terminal_ctrl =
      (out_w.find(L'\x1b') != std::wstring::npos) ||
      (out_w.find(L'\b') != std::wstring::npos) ||
      has_standalone_cr;
  const std::optional<AnsiReplayResult> replay =
      (!out_w.empty() && has_terminal_ctrl) ? std::make_optional(parseAnsiLines(out_w)) : std::nullopt;

  el::ui::Column(
      el::Mod()
          .fillMaxWidth()
          .background(pal.bg_subtle)
          .border(pal.border_l1, 0.5f)
          .radius(16.f)
          .clipContent(),
      [&]() {
        // 命令头（30px 左侧 StateDot 槽、150px 限高滚动多行命令、18px 行高）
        const bool cmd_running = !item.tool_done && !item.interrupted && ctrl->isAgentRunning();
        const SessionDotState cmd_dot =
            cmd_running ? SessionDotState::Ongoing
                        : (item.interrupted ? SessionDotState::Warning
                                            : ((item.is_error || (item.has_exit_code && item.exit_code != 0))
                                                   ? SessionDotState::Error
                                                   : SessionDotState::Done));
        const el::Color cmd_dot_col =
            cmd_running ? pal.accent
                        : (item.interrupted ? pal.warning
                                            : ((item.is_error || (item.has_exit_code && item.exit_code != 0))
                                                   ? pal.danger
                                                   : pal.success));
        el::ui::Row(
            el::Mod().fillMaxWidth().padding(2.f, 9.f, 14.f, 9.f).gapSize(8.f).alignItems(el::Align::Start),
            [&]() {
              el::ui::Box(
                  el::Mod().fixedWidth(20.f).fixedHeight(18.f).alignItems(el::Align::Center)
                      .justifyContent(el::Justify::Center),
                  [&]() { renderStateDot(cmd_dot, cmd_dot_col, 14.f); });

              el::ui::Scroll(
                  el::ui::ScrollProps{},
                  el::Mod().growWeight(1.f).maxSize(10000.f, 150.f),
                  [&]() {
                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(0.f), [&]() {
                      el::FontSpec cf = el::Tok::font(el::Tk::kFontMono);
                      cf.size = code_fs;
                      cf.weight = 400;
                      cf.lineHeight = 18.f;
                      // 按行拆分命令并逐行渲染 "$ " 提示符
                      size_t pos = 0;
                      int ln_idx = 0;
                      while (pos <= parsed.command.size()) {
                        const size_t nl = parsed.command.find(L'\n', pos);
                        std::wstring seg = parsed.command.substr(
                            pos, nl == std::wstring::npos ? nl : nl - pos);
                        if (!seg.empty() && seg.back() == L'\r') seg.pop_back();
                        el::ui::Row(el::Mod().fillMaxWidth().gapSize(6.f).alignItems(el::Align::Start), [&]() {
                          if (ln_idx == 0 && !parsed.cwd_label.empty()) {
                            el::ui::TextProps cw{parsed.cwd_label, el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
                            cw.fontSpec = &cf;
                            cw.wrap = false;
                            el::ui::Text(cw);
                          }
                          const std::wstring cmd_seg = L"$ " + seg;
                          el::ui::TextProps cp{cmd_seg, el::Tk::kFontMono, el::Tk::kColorTextPrimary};
                          cp.fontSpec = &cf;
                          cp.selectable = true;
                          el::ui::Text(cp, el::Mod().growWeight(1.f));
                        });
                        ++ln_idx;
                        if (nl == std::wstring::npos) break;
                        pos = nl + 1;
                      }
                    });
                  });

              // exit 0 静默隐藏，展示非零退出码 / signal / 无退出码 / 后台运行胶囊
              if (item.run_in_background) {
                renderStatusPillBadge(ctrl->tr(L"后台运行", L"Background"), pal.accent, pal);
              }
              if (item.has_exit_code && item.exit_code != 0) {
                renderExitCodeBadge(item.exit_code, pal, ctrl->isEnglish(),
                                    [&ctrl](const wchar_t* zh, const wchar_t* en) {
                                      return std::wstring(ctrl->tr(zh, en));
                                    });
              } else if (!item.exit_signal.empty()) {
                renderStatusPillBadge(std::wstring(ctrl->tr(L"信号 ", L"signal ")) + item.exit_signal, pal.danger, pal);
              } else if (item.null_exit_code) {
                renderStatusPillBadge(ctrl->tr(L"未正常退出", L"no exit code"), pal.warning, pal);
              } else if (item.interrupted) {
                renderStatusPillBadge(ctrl->tr(L"已停止", L"Stopped"), pal.warning, pal);
              }

              // 复制输出优先（复用完整终端回放后的干净纯文本，彻底剥离 CSI/OSC 与覆写进度条）
              std::wstring copy_payload;
              if (!out_w.empty()) {
                copy_payload = replay.has_value() ? replay->plain_text : out_w;
              } else {
                copy_payload = parsed.command;
              }
              renderCopyWithFeedbackBtn(
                  ctrl, pal, copy_payload,
                  !out_w.empty() ? ctrl->tr(L"复制终端输出", L"Copy output")
                                 : ctrl->tr(L"复制命令", L"Copy command"));
            });

        el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline));

        if (out_w.empty()) {
          if (item.tool_done && !item.interrupted) {
            el::ui::Box(el::Mod().fillMaxWidth().padding(12.f, 8.f), [&]() {
              el::FontSpec nf = el::Tok::font(el::Tk::kFontMono);
              nf.size = 11.5f;
              el::ui::TextProps np{ctrl->tr(L"无输出", L"No output"), el::Tk::kFontMono, el::Tk::kColorTextPlaceholder};
              np.fontSpec = &nf;
              el::ui::Text(np);
            });
          }
          return;
        }

        // 直接以 224px 上限滚动展示完整输出，不做 16 行折叠
        if (replay.has_value()) {
          const auto& ansi_lines = replay->lines;
          auto emitAnsiLine = [&](const AnsiLine& ln) {
            el::ui::Row(el::Mod().fillMaxWidth().wrapItems(true), [&]() {
              if (ln.spans.empty()) {
                el::ui::Box(el::Mod().fixedHeight(16.f));
                return;
              }
              for (const auto& sp : ln.spans) {
                el::FontSpec sf = el::Tok::font(el::Tk::kFontMono);
                sf.size = code_fs;
                sf.weight = sp.bold ? 600 : 400;
                sf.lineHeight = 18.f;
                el::ui::TextProps tp{sp.text, el::Tk::kFontMono, sp.color_tok};
                tp.fontSpec = &sf;
                tp.selectable = true;
                el::ui::Text(tp);
              }
            });
          };
          el::ui::Scroll(
              el::ui::ScrollProps{},
              el::Mod().fillMaxWidth().maxSize(10000.f, 224.f).padding(14.f, 10.f),
              [&]() {
                el::ui::Column(el::Mod().fillMaxWidth(), [&]() {
                  for (const auto& ln : ansi_lines) emitAnsiLine(ln);
                });
              });
        } else {
          el::ui::CodeBlockProps out_cb;
          out_cb.code = out_w;
          out_cb.language = L"sh";
          out_cb.fontSize = code_fs;
          out_cb.lineHeight = 18.f;
          out_cb.showLineNumbers = false;
          out_cb.enableHighlight = false;
          out_cb.framed = false;
          out_cb.maxHeight = 224.f;
          el::ui::CodeBlock(out_cb, el::Mod().fillMaxWidth());
        }
      });
}

}  // namespace dsh::ui
