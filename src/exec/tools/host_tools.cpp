#include "agent/agent_loop.h"
#include "agent/exec_host_policy.h"
#include "agent/session_manager.h"
#include "agent/tool_batch.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "exec/ssh/ssh_config.h"
#include "exec/ssh/ssh_world.h"
#include "exec/tools/tool_registrars.h"
#include "exec/world/world_registry.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace dsh::exec::detail {

namespace {

using agent::exec_host_policy::ExecHost;

// 会话当前 allowed 列表、各执行主机最近目录与当前选择均从会话日志折叠，不写私有缓存文件。
struct HostSessionView {
  std::vector<compat::SessionEvent> events;
  std::vector<ExecHost> allowed;
  std::map<std::string, std::string> cwds;
  std::optional<std::pair<std::string, std::string>> selected;
  std::string workspace_root;
  std::string local_cwd;
  agent::SandboxMode sandbox_mode = agent::SandboxMode::WorkspaceWrite;
};

class HostToolBase {
public:
  HostToolBase(std::shared_ptr<WorldRegistry> worlds, std::weak_ptr<agent::SessionManager> sessions)
      : worlds_(std::move(worlds)), sessions_(std::move(sessions)) {}

  std::shared_ptr<agent::SessionManager> sessions() const { return sessions_.lock(); }

  HostSessionView view(const agent::ToolExecutionContext& ctx) const {
    HostSessionView v;
    std::shared_ptr<agent::AgentLoop> live;
    if (auto sm = sessions()) live = sm->findLiveSession(ctx.session_id);
    if (live) {
      const auto opts = live->options();
      v.events = live->eventsSnapshot();
      v.workspace_root = !opts.workspace_root.empty() ? opts.workspace_root : ctx.workspace_root;
      v.sandbox_mode = live->sandboxMode();
    } else {
      if (ctx.batch_env && ctx.batch_env->read_session_events) {
        v.events = ctx.batch_env->read_session_events();
      }
      v.workspace_root = ctx.workspace_root;
      if (ctx.batch_env) v.sandbox_mode = ctx.batch_env->sandbox_mode;
    }
    v.allowed = agent::exec_host_policy::allowedForSession(v.events, v.workspace_root);
    v.cwds = agent::exec_host_policy::foldHostCwds(v.events);
    v.selected = agent::exec_host_policy::selectedHostFromEvents(v.events, v.workspace_root);
    v.local_cwd = agent::exec_host_policy::lastLocalWorkspaceCwd(v.events, v.workspace_root);
    return v;
  }

  bool severalMachines(std::string_view session_id) const {
    if (session_id.empty()) return false;
    std::shared_ptr<agent::AgentLoop> live;
    if (auto sm = sessions()) live = sm->findLiveSession(std::string(session_id));
    std::vector<compat::SessionEvent> events;
    std::string workspace;
    if (live) {
      events = live->eventsSnapshot();
      workspace = live->options().workspace_root;
    }
    return agent::exec_host_policy::allowedForSession(events, workspace).size() > 1;
  }

  std::vector<agent::ExecHostCatalogEntry> catalog(const agent::ToolExecutionContext& ctx,
                                                    const HostSessionView& v) const {
    std::vector<agent::ExecHostCatalogEntry> out;
    if (ctx.batch_env && ctx.batch_env->host_catalog) {
      out = ctx.batch_env->host_catalog();
      return out;
    }
    // 未注入目录回调时退回 allowed 列表中的远端条目（displayName 与 handle 同名），便于离线/测试环境一致使用。
    for (const auto& h : v.allowed) {
      if (h.kind != ExecHost::Kind::Exec) continue;
      bool seen = false;
      for (const auto& e : out) if (e.id == h.id) seen = true;
      if (!seen) out.push_back({h.id, h.id});
    }
    return out;
  }

  // 上游 aliases.list：本地固定 local + Local machine，后接 allowed 且已注册的非冲突远端主机（保持注册顺序）。
  std::vector<std::pair<std::string, std::string>> selectable(const agent::ToolExecutionContext& ctx,
                                                             const HostSessionView& v) const {
    std::vector<std::pair<std::string, std::string>> list;
    if (agent::exec_host_policy::holdsMachine(v.allowed, std::nullopt)) {
      list.push_back({std::string(agent::exec_host_policy::kLocalAlias), "Local machine"});
    }
    for (const auto& entry : catalog(ctx, v)) {
      if (entry.id.empty() || entry.id == agent::exec_host_policy::kLocalAlias) continue;
      if (!agent::exec_host_policy::holdsMachine(v.allowed, entry.id)) continue;
      list.push_back({entry.id, entry.display_name.empty() ? entry.id : entry.display_name});
    }
    return list;
  }

  static std::string quotedNames(const std::vector<std::pair<std::string, std::string>>& list) {
    std::string names;
    for (const auto& [alias, _] : list) {
      if (!names.empty()) names += ", ";
      names += nlohmann::json(alias).dump();
    }
    return names.empty() ? "none" : names;
  }

  static agent::ToolResult argsError(std::string message,
                                    std::string code = "INVALID_ARGS",
                                    std::string name = "ToolArgsError") {
    agent::ToolResult tr;
    tr.output = std::move(message);
    tr.is_error = true;
    tr.error_code = std::move(code);
    tr.error_name = std::move(name);
    return tr;
  }

  // 目录解析不依赖会话当前根约束：直接使用目标主机的 SFTP stat/realpath 校验相对/绝对目录。
  agent::ToolResult resolveRemoteDirectory(const std::shared_ptr<agent::IExecutionWorld>& check_world,
                                           std::string_view host_id, std::string_view base_cwd,
                                           const std::optional<std::string>& cwd_arg,
                                           std::string& out_dir,
                                           std::stop_token stop_tok) const {
    if (!check_world) {
      return argsError("Execution host " + nlohmann::json(std::string(host_id)).dump() +
                           " is unavailable.",
                       "EXEC_HOST_UNAVAILABLE", "ExecHostSelectionError");
    }
    const std::string base = base_cwd.empty() ? "/" : std::string(base_cwd);
    const std::string requested = cwd_arg.has_value() ? *cwd_arg : std::string{};
    std::string target;
    if (auto ssh_world = std::dynamic_pointer_cast<exec::ssh::SshWorld>(check_world)) {
      auto conn = ssh_world->connectWorkspaceFiles(stop_tok);
      if (!conn) {
        return argsError(conn.error().message, conn.error().code.empty() ? "EXEC_HOST_UNAVAILABLE" : conn.error().code,
                         "ExecHostSelectionError");
      }
      target = expandTargetPath(requested, base, conn.value()->remoteHomeDir());
      auto st = conn.value()->sftpStat(target, true);
      if (!st) {
        return argsError(st.error().message, st.error().code, "ExecHostSelectionError");
      }
      if (!st->exists) {
        return missingDir(target, host_id, "does not exist");
      }
      if (!st->is_dir) {
        return missingDir(target, host_id, "is not a directory");
      }
      if (auto rp = conn.value()->sftpRealpath(target); rp) out_dir = rp.value();
      else out_dir = target;
      return {std::string{}, false};
    }

    // 非 SshWorld（如测试世界）经世界接口解析与 stat 验证目录存在性。
    const std::string norm = requested.empty() ? base : exec::ssh::normalizeRemotePosixPath(requested, base);
    auto wp = check_world->resolveWorldPath(norm, false);
    if (!wp) return missingDir(norm, host_id, "does not exist");
    auto stamp = check_world->statFile(*wp);
    if (!stamp || !stamp->exists) return missingDir(*wp, host_id, "does not exist");
    if (!stamp->is_dir) return missingDir(*wp, host_id, "is not a directory");
    out_dir = *wp;
    return {std::string{}, false};
  }

  static std::string expandTargetPath(std::string_view requested, std::string_view base,
                                      std::string_view remote_home) {
    if (requested.empty()) return std::string(base);
    if (requested == "~" || requested.starts_with("~/")) {
      const std::string home = remote_home.empty() ? std::string(base) : std::string(remote_home);
      if (requested == "~") return exec::ssh::normalizeRemotePosixPath(home, "/");
      return exec::ssh::normalizeRemotePosixPath(requested.substr(2), home);
    }
    return exec::ssh::normalizeRemotePosixPath(requested, base);
  }

  static agent::ToolResult missingDir(const std::string& path, std::string_view host_id,
                                      std::string_view reason) {
    return argsError(nlohmann::json(path).dump() + " " + std::string(reason) + " on host " +
                         nlohmann::json(std::string(host_id)).dump(),
                     "INVALID_ARGS", "ToolArgsError");
  }

  std::shared_ptr<agent::IExecutionWorld> checkWorld(const agent::ToolExecutionContext& ctx,
                                                    std::optional<std::string_view> host_id,
                                                    std::string_view base_cwd,
                                                    const HostSessionView& v) const {
    if (ctx.batch_env && ctx.batch_env->resolve_host_world) {
      return ctx.batch_env->resolve_host_world(host_id, base_cwd);
    }
    if (worlds_) return worlds_->createHostWorld(host_id, base_cwd, v.local_cwd, v.sandbox_mode);
    return nullptr;
  }

  Result<std::shared_ptr<agent::IExecutionWorld>> bindWorld(
      const agent::ToolExecutionContext& ctx, std::optional<std::string_view> host_id,
      std::string_view target_cwd, const HostSessionView& v) const {
    if (ctx.batch_env && ctx.batch_env->bind_host_world) {
      return ctx.batch_env->bind_host_world(host_id, target_cwd);
    }
    if (worlds_) {
      if (auto w = worlds_->bindHostWorld(ctx.session_id, host_id, target_cwd, v.local_cwd, v.sandbox_mode)) {
        return w;
      }
    }
    return Error::make(ErrorDomain::Tool, "EXEC_HOST_UNAVAILABLE", "Could not bind execution world for session");
  }

  Result<void> recordWorkspaceChange(const agent::ToolExecutionContext& ctx,
                                            const nlohmann::json& data) const {
    if (ctx.batch_env && ctx.batch_env->append_event) {
      compat::SessionEvent ev{"workspace-root/change", 0, nowEpochMs(), data};
      ev.ignorable = false;
      auto r = ctx.batch_env->append_event(std::move(ev));
      if (!r) return r.error();
      return Result<void>::success();
    }
    if (auto sm = sessions()) {
      if (auto live = sm->findLiveSession(ctx.session_id)) {
        auto r = live->appendDomainEvent("workspace-root/change", data);
        if (!r) return r.error();
        return Result<void>::success();
      }
    }
    if (ctx.emit_session_event) {
      ctx.emit_session_event("workspace-root/change", data);
      return Result<void>::success();
    }
    return Error::make(ErrorDomain::Tool, "TOOL_CONTEXT_UNAVAILABLE",
                       "change_host requires an active session event sink");
  }

  std::shared_ptr<WorldRegistry> worlds_;
  std::weak_ptr<agent::SessionManager> sessions_;
};

class ListHostTool final : public HostToolBase, public agent::ITool {
public:
  using HostToolBase::HostToolBase;

  llm::ToolSchema schema() const override {
    return {
        "list_host",
        "List the hosts your tool calls can run on and their display names.",
        {{"type", "object"}, {"properties", nlohmann::json::object()}}};
  }

  bool isEnabled(const agent::ToolActivationContext& ctx) const noexcept override {
    return severalMachines(ctx.session_id);
  }
  bool isConcurrencySafe(const nlohmann::json&) const noexcept override { return true; }

  agent::ToolResult execute(const nlohmann::json&, const agent::ToolExecutionContext& ctx) override {
    const HostSessionView v = view(ctx);
    const auto list = selectable(ctx, v);
    nlohmann::json items = nlohmann::json::array();
    std::string text = "Available hosts:";
    for (const auto& [alias, display] : list) {
      items.push_back({{"host", alias}, {"displayName", display}});
      text += "\n" + nlohmann::json(alias).dump() + " (" + nlohmann::json(display).dump() + ")";
    }
    agent::ToolResult tr{text, false};
    if (ctx.for_program) tr.program_value = std::move(items);
    return tr;
  }
};

class ChangeHostTool final : public HostToolBase, public agent::ITool {
public:
  using HostToolBase::HostToolBase;

  llm::ToolSchema schema() const override {
    return {
        "change_host",
        "Select the host that your following tool calls run on; tool names and parameters stay the same. "
        "Tools that do not support the selected host fail; select a host that supports them. "
        "Called from a run_code program, the selection applies from the next run_code call, and the program's "
        "tool calls stay on its current host.",
        {{"type", "object"},
         {"properties",
          {{"host",
            {{"type", "string"},
             {"description", "Host to run the following tool calls on. Use list_host to find host names."}}},
           {"cwd",
            {{"type", "string"},
             {"description",
              "Directory on the host that relative paths resolve against; relative to the host's last directory. "
              "Defaults to the last directory used on that host. Not accepted for the local host."}}}}},
         {"required", nlohmann::json::array({"host"})}}};
  }

  bool isMutating() const noexcept override { return true; }
  bool isEnabled(const agent::ToolActivationContext& ctx) const noexcept override {
    return severalMachines(ctx.session_id);
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    if (ctx.session_id.empty()) return argsError("change_host requires an owning agent session");
    if (!args.is_object() || !args.contains("host") || !args["host"].is_string()) {
      return argsError("INVALID_ARGS: 'host' must be a non-empty string");
    }
    const std::string target_name = args["host"].get<std::string>();
    if (target_name.empty()) return argsError("INVALID_ARGS: 'host' must be a non-empty string");

    const HostSessionView v = view(ctx);
    const auto cat = catalog(ctx, v);
    // 注册主机 handle 与 local 别名冲突：上游 assertNoConflict 优先报 EXEC_HOST_ALIAS_CONFLICT。
    for (const auto& entry : cat) {
      if (entry.id == agent::exec_host_policy::kLocalAlias) {
        return argsError(agent::exec_host_policy::aliasConflictMessage(entry.id),
                         "EXEC_HOST_ALIAS_CONFLICT", "ExecHostAliasConflictError");
      }
    }
    const auto list = selectable(ctx, v);
    std::optional<std::pair<std::string, std::string>> found;
    for (const auto& entry : list) if (entry.first == target_name) { found = entry; break; }
    if (!found) {
      return argsError("INVALID_ARGS: unknown host " + nlohmann::json(target_name).dump() +
                           "; available hosts: " + quotedNames(list));
    }

    std::optional<std::string> cwd_arg;
    if (args.contains("cwd") && !args["cwd"].is_null()) {
      if (!args["cwd"].is_string()) return argsError("INVALID_ARGS: 'cwd' must be a string");
      cwd_arg = args["cwd"].get<std::string>();
    }
    const bool deferred = ctx.parent.has_value();
    const std::string& local_alias = target_name;
    if (local_alias == agent::exec_host_policy::kLocalAlias) {
      if (cwd_arg.has_value()) {
        return argsError("INVALID_ARGS: cwd is not accepted for the local host; it keeps the working directory");
      }
      std::string local_root = v.local_cwd;
      if (auto sm = sessions()) {
        if (auto live = sm->findLiveSession(ctx.session_id); live) {
          const auto opts = live->options();
          if (opts.active_worktree_of_session) {
            if (auto wt = opts.active_worktree_of_session(ctx.session_id); wt.has_value()) {
              local_root = *wt;
            }
          }
        }
      }
      if (local_root.empty() || local_root.starts_with("ssh://")) {
        local_root = utf::wideToUtf8(std::filesystem::current_path().wstring());
      }
      auto bound = bindWorld(ctx, std::nullopt, local_root, v);
      if (!bound) return argsError(bound.error().message, bound.error().code, "ExecHostSelectionError");
      // 仅切主机、未移动本地目录时仍落标准 workspace-root/change（cwd 保持会话本地目录，不带 host）。
      auto wr = recordWorkspaceChange(ctx, nlohmann::json{{"cwd", local_root}});
      if (!wr) return argsError(wr.error().message, wr.error().code, "ExecHostSelectionError");

      const std::string where = nlohmann::json(found->first).dump() + " (" +
                                nlohmann::json(found->second).dump() + ") in the working directory";
      return makeResult(found->first, found->second, std::nullopt, deferred, where, ctx.for_program);
    }

    const std::string host_id = found->first;
    // 目录基准：该主机上次选择目录 > cwds 历史 > allowed 条目目录 > "/"。
    std::string base = "/";
    if (v.selected.has_value() && v.selected->first == host_id && !v.selected->second.empty()) {
      base = v.selected->second;
    } else if (auto it = v.cwds.find(host_id); it != v.cwds.end() && !it->second.empty()) {
      base = it->second;
    } else {
      for (const auto& h : v.allowed) {
        if (h.kind == ExecHost::Kind::Exec && h.id == host_id && !h.cwd.empty()) { base = h.cwd; break; }
      }
    }

    auto check_world = checkWorld(ctx, host_id, base, v);
    std::string canon_dir;
    auto dir_res = resolveRemoteDirectory(check_world, host_id, base, cwd_arg, canon_dir, ctx.stop);
    if (dir_res.is_error) return dir_res;

    // 目录验证通过后做 worktree 与 allowed 复核，拒绝时不改变绑定、不写事件。
    if (auto sm = sessions()) {
      if (auto live = sm->findLiveSession(ctx.session_id)) {
        const auto opts = live->options();
        if (opts.active_worktree_of_session) {
          if (auto wt = opts.active_worktree_of_session(ctx.session_id); wt.has_value()) {
            const std::string local_ref = v.local_cwd.empty() ? opts.workspace_root : v.local_cwd;
            if (agent::exec_host_policy::isWithinLocalPath(*wt, local_ref)) {
              return argsError(agent::exec_host_policy::worktreeSwitchUnsupportedMessage(host_id, *wt),
                               "WORKTREE_HOST_UNSUPPORTED", "WorktreeError");
            }
          }
        }
      }
    }
    if (!agent::exec_host_policy::holdsMachine(v.allowed, host_id)) {
      return argsError(agent::exec_host_policy::hostNotAllowedMessage(v.allowed, host_id),
                       "HOST_NOT_ALLOWED", "HostNotAllowedError");
    }

    auto bound = bindWorld(ctx, host_id, canon_dir, v);
    if (!bound) {
      return argsError(bound.error().message, bound.error().code, "ExecHostSelectionError");
    }

    std::string event_cwd = v.local_cwd;
    if (event_cwd.empty()) event_cwd = v.workspace_root;
    nlohmann::json ev_data = {{"cwd", event_cwd}, {"host", {{"id", host_id}, {"cwd", canon_dir}}}};
    auto wr = recordWorkspaceChange(ctx, ev_data);
    if (!wr) return argsError(wr.error().message, wr.error().code, "ExecHostSelectionError");

    const std::string where = nlohmann::json(found->first).dump() + " (" +
                              nlohmann::json(found->second).dump() + ") in " +
                              nlohmann::json(canon_dir).dump();
    return makeResult(found->first, found->second, canon_dir, deferred, where, ctx.for_program);
  }

private:
  static agent::ToolResult makeResult(const std::string& host, const std::string& display,
                                     std::optional<std::string> cwd, bool deferred,
                                     const std::string& where, bool for_program) {
    const std::string text = deferred
        ? "Tool calls run on " + where + " from the next run_code call; this program keeps running on its current host."
        : "Tool calls now run on " + where + ".";
    agent::ToolResult tr{text, false};
    if (for_program) {
      tr.program_value = {{"host", host},
                          {"displayName", display},
                          {"cwd", cwd.has_value() ? nlohmann::json(*cwd) : nlohmann::json(nullptr)},
                          {"deferred", deferred}};
    }
    return tr;
  }
};

}  // namespace

void registerHostTools(agent::ToolRegistry& registry, std::shared_ptr<WorldRegistry> worlds,
                       std::weak_ptr<agent::SessionManager> sessions) {
  registry.registerTool(std::make_shared<ListHostTool>(worlds, sessions));
  registry.registerTool(std::make_shared<ChangeHostTool>(worlds, sessions));
}

}  // namespace dsh::exec::detail
