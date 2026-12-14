#pragma once

#include "agent/agent_hooks.h"
#include "agent/tool.h"
#include "agent/tool_batch.h"
#include "base/result.h"
#include "base/thread_pool.h"
#include "compat/config_store.h"
#include "compat/credentials.h"
#include "net/http_transport.h"
#include "plugin/services/connector_account_service.h"
#include "plugin/services/mcp_tool_loader.h"
#include "plugin/services/session_ext_services.h"
#include "proto/mcp_client.h"
#include "proto/mcp_oauth.h"
#include "proto/mcp_oauth_session.h"
#include "proto/mcp_probe.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

// 单台 MCP 服务器的生命周期状态机（对齐原版 dsh-mcp-manager）
enum class McpServerState : uint8_t {
  Disabled = 0,
  Connecting = 1,
  Connected = 2,
  Reconnecting = 3,
  WaitingCredentials = 4,
  WaitingAuthorization = 5,
  Failed = 6,
  Closed = 7,
};

inline constexpr std::string_view mcpServerStateName(McpServerState state) noexcept {
  constexpr std::array<std::string_view, 8> kNames = {
      "disabled", "connecting", "connected", "reconnecting",
      "waiting-credentials", "waiting-authorization", "failed", "closed",
  };
  const auto idx = static_cast<size_t>(state);
  return idx < kNames.size() ? kNames[idx] : "disabled";
}

// 单台 MCP 服务器的实时运行态快照（供连接器 Tab、账号投影与 CLI 状态查询使用）
struct McpServerRuntimeSnapshot {
  std::string name;
  McpServerState state = McpServerState::Disabled;
  int attempt = 0;
  int max_attempts = 10;
  int64_t next_retry_at_ms = 0;
  size_t tool_count = 0;
  int64_t connected_at_ms = 0;
  std::string last_error;
  std::string failure_reason;  // "" | "gave-up" | "cleanup" | "unclosed-generation" | "load"
  std::optional<proto::McpAuthorizationReason> auth_reason;
  bool cleanup_unconfirmed = false;
  std::optional<proto::McpOAuthPhase> oauth_phase;
  std::string oauth_url;
  std::string oauth_error;
  bool is_managed = false;
  std::string managed_owner;
};

// MCP 账号双语文案描述（官方 MCP 连接器传专属文案，自定义 MCP 使用默认生成文案）
struct McpAccountCopy {
  std::string package_name;  // 官方连接器填原版包名（如 "@deepseek-ai/dsh-notion"），自定义 MCP 留空
  std::string plugin_id;     // 官方连接器填插件 ID（如 "notion"），自定义 MCP 留空
  LocalizedText title;
  LocalizedText connect;
  LocalizedText activation_title;
  LocalizedText activation_body;
  LocalizedText detail_disconnected;
  LocalizedText detail_waiting_browser;
  LocalizedText detail_authorizing;
  LocalizedText detail_connecting;
  LocalizedText detail_connected;
  LocalizedText detail_rejected;
  LocalizedText detail_scope;
  LocalizedText sign_out_title;
  LocalizedText sign_out_body;
  LocalizedText notice_connected;
  LocalizedText notice_signed_out;
};

// 生成自定义 MCP OAuth 服务器的默认双语文案（对齐原版 server-copy.ts）
inline McpAccountCopy makeDefaultCustomMcpAccountCopy(std::string_view server_name) {
  auto fill = [server_name](std::string_view zh, std::string_view en) -> LocalizedText {
    auto rep = [server_name](std::string_view tpl) {
      std::string out;
      out.reserve(tpl.size() + server_name.size());
      for (size_t p = 0; p < tpl.size();) {
        const size_t hit = tpl.find("{name}", p);
        if (hit == std::string_view::npos) { out.append(tpl.substr(p)); break; }
        out.append(tpl.substr(p, hit - p));
        out.append(server_name);
        p = hit + 6;
      }
      return out;
    };
    return {rep(zh), rep(en)};
  };
  McpAccountCopy c;
  c.title = {"账号", "Account"};
  c.connect = {"连接", "Connect"};
  c.activation_title = fill("连接 {name}", "Connect {name}");
  c.activation_body = fill("连接账号后，就可以在对话中使用 {name} 的工具。",
                           "Connect an account to use the tools of {name} in conversations.");
  c.detail_disconnected = fill("连接账号后，可以在对话中使用 {name} 的工具。",
                               "Connect an account to use the tools of {name} in conversations.");
  c.detail_waiting_browser = fill(
      "已打开 {name} 的授权页面。确认授权后，回到这里查看结果。",
      "The authorization page of {name} is open. Confirm there, then come back here to see the result.");
  c.detail_authorizing = fill("正在与 {name} 完成授权。", "Finishing authorization with {name}.");
  c.detail_connecting = fill("正在连接 {name}。", "Connecting to {name}.");
  c.detail_connected = fill("可以在对话中请 Agent 使用 {name} 的工具。",
                            "Ask the agent to use the tools of {name} in a conversation.");
  c.detail_rejected = fill("{name} 不再接受当前授权，请重新连接。",
                           "{name} no longer accepts the current authorization. Connect again.");
  c.detail_scope = fill(
      "当前授权缺少 {name} 要求的权限。重新连接时，请确认所需权限。",
      "The current authorization lacks permissions {name} requires. Confirm them when you connect again.");
  c.sign_out_title = fill("退出 {name} 登录？", "Sign out of {name}?");
  c.sign_out_body = fill(
      "将删除 DSH 保存的 {name} 授权，之后对话中无法使用它的工具。",
      "This deletes the authorization of {name} that DSH saved, so conversations can no longer use its tools.");
  c.notice_connected = fill("{name} 已连接", "{name} connected");
  c.notice_signed_out = fill("已退出 {name} 登录", "Signed out of {name}");
  return c;
}

inline bool isRunningMcpOAuthPhase(std::optional<proto::McpOAuthPhase> phase) noexcept {
  return phase.has_value() && (*phase == proto::McpOAuthPhase::Starting ||
                               *phase == proto::McpOAuthPhase::WaitingBrowser ||
                               *phase == proto::McpOAuthPhase::Exchanging ||
                               *phase == proto::McpOAuthPhase::Committing);
}

// 将 MCP 服务器运行态快照与双语文案映射为统一连接器账号展示态与操作按钮矩阵
inline ConnectorAccountDisplay presentMcpAccountDisplay(const McpServerRuntimeSnapshot& snap,
                                                        const McpAccountCopy& copy) {
  auto btn = [](LocalizedText label, ConnectorButtonVariant var, ConnectorAccountCommandKind cmd,
                std::string op = {}, std::string url = {},
                std::optional<ConnectorAccountConfirm> confirm = std::nullopt) {
    return ConnectorAccountButton{std::move(label), var, cmd, std::move(op), std::move(url),
                                  std::move(confirm)};
  };
  const auto cancel_btn =
      btn({"取消", "Cancel"}, ConnectorButtonVariant::Ghost, ConnectorAccountCommandKind::CancelOp);

  // 1) 运行中的交互式 OAuth 授权会话优先展示
  if (isRunningMcpOAuthPhase(snap.oauth_phase)) {
    ConnectorAccountDisplay d;
    d.phase = ConnectorAccountPhase::Connecting;
    d.badge = LocalizedText{"连接中", "Connecting"};
    if (*snap.oauth_phase == proto::McpOAuthPhase::WaitingBrowser) {
      d.status = {"等待你在浏览器中确认", "Waiting for you to confirm in the browser"};
      d.detail = copy.detail_waiting_browser;
      d.buttons = {btn({"打开授权页面", "Open authorization page"}, ConnectorButtonVariant::Primary,
                       ConnectorAccountCommandKind::OpenAuthUrl, {}, snap.oauth_url),
                   cancel_btn};
    } else {
      d.status = {"正在连接", "Connecting"};
      d.detail = copy.detail_authorizing;
      d.buttons = {cancel_btn};
    }
    return d;
  }

  std::optional<ConnectorAccountFailure> fail;
  if (snap.oauth_phase.has_value() && *snap.oauth_phase == proto::McpOAuthPhase::Failed) {
    fail = ConnectorAccountFailure{{"授权未完成，请重试", "Authorization was not completed. Try again."}, {}};
  }

  // 2) 依据服务器连接状态机映射展示态
  ConnectorAccountDisplay d;
  switch (snap.state) {
    case McpServerState::Connected:
      d.phase = ConnectorAccountPhase::Connected;
      d.status = {"已连接", "Connected"};
      d.badge = LocalizedText{"已连接", "Connected"};
      d.detail = copy.detail_connected;
      d.buttons = {
          btn({"重新授权", "Authorize again"}, ConnectorButtonVariant::Outline,
              ConnectorAccountCommandKind::StartOp, "connect"),
          btn({"退出登录", "Sign out"}, ConnectorButtonVariant::Outline,
              ConnectorAccountCommandKind::StartOp, "sign-out", {},
              ConnectorAccountConfirm{copy.sign_out_title, copy.sign_out_body, {"退出登录", "Sign out"}}),
      };
      return d;

    case McpServerState::Connecting:
    case McpServerState::Reconnecting:
      d.phase = ConnectorAccountPhase::Connecting;
      d.status = {"正在连接", "Connecting"};
      d.badge = LocalizedText{"连接中", "Connecting"};
      d.detail = copy.detail_connecting;
      return d;

    case McpServerState::WaitingAuthorization: {
      d.phase = ConnectorAccountPhase::Disconnected;
      d.connect_op = "connect";
      d.failure = std::move(fail);
      const auto reason = snap.auth_reason.value_or(proto::McpAuthorizationReason::Missing);
      if (reason == proto::McpAuthorizationReason::Missing) {
        d.status = {"未连接", "Not connected"};
        d.badge = LocalizedText{"未连接", "Not connected"};
        d.detail = copy.detail_disconnected;
        d.buttons = {btn(copy.connect, ConnectorButtonVariant::Primary,
                         ConnectorAccountCommandKind::StartOp, "connect")};
      } else {
        d.status = {"需要重新连接", "Reconnection needed"};
        d.badge = LocalizedText{"需要重新连接", "Reconnect"};
        if (reason == proto::McpAuthorizationReason::Rejected) d.detail = copy.detail_rejected;
        else if (reason == proto::McpAuthorizationReason::Scope) d.detail = copy.detail_scope;
        else if (reason == proto::McpAuthorizationReason::Expired) {
          d.detail = LocalizedText{"授权已过期，请重新连接。", "The authorization has expired. Connect again."};
        } else {
          d.detail = LocalizedText{
              "授权与当前设置不再匹配，请重新连接。",
              "The authorization no longer matches the current settings. Connect again."};
        }
        d.buttons = {btn({"重新连接", "Connect again"}, ConnectorButtonVariant::Primary,
                         ConnectorAccountCommandKind::StartOp, "connect")};
      }
      return d;
    }

    case McpServerState::Closed:
    case McpServerState::WaitingCredentials:
    case McpServerState::Disabled:
    case McpServerState::Failed: {
      d.phase = ConnectorAccountPhase::Unavailable;
      d.status = {"暂时无法连接", "Cannot connect right now"};
      d.badge = LocalizedText{"暂时无法连接", "Unavailable"};
      d.detail = LocalizedText{"已保留现有授权，可以稍后重试。",
                               "The existing authorization is kept. Try again later."};
      d.failure = std::move(fail);
      const bool retryable =
          (snap.state == McpServerState::Closed) ||
          (snap.state == McpServerState::Failed && !snap.cleanup_unconfirmed &&
           snap.failure_reason != "cleanup" && snap.failure_reason != "unclosed-generation");
      if (retryable) {
        d.buttons = {btn({"重试", "Retry"}, ConnectorButtonVariant::Outline,
                         ConnectorAccountCommandKind::StartOp, "retry")};
      }
      return d;
    }
  }
  return d;
}

// MCP 服务器统一管理底座：
// - 合并用户配置源与插件托管源，强校验 serverName 与 oauth.credentialKey 全局唯一；
// - 维护每台服务器独立状态机、指数退避重连（500ms~30s, 10次上限, 稳定>=30s清零）与凭据唤醒；
// - 通过 McpToolLoader 统一支持 eager / on-demand 工具加载与 list_changed 代际同步；
// - 提供 MCP Prompts 斜杠命令、3 个 Resources 工具、serverInstructions 注入与 OAuth 账号投影；
// - O(1) 非阻塞注销与停机态并发收尾（总上限 <= 3s，严守单向锁序）。
class McpManagerService : public std::enable_shared_from_this<McpManagerService> {
public:
  static constexpr int64_t kReconnectInitialDelayMs = 500;
  static constexpr int64_t kReconnectMaxDelayMs = 30'000;
  static constexpr int kReconnectMaxAttempts = 10;
  static constexpr size_t kMaxInstructionBytes = 32'768;

  McpManagerService(std::shared_ptr<agent::ToolRegistry> tools,
                    std::shared_ptr<net::IHttpTransport> http,
                    std::shared_ptr<compat::CredentialStore> creds,
                    std::shared_ptr<ConnectorAccountService> account_svc,
                    ThreadPool* io_pool,
                    std::stop_token io_stop);
  ~McpManagerService();

  McpManagerService(const McpManagerService&) = delete;
  McpManagerService& operator=(const McpManagerService&) = delete;

  // 双源配置校验、用户源对账与插件托管源注册/O(1)非阻塞注销
  Result<void> validateUserServers(const std::vector<compat::McpServerConfig>& servers) const;
  Result<void> reconcileUserServers(std::vector<compat::McpServerConfig> servers);
  Result<void> registerManagedServer(std::string owner_id,
                                     compat::McpServerConfig cfg,
                                     std::optional<McpAccountCopy> account_copy = std::nullopt);
  void unregisterManagedServer(std::string_view owner_id, std::string_view server_name);

  // 运行态快照与归属查询
  std::vector<McpServerRuntimeSnapshot> listSnapshots() const;
  std::optional<McpServerRuntimeSnapshot> findSnapshot(std::string_view server_name) const;
  std::vector<std::string> managedServerNames() const;
  bool isOAuthKeyOwnedByManaged(std::string_view cred_key) const;
  bool isUserServerRunning(std::string_view server_name) const;

  // 显式 OAuth 授权会话、登出、重启与隔离探活
  Result<std::string> startAuthorization(std::string_view server_name);
  Result<void> cancelAuthorization(std::string_view server_name, std::string_view op_id);
  Result<void> signOut(std::string_view server_name);
  Result<void> restartServer(std::string_view server_name);
  proto::McpProbeResult probeServer(const compat::McpServerConfig& cfg, std::stop_token stop = {});
  Result<proto::McpProbeResult> probeServerByName(std::string_view server_name,
                                                  std::stop_token stop = {});

  // 凭据引用/OAuth Grant 更新唤醒（自动重连等待中的服务器）
  void notifyCredentialRefUpdated(std::string_view ref);
  void notifyCredentialRecordUpdated(std::string_view key);

  // 有界等待所有活跃服务器离开首次连接尝试（Connecting attempt=0），返回尚未收敛的服务器名列表
  std::vector<std::string> whenSettled(std::stop_token stop = {}, int64_t timeout_ms = 10'000);

  // 提供 MCP Prompts 斜杠命令与系统提示词 instructions 段落注入
  std::vector<McpPromptSlashEntry> listPromptSlashCommands() const;
  Result<std::string> invokePromptSlashCommand(std::string_view server_name,
                                               std::string_view prompt_name,
                                               const nlohmann::json& args,
                                               std::stop_token stop = {});
  std::vector<agent::SessionBootstrapItem> buildPromptSections() const;

  void setUiNotify(std::function<void()> cb);
  void shutdown(int64_t max_wait_ms = 3'000);

private:
  struct ServerRuntime;

  static Result<void> validateMergedLocked(
      const std::vector<compat::McpServerConfig>& user_servers,
      const std::unordered_map<std::string, compat::McpServerConfig>& managed_servers);

  std::shared_ptr<ServerRuntime> findRuntime(std::string_view server_name) const;
  std::vector<std::shared_ptr<ServerRuntime>> allRuntimesSnapshot() const;
  uint64_t signOutEpoch(std::string_view cred_key) const;
  std::shared_ptr<ServerRuntime> createRuntimeLocked(const compat::McpServerConfig& cfg,
                                                     bool is_managed,
                                                     std::string managed_owner,
                                                     std::optional<McpAccountCopy> copy);
  void registerAccountProjection(const std::shared_ptr<ServerRuntime>& rt);
  void pushAccountProjection(const std::shared_ptr<ServerRuntime>& rt);
  void retireRuntime(const std::shared_ptr<ServerRuntime>& rt,
                     std::vector<std::shared_ptr<proto::McpClient>>* out_sync_close = nullptr);
  void replaceRuntime(const std::shared_ptr<ServerRuntime>& old_rt,
                      bool start_connect,
                      std::optional<proto::McpAuthorizationReason> fixed_auth_reason = std::nullopt);
  void launchConnect(const std::shared_ptr<ServerRuntime>& rt);
  void attemptConnectWorker(const std::shared_ptr<ServerRuntime>& rt);
  void handleConnectFailure(const std::shared_ptr<ServerRuntime>& rt,
                            const Error& err,
                            std::optional<proto::McpAuthorizationReason> auth_reason,
                            const std::string& www_auth);
  void scheduleReconnect(const std::shared_ptr<ServerRuntime>& rt,
                         const std::string& last_error,
                         int64_t prev_connected_at_ms);
  void handleTransportClosed(const std::shared_ptr<ServerRuntime>& rt,
                             const std::shared_ptr<proto::McpClient>& closed_client,
                             std::string_view reason);
  void handleToolsListChanged(const std::shared_ptr<ServerRuntime>& rt,
                              const std::shared_ptr<proto::McpClient>& target_client);
  void restartMatchingRuntimes(const std::function<bool(const ServerRuntime&)>& pred);
  void syncResourceTools();
  void bumpSettledEpochAndNotify();
  void notifyUiAndSettled();
  void postIoTask(std::function<void()> fn);
  std::vector<std::shared_ptr<proto::McpClient>> connectedClientsSnapshot() const;

  std::shared_ptr<agent::ToolRegistry> tools_;
  std::shared_ptr<net::IHttpTransport> http_;
  std::shared_ptr<compat::CredentialStore> creds_;
  std::shared_ptr<ConnectorAccountService> account_svc_;
  ThreadPool* io_pool_ = nullptr;
  std::stop_token io_stop_;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

  mutable std::mutex mu_;
  bool shutting_down_ = false;
  bool resource_tools_registered_ = false;
  std::vector<compat::McpServerConfig> user_configs_;
  std::unordered_map<std::string, compat::McpServerConfig> managed_configs_;
  std::unordered_map<std::string, std::string> managed_owners_;
  std::unordered_map<std::string, std::optional<McpAccountCopy>> managed_copies_;
  std::unordered_map<std::string, std::shared_ptr<ServerRuntime>> runtimes_;
  std::unordered_map<std::string, uint64_t> sign_out_epochs_;
  std::function<void()> ui_notify_;

  struct ShutdownSync {
    std::mutex mu;
    std::condition_variable cv;
    size_t in_flight = 0;

    // 独立于服务生命周期的在途任务计数令牌：无论任务完成、取消还是被停机池丢弃均无条件递减并唤醒
    struct Token {
      std::shared_ptr<ShutdownSync> sync;
      explicit Token(std::shared_ptr<ShutdownSync> s) : sync(std::move(s)) {
        if (sync) {
          std::scoped_lock lk(sync->mu);
          ++sync->in_flight;
        }
      }
      ~Token() {
        if (!sync) return;
        std::scoped_lock lk(sync->mu);
        if (sync->in_flight > 0 && --sync->in_flight == 0) {
          sync->cv.notify_all();
        }
      }
      Token(const Token&) = delete;
      Token& operator=(const Token&) = delete;
    };
  };

  // 复用单线程超时看门狗调度指数退避重连，避免休眠占用 3 线程 connector_io_pool_
  agent::ToolDeadlineWatchdog reconnect_watchdog_;
  std::mutex settled_mu_;
  std::condition_variable settled_cv_;
  uint64_t settled_epoch_ = 0;
  std::shared_ptr<ShutdownSync> shutdown_sync_ = std::make_shared<ShutdownSync>();
};

}  // namespace dsh::plugin
