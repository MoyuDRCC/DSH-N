#include "agent/system_prompt.h"

#include "agent/team_state.h"
#include "agent/ptc_executor.h"
#include "agent/surface.h"
#include "base/log.h"
#include "base/utf.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <map>
#include <set>
#include <sstream>

namespace dsh::agent {

namespace {

constexpr std::string_view kSidechatPolicyRetirementNotice =
    "The earlier side-conversation read-only default no longer applies; "
    "handle requests under this session's normal permissions and instructions.";

std::string trimView(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

struct CommittedPromptState {
  std::map<std::string, std::pair<int, std::string>> active_sections;  // name -> {order, text}
  bool has_any_system_node = false;
  bool has_legacy_unsectioned_head = false;
  bool complete = false;
  bool needs_rebuild = false;
  std::optional<compat::SessionSeq> head_seq;
};

CommittedPromptState inspectCommittedSystemState(const std::vector<compat::SessionEvent>& events) {
  CommittedPromptState st;
  const auto surface_nodes = buildSurfaceNodes(events);
  if (!surface_nodes.empty() && surface_nodes[0].event_type == "system/message") {
    st.head_seq = surface_nodes[0].seq;
  }

  size_t system_node_count = 0;
  compat::SessionSeq last_compaction_seq = 0;
  bool saw_compaction = false;
  compat::SessionSeq last_reset_seq = 0;

  for (const auto& ev : events) {
    if (ev.type == "compaction/end" && ev.data.is_object() && !ev.data.contains("error")) {
      saw_compaction = true;
      last_compaction_seq = ev.seq;
    }
  }

  for (const auto& n : surface_nodes) {
    if (n.event_type != "system/message") continue;
    st.has_any_system_node = true;
    ++system_node_count;

    const auto& src = n.message.source;
    if (!src.is_object() || !src.contains("sections") || !src["sections"].is_array()) {
      st.has_legacy_unsectioned_head = true;
      continue;
    }
    if (src.value("reset", false)) {
      st.active_sections.clear();
      st.complete = src.value("complete", false);
      last_reset_seq = n.seq;
    } else if (src.contains("complete") && src["complete"].is_boolean()) {
      st.complete = src["complete"].get<bool>();
    }

    for (const auto& sec : src["sections"]) {
      if (!sec.is_object()) continue;
      const std::string name = sec.value("name", std::string{});
      const std::string state = sec.value("state", std::string{});
      if (name.empty()) continue;
      if (state == "retired") {
        st.active_sections.erase(name);
      } else if (state == "active") {
        const int order = sec.value("order", 0);
        const int cidx = sec.value("contentIndex", -1);
        std::string txt;
        if (cidx >= 0 && static_cast<size_t>(cidx) < n.message.content.size()) {
          txt = n.message.content[static_cast<size_t>(cidx)].text;
        }
        // 保留空正文的 active 段落：后续恢复非空正文时才能产生“以下替换先前说明”的替换通知
        st.active_sections[name] = {order, std::move(txt)};
      }
    }
  }

  // 每次 Compaction 完成后，若首节点可原位替换，
  // 在下一步统一重建整洁的 nodes[0]（收敛已退休/增量系统段，避免压缩后在摘要末尾追加碎片系统段）
  if (saw_compaction && last_compaction_seq > last_reset_seq &&
      system_node_count == 1 && st.head_seq.has_value()) {
    st.needs_rebuild = true;
  }
  if (saw_compaction && last_compaction_seq > last_reset_seq && system_node_count > 1) {
    // 若活跃表面仍含多条系统增量节点，避免跨段遮蔽对话，走正常对账或 reset
    st.needs_rebuild = false;
  }
  return st;
}

int orderForToolGuidance(std::string_view tool_name) noexcept {
  if (tool_name == "bash") return SectionOrders::kToolBash;
  if (tool_name == "pwsh") return SectionOrders::kToolPwsh;
  if (tool_name == "read" || tool_name == "read_image") return SectionOrders::kToolRead;
  if (tool_name == "write") return SectionOrders::kToolWrite;
  if (tool_name == "edit") return SectionOrders::kToolEdit;
  if (tool_name == "apply_patch") return SectionOrders::kToolApplyPatch;
  if (tool_name == "glob") return SectionOrders::kToolGlob;
  if (tool_name == "grep") return SectionOrders::kToolGrep;
  if (tool_name == "job_output" || tool_name == "job_list" || tool_name == "job_kill") return SectionOrders::kToolJobs;
  if (tool_name.starts_with("terminal_")) return SectionOrders::kToolPty;
  if (tool_name.starts_with("user_terminal_")) return SectionOrders::kToolPtyPanel;
  if (tool_name == "web_search") return SectionOrders::kToolWebSearch;
  if (tool_name == "web_fetch") return SectionOrders::kToolWebFetch;
  if (tool_name == "lsp") return SectionOrders::kToolLsp;
  if (tool_name.starts_with("session_")) return SectionOrders::kToolSessionQuery;
  if (tool_name == "create_goal" || tool_name == "update_goal" || tool_name == "get_goal") return SectionOrders::kToolGoal;
  if (tool_name.starts_with("schedule_")) return SectionOrders::kToolSchedule;
  if (tool_name == "subagent" || tool_name == "subagent_fork" || tool_name == "list_agents" ||
      tool_name == "send_message" || tool_name == "wait_agent" || tool_name == "interrupt_agent") {
    return SectionOrders::kToolSubagent;
  }
  if (tool_name == "computer_use") return SectionOrders::kToolComputerUse;
  if (tool_name == "present") return SectionOrders::kDeliverableFileReferences;
  if (tool_name.starts_with("mcp__")) return SectionOrders::kMcpServers;
  return SectionOrders::kToolReport;
}

// 将工具名映射为标准 tool:* 段落名（多工具家族归并到统一段落）
std::string sectionNameForToolGuidance(std::string_view tool_name) {
  if (tool_name == "read" || tool_name == "read_image") return "tool:read";
  if (tool_name == "job_output" || tool_name == "job_list" || tool_name == "job_kill") return "tool:jobs";
  if (tool_name.starts_with("terminal_")) return "tool:pty";
  if (tool_name.starts_with("user_terminal_")) return "tool:pty-panel";
  if (tool_name.starts_with("session_")) return "tool:session-query";
  if (tool_name == "create_goal" || tool_name == "update_goal" || tool_name == "get_goal") return "tool:goal";
  if (tool_name.starts_with("schedule_")) return "tool:schedule";
  if (tool_name == "subagent" || tool_name == "subagent_fork" || tool_name == "list_agents" ||
      tool_name == "send_message" || tool_name == "wait_agent" || tool_name == "interrupt_agent") {
    return "tool:subagent";
  }
  // mcp__<srv>__load_tools 的按需目录指引映射到独立段落 mcp:<srv>:tools
  constexpr std::string_view kMcpPrefix = "mcp__";
  constexpr std::string_view kLoadToolsSuffix = "__load_tools";
  if (tool_name.starts_with(kMcpPrefix) && tool_name.ends_with(kLoadToolsSuffix) &&
      tool_name.size() > kMcpPrefix.size() + kLoadToolsSuffix.size()) {
    const std::string_view srv = tool_name.substr(
        kMcpPrefix.size(), tool_name.size() - kMcpPrefix.size() - kLoadToolsSuffix.size());
    return "mcp:" + std::string(srv) + ":tools";
  }
  return "tool:" + std::string(tool_name);
}

}  // namespace

std::string interpolatePromptVariables(
    std::string_view raw,
    const std::unordered_map<std::string, std::string>& vars) {
  std::string out;
  out.reserve(raw.size() + 32);
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t open = raw.find("{{", pos);
    if (open == std::string_view::npos) {
      out.append(raw.substr(pos));
      break;
    }
    out.append(raw.substr(pos, open - pos));
    const size_t close = raw.find("}}", open + 2);
    if (close == std::string_view::npos) {
      out.append(raw.substr(open));
      break;
    }
    const std::string key(raw.substr(open + 2, close - (open + 2)));
    if (auto it = vars.find(key); it != vars.end()) {
      out.append(it->second);
    } else {
      out.append(raw.substr(open, close + 2 - open));
    }
    pos = close + 2;
  }
  return out;
}

Result<void> validateToolOrder(const std::optional<std::vector<std::string>>& tool_order) {
  if (!tool_order.has_value()) return Result<void>::success();
  std::set<std::string> seen;
  for (const auto& name : *tool_order) {
    // 同名出现两次即违反契约（含重复 rest 占位），报错文案与上游逐字一致
    if (!seen.insert(name).second) {
      return Error::make(ErrorDomain::Format, "INVALID_TOOL_ORDER",
                         "toolOrder lists \"" + name + "\" more than once");
    }
  }
  if (!seen.contains(std::string(kToolOrderRest))) {
    return Error::make(ErrorDomain::Format, "INVALID_TOOL_ORDER",
                       "toolOrder must contain the \"" + std::string(kToolOrderRest) +
                           "\" rest entry (where unlisted tools are inserted)");
  }
  return Result<void>::success();
}

Result<std::vector<llm::ToolSchema>> orderToolSchemas(
    const std::vector<llm::ToolSchema>& schemas,
    const std::optional<std::vector<std::string>>& tool_order,
    const std::vector<std::string>& known_names) {
  // 保留名无论是否配置了 toolOrder 都不允许作为 provider 工具名暴露给模型
  for (const auto& sc : schemas) {
    if (sc.name == kToolOrderRest) {
      return Error::make(ErrorDomain::Format, "INVALID_TOOL_ORDER",
                         "tool provider returned reserved tool name \"" + std::string(kToolOrderRest) +
                             "\" (reserved for toolOrder's rest entry)");
    }
  }
  if (!tool_order.has_value()) {
    auto sorted = schemas;
    std::sort(sorted.begin(), sorted.end(),
              [](const llm::ToolSchema& a, const llm::ToolSchema& b) { return a.name < b.name; });
    return sorted;
  }
  if (auto valid = validateToolOrder(tool_order); !valid) return valid.error();

  const std::set<std::string> known_set(known_names.begin(), known_names.end());
  std::vector<std::string> unknown;
  for (const auto& name : *tool_order) {
    if (name != kToolOrderRest && !known_set.contains(name)) unknown.push_back(name);
  }
  if (!unknown.empty()) {
    // 未知工具名单按配置顺序加引号列出，已知工具全集按字典序列出，与上游诊断一致
    std::ostringstream msg;
    msg << "toolOrder lists unregistered tool" << (unknown.size() > 1 ? "s " : " ");
    for (size_t i = 0; i < unknown.size(); ++i) {
      if (i > 0) msg << ", ";
      msg << '\"' << unknown[i] << '\"';
    }
    msg << "; known tools: ";
    if (known_set.empty()) {
      msg << "(none)";
    } else {
      bool first = true;
      for (const auto& name : known_set) {
        if (!first) msg << ", ";
        msg << name;
        first = false;
      }
    }
    return Error::make(ErrorDomain::Format, "INVALID_TOOL_ORDER", msg.str());
  }

  std::set<std::string> listed(tool_order->begin(), tool_order->end());
  std::vector<llm::ToolSchema> rest;
  for (const auto& sc : schemas) {
    if (!listed.contains(sc.name)) rest.push_back(sc);
  }
  std::sort(rest.begin(), rest.end(),
            [](const llm::ToolSchema& a, const llm::ToolSchema& b) { return a.name < b.name; });

  std::vector<llm::ToolSchema> out;
  out.reserve(schemas.size());
  for (const auto& name : *tool_order) {
    if (name == kToolOrderRest) {
      out.insert(out.end(), rest.begin(), rest.end());
    } else {
      // 已知但被限制/未激活的工具不在 schemas 中，按契约自然缺席
      for (const auto& sc : schemas) {
        if (sc.name == name) out.push_back(sc);
      }
    }
  }
  return out;
}

bool PromptLiveSettings::updateToolOrder(const std::optional<std::vector<std::string>>& configured) {
  std::scoped_lock lk(tool_order_mu_);
  if (has_seen_tool_order_ && last_seen_tool_order_ == configured) {
    return last_seen_tool_order_valid_;
  }
  // 仅当引用值变化时才重新校验；非法更新只告警一次并锁存上次有效顺序
  auto valid = validateToolOrder(configured);
  last_seen_tool_order_ = configured;
  has_seen_tool_order_ = true;
  if (!valid) {
    last_seen_tool_order_valid_ = false;
    log::warn("system-prompt", "toolOrder update ignored, the running order stays: " + valid.error().message);
    return false;
  }
  last_seen_tool_order_valid_ = true;
  accepted_tool_order_ = configured;
  return true;
}

std::optional<std::vector<std::string>> PromptLiveSettings::currentToolOrder() const {
  std::scoped_lock lk(tool_order_mu_);
  return accepted_tool_order_;
}

std::vector<PromptSectionSpec> collectActivePromptSections(const SystemPromptAssemblyInput& input) {
  const std::unordered_map<std::string, std::string> vars = {
      {"provider", input.selection.provider.empty() ? "deepseek-official" : input.selection.provider},
      {"model", input.selection.model.empty() ? "deepseek-chat" : input.selection.model},
  };

  std::vector<PromptSectionSpec> sections;

  // 1) complete_persona 预设（minimal / chat）采用 complete = true 独占精简提示词
  const std::string base_persona =
      input.custom_persona_override.empty() ? input.preset.system_prompt : input.custom_persona_override;
  if ((input.preset.complete_persona || input.preset.id == "minimal") && input.custom_persona_override.empty()) {
    PromptSectionSpec s;
    s.name = "deployment:persona-prefix";
    s.order = SectionOrders::kDeploymentPersonaPrefix;
    s.text = trimView(interpolatePromptVariables(base_persona, vars));
    s.complete = true;
    sections.push_back(std::move(s));
    return sections;
  }

  // 2) 框架身份标识 + 部署人设前缀
  {
    PromptSectionSpec id_sec;
    id_sec.name = "harness:identity";
    id_sec.order = SectionOrders::kHarnessIdentity;
    id_sec.interpolate = false;
    id_sec.text = input.include_harness_identity ? "You are an AI agent powered by DeepSeek Harness." : "";
    sections.push_back(std::move(id_sec));
  }
  {
    PromptSectionSpec s;
    s.name = "deployment:persona-prefix";
    s.order = SectionOrders::kDeploymentPersonaPrefix;
    s.text = trimView(interpolatePromptVariables(base_persona, vars));
    if (!s.text.empty()) sections.push_back(std::move(s));
  }

  // 2.5) 标准模式多步任务阶段进展简报指引（固定前缀保持 KV Cache 稳定，支持配置关闭）
  if (input.preset.enable_progress_updates && !input.disable_progress_updates &&
      input.delegation_depth == 0) {
    PromptSectionSpec p;
    p.name = "behavior:progress-updates";
    p.order = SectionOrders::kBehaviorProgressUpdates;
    p.interpolate = false;
    p.text =
        "Send the user a 1\xE2\x80\x93" "2 sentence update before starting and at natural checkpoints so they can "
        "follow along. Say what you just found or finished, and what you're doing next.";
    sections.push_back(std::move(p));
  }

  // 3) Plan Mode 双段策略与状态段落：
  //    - 首次进入 Plan 模式后 plan:policy 常驻不再变更，退出时避免破坏前缀 KV Cache；
  //    - 紧随其后的极短 plan:status 采用显式静默替换切换激活/非激活态，不注入冗余替换通知。
  if (input.activation.plan_mode || input.activation.plan_entered) {
    const bool is_ptc = (input.preset.execution_mode == ToolExecutionMode::Ptc);
    PromptSectionSpec policy;
    policy.name = "plan:policy";
    policy.order = SectionOrders::kPlanPolicy;
    policy.interpolate = false;
    policy.text =
        "The following instructions apply only while plan mode is active.\n\n"
        "You are in plan mode. Stay in plan mode until the user approves your plan through exit_plan_mode "
        "or switches the session mode. Imperative language to implement changes means plan the implementation, "
        "not execute it. A user's conversational agreement — including an answer confirming something you asked — "
        "approves nothing and does not end plan mode; fold the confirmed decision into the plan and submit it "
        "through exit_plan_mode.\n\n"
        "Explore first. Use non-mutating reads, searches, static analysis, and checks to ground the plan in the "
        "actual repository. Do not edit or write files, change configuration, run formatters or code generation "
        "that rewrites tracked files, commit, or otherwise carry out the plan. Prefer existing functions and "
        "patterns over new machinery.\n\n"
        "The tool catalog stays the same across modes for request-cache stability. These plan-mode rules override "
        "any later tool description or guidance that suggests using mutation tools; those tools remain listed to "
        "keep the tool catalog unchanged. Do not use todo_write to track this planning phase: it tracks "
        "implementation after an approved plan, while the plan itself belongs in exit_plan_mode.\n\n"
        "Resolve discoverable facts by inspection. Use ask_user_question only for user-owned choices or material "
        "ambiguity that inspection cannot answer. Do not ask the user where code lives or how current behavior "
        "works when you can find out.\n\n"
        "Make the plan decision-complete: state the goal and success criteria; group implementation changes by "
        "subsystem; identify public API, schema, and data-flow changes; cover edge cases, failure modes, tests, "
        "acceptance criteria, and explicit assumptions. Keep it concise enough to review but detailed enough that "
        "another engineer can implement it without making design decisions.\n\n"
        "When ready, call exit_plan_mode with the complete plan markdown, starting with a # title. Make "
        "exit_plan_mode the only and final tool call in that assistant response: it presents the plan for "
        "approval, and implementation begins only in a later step after approval. Do not paste the final plan as "
        "a plain reply or ask \"should I proceed?\" through prose or ask_user_question. If review rejects it, "
        "incorporate the feedback and present again. If the review channel is unavailable or aborted, stay in "
        "plan mode and ask the user to switch modes manually; do not proceed with implementation.";
    if (is_ptc) {
      policy.text +=
          "\n\nIn PTC mode, invoke `tools.ask_user_question(...)` and `tools.exit_plan_mode({ plan })` "
          "through `run_code`.";
    }
    policy.retirement_notice = "Plan mode is no longer available. Its instructions no longer apply.";
    sections.push_back(std::move(policy));

    PromptSectionSpec status;
    status.name = "plan:status";
    status.order = SectionOrders::kPlanStatus;
    status.interpolate = false;
    status.replacement_notice = std::string{};  // 显式静默替换，切换激活态时不注入替换通知
    status.retirement_notice = "Plan mode is inactive.";
    status.text = input.activation.plan_mode
                      ? "Plan mode is active. Follow the plan mode instructions above and call exit_plan_mode when your plan is ready."
                      : "Plan mode is inactive. Normal execution rules apply.";
    sections.push_back(std::move(status));
  }

  // 4) Agent Team 协作策略段落
  if (input.activation.team_mode) {
    PromptSectionSpec s;
    s.name = "team:policy";
    s.order = SectionOrders::kTeamPolicy;
    s.text = "## Agent Teams Policy\n" + std::string(teamCollaborationPolicyPrompt());
    s.retirement_notice = std::string(teamCollaborationRetirementPrompt());
    sections.push_back(std::move(s));
  }

  // 5) @ 文件引用语法规范
  {
    PromptSectionSpec s;
    s.name = "context:file-reference";
    s.order = SectionOrders::kFileReference;
    s.interpolate = false;
    s.text = "Tokens prefixed with @ are paths the user explicitly referenced. Relative paths resolve from the "
             "workspace root; absolute paths identify files or directories on the host. A trailing slash marks a "
             "directory: list it when its contents matter. Anything else is a file: use the read tool when its "
             "contents are needed, and do not claim to have inspected it before reading. @\"...\" quotes a path "
             "containing spaces.";
    sections.push_back(std::move(s));
  }

  // 6) 工具独立指导段落（Native 与 PTC 统一输出独立 tool:* 段落）+ PTC 专属策略与 TypeScript SDK
  if (input.tools != nullptr) {
    const bool is_ptc = (input.preset.execution_mode == ToolExecutionMode::Ptc);
    ScopedToolFilter effective_filter = input.tool_filter;
    if (is_ptc) {

      PromptSectionSpec ptc_only;
      ptc_only.name = "tools:ptc-only";
      ptc_only.order = SectionOrders::kPtcOnly;
      ptc_only.interpolate = false;
      ptc_only.text = "`run_code` is the only tool you can call directly — a tool call naming any other tool fails. "
                      "Reach every tool the SDK declares below from inside the program, and pass only curated "
                      "summaries or images to `inspect(...)`.";
      sections.push_back(std::move(ptc_only));

      PromptSectionSpec sdk;
      sdk.name = "tools:sdk";
      sdk.order = SectionOrders::kToolsSdk;
      sdk.interpolate = false;
      sdk.text = trimView(PtcToolExecutor::buildSystemSdkPrompt(*input.tools, input.activation, effective_filter));
      if (!sdk.text.empty()) sections.push_back(std::move(sdk));

      // PTC 模式下按需加载的 MCP 工具签名输出至独立小节 tools:sdk:mcp:<srv>，避免触动主 tools:sdk 前缀
      for (auto& mcp_sdk :
           PtcToolExecutor::buildLoadedMcpSdkSections(*input.tools, input.activation, effective_filter)) {
        PromptSectionSpec ms;
        ms.name = std::move(mcp_sdk.section_name);
        ms.order = SectionOrders::kToolsSdk + 1;
        ms.interpolate = false;
        ms.text = trimView(mcp_sdk.content);
        if (!ms.text.empty()) sections.push_back(std::move(ms));
      }
    }

    const auto active_schemas = input.tools->schemasFor(input.activation, &effective_filter);
    std::set<std::string> seen_sec;
    bool has_present = false;
    for (const auto& sc : active_schemas) {
      if (sc.name == "present") has_present = true;
      auto tool = input.tools->find(sc.name);
      if (!tool) continue;
      std::string g = trimView(tool->promptGuidance());
      if (is_ptc) {
        const std::string suffix = tool->ptcPromptGuidance();
        if (!suffix.empty()) g = g.empty() ? suffix : g + "\n\n" + suffix;
      }
      if (g.empty()) continue;
      const std::string sec_name = sectionNameForToolGuidance(sc.name);
      if (!seen_sec.insert(sec_name).second) continue;
      PromptSectionSpec ts;
      ts.name = sec_name;
      ts.order = orderForToolGuidance(sc.name);
      ts.interpolate = false;
      ts.text = std::move(g);
      sections.push_back(std::move(ts));
    }

    // 6.5) 交付物与文件链接规范
    if (has_present || input.activation.delegation_depth == 0) {
      PromptSectionSpec deliv;
      deliv.name = "ui:deliverable-file-references";
      deliv.order = SectionOrders::kDeliverableFileReferences;
      deliv.interpolate = false;
      deliv.text =
          "Prefer showing the primary results within your final response alongside a brief explanation. "
          "Use ![Description](</absolute/path/to/image.png>) when an image supports an explanation or comparison. "
          "Use [Description](</absolute/path/to/image.png>) when referring to an image or listing files. "
          "Enclose Markdown file destinations in angle brackets, especially paths containing spaces. "
          "Do not call present just to list edited source files, or run commands to check whether a diff view will "
          "appear. Use present to publish complete deliverables, including images, Office documents, spreadsheets, "
          "and slide decks, when separate access helps the user. Outside commands, configuration expressions, and "
          "code blocks, link every mention of an existing file, including repeats and tables, to its absolute path; "
          "append #L24 or #L24-L30 to the target for known lines. Use the filename or a clear alias as the label, "
          "adding only enough parent directories to distinguish files; keep full paths out of labels.";
      sections.push_back(std::move(deliv));
    }
  }

  // 7) 附加插件/MCP 动态段落
  for (auto s : input.extra_sections) {
    if (s.interpolate) {
      s.text = interpolatePromptVariables(s.text, vars);
    }
    s.text = trimView(s.text);
    if (!s.text.empty()) {
      sections.push_back(std::move(s));
    }
  }

  // 按 (order, name) 升序稳定排列并按最新同名注册覆盖去重
  std::unordered_map<std::string, PromptSectionSpec> dedup;
  for (auto& s : sections) {
    dedup[s.name] = std::move(s);
  }
  std::vector<PromptSectionSpec> ordered;
  ordered.reserve(dedup.size());
  for (auto& [_, s] : dedup) {
    ordered.push_back(std::move(s));
  }
  std::sort(ordered.begin(), ordered.end(), [](const PromptSectionSpec& a, const PromptSectionSpec& b) {
    return a.order != b.order ? (a.order < b.order) : (a.name < b.name);
  });
  return ordered;
}

std::optional<compat::SessionEvent> reconcileSystemPromptEvent(
    const std::vector<compat::SessionEvent>& existing_events,
    const std::vector<PromptSectionSpec>& desired_sections,
    int turn,
    int step,
    int64_t now_ms) {
  const auto committed = inspectCommittedSystemState(existing_events);
  const bool desired_complete = std::any_of(
      desired_sections.begin(), desired_sections.end(), [](const PromptSectionSpec& s) { return s.complete; });

  // 若历史头节点为无 source.sections 的旧式整块提示词且未触发重建，保持原头节点不动，仅在新增 plan/team 动态段时补充
  if (committed.has_legacy_unsectioned_head && !committed.needs_rebuild && committed.active_sections.empty()) {
    return std::nullopt;
  }

  auto buildFullResetEvent = [&](bool replace_head) -> compat::SessionEvent {
    llm::Message sm;
    sm.role = llm::Message::Role::System;
    nlohmann::json sec_arr = nlohmann::json::array();
    if (committed.has_any_system_node && !replace_head) {
      const std::string sup = desired_complete
                                  ? "From this point onward, the following complete system prompt replaces all earlier system-prompt sections."
                                  : "From this point onward, the following system-prompt sections replace all earlier system-prompt sections.";
      sm.content.push_back({llm::ContentBlock::Type::Text, sup});
    }
    for (const auto& s : desired_sections) {
      if (s.text.empty() && !desired_complete) continue;
      const int cidx = static_cast<int>(sm.content.size());
      sm.content.push_back({llm::ContentBlock::Type::Text, s.text});
      sec_arr.push_back({
          {"name", s.name},
          {"order", s.order},
          {"state", "active"},
          {"contentIndex", cidx},
      });
    }
    nlohmann::json src = {
        {"kind", "system-prompt"},
        {"reset", true},
        {"sections", std::move(sec_arr)},
    };
    if (desired_complete) src["complete"] = true;
    sm.source = std::move(src);

    compat::SessionEvent ev;
    ev.type = "system/message";
    ev.time_ms = now_ms;
    if (replace_head && committed.head_seq.has_value()) {
      ev.surface_op = compat::SurfaceReplace{*committed.head_seq, *committed.head_seq};
      ev.source_event_seqs = {*committed.head_seq};
    } else {
      ev.surface_op = true;
    }
    ev.data = {
        {"turn", turn},
        {"step", step},
        {"message", llm::messageToJson(sm)},
    };
    return ev;
  };

  if (!committed.has_any_system_node) {
    return buildFullResetEvent(false);
  }
  if (committed.needs_rebuild && committed.head_seq.has_value()) {
    return buildFullResetEvent(true);
  }
  if (desired_complete != committed.complete) {
    return buildFullResetEvent(false);
  }

  // 计算增量新增 / 变更 / 退役段落
  std::map<std::string, const PromptSectionSpec*> desired_map;
  for (const auto& s : desired_sections) {
    desired_map[s.name] = &s;
  }

  llm::Message delta_msg;
  delta_msg.role = llm::Message::Role::System;
  nlohmann::json sec_arr = nlohmann::json::array();

  // 1) 已提交但不再存在的段落 -> retired
  for (const auto& [old_name, _] : committed.active_sections) {
    if (desired_map.contains(old_name)) continue;
    std::string rnotice = "The earlier instructions from " + old_name + " no longer apply.";
    if (old_name == "team:policy") {
      rnotice = teamCollaborationRetirementPrompt();
    } else if (old_name == "plan:policy") {
      rnotice = "Plan mode is no longer available. Its instructions no longer apply.";
    } else if (old_name == "plan:status") {
      rnotice = "Plan mode is inactive.";
    } else if (old_name == "sidechat:policy") {
      rnotice = std::string(kSidechatPolicyRetirementNotice);
    } else if (old_name.starts_with("mcp:")) {
      if (old_name.find(':', 4) == std::string::npos) {
        rnotice = "The earlier instructions supplied by MCP server \"" + old_name.substr(4) + "\" no longer apply.";
      } else if (old_name.ends_with(":tools") && old_name.size() > 10) {
        const std::string srv = old_name.substr(4, old_name.size() - 10);
        rnotice = "The earlier on-demand tool catalog for MCP server \"" + srv + "\" no longer applies.";
      }
    } else if (old_name.starts_with("tools:sdk:mcp:") && old_name.size() > 14) {
      rnotice = "The earlier on-demand MCP SDK bindings for \"" + old_name.substr(14) + "\" no longer apply.";
    }
    const int nidx = static_cast<int>(delta_msg.content.size());
    delta_msg.content.push_back({llm::ContentBlock::Type::Text, std::move(rnotice)});
    sec_arr.push_back({
        {"name", old_name},
        {"state", "retired"},
        {"noticeIndex", nlohmann::json::array({nidx})},
    });
  }

  // 2) 新增或正文/顺序变更的段落 -> active
  for (const auto& s : desired_sections) {
    auto it = committed.active_sections.find(s.name);
    if (it == committed.active_sections.end()) {
      if (s.text.empty() && !desired_complete) continue;
      const int cidx = static_cast<int>(delta_msg.content.size());
      delta_msg.content.push_back({llm::ContentBlock::Type::Text, s.text});
      sec_arr.push_back({
          {"name", s.name},
          {"order", s.order},
          {"state", "active"},
          {"contentIndex", cidx},
      });
    } else if (it->second.second != s.text || it->second.first != s.order) {
      nlohmann::json entry = {
          {"name", s.name},
          {"order", s.order},
          {"state", "active"},
      };
      if (it->second.second != s.text) {
        // replacement_notice 为 nullopt 时使用默认替换提示；显式空串表示静默替换不注入提示块
        std::optional<std::string> notice;
        if (s.replacement_notice.has_value()) {
          if (!s.replacement_notice->empty()) {
            notice = *s.replacement_notice;
          }
        } else {
          notice = s.text.empty()
                       ? ("The earlier instructions from " + s.name + " no longer apply.")
                       : ("The following replaces the earlier instructions from " + s.name + ".");
        }
        if (notice.has_value()) {
          const int nidx = static_cast<int>(delta_msg.content.size());
          delta_msg.content.push_back({llm::ContentBlock::Type::Text, std::move(*notice)});
          entry["noticeIndex"] = nlohmann::json::array({nidx});
        }
      }
      const int cidx = static_cast<int>(delta_msg.content.size());
      delta_msg.content.push_back({llm::ContentBlock::Type::Text, s.text});
      entry["contentIndex"] = cidx;
      sec_arr.push_back(std::move(entry));
    }
  }

  if (sec_arr.empty()) {
    return std::nullopt;
  }

  if (desired_complete) {
    return buildFullResetEvent(false);
  }

  delta_msg.source = {
      {"kind", "system-prompt"},
      {"sections", std::move(sec_arr)},
  };
  compat::SessionEvent ev;
  ev.type = "system/message";
  ev.time_ms = now_ms;
  ev.surface_op = true;
  ev.data = {
      {"turn", turn},
      {"step", step},
      {"message", llm::messageToJson(delta_msg)},
  };
  return ev;
}

std::optional<compat::SessionEvent> reconcileRuntimeContextEvent(
    const std::vector<compat::SessionEvent>& existing_events,
    const SystemPromptAssemblyInput& input,
    int64_t now_ms) {
  if (!input.preset.include_runtime_context) {
    return std::nullopt;
  }
  // 实时开关关闭时抑制 optional 条目，required 条目（工作目录/会话环境等）保留
  const bool suppress_optional = (input.preset.id == "minimal") || !input.include_runtime_context;

  std::vector<RuntimeContextEntry> entries;
  if (!input.workspace_root.empty()) {
    entries.push_back({
        "working-directory",
        100,
        "Current working directory: " + input.workspace_root,
        true,
    });
  }
  if (!suppress_optional) {
    entries.push_back({
        "sandbox-policy",
        110,
        "Sandbox mode: " + std::string(sandboxModeName(input.sandbox_mode)),
        false,
    });
    const std::string effective_policy =
        input.approval_policy.empty() ? std::string("on-request") : input.approval_policy;
    std::string approval_text;
    if (effective_policy == "never") {
      approval_text =
          "Approval policy: never. Approval prompts are disabled in this session: actions that require "
          "approval are rejected automatically — do not request approval or sandbox escalation "
          "(do not set `sandbox_permissions`).";
    } else if (effective_policy == "ask" || effective_policy == "on-request") {
      approval_text =
          "Approval policy: " + effective_policy +
          ". Approval prompts are enabled in this session: operations that require approval may ask "
          "through the configured approval gate; without an available gate, the request fails closed.";
    } else {
      approval_text =
          "Approval policy: " + effective_policy +
          ". Operations that require approval follow the configured approval gate and fail closed if unavailable.";
    }
    entries.push_back({
        "approval-policy",
        115,
        std::move(approval_text),
        false,
    });
    if (input.delegation_depth > 0) {
      std::string deleg_text =
          "You are a delegated subagent (depth " + std::to_string(input.delegation_depth) +
          "): your permission scope was fixed when you were started and cannot be widened from inside this session — "
          "operations that require approval are rejected automatically. When the task needs access beyond that scope, "
          "do not retry the denied operation; state the limitation in your reply so the delegating agent can handle it.";
      if (!input.subagent_role.empty()) {
        deleg_text += " Subagent role: " + input.subagent_role + ".";
      }
      entries.push_back({
          "subagent-delegation",
          120,
          std::move(deleg_text),
          false,
      });
    }
  }
  // 合并插件动态贡献的 runtime-context 段落（如 subagent:identity、tool:subagent:depth），统一按 (order, name) 排序去重
  for (const auto& extra : input.extra_runtime_context) {
    if (extra.text.empty()) continue;
    if (suppress_optional && !extra.required) continue;
    entries.push_back(extra);
  }
  if (entries.empty()) return std::nullopt;

  std::unordered_map<std::string, RuntimeContextEntry> dedup_entries;
  for (auto& e : entries) {
    dedup_entries[e.name] = std::move(e);
  }
  entries.clear();
  entries.reserve(dedup_entries.size());
  for (auto& [_, e] : dedup_entries) {
    entries.push_back(std::move(e));
  }
  std::sort(entries.begin(), entries.end(), [](const RuntimeContextEntry& a, const RuntimeContextEntry& b) {
    return a.order != b.order ? (a.order < b.order) : (a.name < b.name);
  });

  nlohmann::json sections_json = nlohmann::json::array();
  std::string body = "<system-reminder>\nThe following information describes your current session:\n\n";
  for (size_t i = 0; i < entries.size(); ++i) {
    if (i > 0) body.append("\n\n");
    body.append(entries[i].text);
    sections_json.push_back({{"name", entries[i].name}, {"text", entries[i].text}});
  }
  body.append("\n</system-reminder>");

  // 检查当前活跃 Surface 上最后一条 runtime-context 环境快照是否完全一致（Compaction 遮蔽后会自动缺失并重新补入）
  const auto surface_nodes = buildSurfaceNodes(existing_events);
  nlohmann::json last_sections;
  for (const auto& n : surface_nodes) {
    if (n.event_type != "user/message" || !n.message.source.is_object()) continue;
    const auto& src = n.message.source;
    if (src.value("kind", std::string{}) == "runtime-context" &&
        src.value("form", std::string{}) == "snapshot" &&
        src.contains("sections") && src["sections"].is_array()) {
      const auto& sarr = src["sections"];
      if (!sarr.empty() && sarr[0].is_object() &&
          sarr[0].value("name", std::string{}).starts_with("agents-md:")) {
        continue;
      }
      last_sections = sarr;
    }
  }
  if (last_sections == sections_json) {
    return std::nullopt;
  }

  llm::Message msg;
  msg.role = llm::Message::Role::User;
  msg.source = {
      {"kind", "runtime-context"},
      {"form", "snapshot"},
      {"sections", std::move(sections_json)},
  };
  msg.content.push_back({llm::ContentBlock::Type::Text, std::move(body)});

  compat::SessionEvent ev;
  ev.type = "user/message";
  ev.time_ms = now_ms;
  ev.surface_op = true;
  ev.data = llm::messageToJson(msg);
  return ev;
}

std::optional<compat::SessionEvent> reconcileTimeContextEvent(
    const std::vector<compat::SessionEvent>& existing_events,
    int64_t now_ms) {
  static constexpr int64_t kThrottleMs = 10LL * 60LL * 1000LL;

  // 扫描全量日志而非仅存活 surface，避免压缩后未满 10 分钟重复注入
  int64_t last_time_ms = 0;
  for (const auto& ev : existing_events) {
    if (ev.type != "user/message" || !ev.data.is_object()) continue;
    const nlohmann::json* src = nullptr;
    if (ev.data.contains("source") && ev.data["source"].is_object()) {
      src = &ev.data["source"];
    } else if (ev.data.contains("message") && ev.data["message"].is_object() &&
               ev.data["message"].contains("source") && ev.data["message"]["source"].is_object()) {
      src = &ev.data["message"]["source"];
    }
    if (src != nullptr && src->value("kind", std::string{}) == "time-context") {
      last_time_ms = std::max(last_time_ms, ev.time_ms);
    }
  }
  if (last_time_ms > 0 && now_ms >= last_time_ms && (now_ms - last_time_ms) < kThrottleMs) {
    return std::nullopt;
  }

  const std::time_t sec = static_cast<std::time_t>(now_ms / 1000);
  std::tm local_tm{};
  std::tm utc_tm{};
#if defined(_WIN32)
  localtime_s(&local_tm, &sec);
  gmtime_s(&utc_tm, &sec);
#else
  localtime_r(&sec, &local_tm);
  gmtime_r(&sec, &utc_tm);
#endif
  // 计算本地时区相对 UTC 的分钟偏移
  int day_diff = local_tm.tm_yday - utc_tm.tm_yday;
  if (day_diff > 1) day_diff = -1;
  else if (day_diff < -1) day_diff = 1;
  const int offset_min = day_diff * 1440 + (local_tm.tm_hour - utc_tm.tm_hour) * 60 + (local_tm.tm_min - utc_tm.tm_min);
  const char sign = offset_min >= 0 ? '+' : '-';
  const int abs_min = offset_min >= 0 ? offset_min : -offset_min;

  char time_text[160]{};
  std::snprintf(time_text, sizeof(time_text),
                "Time sampled while preparing turn: %04d-%02d-%02d %02d:%02d (UTC%c%02d:%02d)",
                local_tm.tm_year + 1900, local_tm.tm_mon + 1, local_tm.tm_mday,
                local_tm.tm_hour, local_tm.tm_min, sign, abs_min / 60, abs_min % 60);

  llm::Message msg;
  msg.role = llm::Message::Role::User;
  msg.source = {
      {"kind", "time-context"},
      {"form", "snapshot"},
      {"sections", nlohmann::json::array({{{"name", "time-context"}, {"text", time_text}}})},
  };
  msg.content.push_back({llm::ContentBlock::Type::Text, std::string("<system-reminder>\n") + time_text + "\n</system-reminder>"});

  compat::SessionEvent ev;
  ev.type = "user/message";
  ev.time_ms = now_ms;
  ev.surface_op = true;
  ev.data = llm::messageToJson(msg);
  return ev;
}

std::vector<compat::SessionEvent> reconcileBootstrapContextEvents(
    const std::vector<compat::SessionEvent>& existing_events,
    const SessionBootstrapContext& boot,
    const ResolvedSessionPreset& preset,
    const std::filesystem::path& dsh_home,
    const std::optional<std::filesystem::path>& ws_opt,
    const std::vector<compat::SkillDescriptor>& all_skills,
    bool& boot_extra_emitted,
    int64_t now_ms) {
  std::vector<compat::SessionEvent> evs;
  const auto active_nodes = buildSurfaceNodes(existing_events);

  auto hasSurfaceSource = [&](std::string_view kind, std::string_view sec_prefix) {
    for (const auto& n : active_nodes) {
      if (n.event_type != "user/message" || !n.message.source.is_object()) continue;
      const auto& src = n.message.source;
      if (src.value("kind", std::string{}) != kind) continue;
      if (sec_prefix.empty()) return true;
      if (src.contains("sections") && src["sections"].is_array() && !src["sections"].empty() &&
          src["sections"][0].is_object() &&
          src["sections"][0].value("name", std::string{}).starts_with(sec_prefix)) {
        return true;
      }
    }
    return false;
  };

  if (boot.enable_default_agents_md && ws_opt.has_value() &&
      !hasSurfaceSource("agent-instructions", {}) &&
      !hasSurfaceSource("runtime-context", "agents-md:")) {
    auto agents_files = compat::discoverAgentsInstructions(*ws_opt, *ws_opt, 32 * 1024, dsh_home);
    if (!agents_files.empty()) {
      auto canonicalKey = [](const std::filesystem::path& p) {
        std::error_code ec;
        auto w = std::filesystem::weakly_canonical(p, ec);
        std::string s = utf::wideToUtf8((ec ? p : w).wstring());
        for (char& c : s) {
          if (c == '\\') c = '/';
#ifdef _WIN32
          if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
#endif
        }
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        return s;
      };
      const std::string dsh_home_key = dsh_home.empty() ? std::string{} : canonicalKey(dsh_home);
      const std::string agents_home_key =
          (!dsh_home.empty() && !dsh_home.parent_path().empty() && dsh_home.parent_path() != dsh_home)
              ? canonicalKey(dsh_home.parent_path() / ".agents")
              : std::string{};

      // 生成 displayPath 与 scope（<dir>\0<filename>）
      auto makeInstructionChange = [&](const std::filesystem::path& file_path) -> std::pair<std::string, std::string> {
        const std::string fname = utf::wideToUtf8(file_path.filename().wstring());
        const std::string parent_key = canonicalKey(file_path.parent_path());
        if (!dsh_home_key.empty() && parent_key == dsh_home_key) {
          std::string scope = "user-global";
          scope.push_back('\0');
          scope += fname;
          return {"~/.dsh/" + fname, std::move(scope)};
        }
        if (!agents_home_key.empty() && parent_key == agents_home_key) {
          std::string scope = "agents-global";
          scope.push_back('\0');
          scope += fname;
          return {"~/.agents/" + fname, std::move(scope)};
        }
        std::error_code ec;
        std::string rel = utf::wideToUtf8(std::filesystem::relative(file_path, *ws_opt, ec).wstring());
        if (ec || rel.empty()) rel = utf::wideToUtf8(file_path.wstring());
        for (char& c : rel) {
          if (c == '\\') c = '/';
        }
        const size_t slash = rel.find('/');
        const std::string_view first_seg = (slash == std::string::npos) ? std::string_view(rel)
                                                                        : std::string_view(rel).substr(0, slash);
        if (first_seg == "user-global" || first_seg == "agents-global") {
          rel = "./" + rel;
        }
        const size_t last_slash = rel.rfind('/');
        std::string dir = (last_slash == std::string::npos) ? std::string(".") : rel.substr(0, last_slash);
        std::string scope = std::move(dir);
        scope.push_back('\0');
        scope += fname;
        return {std::move(rel), std::move(scope)};
      };

      std::string rem = "<system-reminder>\nWorkspace instructions (AGENTS.md):\n";
      nlohmann::json changes = nlohmann::json::array();
      for (const auto& af : agents_files) {
        auto [display_path, scope] = makeInstructionChange(af.path);
        rem += "\n--- " + display_path + " ---\n" + af.content + "\n";
        changes.push_back({{"action", "set"}, {"scope", std::move(scope)}, {"path", std::move(display_path)}});
      }
      rem += "</system-reminder>";
      llm::Message m;
      m.role = llm::Message::Role::User;
      m.source = {
          {"kind", "agent-instructions"},
          {"form", "instructions"},
          {"baseline", true},
          {"changes", std::move(changes)},
      };
      m.content.push_back({llm::ContentBlock::Type::Text, std::move(rem)});
      compat::SessionEvent e{"user/message", 0, now_ms, llm::messageToJson(m)};
      e.surface_op = true;
      evs.push_back(std::move(e));
    }
  }

  if (boot.enable_default_skills) {
    if (auto skill_ev = reconcileSkillCatalogEvent(existing_events, all_skills, now_ms)) {
      evs.push_back(std::move(*skill_ev));
    }
  }

  if (!boot_extra_emitted && (preset.load_agents_md || preset.load_skills)) {
    boot_extra_emitted = true;
    for (const auto& item : boot.extra_items) {
      if (item.target != SessionBootstrapItem::Target::ContextMessage || item.content.empty()) continue;
      llm::Message m;
      m.role = llm::Message::Role::User;
      m.source = {{"kind", item.kind.empty() ? "runtime-context" : item.kind},
                  {"name", item.name},
                  {"meta", item.metadata}};
      m.content.push_back({llm::ContentBlock::Type::Text, "<system-reminder>\n" + item.content + "\n</system-reminder>"});
      compat::SessionEvent e{"user/message", 0, now_ms, llm::messageToJson(m)};
      e.surface_op = true;
      evs.push_back(std::move(e));
    }
  }

  return evs;
}

}  // namespace dsh::agent
