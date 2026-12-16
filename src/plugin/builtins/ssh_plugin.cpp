#include "plugin/builtins/builtin_registrars.h"
#include "plugin/services/ssh_service.h"

#include "exec/ssh/ssh_config.h"
#include "exec/ssh/ssh_tools.h"
#include "exec/ssh/ssh_world.h"

#include <memory>
#include <string>

namespace dsh::plugin {

namespace {

class SshBuiltinPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext& ctx) override {
    auto host_store = std::make_shared<compat::SshHostStore>(ctx.dshHome());
    auto pool = std::make_shared<exec::ssh::SshSessionPool>(host_store);

    auto svc = std::make_shared<SshPluginService>();
    svc->host_store = host_store;
    svc->session_pool = pool;
    ctx.provideService<SshPluginService>(svc);

    ctx.defer([pool]() { pool->closeAll(); });

    // 1. 注册 ssh://<host_id>/<remote_path> 远程工作区世界提供者
    std::weak_ptr<agent::SessionManager> weak_smgr = ctx.sessionManagerPtr();
    ctx.registerWorldProvider(
        "ssh",
        [pool, weak_smgr](std::string_view uri,
                          agent::SandboxMode mode) -> Result<std::shared_ptr<agent::IExecutionWorld>> {
          auto parsed = exec::ssh::parseSshWorkspaceUri(uri);
          if (!parsed.has_value()) {
            return Error::make(ErrorDomain::Format, "SSH_INVALID_URI",
                               "Invalid SSH workspace URI: " + std::string(uri));
          }
          agent::IUserInteractionGate* gate = nullptr;
          if (auto sm = weak_smgr.lock()) {
            gate = sm->defaultAgentOptions().interaction_gate;
          }
          return std::shared_ptr<agent::IExecutionWorld>(
              std::make_shared<exec::ssh::SshWorld>(
                  pool, parsed->host_id, parsed->remote_path, mode, gate));
        });

    // 2. 注册普通会话跨机 9 个 ssh_* 正交工具
    for (auto& tool : exec::ssh::makeSshCrossHostTools(host_store, pool)) {
      ctx.registerTool(std::move(tool));
    }

    // 3. 只读主机统一保护门禁：覆盖跨机写/执行与 ssh:// 工作区变更工具；非交互会话拒绝，交互式会话升级 AskUser
    ctx.intercept<agent::ToolPreExecuteContext>(
        [host_store, weak_smgr](agent::ToolPreExecuteContext& pre, const std::function<void()>& next) {
          std::string target_host_id;
          if ((pre.tool_name == "ssh_exec" || pre.tool_name == "ssh_write_file") &&
              pre.parsed_args.is_object()) {
            target_host_id = pre.parsed_args.value("host", "");
          } else if (pre.tool_name == "ssh_transfer" && pre.parsed_args.is_object()) {
            const std::string dir = pre.parsed_args.value("direction", "");
            if (dir == "upload") {
              target_host_id = pre.parsed_args.value("host", "");
            } else if (dir == "download") {
              if (auto ws = exec::ssh::parseSshWorkspaceUri(pre.workspace_root); ws.has_value()) {
                target_host_id = ws->host_id;
              }
            }
          } else if (pre.tool_name == "write" || pre.tool_name == "write_file" ||
                     pre.tool_name == "edit" || pre.tool_name == "edit_file" ||
                     pre.tool_name == "multi_edit" || pre.tool_name == "apply_patch" ||
                     pre.tool_name == "bash" || pre.tool_name == "pwsh" ||
                     pre.tool_name == "shell" || pre.tool_name == "run_shell" ||
                     pre.tool_name == "run_command") {
            if (auto ws = exec::ssh::parseSshWorkspaceUri(pre.workspace_root); ws.has_value()) {
              target_host_id = ws->host_id;
            }
          }
          if (!target_host_id.empty()) {
            if (auto prof = host_store->findById(target_host_id);
                prof.has_value() && prof->read_only) {
              // 按是否具备交互确认通道判定，避免完全权限交互会话在只读主机上被无声拒绝
              bool is_non_interactive = false;
              if (auto sm = weak_smgr.lock()) {
                if (auto loop = sm->findLiveSession(pre.session_id)) {
                  const auto opts = loop->options();
                  is_non_interactive =
                      opts.pin_approval_never ||
                      (!loop->approvalCallback() && opts.interaction_gate == nullptr);
                } else {
                  const auto def_opts = sm->defaultAgentOptions();
                  is_non_interactive =
                      def_opts.pin_approval_never || def_opts.interaction_gate == nullptr;
                }
              }
              if (is_non_interactive) {
                pre.propose(agent::ApprovalDecision::Deny,
                            "SSH_HOST_READ_ONLY: Remote host '" + target_host_id +
                                "' is locked as read-only in a non-interactive session");
              } else {
                pre.propose(agent::ApprovalDecision::AskUser,
                            "Target SSH host '" + target_host_id +
                                "' is locked as read-only; explicit user approval required");
              }
            }
          }
          next();
        });

    // 4. 注册 /ssh 快捷诊断斜杠指令
    ctx.registerSlashCommand(
        {"ssh", "ssh", "查看已配置的 SSH 远程主机与端口转发状态", "List SSH remote hosts and forwards", "/ssh"},
        [host_store, pool](const agent::SlashCommandInvocation&) -> Result<agent::SlashCommandOutcome> {
          const auto all = host_store->listAll();
          if (all.empty()) {
            return agent::SlashCommandOutcome{
                agent::SlashCommandOutcome::Kind::HandledLocally,
                "尚未配置 SSH 远程主机（可在「设置 -> SSH 远程」中添加或同步 ~/.ssh/config）。"};
          }
          const auto active = pool->listActiveStates();
          const auto forwards = pool->listForwards();
          std::string msg = "SSH 主机 " + std::to_string(all.size()) + " 台（在线 " +
                            std::to_string(active.size()) + " 台，转发 " +
                            std::to_string(forwards.size()) + " 条）：";
          for (const auto& h : all) {
            bool online = false;
            for (const auto& st : active) {
              if (st.host_id == h.id && st.healthy) {
                online = true;
                break;
              }
            }
            msg += " [" + h.id + (online ? ":在线" : ":离线") +
                   (h.agent_tool_enabled ? ",AI已授权" : ",仅手动") +
                   (h.read_only ? ",只读" : "") + "]";
          }
          return agent::SlashCommandOutcome{
              agent::SlashCommandOutcome::Kind::HandledLocally, std::move(msg)};
        });

    return Result<void>::success();
  }
};

}  // namespace

void registerSshBuiltinPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "ssh";
  m.name_zh = "SSH 远程工作区与跨机工具";
  m.name_en = "SSH Remote Workspaces & Tools";
  m.desc_zh = "零远端部署连接远程 Linux/POSIX 服务器：支持直接打开远程 SSH 工作区，并在常规本地会话中通过 ssh_* 工具访问已授权主机";
  m.desc_en = "Zero-footprint SSH remote workspaces (SFTP + Exec + PTY) and cross-host ssh_* tools for local sessions";
  m.icon = "terminal";
  m.experimental = false;
  m.listed_by_default = false;
  m.hidden_from_manager = true;
  m.default_enabled = true;
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<SshBuiltinPlugin>(); });
}

}  // namespace dsh::plugin
