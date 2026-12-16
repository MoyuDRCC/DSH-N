#include "exec/tools/interaction_tools.h"

#include "exec/tools/tool_registrars.h"
#include "exec/tools/workflow_tool.h"

#include "agent/dynamic_skill_registry.h"
#include "agent/preset_registry.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace dsh::exec::detail {

namespace {

std::string trimWhitespace(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

bool equalsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

// 校验计划正文去前导空白后以 Markdown 一级标题 "# <非空文本>" 开头，并提取标题文本
bool extractLeadingH1Heading(std::string_view plan, std::string& heading_out) {
  size_t b = 0;
  while (b < plan.size() && std::isspace(static_cast<unsigned char>(plan[b]))) ++b;
  if (b >= plan.size() || plan[b] != '#') return false;
  if (b + 1 >= plan.size() || (plan[b + 1] != ' ' && plan[b + 1] != '\t')) return false;
  const size_t line_end = plan.find('\n', b);
  const std::string_view first_line =
      (line_end == std::string_view::npos) ? plan.substr(b + 1) : plan.substr(b + 1, line_end - (b + 1));
  std::string title = trimWhitespace(first_line);
  if (title.empty()) return false;
  heading_out = std::move(title);
  return true;
}

// 提取 Markdown 中首个任意级别标题（用于卡片摘要展示）
std::string extractFirstMarkdownHeading(std::string_view md) {
  size_t pos = 0;
  while (pos < md.size()) {
    const size_t nl = md.find('\n', pos);
    const std::string_view line = (nl == std::string_view::npos) ? md.substr(pos) : md.substr(pos, nl - pos);
    size_t hashes = 0;
    while (hashes < line.size() && hashes < 6 && line[hashes] == '#') ++hashes;
    if (hashes > 0 && hashes < line.size() && (line[hashes] == ' ' || line[hashes] == '\t')) {
      std::string title = trimWhitespace(line.substr(hashes + 1));
      if (!title.empty()) return title;
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  return {};
}

// 按名加载 SKILL.md（磁盘、动态技能注册表与内置虚拟技能）并通过 deferred_messages 注入上下文
class SkillTool final : public agent::ITool {
public:
  explicit SkillTool(std::shared_ptr<agent::DynamicSkillRegistry> dynamic_skills = nullptr)
      : dynamic_skills_(std::move(dynamic_skills)) {}

  llm::ToolSchema schema() const override {
    return {
        "skill",
        "Load the full SKILL.md instructions and base directory of an available skill by name.",
        {{"type", "object"},
         {"properties", {{"name", {{"type", "string"}, {"description", "Exact skill name from <available_skills>."}}}}},
         {"required", nlohmann::json::array({"name"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"name", {{"type", "string"}}},
            {"provider", {{"type", "string"}}},
            {"resourceBase", {
                {"oneOf", nlohmann::json::array({
                    {
                        {"type", "object"},
                        {"additionalProperties", false},
                        {"properties", {
                            {"kind", {{"type", "string"}, {"const", "directory"}}},
                            {"path", {{"type", "string"}}},
                        }},
                        {"required", nlohmann::json::array({"kind", "path"})},
                    },
                    {
                        {"type", "object"},
                        {"additionalProperties", false},
                        {"properties", {
                            {"kind", {{"type", "string"}, {"const", "opaque"}}},
                            {"description", {{"type", "string"}}},
                        }},
                        {"required", nlohmann::json::array({"kind", "description"})},
                    },
                })},
            }},
            {"content", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"name", "provider", "content"})},
    };
  }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"generic", "加载技能", args.value("name", std::string{}), {}};
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string name = args.value("name", args.value("skill", std::string{}));
    if (name.empty()) return {"Missing required skill 'name'", true};

    const auto preset_resolved = agent::AgentPresetRegistry::shared().resolveForSession(ctx.preset, {});
    if (preset_resolved.excluded_skills.contains(name)) {
      return {"Skill '" + name + "' is unknown or not available in preset '" + ctx.preset + "'.", true};
    }

    const agent::SkillQueryContext qctx{
        ctx.delegation_depth,
        (ctx.world && ctx.world->isRemote()),
        ctx.session_id,
    };

    const std::filesystem::path home = ctx.dsh_home.empty() ? compat::resolveDshHome() : ctx.dsh_home;
    std::optional<std::filesystem::path> ws_opt;
    if (!qctx.is_remote_host && !ctx.workspace_root.empty()) {
      ws_opt = std::filesystem::path(utf::utf8ToWide(ctx.workspace_root));
    }

    std::string resolve_err;
    if (auto resolved = agent::resolveSkillContentForSession(
            name, home, ws_opt, dynamic_skills_, !qctx.is_remote_host,
            /*require_user_invocable=*/false, qctx, &resolve_err)) {
      return buildResolvedResult(*resolved, ctx);
    }
    if (!resolve_err.empty()) {
      return {std::move(resolve_err), true};
    }

    // 汇总当前上下文实际可用的技能列表用于错误诊断
    std::set<std::string> available_names;
    if (!qctx.is_remote_host) {
      for (const auto& s : compat::discoverSkills(home, ws_opt)) {
        if (!s.disable_model_invocation && !preset_resolved.excluded_skills.contains(s.name)) {
          available_names.insert(s.name);
        }
      }
    }
    if (dynamic_skills_) {
      for (const auto& ds : dynamic_skills_->collectAll(qctx)) {
        if (ds.model_invocable && !preset_resolved.excluded_skills.contains(ds.name)) {
          available_names.insert(ds.name);
        }
      }
    }
    for (const char* vsk : {"dsh-doc", "office"}) {
      if (!preset_resolved.excluded_skills.contains(vsk)) available_names.insert(vsk);
    }
    std::string available;
    for (const auto& an : available_names) {
      if (!available.empty()) available += ", ";
      available += an;
    }
    return {"Unknown skill '" + name + "'. Available skills: " + available, true};
  }

private:
  // 统一将 3 级解析结果组装为 skill 工具结果、deferred_messages 及 PTC 程序化结构
  static agent::ToolResult buildResolvedResult(const agent::ResolvedSkillBody& resolved,
                                               const agent::ToolExecutionContext& ctx) {
    llm::Message dm;
    dm.role = llm::Message::Role::User;
    dm.source = {{"kind", "skill"}, {"name", resolved.name}, {"callId", ctx.call_id}};
    dm.content.push_back({llm::ContentBlock::Type::Text, resolved.rendered_xml, {}, {}, {}, {}, {}, {}});

    agent::ToolResult tr;
    tr.deferred_messages.push_back(std::move(dm));

    nlohmann::json meta = {{"skill", resolved.name}, {"provider", resolved.provider}};
    std::optional<nlohmann::json> resource_base;
    if (resolved.resource_base_kind == agent::SkillResourceBaseKind::Opaque) {
      tr.output = "Loaded skill '" + resolved.name + "'. Instructions injected below.";
      resource_base = nlohmann::json{{"kind", "opaque"}, {"description", resolved.opaque_resource_desc}};
      meta["resourceBase"] = *resource_base;
    } else if (!resolved.resource_path.empty()) {
      tr.output = resolved.is_builtin
                      ? ("Loaded built-in skill '" + resolved.name + "'. Instructions injected below.")
                      : ("Loaded skill '" + resolved.name + "' (base_dir: " + resolved.resource_path +
                         "). Instructions injected below.");
      meta["baseDir"] = resolved.resource_path;
      resource_base = nlohmann::json{{"kind", "directory"}, {"path", resolved.resource_path}};
      if (!resolved.is_builtin) meta["resourceBase"] = *resource_base;
    } else {
      tr.output = "Loaded built-in skill '" + resolved.name + "'. Instructions injected below.";
    }
    tr.meta = std::move(meta);

    if (ctx.for_program) {
      nlohmann::json pv = {
          {"name", resolved.name},
          {"provider", resolved.provider},
          {"content", resolved.raw_content},
      };
      if (resource_base.has_value()) {
        pv["resourceBase"] = std::move(*resource_base);
      }
      tr.program_value = std::move(pv);
    }
    return tr;
  }

  std::shared_ptr<agent::DynamicSkillRegistry> dynamic_skills_;
};

// 结构化用户问答交互门禁
class AskUserQuestionTool final : public agent::ITool {
public:
  llm::ToolSchema schema() const override {
    nlohmann::json opt_schema = nlohmann::json::object();
    opt_schema["type"] = "object";
    opt_schema["properties"] = {{"label", {{"type", "string"}}}, {"description", {{"type", "string"}}}};
    opt_schema["required"] = nlohmann::json::array({"label"});

    nlohmann::json q_props = nlohmann::json::object();
    q_props["header"] = {{"type", "string"}, {"description", "Short chip label (<= 16 chars)."}};
    q_props["question"] = {{"type", "string"}, {"description", "Clear question text."}};
    q_props["multi_select"] = {{"type", "boolean"}};
    q_props["options"] = {{"type", "array"}, {"items", std::move(opt_schema)}};

    nlohmann::json q_item = nlohmann::json::object();
    q_item["type"] = "object";
    q_item["properties"] = std::move(q_props);
    q_item["required"] = nlohmann::json::array({"question", "options"});

    nlohmann::json root = nlohmann::json::object();
    root["type"] = "object";
    root["properties"] = {{"questions", {{"type", "array"}, {"items", std::move(q_item)}}}};
    root["required"] = nlohmann::json::array({"questions"});
    return {
        "ask_user_question",
        "Ask the user 1 to 4 structured multiple-choice questions to clarify ambiguous requirements or design choices.",
        std::move(root),
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"answers", {{"type", "array"},
                         {"items", {{"type", "object"},
                                    {"additionalProperties", false},
                                    {"properties", {
                                        {"id", {{"type", "string"}}},
                                        {"selected", {{"type", "array"}, {"items", {{"type", "string"}}}}},
                                        {"custom", {{"type", "string"}}},
                                    }},
                                    {"required", nlohmann::json::array({"id", "selected"})}}}}},
        }},
        {"required", nlohmann::json::array({"answers"})},
    };
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  int64_t defaultTimeoutMs() const noexcept override { return 0; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.delegation_depth == 0;
  }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    std::string sub;
    if (args.contains("questions") && args["questions"].is_array() && !args["questions"].empty() &&
        args["questions"][0].is_object()) {
      sub = utf::truncateUtf8Safe(args["questions"][0].value("question", std::string{}), 80, "…");
    }
    return {"question", "向用户提问", std::move(sub), {}};
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!ctx.interaction) {
      return {"USER_INTERACTION_UNAVAILABLE: Current headless session has no interactive prompt gate.", true};
    }
    if (!args.contains("questions") || !args["questions"].is_array() || args["questions"].empty()) {
      return {"'questions' must be a non-empty array", true};
    }

    std::vector<agent::UserQuestionItem> items;
    std::vector<std::string> item_ids;
    for (const auto& qj : args["questions"]) {
      if (!qj.is_object() || items.size() >= 4) break;
      agent::UserQuestionItem qi;
      qi.header = qj.value("header", std::string{});
      qi.question = qj.value("question", std::string{});
      qi.multi_select = qj.value("multi_select", qj.value("is_multi_select", false));
      if (qj.contains("options") && qj["options"].is_array()) {
        for (const auto& oj : qj["options"]) {
          if (oj.is_object()) {
            qi.options.push_back({oj.value("label", std::string{}), oj.value("description", std::string{})});
          } else if (oj.is_string()) {
            qi.options.push_back({oj.get<std::string>(), {}});
          }
        }
      }
      if (!qi.question.empty()) {
        std::string qid = qj.value("id", std::string{});
        if (qid.empty()) qid = "q" + std::to_string(items.size() + 1);
        item_ids.push_back(std::move(qid));
        items.push_back(std::move(qi));
      }
    }
    if (items.empty()) return {"No valid question items parsed", true};

    auto resp = ctx.interaction->askQuestions(ctx.session_id, ctx.call_id, items, ctx.stop);
    if (resp.cancelled || ctx.stop.stop_requested()) {
      return {"User skipped or cancelled the question prompt.", true};
    }

    std::ostringstream out;
    nlohmann::json qa_json = nlohmann::json::array();
    nlohmann::json answers_arr = nlohmann::json::array();
    for (size_t i = 0; i < items.size(); ++i) {
      const auto& ans = (i < resp.answers.size()) ? resp.answers[i] : std::vector<std::string>{};
      std::string joined;
      for (size_t k = 0; k < ans.size(); ++k) {
        if (k > 0) joined += ", ";
        joined += ans[k];
      }
      if (joined.empty()) joined = "(no selection)";
      out << "Q: " << items[i].question << "\nA: " << joined << "\n\n";
      qa_json.push_back({{"header", items[i].header}, {"question", items[i].question}, {"answers", ans}});
      if (ctx.for_program) {
        answers_arr.push_back({{"id", item_ids[i]}, {"selected", ans}});
      }
    }
    agent::ToolResult tr{out.str(), false, nlohmann::json{{"cardType", "question_answered"}, {"qa", std::move(qa_json)}}};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{{"answers", std::move(answers_arr)}};
    }
    return tr;
  }
};

// 计划审阅与同步阻塞退出工具（单会话按需披露，退出不撤回以保 KV Cache）
class ExitPlanModeTool final : public agent::ITool {
public:
  llm::ToolSchema schema() const override {
    return {
        "exit_plan_mode",
        "Use only in plan mode. Present your complete Markdown plan (starting with a '# ' heading) for user review "
        "and, on approval, leave plan mode so implementation begins from your next step. If the user requests "
        "revisions, their feedback is returned in the tool result.",
        {{"type", "object"},
         {"properties", {
             {"title", {{"type", "string"}, {"description", "Optional concise plan title (defaults to the leading '# ' heading)."}}},
             {"plan", {{"type", "string"}, {"description", "The complete plan as Markdown, starting with a '# ' heading that names it."}}},
         }},
         {"required", nlohmann::json::array({"plan"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"approved", {{"type", "boolean"}}},
            {"reason", {{"type", "string"}}},
        }},
        {"required", nlohmann::json::array({"approved"})},
    };
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  int64_t defaultTimeoutMs() const noexcept override { return 0; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    // 渐进披露：仅主会话在进入过 Plan 模式后暴露，退出 Plan 模式后继续保留以稳定工具前缀缓存
    return act.delegation_depth == 0 && (act.plan_mode || act.plan_entered);
  }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    std::string title = trimWhitespace(args.value("title", std::string{}));
    if (title.empty()) {
      title = extractFirstMarkdownHeading(args.value("plan", std::string{}));
    }
    if (title.empty()) title = "Implementation Plan";
    return {"plan", "提交实施方案", std::move(title), {}};
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (!ctx.plan_mode) {
      return {"PLAN_NOT_ACTIVE: exit_plan_mode is only available in plan mode. "
              "Plan mode is already inactive; proceed directly with normal execution.",
              true};
    }

    std::string plan = args.value("plan", std::string{});
    std::string title = trimWhitespace(args.value("title", std::string{}));
    std::string h1_heading;
    if (!extractLeadingH1Heading(plan, h1_heading)) {
      const std::string trimmed_plan = trimWhitespace(plan);
      if (!trimmed_plan.empty() && !title.empty()) {
        // 模型显式传入 title 且正文省略一级标题时自动补全规范 Markdown 标题头
        plan = "# " + title + "\n\n" + trimmed_plan;
        h1_heading = title;
      } else {
        return {"INVALID_ARGS: exit_plan_mode requires a non-empty Markdown 'plan' starting with a top-level '# ' "
                "heading (e.g. '# Implementation Plan'). Add a '# ' title at the beginning and call exit_plan_mode again.",
                true};
      }
    }
    if (title.empty()) title = h1_heading;

    // 交互通道可用时同步挂起 plan-review 审阅弹窗，按用户裁决同轮开工、同轮修订或交还回合
    if (ctx.interaction != nullptr) {
      agent::UserQuestionItem item;
      item.header = title.empty() ? "实施方案审阅" : title;
      item.question = "请审阅实施计划并选择是否批准执行";
      item.detail = plan;
      item.intent_kind = "plan-review";
      item.options = {
          {"Approve", "批准方案并退出计划模式开始执行"},
          {"Keep planning", "保持计划模式并根据意见修订"},
      };

      const auto resp = ctx.interaction->askQuestions(ctx.session_id, ctx.call_id, {item}, ctx.stop);
      if (ctx.stop.stop_requested()) {
        return {"Plan review aborted because the current turn was cancelled.", true};
      }
      if (resp.cancelled) {
        // 用户关闭/忽略审阅弹窗：保持 Plan 模式并结束本轮，等待用户自由回复
        nlohmann::json payload = {{"approved", false}, {"reason", "dismissed"}};
        agent::ToolResult tr;
        tr.output = payload.dump();
        tr.is_error = false;
        tr.conclude_turn = true;
        tr.meta = nlohmann::json{
            {"cardType", "plan_review"},
            {"status", "dismissed"},
            {"title", title},
            {"plan", plan},
        };
        if (ctx.for_program) tr.program_value = std::move(payload);
        return tr;
      }

      const auto& ans = !resp.answers.empty() ? resp.answers[0] : std::vector<std::string>{};
      const bool is_approved =
          !ans.empty() && equalsIgnoreCaseAscii(trimWhitespace(ans[0]), "Approve") &&
          std::all_of(ans.begin() + 1, ans.end(),
                      [](const std::string& extra) { return trimWhitespace(extra).empty(); });
      if (is_approved) {
        // 批准执行：延迟在下一步 pre-step 退出 Plan 模式，同轮下一步直接开始实施
        nlohmann::json payload = {{"approved", true}};
        agent::ToolResult tr;
        tr.output = payload.dump();
        tr.is_error = false;
        tr.conclude_turn = false;
        tr.next_plan_mode = false;
        tr.meta = nlohmann::json{
            {"cardType", "plan_review"},
            {"status", "approved"},
            {"title", title},
            {"plan", plan},
        };
        if (ctx.for_program) tr.program_value = std::move(payload);
        return tr;
      }

      // 修订分支：提取用户除动作选项标签之外的修改意见，以错误结果同轮回传模型修订
      std::string feedback;
      for (const auto& entry : ans) {
        std::string trimmed = trimWhitespace(entry);
        if (trimmed.empty() ||
            equalsIgnoreCaseAscii(trimmed, "Approve") ||
            equalsIgnoreCaseAscii(trimmed, "Keep planning")) {
          continue;
        }
        if (!feedback.empty()) feedback.push_back('\n');
        feedback.append(trimmed);
      }
      agent::ToolResult tr;
      tr.is_error = true;
      tr.conclude_turn = false;
      tr.output = feedback.empty()
                      ? "The user chose to keep planning; revise the plan and call exit_plan_mode again."
                      : ("The user chose to keep planning and provided the following feedback:\n" + feedback +
                         "\n\nRevise the plan to incorporate this feedback and call exit_plan_mode again.");
      tr.meta = nlohmann::json{
          {"cardType", "plan_review"},
          {"status", "revision_requested"},
          {"title", title},
          {"plan", plan},
          {"feedback", feedback},
      };
      return tr;
    }

    // 无头模式回退：无交互门禁时收敛当前轮并附带结构化计划卡片，防止崩溃
    agent::ToolResult tr;
    tr.output = "Plan submitted for user review ('" + title +
                "'). No interactive review gate is attached; staying in plan mode until the user approves.";
    tr.conclude_turn = true;
    tr.meta = nlohmann::json{
        {"cardType", "plan_review"},
        {"status", "pending"},
        {"title", title},
        {"plan", plan},
    };
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{{"approved", false}, {"reason", "headless"}};
    }
    return tr;
  }
};

class TodoWriteTool final : public agent::ITool {
public:
  llm::ToolSchema schema() const override {
    return {
        "todo_write",
        "Update the structured task checklist for the current session.",
        {{"type", "object"},
         {"properties", {
             {"todos", {{"type", "array"},
                        {"items", {{"type", "object"},
                                   {"additionalProperties", false},
                                   {"properties", {{"content", {{"type", "string"}}},
                                                   {"status", {{"type", "string"},
                                                               {"enum", nlohmann::json::array({"pending", "in_progress", "completed"})}}}}},
                                   {"required", nlohmann::json::array({"content", "status"})}}}}},
         }},
         {"required", nlohmann::json::array({"todos"})}},
    };
  }
  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"todos", {{"type", "array"},
                       {"items", {{"type", "object"},
                                  {"additionalProperties", false},
                                  {"properties", {
                                      {"content", {{"type", "string"}}},
                                      {"status", {{"type", "string"},
                                                  {"enum", nlohmann::json::array({"pending", "in_progress", "completed"})}}},
                                  }},
                                  {"required", nlohmann::json::array({"content", "status"})}}}}},
            {"counts", {{"type", "object"},
                        {"additionalProperties", false},
                        {"properties", {
                            {"pending", {{"type", "integer"}}},
                            {"inProgress", {{"type", "integer"}}},
                            {"completed", {{"type", "integer"}}},
                        }},
                        {"required", nlohmann::json::array({"pending", "inProgress", "completed"})}}},
        }},
        {"required", nlohmann::json::array({"todos", "counts"})},
    };
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  agent::ToolPresentation presentCall(const nlohmann::json&, std::string_view) const override {
    return {"generic", "更新任务清单", {}, {}};
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const nlohmann::json* list = nullptr;
    if (args.contains("todos") && args["todos"].is_array()) list = &args["todos"];
    else if (args.contains("items") && args["items"].is_array()) list = &args["items"];
    if (list == nullptr) {
      return {"INVALID_ARGS: 'todos' must be an array", true};
    }

    // 严格对齐原版 tool-todo：仅落盘经校验的 { content, status }，剔除多余字段并拒绝非法项
    nlohmann::json canonical_todos = nlohmann::json::array();
    int pending = 0, in_progress = 0, completed = 0;
    for (const auto& item : *list) {
      if (!item.is_object() || !item.contains("content") || !item["content"].is_string() ||
          !item.contains("status") || !item["status"].is_string()) {
        return {"INVALID_ARGS: each todo item must be an object with string 'content' and 'status'", true};
      }
      std::string content = item["content"].get<std::string>();
      while (!content.empty() && std::isspace(static_cast<unsigned char>(content.front()))) content.erase(content.begin());
      while (!content.empty() && std::isspace(static_cast<unsigned char>(content.back()))) content.pop_back();
      if (content.empty()) {
        return {"INVALID_ARGS: todo 'content' must be non-empty", true};
      }
      const std::string st = item["status"].get<std::string>();
      if (st == "pending") ++pending;
      else if (st == "in_progress") ++in_progress;
      else if (st == "completed") ++completed;
      else return {"INVALID_ARGS: todo 'status' must be pending, in_progress, or completed", true};
      canonical_todos.push_back({{"content", std::move(content)}, {"status", st}});
    }

    if (ctx.emit_session_event) {
      ctx.emit_session_event("todo/write", {{"todos", canonical_todos}});
    }
    agent::ToolResult tr{"Updated " + std::to_string(canonical_todos.size()) + " todo item(s).", false,
                         nlohmann::json{{"todos", canonical_todos}}};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"todos", std::move(canonical_todos)},
          {"counts", {{"pending", pending}, {"inProgress", in_progress}, {"completed", completed}}},
      };
    }
    return tr;
  }
};

}  // namespace

void registerInteractionAndWorkflowTools(agent::ToolRegistry& registry, const BuiltinToolDeps& deps) {
  registry.registerTool(std::make_shared<SkillTool>(registry.dynamicSkills()));
  registry.registerTool(std::make_shared<AskUserQuestionTool>());
  registry.registerTool(std::make_shared<ExitPlanModeTool>());
  registry.registerTool(std::make_shared<TodoWriteTool>());
  registry.registerTool(makeWorkflowTool(&registry, deps.default_world));
}

}  // namespace dsh::exec::detail
