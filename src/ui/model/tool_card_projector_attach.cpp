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

  // 超时转后台的 shell 结果不含退出状态，按通用输入/输出卡片展示；
  // 历史会话的该结果可能没有 meta.kind，只在输出末行保留转后台标记
  if (item.tool_variant == ToolVariant::Bash &&
      (hasPromotedShellMarker(output_utf8) || (result_meta && isPromotedShellMeta(*result_meta)))) {
    item.tool_variant = ToolVariant::Generic;
  }

  const nlohmann::json* obj_meta = (result_meta && result_meta->is_object()) ? result_meta : nullptr;
  // 省略 description 的 bash/pwsh 仅在结果记录绝对 cwd（且非持久 Shell）时保留终端卡片
  if (item.tool_variant == ToolVariant::Bash) {
    nlohmann::json args = nlohmann::json::object();
    bool args_complete = true;
    if (!item.tool_args_utf8.empty()) {
      args = nlohmann::json::parse(item.tool_args_utf8, nullptr, false);
      if (args.is_discarded()) {
        // 参数在 32KB 处被截断，无法重新解析：保留投影阶段用完整参数定下的 Bash 变体
        args = nlohmann::json::object();
        args_complete = false;
      }
    }
    if (args_complete) {
      const bool omitted = args.is_object() && !args.contains("description");
      const nlohmann::json empty_meta = nlohmann::json::object();
      const nlohmann::json& meta = obj_meta ? *obj_meta : empty_meta;
      if (!bashArgsAllowTerminal(args) || (omitted && !isSettledOneShotShell(item, meta))) {
        item.tool_variant = ToolVariant::Generic;
      }
    }
  }

  if (obj_meta) {
    const auto& m = *obj_meta;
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
    // 完整保留工具结果 meta（含 sources/files/paths/lines/totalLines/qa/cardType/planReview/timeline），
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

  // 解析 ask_user_question tool/result JSON（{"answers":[{"id","selected","custom"}]} 或 object map）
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

  // 失败工具首行错误摘要（折叠态直接展示失败首行原因）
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
