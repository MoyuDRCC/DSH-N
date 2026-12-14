#include "exec/tools/extra_workspace_tools.h"

#include "base/utf.h"
#include "exec/world/local_world.h"
#include "llm/types.h"

#include <algorithm>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace dsh::exec::detail {

namespace {

// ---- 1. str_replace_editor（view / create / str_replace / insert） ----
class StrReplaceEditorTool final : public agent::ITool {
public:
  explicit StrReplaceEditorTool(std::shared_ptr<agent::IExecutionWorld> default_world)
      : default_world_(std::move(default_world)) {}

  llm::ToolSchema schema() const override {
    return {
        "str_replace_editor",
        "Inspect, create, or edit workspace files using commands: view, create, str_replace, insert.",
        {{"type", "object"},
         {"properties", {
             {"command", {{"type", "string"}, {"enum", nlohmann::json::array({"view", "create", "str_replace", "insert"})}}},
             {"path", {{"type", "string"}, {"description", "Workspace-relative or absolute file path."}}},
             {"view_range", {{"type", "array"}, {"items", {{"type", "integer"}}}, {"description", "Optional [start_line, end_line] (1-based) for view."}}},
             {"file_text", {{"type", "string"}, {"description", "File content for create."}}},
             {"old_str", {{"type", "string"}, {"description", "Exact unique target string for str_replace."}}},
             {"new_str", {{"type", "string"}, {"description", "Replacement text for str_replace or inserted text for insert."}}},
             {"insert_line", {{"type", "integer"}, {"description", "0-based line index after which to insert new_str."}}},
             {"sandbox_permissions",
              {{"type", "string"},
               {"enum", nlohmann::json::array({"workspace-write", "danger-full-access", "use_default", "require_escalated"})},
               {"description", "Narrowest wider sandbox mode for a one-shot retry after a sandbox denial; requires justification."}}},
             {"justification",
              {{"type", "string"}, {"description", "Reason shown to the user when widening sandbox_permissions."}}},
         }},
         {"required", nlohmann::json::array({"command", "path"})}},
    };
  }

  bool isMutating() const noexcept override { return true; }
  bool isConcurrencySafe(const nlohmann::json& args) const noexcept override {
    return llm::jsonStrOr(args, "command") == "view";
  }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view ws) const override {
    const std::string cmd = llm::jsonStrOr(args, "command", "view");
    const std::string p = llm::jsonStrOr(args, "path");
    auto base = ITool::presentCall(args, ws);
    base.kind = (cmd == "view") ? "read" : "edit";
    base.title = (cmd == "view") ? "查看文件" : (cmd == "create" ? "创建文件" : "编辑文件");
    if (base.subtitle.empty()) base.subtitle = p;
    return base;
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto world = ctx.world ? ctx.world : default_world_;
    if (!world) return {"Execution world unavailable", true};

    const std::string cmd = llm::jsonStrOr(args, "command");
    if (cmd != "view") {
      world = LocalWorld::resolveEscalated(world, llm::jsonStrOr(args, "sandbox_permissions"));
    }
    const std::string path = llm::jsonStrOr(args, "path");
    if (path.empty()) return {"'path' is required", true};

    if (cmd == "view") {
      agent::FsReadRequest r;
      r.path = path;
      r.session_id = ctx.session_id;
      if (args.contains("view_range") && args["view_range"].is_array() && !args["view_range"].empty() &&
          args["view_range"][0].is_number_integer()) {
        const int s = std::max(1, args["view_range"][0].get<int>());
        r.start_line = s;
        if (args["view_range"].size() >= 2 && args["view_range"][1].is_number_integer()) {
          const int e = args["view_range"][1].get<int>();
          if (e >= s) r.end_line = e;
        }
      }
      auto res = world->readFile(r);
      if (!res) return {res.error().message, true};
      return {res.value().content, false};
    }

    if (cmd == "create") {
      if (!args.contains("file_text") || !args["file_text"].is_string()) {
        return {"'file_text' is required for create command", true};
      }
      agent::FsWriteRequest w;
      w.path = path;
      w.content = args["file_text"].get<std::string>();
      w.session_id = ctx.session_id;
      auto res = world->writeFile(w);
      if (!res) return {res.error().message, true};
      return {"Created file: " + res.value(), false};
    }

    if (cmd == "str_replace") {
      if (!args.contains("old_str") || !args["old_str"].is_string()) {
        return {"'old_str' is required for str_replace command", true};
      }
      agent::FsEditRequest e;
      e.path = path;
      e.target = args["old_str"].get<std::string>();
      e.replacement = llm::jsonStrOr(args, "new_str");
      e.replace_all = false;
      e.session_id = ctx.session_id;
      auto res = world->editFile(e);
      if (!res) return {res.error().message, true};
      return {res.value().unified_diff.empty() ? ("Updated " + res.value().resolved_path) : res.value().unified_diff,
              false,
              nlohmann::json{{"filePath", res.value().resolved_path},
                             {"diff", res.value().unified_diff},
                             {"oldText", res.value().old_normalized},
                             {"newText", res.value().new_normalized}}};
    }

    if (cmd == "insert") {
      if (!args.contains("new_str") || !args["new_str"].is_string()) {
        return {"'new_str' is required for insert command", true};
      }
      if (!args.contains("insert_line") || !args["insert_line"].is_number_integer()) {
        return {"'insert_line' (integer) is required for insert command", true};
      }
      const int insert_line = args["insert_line"].get<int>();
      // 先通过 readFile 登记观测快照，再保留原有换行风格（CRLF/LF）执行插入写回
      agent::FsReadRequest obs_req;
      obs_req.path = path;
      obs_req.session_id = ctx.session_id;
      obs_req.start_line = 1;
      obs_req.end_line = 1;
      (void)world->readFile(obs_req);

      auto raw = world->readBinaryFile(path, 2u * 1024u * 1024u);
      if (!raw) return {raw.error().message, true};
      const bool use_crlf = raw.value().find("\r\n") != std::string::npos;
      const char* eol = use_crlf ? "\r\n" : "\n";

      std::vector<std::string> lines;
      std::istringstream iss(raw.value());
      std::string ln;
      while (std::getline(iss, ln)) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        lines.push_back(std::move(ln));
      }
      if (insert_line < 0 || static_cast<size_t>(insert_line) > lines.size()) {
        return {"insert_line " + std::to_string(insert_line) + " is out of range [0, " +
                    std::to_string(lines.size()) + "]",
                true};
      }
      const size_t pos = static_cast<size_t>(insert_line);
      lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(pos), args["new_str"].get<std::string>());

      std::ostringstream oss;
      for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) oss << eol;
        oss << lines[i];
      }
      if (!raw.value().empty() && raw.value().back() == '\n') oss << eol;

      agent::FsWriteRequest w;
      w.path = path;
      w.content = oss.str();
      w.session_id = ctx.session_id;
      auto res = world->writeFile(w);
      if (!res) return {res.error().message, true};
      return {"Inserted text at line " + std::to_string(pos) + " in " + res.value(), false};
    }

    return {"Unsupported str_replace_editor command: " + cmd, true};
  }

private:
  std::shared_ptr<agent::IExecutionWorld> default_world_;
};

// ---- 2. load_workspace_dependencies（多生态工作区依赖清单扫描） ----
class WorkspaceDependenciesTool final : public agent::ITool {
public:
  explicit WorkspaceDependenciesTool(std::shared_ptr<agent::IExecutionWorld> default_world)
      : default_world_(std::move(default_world)) {}

  llm::ToolSchema schema() const override {
    return {
        "load_workspace_dependencies",
        "Inspect workspace dependency manifests (package.json, Cargo.toml, pyproject.toml, go.mod, CMakeLists.txt) and return a structured summary.",
        {{"type", "object"},
         {"properties", {
             {"subdir", {{"type", "string"}, {"description", "Optional subdirectory relative to workspace root."}}},
         }}},
    };
  }

  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  agent::ToolPresentation presentCall(const nlohmann::json& args, std::string_view) const override {
    return {"read", "读取工作区依赖", args.value("subdir", std::string{"workspace"}), {}};
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto world = ctx.world ? ctx.world : default_world_;
    if (!world) return {"Execution world unavailable", true};

    const std::string sub = args.value("subdir", std::string{});
    auto joinPath = [&](std::string_view name) -> std::string {
      if (sub.empty() || sub == ".") return std::string(name);
      return (sub.back() == '/' || sub.back() == '\\') ? (sub + std::string(name)) : (sub + "/" + std::string(name));
    };

    nlohmann::json result = nlohmann::json::object();

    // 1) package.json (Node / TypeScript)
    if (auto pkg = world->readBinaryFile(joinPath("package.json"), 512u * 1024u); pkg) {
      auto parsed = nlohmann::json::parse(pkg.value(), nullptr, false);
      if (!parsed.is_discarded() && parsed.is_object()) {
        nlohmann::json node = nlohmann::json::object();
        if (parsed.contains("name")) node["name"] = parsed["name"];
        if (parsed.contains("dependencies")) node["dependencies"] = parsed["dependencies"];
        if (parsed.contains("devDependencies")) node["devDependencies"] = parsed["devDependencies"];
        if (parsed.contains("peerDependencies")) node["peerDependencies"] = parsed["peerDependencies"];
        if (parsed.contains("scripts")) node["scripts"] = parsed["scripts"];
        result["package.json"] = std::move(node);
      }
    }

    // 2) Cargo.toml (Rust)
    if (auto cargo = world->readBinaryFile(joinPath("Cargo.toml"), 256u * 1024u); cargo) {
      nlohmann::json deps = nlohmann::json::array();
      std::istringstream iss(cargo.value());
      std::string line;
      bool in_deps = false;
      while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.starts_with("[")) {
          in_deps = (line.find("dependencies") != std::string::npos);
          continue;
        }
        if (in_deps && !line.empty() && line[0] != '#' && line.find('=') != std::string::npos) {
          deps.push_back(line);
        }
      }
      result["Cargo.toml"] = std::move(deps);
    }

    // 3) pyproject.toml / requirements.txt (Python)
    if (auto py = world->readBinaryFile(joinPath("pyproject.toml"), 256u * 1024u); py) {
      result["pyproject.toml"] = utf::truncateUtf8Safe(py.value(), 8192, "\n...[truncated]");
    } else if (auto req = world->readBinaryFile(joinPath("requirements.txt"), 128u * 1024u); req) {
      nlohmann::json reqs = nlohmann::json::array();
      std::istringstream iss(req.value());
      std::string line;
      while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] != '#') reqs.push_back(line);
      }
      result["requirements.txt"] = std::move(reqs);
    }

    // 4) go.mod (Go)
    if (auto gomod = world->readBinaryFile(joinPath("go.mod"), 256u * 1024u); gomod) {
      result["go.mod"] = utf::truncateUtf8Safe(gomod.value(), 8192, "\n...[truncated]");
    }

    // 5) CMakeLists.txt (C/C++)
    if (auto cmake = world->readBinaryFile(joinPath("CMakeLists.txt"), 256u * 1024u); cmake) {
      nlohmann::json cmake_deps = nlohmann::json::array();
      std::istringstream iss(cmake.value());
      std::string line;
      while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find("find_package(") != std::string::npos ||
            line.find("FetchContent_Declare(") != std::string::npos ||
            line.find("add_subdirectory(") != std::string::npos) {
          cmake_deps.push_back(line);
        }
      }
      result["CMakeLists.txt"] = std::move(cmake_deps);
    }

    if (result.empty()) {
      return {"No recognized dependency manifest found (checked package.json, Cargo.toml, pyproject.toml, requirements.txt, go.mod, CMakeLists.txt).", false};
    }
    return {result.dump(2), false};
  }

private:
  std::shared_ptr<agent::IExecutionWorld> default_world_;
};

}  // namespace

std::shared_ptr<agent::ITool> makeStrReplaceEditorTool(std::shared_ptr<agent::IExecutionWorld> default_world) {
  return std::make_shared<StrReplaceEditorTool>(std::move(default_world));
}

std::shared_ptr<agent::ITool> makeWorkspaceDependenciesTool(std::shared_ptr<agent::IExecutionWorld> default_world) {
  return std::make_shared<WorkspaceDependenciesTool>(std::move(default_world));
}

}  // namespace dsh::exec::detail
