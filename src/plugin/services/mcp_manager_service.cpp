#include "plugin/services/mcp_manager_service.h"

#include "agent/system_prompt.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/credential_template.h"

#include <algorithm>
#include <cctype>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace dsh::plugin {

namespace {

bool isHttpTransport(std::string_view t) noexcept { return t == "http" || t == "streamable-http" || t == "sse"; }
bool isOAuthEnabled(const compat::McpServerConfig& c) noexcept { return c.auth_mode == "oauth" && isHttpTransport(c.transport); }

auto configTuple(const compat::McpServerConfig& c) {
  return std::tie(c.name, c.transport, c.command, c.args, c.cwd, c.url, c.env, c.headers,
                  c.auth_mode, c.oauth_credential_key, c.oauth_client_id, c.oauth_scopes,
                  c.tool_call_timeout_ms, c.tool_loading, c.disabled, c.uneditable);
}

std::string formatInstructions(std::string_view server_name, std::string_view raw) {
  size_t e = raw.size();
  while (e > 0 && std::isspace(static_cast<unsigned char>(raw[e - 1])) != 0) --e;
  if (e == 0) return {};
  std::string out = "### MCP server: " + std::string(server_name) + "\n\n" + std::string(raw.substr(0, e));
  return out.size() > McpManagerService::kMaxInstructionBytes
             ? utf::capUtf8Prefix(out, McpManagerService::kMaxInstructionBytes)
             : out;
}

// 组合外部取消令牌的轻量 RAII 守卫
struct LinkedStop {
  std::stop_source src;
  std::stop_callback<std::function<void()>> c1, c2, c3;
  LinkedStop(std::stop_token a, std::stop_token b, std::stop_token c = {})
      : c1(a, [this]() { src.request_stop(); }),
        c2(b, [this]() { src.request_stop(); }),
        c3(c, [this]() { src.request_stop(); }) {}
  std::stop_token token() const noexcept { return src.get_token(); }
};

}  // namespace

struct McpManagerService::ServerRuntime {
  std::string name, managed_owner;
  compat::McpServerConfig cfg;
  bool is_managed = false, has_account_projection = false;
  McpAccountCopy account_copy;
  std::shared_ptr<std::stop_source> stop_src = std::make_shared<std::stop_source>();
  std::atomic<bool> retired{false}, settled_first_attempt{false};

  mutable std::mutex state_mu;
  McpServerRuntimeSnapshot snap;
  std::shared_ptr<proto::McpClient> client;
  std::shared_ptr<McpToolLoader> loader;
  std::vector<McpPromptSlashEntry> prompts;
  std::string formatted_instructions, last_www_authenticate, oauth_cred_key, active_oauth_op_id;
  std::vector<std::string> referenced_creds;
  uint64_t reconnect_ticket = 0;
  std::shared_ptr<std::stop_source> active_oauth_stop;
  std::optional<ConnectorOperationResult> latest_op_result;
  ConnectorAccountService::Registration account_reg;
  std::vector<std::shared_ptr<std::stop_source>> active_probes;

  bool isRetired() const noexcept { return retired.load(std::memory_order_acquire); }
  bool isSettled() const noexcept { return settled_first_attempt.load(std::memory_order_acquire); }
  void markSettled() noexcept { settled_first_attempt.store(true, std::memory_order_release); }
};

McpManagerService::McpManagerService(std::shared_ptr<agent::ToolRegistry> tools,
                                     std::shared_ptr<net::IHttpTransport> http,
                                     std::shared_ptr<compat::CredentialStore> creds,
                                     std::shared_ptr<ConnectorAccountService> account_svc,
                                     ThreadPool* io_pool,
                                     std::stop_token io_stop)
    : tools_(std::move(tools)), http_(std::move(http)), creds_(std::move(creds)),
      account_svc_(std::move(account_svc)), io_pool_(io_pool), io_stop_(std::move(io_stop)) {}

McpManagerService::~McpManagerService() {
  alive_->store(false, std::memory_order_release);
  shutdown(3'000);
}

uint64_t McpManagerService::signOutEpoch(std::string_view cred_key) const {
  if (cred_key.empty()) return 0;
  std::scoped_lock lk(mu_);
  auto it = sign_out_epochs_.find(std::string(cred_key));
  return it == sign_out_epochs_.end() ? 0 : it->second;
}

std::shared_ptr<McpManagerService::ServerRuntime> McpManagerService::findRuntime(std::string_view name) const {
  std::scoped_lock lk(mu_);
  auto it = runtimes_.find(std::string(name));
  return it == runtimes_.end() ? nullptr : it->second;
}

std::vector<std::shared_ptr<McpManagerService::ServerRuntime>> McpManagerService::allRuntimesSnapshot() const {
  std::scoped_lock lk(mu_);
  std::vector<std::shared_ptr<ServerRuntime>> out;
  out.reserve(runtimes_.size());
  for (const auto& [_, rt] : runtimes_) out.push_back(rt);
  return out;
}

Result<void> McpManagerService::validateMergedLocked(
    const std::vector<compat::McpServerConfig>& user_servers,
    const std::unordered_map<std::string, compat::McpServerConfig>& managed_servers) {
  std::unordered_set<std::string> seen_names, seen_oauth_keys;
  auto fail = [](std::string code, std::string msg) {
    return Error::make(ErrorDomain::Format, std::move(code), std::move(msg));
  };
  auto checkOne = [&](const compat::McpServerConfig& cfg) -> Result<void> {
    if (cfg.uneditable) return Result<void>::success();
    if (cfg.name.empty()) return fail("MCP_NAME_EMPTY", "MCP server name must not be empty");
    if (!seen_names.insert(cfg.name).second) return fail("MCP_NAME_DUPLICATE", "Duplicate MCP server: " + cfg.name);
    if (cfg.auth_mode == "oauth") {
      if (!isHttpTransport(cfg.transport)) return fail("MCP_OAUTH_TRANSPORT", cfg.name + ": OAuth requires HTTP");
      const std::string key = proto::McpOAuthClient::grantKeyFor(cfg);
      if (!compat::CredentialStore::isValidRecordKey(key)) return fail("MCP_OAUTH_KEY_INVALID", cfg.name + ": invalid OAuth key");
      if (!seen_oauth_keys.insert(key).second) return fail("MCP_OAUTH_KEY_DUPLICATE", cfg.name + ": duplicate OAuth key");
    }
    if (cfg.transport == "stdio") return cfg.command.empty() ? fail("MCP_COMMAND_MISSING", cfg.name + ": stdio requires command") : Result<void>::success();
    if (isHttpTransport(cfg.transport)) return cfg.url.empty() ? fail("MCP_URL_MISSING", cfg.name + ": HTTP requires url") : Result<void>::success();
    return fail("MCP_UNSUPPORTED_TRANSPORT", cfg.name + ": unsupported transport " + cfg.transport);
  };
  for (const auto& [_, cfg] : managed_servers) if (auto r = checkOne(cfg); !r) return r;
  for (const auto& cfg : user_servers) if (auto r = checkOne(cfg); !r) return r;
  return Result<void>::success();
}

Result<void> McpManagerService::validateUserServers(const std::vector<compat::McpServerConfig>& servers) const {
  std::scoped_lock lk(mu_);
  return validateMergedLocked(servers, managed_configs_);
}

std::shared_ptr<McpManagerService::ServerRuntime> McpManagerService::createRuntimeLocked(
    const compat::McpServerConfig& cfg, bool is_managed, std::string owner, std::optional<McpAccountCopy> copy) {
  auto rt = std::make_shared<ServerRuntime>();
  rt->name = cfg.name;
  rt->cfg = cfg;
  rt->is_managed = is_managed;
  rt->managed_owner = std::move(owner);
  rt->account_copy = copy ? std::move(*copy) : makeDefaultCustomMcpAccountCopy(cfg.name);
  rt->has_account_projection = !cfg.disabled && !cfg.uneditable && isOAuthEnabled(cfg);
  rt->loader = std::make_shared<McpToolLoader>(tools_, cfg.name, cfg.tool_loading.empty() ? "eager" : cfg.tool_loading);
  rt->referenced_creds = compat::extractMcpServerCredentialRefs(cfg);
  if (isOAuthEnabled(cfg)) rt->oauth_cred_key = proto::McpOAuthClient::grantKeyFor(cfg);
  rt->snap = {cfg.name, (cfg.disabled || cfg.uneditable) ? McpServerState::Disabled : McpServerState::Connecting,
              0, kReconnectMaxAttempts, 0, 0, 0, {}, {}, std::nullopt, false, std::nullopt, {}, {},
              is_managed, rt->managed_owner};
  if (rt->snap.state == McpServerState::Disabled) rt->markSettled();
  return rt;
}

void McpManagerService::registerAccountProjection(const std::shared_ptr<ServerRuntime>& rt) {
  if (!account_svc_ || !rt || !rt->has_account_projection || rt->isRetired()) return;

  ConnectorAccountRegistrationSpec spec;
  spec.key = "mcp:" + rt->name;
  spec.package_name = rt->account_copy.package_name;
  spec.plugin_id = rt->account_copy.plugin_id;
  spec.copy = {rt->account_copy.title,
               {"授权需要在运行 DSH 的这台电脑上的浏览器中完成。",
                "Authorization must be completed in a browser on the computer running DSH."},
               {rt->account_copy.activation_title, rt->account_copy.activation_body, rt->account_copy.connect}};
  spec.operations = {{"connect", rt->account_copy.notice_connected},
                     {"sign-out", rt->account_copy.notice_signed_out},
                     {"retry", std::nullopt}};
  { std::scoped_lock lk(rt->state_mu); spec.initial_display = presentMcpAccountDisplay(rt->snap, rt->account_copy); }

  auto weak_self = weak_from_this();
  const std::string sname = rt->name;
  spec.start_op = [weak_self, sname](std::string_view op_kind) -> Result<std::string> {
    auto self = weak_self.lock();
    if (!self) return Error::make(ErrorDomain::Internal, "MCP_STOPPED", "MCP manager stopped");
    if (op_kind == "connect") return self->startAuthorization(sname);
    if (op_kind != "sign-out" && op_kind != "retry") return Error::make(ErrorDomain::Sandbox, "MCP_OP_UNKNOWN", "Unsupported op");
    if (auto r = (op_kind == "sign-out") ? self->signOut(sname) : self->restartServer(sname); !r) return r.error();
    const std::string op_id = crypto::randomUuidV4();
    if (auto cur = self->findRuntime(sname)) {
      { std::scoped_lock slk(cur->state_mu); cur->latest_op_result = {op_id, std::string(op_kind), ConnectorOperationOutcome::Succeeded, std::nullopt}; }
      self->pushAccountProjection(cur);
    }
    return op_id;
  };
  spec.cancel_op = [weak_self, sname](std::string_view op_id) -> Result<void> {
    auto self = weak_self.lock();
    return self ? self->cancelAuthorization(sname, op_id) : Result<void>::success();
  };

  auto reg = account_svc_->registerAccount(std::move(spec));
  if (!reg) { DSH_LOG_WARN("mcp-manager", "Account projection failed for " + rt->name + ": " + reg.error().message); return; }
  ConnectorAccountService::Registration overflow;
  { std::scoped_lock lk(rt->state_mu); if (rt->isRetired()) overflow = std::move(reg.value()); else rt->account_reg = std::move(reg.value()); }
  overflow.reset();
}

void McpManagerService::pushAccountProjection(const std::shared_ptr<ServerRuntime>& rt) {
  if (!account_svc_ || !rt || !rt->has_account_projection || rt->isRetired()) return;
  McpServerRuntimeSnapshot snap;
  std::string op_id, auth_url;
  std::optional<ConnectorOperationResult> latest;
  {
    std::scoped_lock lk(rt->state_mu);
    if (rt->isRetired()) return;
    snap = rt->snap;
    if (isRunningMcpOAuthPhase(snap.oauth_phase)) { op_id = rt->active_oauth_op_id; auth_url = snap.oauth_url; }
    latest = rt->latest_op_result;
  }
  account_svc_->updateSnapshot("mcp:" + rt->name, presentMcpAccountDisplay(snap, rt->account_copy),
                               std::move(op_id), std::move(auth_url), std::move(latest));
}

void McpManagerService::retireRuntime(const std::shared_ptr<ServerRuntime>& rt,
                                      std::vector<std::shared_ptr<proto::McpClient>>* out_sync_close) {
  if (!rt) return;
  rt->retired.store(true, std::memory_order_release);
  rt->markSettled();
  rt->stop_src->request_stop();

  std::shared_ptr<proto::McpClient> doomed_client;
  std::shared_ptr<McpToolLoader> loader;
  std::shared_ptr<std::stop_source> oauth_stop;
  std::vector<std::shared_ptr<std::stop_source>> probes;
  ConnectorAccountService::Registration acc_reg;
  uint64_t ticket = 0;
  {
    std::scoped_lock lk(rt->state_mu);
    doomed_client = std::move(rt->client);
    loader = rt->loader;
    oauth_stop = std::move(rt->active_oauth_stop);
    rt->active_oauth_op_id.clear();
    probes.swap(rt->active_probes);
    acc_reg = std::move(rt->account_reg);
    ticket = std::exchange(rt->reconnect_ticket, 0);
    rt->prompts.clear();
    rt->formatted_instructions.clear();
    rt->snap.state = McpServerState::Closed;
  }
  reconnect_watchdog_.disarm(ticket);
  if (oauth_stop) oauth_stop->request_stop();
  for (auto& p : probes) if (p) p->request_stop();
  // O(1) 非阻塞停用：永久退休工具加载器并摘除账号，耗时关闭投递至连接器 I/O 池异步收尾
  if (loader) loader->retirePermanently();
  acc_reg.reset();

  if (!doomed_client) return;
  if (out_sync_close) out_sync_close->push_back(std::move(doomed_client));
  else if (io_pool_ && !io_stop_.stop_requested()) {
    auto stop_tok = io_stop_;
    postIoTask([cli = std::move(doomed_client), stop_tok]() { cli->close(false, stop_tok); });
  } else doomed_client->close(true, {});
}

void McpManagerService::replaceRuntime(const std::shared_ptr<ServerRuntime>& old_rt,
                                       bool start_connect,
                                       std::optional<proto::McpAuthorizationReason> fixed_auth_reason) {
  if (!old_rt) return;
  std::shared_ptr<ServerRuntime> next_rt;
  {
    std::scoped_lock lk(mu_);
    if (shutting_down_) return;
    auto it = runtimes_.find(old_rt->name);
    if (it == runtimes_.end() || it->second != old_rt) return;
    std::optional<McpAccountCopy> copy_opt;
    if (old_rt->is_managed) if (auto cit = managed_copies_.find(old_rt->name); cit != managed_copies_.end()) copy_opt = cit->second;
    next_rt = createRuntimeLocked(old_rt->cfg, old_rt->is_managed, old_rt->managed_owner, std::move(copy_opt));
    if (fixed_auth_reason && !next_rt->cfg.disabled) {
      next_rt->snap.state = McpServerState::WaitingAuthorization;
      next_rt->snap.auth_reason = *fixed_auth_reason;
      next_rt->markSettled();
    }
    it->second = next_rt;
  }
  // 同名账号投影句柄平滑平移至新运行态，避免重连与登出期间页面闪烁
  ConnectorAccountService::Registration carried;
  if (next_rt && next_rt->has_account_projection) { std::scoped_lock lk(old_rt->state_mu); carried = std::move(old_rt->account_reg); }
  retireRuntime(old_rt);

  if (next_rt && !next_rt->cfg.disabled) {
    if (carried) {
      { std::scoped_lock lk(next_rt->state_mu); next_rt->account_reg = std::move(carried); }
      pushAccountProjection(next_rt);
    } else registerAccountProjection(next_rt);
    if (start_connect) launchConnect(next_rt);
  } else carried.reset();
  syncResourceTools();
  notifyUiAndSettled();
}

Result<void> McpManagerService::reconcileUserServers(std::vector<compat::McpServerConfig> servers) {
  std::vector<std::shared_ptr<ServerRuntime>> to_retire, to_start;
  {
    std::scoped_lock lk(mu_);
    if (shutting_down_) return Error::make(ErrorDomain::Cancelled, "MCP_STOPPED", "MCP manager shutting down");
    if (auto valid = validateMergedLocked(servers, managed_configs_); !valid) return valid;

    std::unordered_map<std::string, compat::McpServerConfig> desired;
    for (const auto& s : servers) if (!s.uneditable && !s.name.empty()) desired.emplace(s.name, s);
    for (auto it = runtimes_.begin(); it != runtimes_.end();) {
      if (it->second->is_managed) { ++it; continue; }
      auto dit = desired.find(it->first);
      if (dit == desired.end() || configTuple(it->second->cfg) != configTuple(dit->second)) {
        to_retire.push_back(std::move(it->second));
        it = runtimes_.erase(it);
      } else ++it;
    }
    for (const auto& s : servers) {
      if (s.uneditable || s.name.empty() || runtimes_.contains(s.name)) continue;
      auto rt = createRuntimeLocked(s, false, {}, std::nullopt);
      runtimes_.emplace(s.name, rt);
      if (!s.disabled) to_start.push_back(rt);
    }
    user_configs_ = std::move(servers);
  }
  for (auto& old_rt : to_retire) retireRuntime(old_rt);
  for (auto& rt : to_start) { registerAccountProjection(rt); launchConnect(rt); }
  syncResourceTools();
  notifyUiAndSettled();
  return Result<void>::success();
}

Result<void> McpManagerService::registerManagedServer(std::string owner_id,
                                                      compat::McpServerConfig cfg,
                                                      std::optional<McpAccountCopy> account_copy) {
  cfg.disabled = false;
  cfg.uneditable = false;
  std::shared_ptr<ServerRuntime> rt;
  {
    std::scoped_lock lk(mu_);
    if (shutting_down_) return Error::make(ErrorDomain::Cancelled, "MCP_STOPPED", "MCP manager shutting down");
    if (managed_configs_.contains(cfg.name)) return Error::make(ErrorDomain::Format, "MCP_NAME_DUPLICATE", "Managed server exists: " + cfg.name);
    auto next_managed = managed_configs_;
    next_managed.emplace(cfg.name, cfg);
    if (auto valid = validateMergedLocked(user_configs_, next_managed); !valid) return valid;
    managed_configs_.emplace(cfg.name, cfg);
    managed_owners_.emplace(cfg.name, owner_id);
    managed_copies_.emplace(cfg.name, account_copy);
    rt = createRuntimeLocked(cfg, true, std::move(owner_id), std::move(account_copy));
    runtimes_.emplace(cfg.name, rt);
  }
  registerAccountProjection(rt);
  launchConnect(rt);
  syncResourceTools();
  notifyUiAndSettled();
  return Result<void>::success();
}

void McpManagerService::unregisterManagedServer(std::string_view owner_id, std::string_view server_name) {
  std::shared_ptr<ServerRuntime> doomed;
  {
    std::scoped_lock lk(mu_);
    const std::string key(server_name);
    auto oit = managed_owners_.find(key);
    if (oit == managed_owners_.end() || (!owner_id.empty() && oit->second != owner_id)) return;
    managed_owners_.erase(oit);
    managed_configs_.erase(key);
    managed_copies_.erase(key);
    if (auto rit = runtimes_.find(key); rit != runtimes_.end() && rit->second->is_managed) {
      doomed = std::move(rit->second);
      runtimes_.erase(rit);
    }
  }
  if (doomed) { retireRuntime(doomed); syncResourceTools(); notifyUiAndSettled(); }
}

void McpManagerService::launchConnect(const std::shared_ptr<ServerRuntime>& rt) {
  if (!rt || rt->isRetired() || io_stop_.stop_requested()) return;
  auto weak_self = weak_from_this();
  postIoTask([weak_self, rt]() { if (auto self = weak_self.lock()) self->attemptConnectWorker(rt); });
}

void McpManagerService::handleConnectFailure(const std::shared_ptr<ServerRuntime>& rt,
                                             const Error& err,
                                             std::optional<proto::McpAuthorizationReason> auth_reason,
                                             const std::string& www_auth) {
  rt->markSettled();
  if (rt->isRetired() || io_stop_.stop_requested()) { notifyUiAndSettled(); return; }
  if (err.domain == ErrorDomain::Credential && err.code == "MISSING_CREDENTIAL") {
    { std::scoped_lock lk(rt->state_mu); rt->snap.state = McpServerState::WaitingCredentials; rt->snap.last_error = err.message; rt->snap.auth_reason.reset(); }
    pushAccountProjection(rt);
    notifyUiAndSettled();
    return;
  }
  if (isOAuthEnabled(rt->cfg) &&
      (auth_reason.has_value() || err.code == "MCP_OAUTH_REQUIRED" || err.code == "MCP_UNAUTHORIZED")) {
    if (rt->loader) rt->loader->retireAll();
    {
      std::scoped_lock lk(rt->state_mu);
      rt->snap.state = McpServerState::WaitingAuthorization;
      rt->snap.auth_reason = auth_reason.value_or(proto::McpAuthorizationReason::Missing);
      rt->snap.last_error = err.message;
      rt->snap.tool_count = 0;
      if (!www_auth.empty()) rt->last_www_authenticate = www_auth;
    }
    pushAccountProjection(rt);
    notifyUiAndSettled();
    return;
  }
  scheduleReconnect(rt, err.message, 0);
}

void McpManagerService::attemptConnectWorker(const std::shared_ptr<ServerRuntime>& rt) {
  if (!rt || rt->isRetired() || io_stop_.stop_requested()) return;
  LinkedStop linked(io_stop_, rt->stop_src->get_token());
  const std::stop_token stop = linked.token();

  { std::scoped_lock lk(rt->state_mu); if (rt->isRetired()) return; rt->snap.state = McpServerState::Connecting; rt->snap.next_retry_at_ms = 0; }
  pushAccountProjection(rt);
  notifyUiAndSettled();

  auto client = std::make_shared<proto::McpClient>(rt->cfg, http_, creds_);
  auto weak_self = weak_from_this();
  std::weak_ptr<ServerRuntime> weak_rt = rt;
  std::weak_ptr<proto::McpClient> weak_cli = client;
  client->setOnToolsListChanged([weak_self, weak_rt, weak_cli]() {
    if (auto s = weak_self.lock()) if (auto r = weak_rt.lock()) if (auto c = weak_cli.lock()) s->handleToolsListChanged(r, c);
  });
  client->setOnTransportClosed([weak_self, weak_rt, weak_cli](std::string_view reason) {
    if (auto s = weak_self.lock()) if (auto r = weak_rt.lock()) if (auto c = weak_cli.lock()) s->handleTransportClosed(r, c, reason);
  });

  auto abortWith = [&](const Error& err) {
    const auto auth_r = client->lastAuthReason();
    const std::string www = client->lastWwwAuthenticate();
    client->close(true, {});
    if (stop.stop_requested()) { rt->markSettled(); notifyUiAndSettled(); }
    else handleConnectFailure(rt, err, auth_r, www);
  };
  if (auto init_res = client->initialize(stop); !init_res) { abortWith(init_res.error()); return; }

  std::vector<proto::McpToolDef> remote_tools;
  if (!client->serverAdvertisedNoTools()) {
    auto listed = client->listTools(stop);
    if (!listed) { abortWith(listed.error()); return; }
    remote_tools = std::move(listed.value());
  }

  std::string formatted_inst = formatInstructions(rt->name, client->serverInstructions());
  std::vector<McpPromptSlashEntry> prompts;
  if (auto pr_res = client->listPrompts(stop); pr_res) {
    for (const auto& p : pr_res.value()) {
      McpPromptSlashEntry e{rt->name, p.name, "/mcp:" + rt->name + ":" + p.name, p.description, {}};
      for (const auto& a : p.arguments) e.arg_names.push_back(a.name);
      prompts.push_back(std::move(e));
    }
  }
  if (rt->isRetired() || stop.stop_requested()) { client->close(true, {}); return; }

  const size_t published = rt->loader ? rt->loader->publishGeneration(client, remote_tools) : 0;
  std::shared_ptr<proto::McpClient> prev_client;
  {
    std::scoped_lock lk(rt->state_mu);
    if (rt->isRetired()) {
      prev_client = std::move(client);
    } else {
      prev_client = std::move(rt->client);
      rt->client = std::move(client);
      rt->prompts = std::move(prompts);
      rt->formatted_instructions = std::move(formatted_inst);
      rt->snap.state = McpServerState::Connected;
      rt->snap.tool_count = published;
      rt->snap.connected_at_ms = nowEpochMs();
      rt->snap.next_retry_at_ms = 0;
      rt->snap.last_error.clear();
      rt->snap.failure_reason.clear();
      rt->snap.auth_reason.reset();
    }
  }
  rt->markSettled();
  if (prev_client) {
    if (rt->isRetired() && rt->loader) rt->loader->retirePermanently();
    prev_client->close(true, {});
  }
  pushAccountProjection(rt);
  notifyUiAndSettled();
}

void McpManagerService::scheduleReconnect(const std::shared_ptr<ServerRuntime>& rt,
                                          const std::string& last_error,
                                          int64_t prev_connected_at_ms) {
  if (!rt || rt->isRetired() || io_stop_.stop_requested()) return;
  bool exhausted = false;
  int64_t delay_ms = kReconnectInitialDelayMs;
  uint64_t prev_ticket = 0;
  {
    std::scoped_lock lk(rt->state_mu);
    if (rt->isRetired()) return;
    // 连续稳定运行 >= 30s 清零重连预算
    if (prev_connected_at_ms > 0 && (nowEpochMs() - prev_connected_at_ms) >= kReconnectMaxDelayMs) rt->snap.attempt = 0;
    ++rt->snap.attempt;
    prev_ticket = std::exchange(rt->reconnect_ticket, 0);
    rt->snap.last_error = last_error;
    if (rt->snap.attempt > kReconnectMaxAttempts) {
      exhausted = true;
      rt->snap.state = McpServerState::Failed;
      rt->snap.failure_reason = "gave-up";
      rt->snap.next_retry_at_ms = 0;
      rt->snap.tool_count = 0;
      rt->prompts.clear();
      rt->formatted_instructions.clear();
    } else {
      delay_ms = std::min<int64_t>(kReconnectMaxDelayMs, kReconnectInitialDelayMs << std::min(rt->snap.attempt - 1, 10));
      rt->snap.state = McpServerState::Reconnecting;
      rt->snap.next_retry_at_ms = nowEpochMs() + delay_ms;
    }
  }
  reconnect_watchdog_.disarm(prev_ticket);

  if (exhausted) {
    if (rt->loader) rt->loader->retireAll();
    DSH_LOG_WARN("mcp-manager", rt->name + ": reconnect budget exhausted (" + last_error + ")");
  } else {
    auto weak_self = weak_from_this();
    std::weak_ptr<ServerRuntime> weak_rt = rt;
    const uint64_t ticket = reconnect_watchdog_.arm(
        std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms),
        [weak_self, weak_rt]() {
          if (auto s = weak_self.lock()) if (auto r = weak_rt.lock(); r && !r->isRetired()) s->launchConnect(r);
        });
    std::scoped_lock lk(rt->state_mu);
    if (rt->isRetired()) reconnect_watchdog_.disarm(ticket);
    else rt->reconnect_ticket = ticket;
  }
  pushAccountProjection(rt);
  notifyUiAndSettled();
}

void McpManagerService::handleTransportClosed(const std::shared_ptr<ServerRuntime>& rt,
                                              const std::shared_ptr<proto::McpClient>& closed_client,
                                              std::string_view reason) {
  if (!rt || rt->isRetired()) return;
  int64_t connected_at = 0;
  std::shared_ptr<proto::McpClient> stale;
  {
    std::scoped_lock lk(rt->state_mu);
    if (rt->isRetired() || rt->client != closed_client) return;
    connected_at = rt->snap.connected_at_ms;
    stale = std::move(rt->client);
  }
  if (stale) postIoTask([stale]() { stale->close(true, {}); });
  scheduleReconnect(rt, reason.empty() ? "connection closed" : std::string(reason), connected_at);
}

void McpManagerService::handleToolsListChanged(const std::shared_ptr<ServerRuntime>& rt,
                                               const std::shared_ptr<proto::McpClient>& target_client) {
  if (!rt || rt->isRetired()) return;
  auto weak_self = weak_from_this();
  postIoTask([weak_self, rt, target_client]() {
    auto self = weak_self.lock();
    if (!self || rt->isRetired()) return;
    { std::scoped_lock lk(rt->state_mu); if (rt->client != target_client) return; }
    auto listed = target_client->listTools(rt->stop_src->get_token());
    if (!listed || rt->isRetired()) return;
    const size_t count = rt->loader ? rt->loader->publishGeneration(target_client, listed.value()) : 0;
    { std::scoped_lock lk(rt->state_mu); if (rt->client == target_client && !rt->isRetired()) rt->snap.tool_count = count; }
    self->notifyUiAndSettled();
  });
}

Result<std::string> McpManagerService::startAuthorization(std::string_view server_name) {
  auto rt = findRuntime(server_name);
  if (!rt) return Error::make(ErrorDomain::Mcp, "MCP_NOT_FOUND", "Unknown MCP server: " + std::string(server_name));
  if (!isOAuthEnabled(rt->cfg)) return Error::make(ErrorDomain::Format, "MCP_OAUTH_NOT_CONFIGURED", "OAuth not configured: " + rt->name);

  const std::string op_id = crypto::randomUuidV4();
  const std::string oauth_cred_key = rt->oauth_cred_key;
  const uint64_t start_epoch = signOutEpoch(oauth_cred_key);
  auto oauth_stop = std::make_shared<std::stop_source>();
  std::string www_hint;
  {
    std::scoped_lock lk(rt->state_mu);
    if (rt->isRetired()) return Error::make(ErrorDomain::Cancelled, "MCP_RETIRED", "Server retired");
    if (isRunningMcpOAuthPhase(rt->snap.oauth_phase)) return rt->active_oauth_op_id;
    rt->active_oauth_op_id = op_id;
    rt->active_oauth_stop = oauth_stop;
    rt->latest_op_result.reset();
    rt->snap.oauth_phase = proto::McpOAuthPhase::Starting;
    rt->snap.oauth_url.clear();
    rt->snap.oauth_error.clear();
    www_hint = rt->last_www_authenticate;
  }
  pushAccountProjection(rt);
  notifyUiAndSettled();

  auto weak_self = weak_from_this();
  postIoTask([weak_self, rt, op_id, oauth_stop, www_hint, oauth_cred_key, start_epoch]() {
    auto self = weak_self.lock();
    if (!self) return;
    LinkedStop linked(self->io_stop_, rt->stop_src->get_token(), oauth_stop->get_token());
    proto::McpOAuthSession session(
        rt->cfg, self->http_, self->creds_,
        [weak_self, rt, op_id](proto::McpOAuthPhase phase, const std::string& url, const std::string& err) {
          auto s = weak_self.lock();
          if (!s || rt->isRetired()) return;
          {
            std::scoped_lock lk(rt->state_mu);
            if (rt->isRetired() || rt->active_oauth_op_id != op_id) return;
            rt->snap.oauth_phase = phase;
            if (!url.empty()) rt->snap.oauth_url = url;
            rt->snap.oauth_error = err;
          }
          s->pushAccountProjection(rt);
          s->notifyUiAndSettled();
        });

    // Committing 前置守卫：若运行态已退休或同凭据键发生过登出，放弃落盘避免复活已删 Grant
    auto can_commit = [weak_self, rt, oauth_cred_key, start_epoch]() -> bool {
      auto s = weak_self.lock();
      return s && !rt->isRetired() && s->signOutEpoch(oauth_cred_key) == start_epoch;
    };
    const auto res = session.run(linked.token(), www_hint, 300'000, std::move(can_commit));
    std::string cred_key;
    {
      std::scoped_lock lk(rt->state_mu);
      if (rt->isRetired()) return;
      if (rt->active_oauth_op_id == op_id) {
        rt->snap.oauth_phase = res.final_phase;
        rt->snap.oauth_url.clear();
        rt->snap.oauth_error = res.error;
        rt->active_oauth_stop.reset();
        rt->active_oauth_op_id.clear();
        const auto out = res.succeeded() ? ConnectorOperationOutcome::Succeeded
                                         : (res.cancelled() ? ConnectorOperationOutcome::Cancelled : ConnectorOperationOutcome::Failed);
        rt->latest_op_result = {op_id, "connect", out, std::nullopt};
        cred_key = rt->oauth_cred_key;
      }
    }
    self->pushAccountProjection(rt);
    self->notifyUiAndSettled();
    if (res.succeeded() && !cred_key.empty() && !rt->isRetired() &&
        self->signOutEpoch(cred_key) == start_epoch) {
      self->notifyCredentialRecordUpdated(cred_key);
    }
  });
  return op_id;
}

Result<void> McpManagerService::cancelAuthorization(std::string_view server_name, std::string_view op_id) {
  auto rt = findRuntime(server_name);
  if (!rt) return Result<void>::success();
  std::shared_ptr<std::stop_source> stop_src;
  { std::scoped_lock lk(rt->state_mu); if (op_id.empty() || rt->active_oauth_op_id == op_id) stop_src = rt->active_oauth_stop; }
  if (stop_src) stop_src->request_stop();
  return Result<void>::success();
}

Result<void> McpManagerService::signOut(std::string_view server_name) {
  auto old_rt = findRuntime(server_name);
  if (!old_rt) return Error::make(ErrorDomain::Mcp, "MCP_NOT_FOUND", "Unknown MCP server: " + std::string(server_name));
  if (!isOAuthEnabled(old_rt->cfg)) return Error::make(ErrorDomain::Format, "MCP_OAUTH_NOT_CONFIGURED", "OAuth not configured: " + old_rt->name);

  // 先递增该凭据键的登出纪元以拦截进入 Committing 的在途授权，再取消在途 OAuth/探活并删 Grant；
  // 仅在 clearGrantOnly 确认成功后才由 replaceRuntime 停旧连，防止删库失败污染健康运行态
  if (!old_rt->oauth_cred_key.empty()) {
    std::scoped_lock lk(mu_);
    ++sign_out_epochs_[old_rt->oauth_cred_key];
  }
  std::shared_ptr<std::stop_source> oauth_stop;
  std::vector<std::shared_ptr<std::stop_source>> probes;
  {
    std::scoped_lock lk(old_rt->state_mu);
    oauth_stop = old_rt->active_oauth_stop;
    probes = old_rt->active_probes;
  }
  if (oauth_stop) oauth_stop->request_stop();
  for (auto& p : probes) {
    if (p) p->request_stop();
  }

  if (auto r = proto::McpOAuthClient::clearGrantOnly(creds_, old_rt->oauth_cred_key); !r) return r;
  replaceRuntime(old_rt, /*start_connect=*/false, proto::McpAuthorizationReason::Missing);
  return Result<void>::success();
}

Result<void> McpManagerService::restartServer(std::string_view server_name) {
  auto rt = findRuntime(server_name);
  if (!rt) return Error::make(ErrorDomain::Mcp, "MCP_NOT_FOUND", "Unknown MCP server: " + std::string(server_name));
  {
    std::scoped_lock lk(rt->state_mu);
    if (rt->snap.cleanup_unconfirmed || rt->snap.failure_reason == "cleanup" || rt->snap.failure_reason == "unclosed-generation") {
      return Error::make(ErrorDomain::Internal, "MCP_CLEANUP_UNCONFIRMED", "Cleanup incomplete; restart host required");
    }
  }
  replaceRuntime(rt, /*start_connect=*/true);
  return Result<void>::success();
}

proto::McpProbeResult McpManagerService::probeServer(const compat::McpServerConfig& cfg, std::stop_token stop) {
  auto linked_rt = findRuntime(cfg.name);
  auto probe_stop = std::make_shared<std::stop_source>();
  if (linked_rt) { std::scoped_lock lk(linked_rt->state_mu); if (!linked_rt->isRetired()) linked_rt->active_probes.push_back(probe_stop); }
  LinkedStop linked(stop, io_stop_, probe_stop->get_token());
  auto res = proto::probeMcpServer(cfg, http_, creds_, linked.token());
  if (linked_rt) {
    std::scoped_lock lk(linked_rt->state_mu);
    auto& v = linked_rt->active_probes;
    v.erase(std::remove(v.begin(), v.end(), probe_stop), v.end());
  }
  return res;
}

Result<proto::McpProbeResult> McpManagerService::probeServerByName(std::string_view server_name, std::stop_token stop) {
  auto rt = findRuntime(server_name);
  return rt ? Result<proto::McpProbeResult>(probeServer(rt->cfg, stop))
            : Error::make(ErrorDomain::Mcp, "MCP_NOT_FOUND", "Unknown MCP server: " + std::string(server_name));
}

void McpManagerService::restartMatchingRuntimes(const std::function<bool(const ServerRuntime&)>& pred) {
  for (const auto& rt : allRuntimesSnapshot()) {
    if (!rt->cfg.disabled && !rt->isRetired() && pred(*rt)) replaceRuntime(rt, /*start_connect=*/true);
  }
}

void McpManagerService::notifyCredentialRefUpdated(std::string_view ref) {
  if (!ref.empty()) restartMatchingRuntimes([ref](const ServerRuntime& rt) {
    return std::find(rt.referenced_creds.begin(), rt.referenced_creds.end(), ref) != rt.referenced_creds.end();
  });
}

void McpManagerService::notifyCredentialRecordUpdated(std::string_view key) {
  if (!key.empty()) restartMatchingRuntimes([key](const ServerRuntime& rt) { return !rt.oauth_cred_key.empty() && rt.oauth_cred_key == key; });
}

std::vector<std::string> McpManagerService::whenSettled(std::stop_token stop, int64_t timeout_ms) {
  auto collectPending = [this]() {
    std::vector<std::string> pending;
    for (const auto& rt : allRuntimesSnapshot()) {
      if (!rt->cfg.disabled && !rt->isRetired() && !rt->isSettled()) pending.push_back(rt->name);
    }
    std::sort(pending.begin(), pending.end());
    return pending;
  };
  auto pending = collectPending();
  if (pending.empty() || timeout_ms <= 0) return pending;

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  auto wake = [this]() { bumpSettledEpochAndNotify(); };
  std::stop_callback cb1(stop, wake);
  std::stop_callback cb2(io_stop_, wake);

  while (!stop.stop_requested() && !io_stop_.stop_requested()) {
    // 先记录代次再采集未收敛列表，随后以代次推进为谓词进入等待，彻底消除 Lost-Wakeup
    uint64_t seen = 0;
    {
      std::scoped_lock lk(settled_mu_);
      seen = settled_epoch_;
    }
    pending = collectPending();
    if (pending.empty()) return pending;

    std::unique_lock lk(settled_mu_);
    const bool woken = settled_cv_.wait_until(lk, deadline, [&]() {
      return settled_epoch_ != seen || stop.stop_requested() || io_stop_.stop_requested();
    });
    if (!woken) {
      lk.unlock();
      return collectPending();
    }
  }
  return collectPending();
}

std::vector<McpServerRuntimeSnapshot> McpManagerService::listSnapshots() const {
  std::vector<McpServerRuntimeSnapshot> out;
  for (const auto& rt : allRuntimesSnapshot()) { std::scoped_lock lk(rt->state_mu); out.push_back(rt->snap); }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
  return out;
}

std::optional<McpServerRuntimeSnapshot> McpManagerService::findSnapshot(std::string_view server_name) const {
  auto rt = findRuntime(server_name);
  if (!rt) return std::nullopt;
  std::scoped_lock lk(rt->state_mu);
  return rt->snap;
}

std::vector<std::string> McpManagerService::managedServerNames() const {
  std::scoped_lock lk(mu_);
  std::vector<std::string> out;
  for (const auto& [name, _] : managed_configs_) out.push_back(name);
  std::sort(out.begin(), out.end());
  return out;
}

bool McpManagerService::isOAuthKeyOwnedByManaged(std::string_view cred_key) const {
  if (cred_key.empty()) return false;
  std::scoped_lock lk(mu_);
  for (const auto& [name, cfg] : managed_configs_) {
    if ("mcp-client/" + name == cred_key || (isOAuthEnabled(cfg) && proto::McpOAuthClient::grantKeyFor(cfg) == cred_key)) return true;
  }
  return false;
}

bool McpManagerService::isUserServerRunning(std::string_view server_name) const {
  auto rt = findRuntime(server_name);
  if (!rt || rt->is_managed) return false;
  std::scoped_lock lk(rt->state_mu);
  return !rt->cfg.disabled && rt->snap.state != McpServerState::Disabled && rt->snap.state != McpServerState::Closed;
}

std::vector<McpPromptSlashEntry> McpManagerService::listPromptSlashCommands() const {
  std::vector<McpPromptSlashEntry> out;
  for (const auto& rt : allRuntimesSnapshot()) {
    std::scoped_lock lk(rt->state_mu);
    if (rt->snap.state == McpServerState::Connected) out.insert(out.end(), rt->prompts.begin(), rt->prompts.end());
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.slash_command < b.slash_command; });
  return out;
}

Result<std::string> McpManagerService::invokePromptSlashCommand(
    std::string_view server_name, std::string_view prompt_name, const nlohmann::json& args, std::stop_token stop) {
  std::shared_ptr<proto::McpClient> target;
  if (auto rt = findRuntime(server_name)) {
    std::scoped_lock lk(rt->state_mu);
    if (rt->snap.state == McpServerState::Connected) target = rt->client;
  }
  return target ? target->getPrompt(prompt_name, args, stop)
                : Error::make(ErrorDomain::Mcp, "MCP_SERVER_NOT_FOUND", "MCP server not connected: " + std::string(server_name));
}

std::vector<agent::SessionBootstrapItem> McpManagerService::buildPromptSections() const {
  std::vector<agent::SessionBootstrapItem> items;
  for (const auto& rt : allRuntimesSnapshot()) {
    std::string inst;
    { std::scoped_lock lk(rt->state_mu); if (rt->snap.state == McpServerState::Connected) inst = rt->formatted_instructions; }
    if (!inst.empty()) {
      items.push_back({"mcp-instructions", "mcp:" + rt->name, std::move(inst), {},
                       agent::SessionBootstrapItem::Target::SystemPrompt, agent::SectionOrders::kMcpServers, false});
    }
  }
  std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.name < b.name; });
  return items;
}

void McpManagerService::setUiNotify(std::function<void()> cb) { std::scoped_lock lk(mu_); ui_notify_ = std::move(cb); }

void McpManagerService::syncResourceTools() {
  if (!tools_) return;
  bool need_add = false, need_remove = false;
  {
    std::scoped_lock lk(mu_);
    bool active = false;
    if (!shutting_down_) for (const auto& [_, rt] : runtimes_) if (!rt->cfg.disabled && !rt->isRetired()) { active = true; break; }
    if (active && !resource_tools_registered_) { resource_tools_registered_ = true; need_add = true; }
    else if (!active && resource_tools_registered_) { resource_tools_registered_ = false; need_remove = true; }
  }
  if (need_add) {
    auto weak_self = weak_from_this();
    for (auto& tool : createMcpResourceTools([weak_self]() {
           auto self = weak_self.lock();
           return self ? self->connectedClientsSnapshot() : std::vector<std::shared_ptr<proto::McpClient>>{};
         })) tools_->registerTool(std::move(tool));
  } else if (need_remove) {
    for (const char* name : {"list_mcp_resources", "list_mcp_resource_templates", "read_mcp_resource"}) tools_->unregisterTool(name);
  }
}

void McpManagerService::bumpSettledEpochAndNotify() {
  {
    std::scoped_lock lk(settled_mu_);
    ++settled_epoch_;
  }
  settled_cv_.notify_all();
}

void McpManagerService::notifyUiAndSettled() {
  bumpSettledEpochAndNotify();
  std::function<void()> cb;
  { std::scoped_lock lk(mu_); cb = ui_notify_; }
  if (cb) cb();
}

void McpManagerService::postIoTask(std::function<void()> fn) {
  if (!fn) return;
  if (!io_pool_) { fn(); return; }
  auto token = std::make_shared<ShutdownSync::Token>(shutdown_sync_);
  auto weak_self = weak_from_this();
  io_pool_->post([weak_self, token = std::move(token), task = std::move(fn)]() mutable {
    // self 先于 scoped_token 构造，确保任务结束时先归还计数令牌再释放服务引用（防 UAF 与析构自等）
    auto self = weak_self.lock();
    auto scoped_token = std::move(token);
    if (!self || !self->alive_->load(std::memory_order_acquire)) return;
    task();
  });
}

std::vector<std::shared_ptr<proto::McpClient>> McpManagerService::connectedClientsSnapshot() const {
  std::vector<std::shared_ptr<proto::McpClient>> clients;
  for (const auto& rt : allRuntimesSnapshot()) {
    std::scoped_lock lk(rt->state_mu);
    if (rt->snap.state == McpServerState::Connected && rt->client) clients.push_back(rt->client);
  }
  return clients;
}

void McpManagerService::shutdown(int64_t max_wait_ms) {
  alive_->store(false, std::memory_order_release);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max<int64_t>(200, max_wait_ms));
  reconnect_watchdog_.stop();

  std::vector<std::shared_ptr<ServerRuntime>> doomed_runtimes;
  {
    std::scoped_lock lk(mu_);
    shutting_down_ = true;
    for (auto& [_, rt] : runtimes_) doomed_runtimes.push_back(std::move(rt));
    runtimes_.clear(); managed_configs_.clear(); managed_owners_.clear(); managed_copies_.clear();
  }

  // 停机态直接并发执行收尾（绝不向即将关闭的 io_pool_ 递归投递）
  std::vector<std::shared_ptr<proto::McpClient>> clients_to_close;
  for (auto& rt : doomed_runtimes) retireRuntime(rt, &clients_to_close);
  syncResourceTools();
  bumpSettledEpochAndNotify();

  if (!clients_to_close.empty()) {
    std::vector<std::thread> closers;
    closers.reserve(clients_to_close.size());
    for (auto& cli : clients_to_close) {
      closers.emplace_back([c = std::move(cli), tok = io_stop_]() noexcept {
        try {
          c->close(false, tok);
        } catch (...) {
        }
      });
    }
    for (auto& t : closers) {
      if (t.joinable()) t.join();
    }
  }
  std::unique_lock lk(shutdown_sync_->mu);
  shutdown_sync_->cv.wait_until(lk, deadline, [this]() { return shutdown_sync_->in_flight == 0; });
}

}  // namespace dsh::plugin
