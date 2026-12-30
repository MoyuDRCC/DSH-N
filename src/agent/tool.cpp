#include "agent/tool.h"

#include "base/utf.h"

#include <algorithm>
#include <cctype>
#include <mutex>

namespace dsh::agent {

namespace {

std::string relativizeDisplayPath(std::string_view raw_path, std::string_view ws_root) {
  std::string p(raw_path);
  for (char& c : p) {
    if (c == '\\') c = '/';
  }
  std::string ws(ws_root);
  for (char& c : ws) {
    if (c == '\\') c = '/';
  }
  while (ws.size() > 1 && ws.back() == '/') ws.pop_back();
  if (!ws.empty() && p.size() > ws.size() + 1) {
    bool match = true;
    for (size_t i = 0; i < ws.size(); ++i) {
      if (std::tolower(static_cast<unsigned char>(p[i])) !=
          std::tolower(static_cast<unsigned char>(ws[i]))) {
        match = false;
        break;
      }
    }
    if (match && p[ws.size()] == '/') {
      return p.substr(ws.size() + 1);
    }
  }
  return p;
}

}  // namespace

ToolPresentation ITool::presentCall(const nlohmann::json& args, std::string_view workspace_root) const {
  ToolPresentation p;
  p.title = schema().name;
  if (args.is_object()) {
    for (const char* k : {"file_path", "path"}) {
      if (args.contains(k) && args[k].is_string()) {
        p.file_path = relativizeDisplayPath(args[k].get_ref<const std::string&>(), workspace_root);
        p.subtitle = p.file_path;
        break;
      }
    }
    if (p.subtitle.empty()) {
      for (const char* k : {"description", "command", "pattern", "query", "url", "name", "title", "prompt"}) {
        if (args.contains(k) && args[k].is_string()) {
          p.subtitle = utf::truncateUtf8Safe(args[k].get_ref<const std::string&>(), 96, "…");
          break;
        }
      }
    }
  }
  return p;
}

namespace {

bool repeatWildcardMatch(std::string_view pat, std::string_view text) noexcept {
  size_t p = 0, t = 0, sp = std::string_view::npos, st = 0;
  while (t < text.size()) {
    if (p < pat.size() && (pat[p] == '?' || pat[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pat.size() && pat[p] == '*') {
      sp = p++;
      st = t;
    } else if (sp != std::string_view::npos) {
      p = sp + 1;
      t = ++st;
    } else {
      return false;
    }
  }
  while (p < pat.size() && pat[p] == '*') ++p;
  return p == pat.size();
}

}  // namespace

std::optional<std::string> RepeatToolReminder::observe(std::string_view tool_name, std::string_view raw_args) {
  for (const auto& ex : cfg_.exclude) {
    if (!ex.empty() && repeatWildcardMatch(ex, tool_name)) return std::nullopt;
  }
  if (!cfg_.include.empty()) {
    bool inc_hit = false;
    for (const auto& inc : cfg_.include) {
      if (!inc.empty() && repeatWildcardMatch(inc, tool_name)) {
        inc_hit = true;
        break;
      }
    }
    if (!inc_hit) return std::nullopt;
  }

  std::string canonical_args;
  if (!raw_args.empty()) {
    try {
      canonical_args = nlohmann::json::parse(raw_args).dump();
    } catch (...) {
      canonical_args.assign(raw_args);
    }
  }
  // 使用完整规范化参数作为比较键（绝不截断前 500 字符），避免大文件写入等前段相同参数误报死循环
  std::string sig;
  sig.reserve(tool_name.size() + 1 + canonical_args.size());
  sig.append(tool_name);
  sig.push_back(':');
  sig.append(canonical_args);

  if (sig == last_signature_) {
    ++streak_;
  } else {
    last_signature_ = std::move(sig);
    streak_ = 1;
  }

  const auto& th = cfg_.thresholds;
  auto hit = std::find(th.begin(), th.end(), streak_);
  if (hit == th.end()) return std::nullopt;

  // 首个阈值给出温和提示；后续更高阈值附带 500 字符参数预览强化纠偏
  if (hit == th.begin()) {
    return "<system-reminder>\nTool '" + std::string(tool_name) +
           "' was called with identical arguments " + std::to_string(streak_) +
           " consecutive times. Consider checking the previous result or trying a different approach.\n</system-reminder>";
  }
  const std::string preview = utf::truncateUtf8Safe(canonical_args, 500, "…");
  return "<system-reminder>\nTool '" + std::string(tool_name) +
         "' has now been called with identical arguments " + std::to_string(streak_) +
         " consecutive times (args preview: " + preview +
         "). Stop repeating this identical call and switch to an alternative strategy or report the blocker.\n</system-reminder>";
}

void RepeatToolReminder::reset() noexcept {
  last_signature_.clear();
  streak_ = 0;
}

bool ScopedToolFilter::accepts(std::string_view name, std::string_view preset) const {
  const std::string key(name);
  const bool is_shell = (name == "bash" || name == "pwsh");
  if (deny.contains(key) || (is_shell && (deny.contains("bash") || deny.contains("pwsh")))) {
    return false;
  }
  if (!allow_only.empty()) {
    if (allow_only.contains(key)) return true;
    if (is_shell && (allow_only.contains("bash") || allow_only.contains("pwsh"))) return true;
    return false;
  }

  // 极简基线模式仅保留终端 Shell 与多模态图像读取
  if (preset == "minimal") {
    return is_shell || name == "read_image";
  }
  return true;
}

void ToolRegistry::registerTool(std::shared_ptr<ITool> tool) {
  if (!tool) return;
  const std::string key = tool->schema().name;
  std::unique_lock lk(mu_);
  tools_[key] = std::move(tool);
}

void ToolRegistry::unregisterTool(std::string_view name) {
  std::unique_lock lk(mu_);
  tools_.erase(std::string(name));
}

std::shared_ptr<ITool> ToolRegistry::find(std::string_view name) const {
  std::shared_lock lk(mu_);
  if (auto it = tools_.find(std::string(name)); it != tools_.end()) {
    return it->second;
  }
  if (!name.starts_with("mcp__") && name.find("__") != std::string_view::npos) {
    if (auto it = tools_.find("mcp__" + std::string(name)); it != tools_.end()) {
      return it->second;
    }
  }
  // 双向兼容标准工具名与跨平台别名
  static const std::pair<std::string_view, std::string_view> kAliases[] = {
      {"read", "read_file"},          {"read_file", "read"},
      {"view_file", "read"},          {"write", "write_file"},
      {"write_file", "write"},        {"edit", "edit_file"},
      {"edit_file", "edit"},          {"glob", "glob_files"},
      {"glob_files", "glob"},         {"glob_search", "glob"},
      {"grep", "grep_search"},        {"grep_search", "grep"},
      {"bash", "pwsh"},               {"pwsh", "bash"},
      {"run_shell", "pwsh"},          {"run_shell", "bash"},
      {"run_command", "pwsh"},        {"run_command", "bash"},
      {"subagent", "spawn_subagent"}, {"spawn_subagent", "subagent"},
      {"subagent_fork", "fork_subagent"}, {"fork_subagent", "subagent_fork"},
  };
  for (const auto& [from, to] : kAliases) {
    if (name == from) {
      if (auto it = tools_.find(std::string(to)); it != tools_.end()) {
        return it->second;
      }
    }
  }
  return nullptr;
}

std::vector<llm::ToolSchema> ToolRegistry::schemas() const {
  ToolActivationContext default_ctx;
  default_ctx.model_supports_images = true;
  return schemasFor(default_ctx, nullptr);
}

std::vector<llm::ToolSchema> ToolRegistry::schemasFor(const ToolActivationContext& ctx,
                                                      const ScopedToolFilter* filter) const {
  std::shared_lock lk(mu_);
  std::vector<llm::ToolSchema> out;
  out.reserve(tools_.size());
  for (const auto& [name, tool] : tools_) {
    if (!tool->isEnabled(ctx)) continue;
    if (filter && !filter->accepts(name, ctx.preset)) continue;
    if (!filter && ctx.preset != "standard") {
      ScopedToolFilter preset_only;
      if (!preset_only.accepts(name, ctx.preset)) continue;
    }
    out.push_back(tool->schemaFor(ctx));
  }
  // 严格按工具名字典序稳定排列，避免 unordered_map rehash 破坏模型前缀 KV Cache
  std::sort(out.begin(), out.end(),
            [](const llm::ToolSchema& a, const llm::ToolSchema& b) { return a.name < b.name; });
  return out;
}

std::vector<std::string> ToolRegistry::registeredToolNames() const {
  std::shared_lock lk(mu_);
  std::vector<std::string> names;
  names.reserve(tools_.size());
  for (const auto& [name, tool] : tools_) names.push_back(name);
  std::sort(names.begin(), names.end());
  return names;
}

std::optional<ToolPresentation> ToolRegistry::presentToolCall(std::string_view name,
                                                              const nlohmann::json& args,
                                                              std::string_view workspace_root) const {
  auto tool = find(name);
  if (!tool) return std::nullopt;
  return tool->presentCall(args, workspace_root);
}

size_t ToolRegistry::size() const {
  std::shared_lock lk(mu_);
  return tools_.size();
}

void ToolRegistry::setPtcRuntime(std::shared_ptr<IPtcRuntime> runtime) {
  std::unique_lock lk(mu_);
  ptc_runtime_ = std::move(runtime);
}

std::shared_ptr<IPtcRuntime> ToolRegistry::ptcRuntime() const {
  std::shared_lock lk(mu_);
  return ptc_runtime_;
}

void ToolRegistry::setTeamModeResolver(TeamModeResolver resolver) {
  std::unique_lock lk(mu_);
  team_mode_resolver_ = std::move(resolver);
}

bool ToolRegistry::isTeamModeEnabled(std::string_view session_id) const {
  TeamModeResolver fn;
  {
    std::shared_lock lk(mu_);
    fn = team_mode_resolver_;
  }
  return fn ? fn(session_id) : false;
}

std::shared_ptr<DynamicSkillRegistry> ToolRegistry::dynamicSkills() const noexcept {
  return dynamic_skills_;
}

}  // namespace dsh::agent
