#include "exec/tools/tool_registrars.h"
#include "exec/tools/workflow_tool.h"

#include "agent/dynamic_skill_registry.h"
#include "agent/preset_registry.h"
#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace dsh::exec::detail {

namespace {

std::string escapeSkillXmlAttr(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '&') out.append("&amp;");
    else if (c == '"') out.append("&quot;");
    else if (c == '<') out.append("&lt;");
    else out.push_back(c);
  }
  return out;
}

std::string escapeSkillXmlText(std::string_view value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '&') out.append("&amp;");
    else if (c == '<') out.append("&lt;");
    else if (c == '>') out.append("&gt;");
    else out.push_back(c);
  }
  return out;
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
    std::vector<compat::SkillDescriptor> disk_skills;
    if (!qctx.is_remote_host) {
      std::optional<std::filesystem::path> ws_opt;
      if (!ctx.workspace_root.empty()) {
        ws_opt = std::filesystem::path(utf::utf8ToWide(ctx.workspace_root));
      }
      disk_skills = compat::discoverSkills(home, ws_opt);
      std::error_code ec;
      const auto bundles_dir = home / "plugins";
      if (std::filesystem::is_directory(bundles_dir, ec)) {
        for (const auto& bundle : std::filesystem::directory_iterator(bundles_dir, ec)) {
          if (!bundle.is_directory(ec)) continue;
          for (auto& bs : compat::discoverSkills(bundle.path(), std::nullopt)) {
            const bool exists = std::any_of(disk_skills.begin(), disk_skills.end(),
                                            [&](const compat::SkillDescriptor& d) { return d.name == bs.name; });
            if (!exists) disk_skills.push_back(std::move(bs));
          }
        }
      }
    }

    // 1) 优先查找本机磁盘技能
    if (auto it = std::find_if(disk_skills.begin(), disk_skills.end(),
                               [&](const compat::SkillDescriptor& s) { return s.name == name; });
        it != disk_skills.end()) {
      if (it->disable_model_invocation) {
        return {"Skill '" + name + "' is not available for model invocation.", true};
      }
      std::ifstream in(compat::toNativeLongPath(it->skill_md_path), std::ios::binary);
      if (!in.is_open()) {
        return {"Failed to read skill file: " + utf::wideToUtf8(it->skill_md_path.wstring()), true};
      }
      std::ostringstream ss;
      ss << in.rdbuf();
      const std::string body = utf::normalizePipeBytesToUtf8(ss.str());
      const std::string skill_dir = utf::wideToUtf8(it->skill_md_path.parent_path().wstring());
      return buildDirectoryResult(name, "filesystem", skill_dir, body, ctx);
    }

    // 2) 查询上下文感知动态技能注册表（已自动过滤远端宿主不可用的本机 Directory / Opaque 技能）
    if (dynamic_skills_) {
      if (auto entry = dynamic_skills_->findByName(name, qctx); entry.has_value()) {
        if (!entry->model_invocable) {
          return {"Skill '" + name + "' is not available for model invocation.", true};
        }
        auto body = entry->load_markdown ? entry->load_markdown() : std::nullopt;
        if (!body.has_value()) {
          return {"Failed to load dynamic skill '" + name + "'.", true};
        }
        const std::string provider = entry->provider_id.empty() ? std::string("dynamic") : entry->provider_id;
        if (entry->resource_base_kind == agent::SkillResourceBaseKind::Opaque) {
          return buildOpaqueResult(name, provider, entry->opaque_resource_desc, *body, ctx);
        }
        if (!entry->resource_dir.empty()) {
          const std::string dir_u8 = utf::wideToUtf8(entry->resource_dir.wstring());
          return buildDirectoryResult(name, provider, dir_u8, *body, ctx);
        }
        return buildVirtualResult(name, provider, std::nullopt, *body, ctx);
      }
    }

    // 3) 内置虚拟技能回退（子代理过滤主会话推荐技能）
    const bool blocked_subagent_virtual =
        (qctx.delegation_depth > 0 && (name == "official-plugins" || name == "personalized-pages"));
    if (!blocked_subagent_virtual) {
      if (auto vbody = agent::AgentPresetRegistry::findBuiltinVirtualSkillMarkdown(name, home)) {
        std::optional<std::string> base_dir;
        if (!qctx.is_remote_host) base_dir = utf::wideToUtf8(home.wstring());
        return buildVirtualResult(name, "builtin", base_dir, *vbody, ctx);
      }
    }

    // 汇总当前上下文实际可用的技能列表用于错误诊断
    std::set<std::string> available_names;
    for (const auto& s : disk_skills) {
      if (!s.disable_model_invocation && !preset_resolved.excluded_skills.contains(s.name)) {
        available_names.insert(s.name);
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
  static agent::ToolResult buildDirectoryResult(const std::string& name,
                                                const std::string& provider,
                                                const std::string& skill_dir,
                                                const std::string& body,
                                                const agent::ToolExecutionContext& ctx) {
    llm::Message dm;
    dm.role = llm::Message::Role::User;
    dm.source = {{"kind", "skill"}, {"name", name}, {"callId", ctx.call_id}};
    std::string payload = "<skill_content name=\"" + escapeSkillXmlAttr(name) + "\" base_dir=\"" +
                          escapeSkillXmlAttr(skill_dir) + "\">\n" +
                          "Base directory for relative paths in this skill: " + escapeSkillXmlText(skill_dir) +
                          "\n\n" + body + "\n</skill_content>";
    dm.content.push_back({llm::ContentBlock::Type::Text, std::move(payload), {}, {}, {}, {}, {}, {}});

    nlohmann::json resource_base = {{"kind", "directory"}, {"path", skill_dir}};
    agent::ToolResult tr;
    tr.output = "Loaded skill '" + name + "' (base_dir: " + skill_dir + "). Instructions injected below.";
    tr.deferred_messages.push_back(std::move(dm));
    tr.meta = nlohmann::json{{"skill", name}, {"baseDir", skill_dir}, {"provider", provider},
                             {"resourceBase", resource_base}};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"name", name},
          {"provider", provider},
          {"resourceBase", std::move(resource_base)},
          {"content", body},
      };
    }
    return tr;
  }

  static agent::ToolResult buildOpaqueResult(const std::string& name,
                                             const std::string& provider,
                                             const std::string& opaque_desc,
                                             const std::string& body,
                                             const agent::ToolExecutionContext& ctx) {
    llm::Message dm;
    dm.role = llm::Message::Role::User;
    dm.source = {{"kind", "skill"}, {"name", name}, {"callId", ctx.call_id}};
    std::string payload = "<skill_content name=\"" + escapeSkillXmlAttr(name) + "\">\n"
                          "<skill_resources>\n"
                          "Resources for this skill: " + escapeSkillXmlText(opaque_desc) + "\n"
                          "Load referenced resources only as needed.\n"
                          "</skill_resources>\n\n"
                          "<skill_instructions>\n" +
                          body + "\n</skill_instructions>\n</skill_content>";
    dm.content.push_back({llm::ContentBlock::Type::Text, std::move(payload), {}, {}, {}, {}, {}, {}});

    nlohmann::json resource_base = {{"kind", "opaque"}, {"description", opaque_desc}};
    agent::ToolResult tr;
    tr.output = "Loaded skill '" + name + "'. Instructions injected below.";
    tr.deferred_messages.push_back(std::move(dm));
    tr.meta = nlohmann::json{{"skill", name}, {"provider", provider}, {"resourceBase", resource_base}};
    if (ctx.for_program) {
      tr.program_value = nlohmann::json{
          {"name", name},
          {"provider", provider},
          {"resourceBase", std::move(resource_base)},
          {"content", body},
      };
    }
    return tr;
  }

  static agent::ToolResult buildVirtualResult(const std::string& name,
                                              const std::string& provider,
                                              const std::optional<std::string>& base_dir,
                                              const std::string& body,
                                              const agent::ToolExecutionContext& ctx) {
    llm::Message dm;
    dm.role = llm::Message::Role::User;
    dm.source = {{"kind", "skill"}, {"name", name}, {"callId", ctx.call_id}};
    std::string payload = "<skill_content name=\"" + escapeSkillXmlAttr(name) + "\"";
    if (base_dir.has_value()) {
      payload += " base_dir=\"" + escapeSkillXmlAttr(*base_dir) + "\"";
    }
    payload += ">\n" + body + "\n</skill_content>";
    dm.content.push_back({llm::ContentBlock::Type::Text, std::move(payload), {}, {}, {}, {}, {}, {}});

    agent::ToolResult tr;
    tr.output = "Loaded built-in skill '" + name + "'. Instructions injected below.";
    tr.deferred_messages.push_back(std::move(dm));
    nlohmann::json meta = {{"skill", name}, {"provider", provider}};
    if (base_dir.has_value()) meta["baseDir"] = *base_dir;
    tr.meta = std::move(meta);
    if (ctx.for_program) {
      nlohmann::json pv = {
          {"name", name},
          {"provider", provider},
          {"content", body},
      };
      if (base_dir.has_value()) {
        pv["resourceBase"] = {{"kind", "directory"}, {"path", *base_dir}};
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

// 非阻塞回合收敛与计划审批卡片工具
class ExitPlanModeTool final : public agent::ITool {
public:
  llm::ToolSchema schema() const override {
    return {
        "exit_plan_mode",
        "Submit a completed Markdown implementation plan during Plan Mode and pause the turn for user approval.",
        {{"type", "object"},
         {"properties", {
             {"title", {{"type", "string"}, {"description", "Concise plan title."}}},
             {"plan", {{"type", "string"}, {"description", "Complete structured Markdown implementation plan."}}},
         }},
         {"required", nlohmann::json::array({"plan"})}},
    };
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return false; }
  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.delegation_depth == 0;
  }
  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"plan", "提交实施方案", args.value("title", std::string{"Implementation Plan"}), {}};
  }
  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    const std::string plan = args.value("plan", std::string{});
    const std::string title = args.value("title", std::string{"Implementation Plan"});
    if (plan.empty()) return {"'plan' markdown content cannot be empty", true};
    if (!ctx.plan_mode) {
      return {"Session is already in normal execution mode (Plan Mode is off). Proceed directly with implementation.", false};
    }

    agent::ToolResult tr;
    tr.output = "Plan submitted for user review ('" + title + "'). Waiting for user approval before executing changes.";
    tr.conclude_turn = true;
    tr.meta = nlohmann::json{
        {"cardType", "plan_review"},
        {"title", title},
        {"plan", plan},
        {"status", "pending"},
    };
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
