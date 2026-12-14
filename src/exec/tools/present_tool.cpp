#include "exec/tools/tool_registrars.h"

#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

namespace dsh::exec::detail {

namespace {

class PresentTool final : public agent::ITool {
public:
  explicit PresentTool(std::shared_ptr<agent::IExecutionWorld> default_world)
      : default_world_(std::move(default_world)) {}

  llm::ToolSchema schema() const override {
    nlohmann::json item_schema = {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties",
         {{"path",
           {{"type", "string"},
            {"description",
             "Path of an existing regular file. Relative paths resolve against the session working directory."}}},
          {"description", {{"type", "string"}, {"description", "Brief description for the user."}}}}},
        {"required", nlohmann::json::array({"path"})},
    };
    return {
        "present",
        "Declare 1 to 8 existing files as final deliverables for the user (especially PDFs, spreadsheets, documents, "
        "and reports). Call once the files are finalized so the user can open and preview them in the workbench.",
        {{"type", "object"},
         {"additionalProperties", false},
         {"properties",
          {{"files",
            {{"type", "array"},
             {"description", "Usually the 1-4 most important deliverable files; at most 8 per call."},
             {"items", std::move(item_schema)}}}}},
         {"required", nlohmann::json::array({"files"})}},
    };
  }

  nlohmann::json outputSchema() const override {
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"files", {{"type", "array"},
                       {"items", {{"type", "object"},
                                  {"additionalProperties", false},
                                  {"properties", {
                                      {"path", {{"type", "string"}}},
                                      {"description", {{"type", "string"}}},
                                  }},
                                  {"required", nlohmann::json::array({"path"})}}}}},
        }},
        {"required", nlohmann::json::array({"files"})},
    };
  }

  bool isEnabled(const agent::ToolActivationContext& act) const noexcept override {
    return act.delegation_depth == 0 && act.preset != "minimal";
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    size_t n = 0;
    if (args.is_object() && args.contains("files") && args["files"].is_array()) {
      n = args["files"].size();
    }
    return {"generic", "交付文件", std::to_string(n) + " 个文件", {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto world = ctx.world ? ctx.world : default_world_;
    if (!world) {
      return {"TOOL_CONTEXT_UNAVAILABLE: present requires an active workspace world", true};
    }
    if (!args.is_object() || !args.contains("files") || !args["files"].is_array()) {
      return {"INVALID_ARGS: 'files' must be a non-empty array", true};
    }
    const auto& arr = args["files"];
    if (arr.empty() || arr.size() > 8) {
      return {"INVALID_ARGS: present accepts 1 to 8 files per call", true};
    }

    nlohmann::json presented = nlohmann::json::array();
    std::string summary;
    for (const auto& item : arr) {
      if (!item.is_object()) {
        return {"INVALID_ARGS: each entry in 'files' must be an object", true};
      }
      const std::string raw_path = item.value("path", std::string{});
      const bool blank = std::all_of(raw_path.begin(), raw_path.end(),
                                     [](unsigned char c) { return std::isspace(c) != 0; });
      if (blank) {
        return {"INVALID_ARGS: present requires a non-empty file path", true};
      }

      auto resolved = world->resolveWorldPath(raw_path, false);
      if (!resolved) {
        return {resolved.error().code + ": Cannot present " + raw_path + ": " + resolved.error().message, true};
      }
      auto st = world->statFile(*resolved);
      if (!st || !st->exists) {
        return {"FS_NOT_FOUND: Cannot present " + raw_path +
                    ": file not found. Check the path, create the file if needed, and retry.",
                true};
      }
      if (st->is_dir) {
        return {"FS_NOT_REGULAR_FILE: Cannot present " + raw_path + ": not a regular file", true};
      }

      // 严格对齐原版 PresentedFile：仅持久化 { path, description? }
      nlohmann::json entry = {{"path", *resolved}};
      if (item.contains("description") && item["description"].is_string() &&
          !item["description"].get<std::string>().empty()) {
        entry["description"] = item["description"];
      }
      if (!summary.empty()) summary.push_back('\n');
      summary += "Presented " + *resolved;
      presented.push_back(std::move(entry));
    }

    agent::ToolResult tr;
    tr.output = std::move(summary);
    nlohmann::json payload = {{"files", presented}};
    if (ctx.for_program) tr.program_value = payload;
    tr.meta = std::move(payload);
    return tr;
  }

private:
  std::shared_ptr<agent::IExecutionWorld> default_world_;
};

}  // namespace

void registerPresentTool(agent::ToolRegistry& registry,
                         std::shared_ptr<agent::IExecutionWorld> default_world) {
  registry.registerTool(std::make_shared<PresentTool>(std::move(default_world)));
}

}  // namespace dsh::exec::detail
