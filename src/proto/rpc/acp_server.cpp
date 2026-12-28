#include "proto/rpc/acp_server.h"

#include "agent/token_meter.h"
#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "proto/rpc/acp_codec.h"

#include <algorithm>

namespace dsh::proto::rpc {

namespace {

bool isAbsoluteHostPath(std::string_view raw) {
  if (raw.empty()) return false;
  std::filesystem::path p(utf::utf8ToWide(raw));
  return p.is_absolute();
}

std::string canonicalizeDirString(std::string_view raw) {
  std::filesystem::path p(utf::utf8ToWide(raw));
  std::error_code ec;
  auto abs = std::filesystem::absolute(p, ec);
  if (ec) abs = p;
  auto weak = std::filesystem::weakly_canonical(abs, ec);
  return utf::wideToUtf8((ec ? abs : weak).wstring());
}

bool samePhysicalDirectory(std::string_view left, std::string_view right) {
  if (left.empty() || right.empty()) return false;
  const std::filesystem::path lp(utf::utf8ToWide(left));
  const std::filesystem::path rp(utf::utf8ToWide(right));
  std::error_code ec1;
  std::error_code ec2;
  if (std::filesystem::exists(lp, ec1) && std::filesystem::exists(rp, ec2) && !ec1 && !ec2) {
    std::error_code eq_ec;
    if (std::filesystem::equivalent(lp, rp, eq_ec) && !eq_ec) {
      return true;
    }
  }
  return canonicalizeDirString(left) == canonicalizeDirString(right);
}

}  // namespace

// 按会话严格隔离的 ACP MCP 工具多路复用路由器：
// 同一工具名可被多个并发 ACP 会话各自挂载，且对无关会话与子代理完全不可见
class AcpServer::SessionMcpToolMultiplexer final : public agent::ITool {
public:
  struct Binding {
    std::shared_ptr<McpClient> client;
    McpToolDef def;
  };

  SessionMcpToolMultiplexer(std::string qualified_name,
                            std::weak_ptr<agent::SessionManager> session_mgr,
                            const Binding& initial)
      : qualified_name_(std::move(qualified_name)),
        session_mgr_(std::move(session_mgr)),
        fallback_server_(initial.client->serverName()),
        fallback_def_(initial.def) {}

  void bindSession(const std::string& session_id, std::shared_ptr<McpClient> client, McpToolDef def) {
    std::scoped_lock lk(mu_);
    bindings_[session_id] = Binding{std::move(client), std::move(def)};
  }

  bool unbindSession(const std::string& session_id) {
    std::scoped_lock lk(mu_);
    bindings_.erase(session_id);
    return bindings_.empty();
  }

  llm::ToolSchema schema() const override {
    std::scoped_lock lk(mu_);
    if (!bindings_.empty()) {
      const auto& b = bindings_.begin()->second;
      return {
          qualified_name_,
          "[MCP:" + b.client->serverName() + "] " + b.def.description,
          b.def.input_schema,
      };
    }
    return {
        qualified_name_,
        "[MCP:" + fallback_server_ + "] " + fallback_def_.description,
        fallback_def_.input_schema,
    };
  }

  bool isMutating() const noexcept override {
    std::scoped_lock lk(mu_);
    for (const auto& [_, b] : bindings_) {
      if (!b.def.read_only_hint) return true;
    }
    return !fallback_def_.read_only_hint;
  }

  bool isEnabled(const agent::ToolActivationContext& ctx) const noexcept override {
    if (ctx.session_id.empty()) return false;
    std::string root_id = ctx.session_id;
    if (auto sm = session_mgr_.lock()) {
      root_id = sm->resolveRootSessionId(ctx.session_id);
    }
    std::scoped_lock lk(mu_);
    return bindings_.contains(ctx.session_id) || bindings_.contains(root_id);
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    std::string root_id = ctx.session_id;
    if (auto sm = session_mgr_.lock()) {
      root_id = sm->resolveRootSessionId(ctx.session_id);
    }
    Binding chosen;
    {
      std::scoped_lock lk(mu_);
      auto it = bindings_.find(ctx.session_id);
      if (it == bindings_.end()) it = bindings_.find(root_id);
      if (it == bindings_.end()) {
        return {"MCP tool '" + qualified_name_ + "' is not mounted in this ACP session", true};
      }
      chosen = it->second;
    }
    auto res = chosen.client->callTool(chosen.def.name, args, ctx.stop);
    if (!res) {
      return {"MCP error [" + res.error().code + "]: " + res.error().message, true};
    }
    return {std::move(res.value()), false};
  }

private:
  std::string qualified_name_;
  std::weak_ptr<agent::SessionManager> session_mgr_;
  std::string fallback_server_;
  McpToolDef fallback_def_;
  mutable std::mutex mu_;
  std::unordered_map<std::string, Binding> bindings_;
};

AcpServer::AcpServer(AcpServerDeps deps, JsonRpcPeer& peer)
    : deps_(std::move(deps)), peer_(peer) {
  if (deps_.bus) {
    auto guard = bus_guard_;
    bus_subs_.push_back(deps_.bus->subscribe<agent::SessionEventNotice>(
        [this, guard](const agent::SessionEventNotice& notice) {
          std::scoped_lock blk(guard->mu);
          if (!guard->alive) return;
          std::shared_ptr<AcpSessionRecord> rec;
          {
            std::scoped_lock lk(mu_);
            if (closed_) return;
            auto it = sessions_.find(notice.session.session_id);
            if (it == sessions_.end()) return;
            rec = it->second;
          }
          if (notice.event.type == "turn/end" && notice.event.data.contains("reason")) {
            std::scoped_lock lk(rec->prompt_mu_);
            rec->last_turn_end_reason = notice.event.data["reason"];
          }

          std::optional<int> ctx_win;
          std::optional<int64_t> used_tokens;
          if (notice.event.type == "assistant/message" && deps_.providers) {
            llm::ModelSelection sel;
            {
              std::scoped_lock lk(mu_);
              sel = rec->selection;
            }
            if (auto mdef = deps_.providers->findModelDefinition(sel.provider, sel.model)) {
              ctx_win = static_cast<int>(mdef->context_window);
              // 直接在共享锁内对内存活跃事件计量 Token，避免每次助手回复触发全量磁盘回读
              used_tokens = rec->loop->withEventsRead([](const std::vector<compat::SessionEvent>& evs) {
                return agent::measureConversationTokens(evs).total_tokens;
              });
            }
          }

          auto updates = buildAcpSessionUpdates(
              notice.event, deps_.attachment_store.get(), ctx_win, used_tokens);
          for (auto& upd : updates) {
            (void)peer_.notifyClient("session/update", {
                {"sessionId", rec->session_id},
                {"update", std::move(upd)},
            });
          }
        }));
  }
}

AcpServer::~AcpServer() {
  shutdown();
}

nlohmann::json AcpServer::handleRequest(std::string_view method,
                                        const nlohmann::json& params,
                                        std::stop_token stop) {
  if (method == "initialize") return handleInitialize(params);
  if (method == "authenticate") return handleAuthenticate(params);
  if (method == "session/new") return handleSessionNew(params);
  if (method == "session/resume") return handleSessionResume(params);
  if (method == "session/list") return handleSessionList(params);
  if (method == "session/set_config_option") return handleSessionSetConfigOption(params);
  if (method == "session/close") return handleSessionClose(params);
  if (method == "session/prompt") return handleSessionPrompt(params, stop);
  if (method == "shutdown") {
    shutdown();
    peer_.requestStopAfterReply();
    return nlohmann::json::object();
  }
  throw JsonRpcErrorException::methodNotFound("unknown ACP method: " + std::string(method));
}

void AcpServer::handleNotification(std::string_view method, const nlohmann::json& params) {
  if (method == "session/cancel") {
    handleSessionCancel(params);
  }
}

nlohmann::json AcpServer::handleInitialize(const nlohmann::json& /*params*/) {
  bool img_supported = false;
  if (deps_.providers) {
    llm::ModelSelection init_sel;
    init_sel.provider = deps_.default_provider;
    init_sel.model = deps_.default_model;
    img_supported = agent::modelSupportsImages(deps_.providers, init_sel);
  }
  {
    std::scoped_lock lk(mu_);
    image_prompt_enabled_ = img_supported;
  }
  return {
      {"protocolVersion", kAcpProtocolVersion},
      {"agentInfo", {{"name", "deepseek-harness-acp"}, {"version", DSH_APP_VERSION}}},
      {"agentCapabilities", {
          {"mcpCapabilities", {{"http", true}}},
          {"promptCapabilities", {{"image", img_supported}, {"audio", false}, {"embeddedContext", false}}},
          {"sessionCapabilities", {
              {"close", nlohmann::json::object()},
              {"list", nlohmann::json::object()},
              {"resume", nlohmann::json::object()},
          }},
      }},
      {"authMethods", nlohmann::json::array()},
  };
}

nlohmann::json AcpServer::handleAuthenticate(const nlohmann::json& /*params*/) {
  return nlohmann::json::object();
}

void AcpServer::validateWorkspaceParams(const nlohmann::json& params) const {
  if (!params.is_object() || !params.contains("cwd") || !params["cwd"].is_string()) {
    throw JsonRpcErrorException::invalidParams("cwd string is required");
  }
  const std::string cwd = params["cwd"].get<std::string>();
  if (!isAbsoluteHostPath(cwd)) {
    throw JsonRpcErrorException::invalidParams("cwd must be an absolute path: " + cwd);
  }
  if (params.contains("additionalDirectories") && !params["additionalDirectories"].is_null()) {
    if (!params["additionalDirectories"].is_array() || !params["additionalDirectories"].empty()) {
      throw JsonRpcErrorException::invalidParams("additionalDirectories is not supported");
    }
  }
}

void AcpServer::mountSessionMcpServers(const std::shared_ptr<AcpSessionRecord>& rec,
                                       const nlohmann::json& mcp_servers) {
  if (!mcp_servers.is_array() || mcp_servers.empty() || !deps_.tools) return;

  for (const auto& entry : mcp_servers) {
    if (!entry.is_object() || !entry.contains("name") || !entry["name"].is_string()) {
      throw JsonRpcErrorException::invalidParams("each mcpServer requires a string name");
    }
    compat::McpServerConfig scfg;
    scfg.name = entry["name"].get<std::string>();
    std::string transport;
    if (entry.contains("type")) {
      if (!entry["type"].is_string()) {
        throw JsonRpcErrorException::invalidParams("mcpServer type must be a string");
      }
      transport = entry["type"].get<std::string>();
    } else {
      transport = entry.contains("url") ? "http" : "stdio";
    }
    if (transport == "sse") {
      throw JsonRpcErrorException::invalidParams("ACP MCP transport 'sse' is not supported");
    }
    if (transport == "http") {
      if (!entry.contains("url") || !entry["url"].is_string()) {
        throw JsonRpcErrorException::invalidParams("HTTP mcpServer requires a url string");
      }
      scfg.transport = "http";
      scfg.url = entry["url"].get<std::string>();
      if (entry.contains("headers") && entry["headers"].is_array()) {
        for (const auto& hv : entry["headers"]) {
          if (hv.is_object() && hv.contains("name") && hv.contains("value") &&
              hv["name"].is_string() && hv["value"].is_string()) {
            scfg.headers.emplace_back(hv["name"].get<std::string>(), hv["value"].get<std::string>());
          }
        }
      }
    } else if (transport == "stdio") {
      if (!entry.contains("command") || !entry["command"].is_string()) {
        throw JsonRpcErrorException::invalidParams("stdio mcpServer requires a command string");
      }
      scfg.transport = "stdio";
      scfg.command = entry["command"].get<std::string>();
      if (entry.contains("args") && entry["args"].is_array()) {
        for (const auto& a : entry["args"]) {
          if (a.is_string()) scfg.args.push_back(a.get<std::string>());
        }
      }
      if (entry.contains("env") && entry["env"].is_array()) {
        for (const auto& ev : entry["env"]) {
          if (ev.is_object() && ev.contains("name") && ev.contains("value") &&
              ev["name"].is_string() && ev["value"].is_string()) {
            scfg.env.emplace_back(ev["name"].get<std::string>(), ev["value"].get<std::string>());
          }
        }
      }
    } else {
      throw JsonRpcErrorException::invalidParams("unsupported ACP MCP transport: " + transport);
    }

    auto client = std::make_shared<McpClient>(std::move(scfg), deps_.http);
    auto init_res = client->initialize(lifetime_stop_.get_token());
    if (!init_res) {
      throw JsonRpcErrorException::invalidParams("MCP server initialize failed: " + init_res.error().message);
    }
    auto listed = client->listTools(lifetime_stop_.get_token());
    if (!listed) {
      throw JsonRpcErrorException::invalidParams("MCP server tools/list failed: " + listed.error().message);
    }
    for (auto& desc : listed.value()) {
      const std::string qname = McpClient::formatQualifiedToolName(client->serverName(), desc.name);
      {
        // 在 mu_ 临界区内原子完成 router 绑定与 ToolRegistry 注册，杜绝跨会话并发 close/new 丢失工具
        std::scoped_lock lk(mu_);
        std::shared_ptr<SessionMcpToolMultiplexer> router;
        bool need_register = false;
        auto it = mcp_routers_.find(qname);
        if (it == mcp_routers_.end()) {
          router = std::make_shared<SessionMcpToolMultiplexer>(
              qname, deps_.session_mgr, SessionMcpToolMultiplexer::Binding{client, desc});
          mcp_routers_[qname] = router;
          need_register = true;
        } else {
          router = it->second;
        }
        router->bindSession(rec->session_id, client, std::move(desc));
        if (need_register) {
          deps_.tools->registerTool(router);
        }
      }
      rec->registered_mcp_tool_names.push_back(qname);
    }
    rec->mcp_clients.push_back(std::move(client));
  }
}

void AcpServer::bindAcpApprovalCallback(const std::shared_ptr<AcpSessionRecord>& rec) {
  const std::string sid = rec->session_id;
  rec->loop->setApprovalCallback(
      [this, sid](const agent::ToolPreExecuteContext& pre, std::string& deny_reason) -> bool {
        if (!pre.is_mutating && pre.decision != agent::ApprovalDecision::AskUser) {
          return true;
        }
        if (pre.call_id.empty()) {
          return true;
        }
        nlohmann::json perm_req = {
            {"sessionId", sid},
            {"toolCall", {{"toolCallId", pre.call_id}}},
            {"options", nlohmann::json::array({
                {{"optionId", "allow-once"}, {"name", "Allow once"}, {"kind", "allow_once"}},
                {{"optionId", "reject-once"}, {"name", "Reject"}, {"kind", "reject_once"}},
            })},
        };
        auto res = peer_.callClient("session/request_permission", std::move(perm_req),
                                    lifetime_stop_.get_token());
        if (!res || !res->is_object() || !res->contains("outcome") || !(*res)["outcome"].is_object()) {
          deny_reason = "Permission request cancelled or malformed";
          return false;
        }
        const auto& outcome = (*res)["outcome"];
        const std::string outcome_kind =
            (outcome.contains("outcome") && outcome["outcome"].is_string())
                ? outcome["outcome"].get<std::string>()
                : std::string{};
        if (outcome_kind == "cancelled") {
          deny_reason = "Permission request cancelled";
          return false;
        }
        const std::string option_id =
            (outcome.contains("optionId") && outcome["optionId"].is_string())
                ? outcome["optionId"].get<std::string>()
                : std::string{};
        if (option_id == "allow-once") {
          return true;
        }
        deny_reason = "Permission rejected by ACP client";
        return false;
      });
}

nlohmann::json AcpServer::handleSessionNew(const nlohmann::json& params) {
  {
    std::scoped_lock lk(mu_);
    if (closed_) throw JsonRpcErrorException::internalError("the ACP bridge has been disposed");
  }
  validateWorkspaceParams(params);
  const std::string resolved_cwd = canonicalizeDirString(params["cwd"].get<std::string>());
  const std::string sid = crypto::randomUuidV4();

  compat::SessionHeader hdr;
  hdr.id = sid;
  hdr.created_at_ms = nowEpochMs();
  hdr.cwd = resolved_cwd;

  agent::AgentOptions opts;
  opts.workspace_registry = deps_.session_mgr->defaultAgentOptions().workspace_registry;
  opts.selection.provider = deps_.default_provider;
  opts.selection.model = deps_.default_model;
  opts.selection.reasoning_effort = deps_.default_reasoning_effort;
  if (deps_.providers) {
    if (auto mdef = deps_.providers->findModelDefinition(opts.selection.provider, opts.selection.model)) {
      opts.selection.max_tokens = mdef->max_tokens;
    }
  }
  if (deps_.auto_compact_tokens > 0) {
    opts.context_gov.auto_compact_trigger_tokens = deps_.auto_compact_tokens;
  }
  agent::applyCompactionBasicConfig(opts.context_gov, deps_.compaction_basic, deps_.compaction_basic_valid,
                                    deps_.compaction_basic_error);
  opts.workspace_root = resolved_cwd;
  opts.disable_progress_updates = deps_.disable_progress_updates;

  auto created = deps_.session_mgr->createAndAttach(hdr, opts);
  if (!created) {
    throw JsonRpcErrorException::internalError(created.error().message);
  }
  deps_.session_mgr->pinSession(sid);

  auto rec = std::make_shared<AcpSessionRecord>();
  rec->session_id = sid;
  rec->cwd = resolved_cwd;
  rec->loop = created.value();
  rec->selection = opts.selection;

  try {
    if (params.contains("mcpServers") && !params["mcpServers"].is_null()) {
      mountSessionMcpServers(rec, params["mcpServers"]);
    }
    bindAcpApprovalCallback(rec);
  } catch (...) {
    teardownSessionRecord(rec, "session/new failed");
    throw;
  }

  bool closed_during_new = false;
  {
    std::scoped_lock lk(mu_);
    if (closed_) {
      closed_during_new = true;
    } else {
      sessions_[sid] = rec;
    }
  }
  if (closed_during_new) {
    // 必须在释放 mu_ 后再调用 teardownSessionRecord，避免其内部再次加锁 mu_ 导致自死锁
    teardownSessionRecord(rec, "ACP bridge closed during session/new");
    throw JsonRpcErrorException::internalError("connection closed during session/new");
  }

  nlohmann::json cfg_opts = deps_.providers
                                ? buildAcpConfigOptions(*deps_.providers, rec->selection)
                                : nlohmann::json::array();
  return {
      {"sessionId", sid},
      {"configOptions", std::move(cfg_opts)},
  };
}

nlohmann::json AcpServer::handleSessionResume(const nlohmann::json& params) {
  validateWorkspaceParams(params);
  if (!params.contains("sessionId") || !params["sessionId"].is_string() ||
      params["sessionId"].get<std::string>().empty()) {
    throw JsonRpcErrorException::invalidParams("session/resume requires a non-empty sessionId");
  }
  const std::string sid = params["sessionId"].get<std::string>();
  const std::string req_cwd = params["cwd"].get<std::string>();

  {
    std::scoped_lock lk(mu_);
    if (closed_) throw JsonRpcErrorException::internalError("the ACP bridge has been disposed");
    if (sessions_.contains(sid) || activating_.contains(sid) ||
        (deps_.session_mgr && deps_.session_mgr->findLiveSession(sid) != nullptr)) {
      throw JsonRpcErrorException::invalidParams("session is already active: " + sid);
    }
    activating_.insert(sid);
  }

  struct ActivatingGuard {
    AcpServer& self;
    std::string id;
    ~ActivatingGuard() {
      std::scoped_lock lk(self.mu_);
      self.activating_.erase(id);
    }
  } guard{*this, sid};

  (void)deps_.session_mgr->refreshSummaries();
  auto hdr = deps_.session_mgr->findKnownHeader(sid);
  auto log_path = deps_.session_mgr->findKnownLogPath(sid);
  if (!hdr.has_value() || !log_path.has_value() ||
      (hdr->origin.has_value() && *hdr->origin == "subagent")) {
    throw JsonRpcErrorException::invalidParams("session is not resumable: " + sid);
  }
  if (!hdr->cwd.has_value() || !samePhysicalDirectory(*hdr->cwd, req_cwd)) {
    throw JsonRpcErrorException::invalidParams("session cwd does not match: " + req_cwd);
  }

  agent::AgentOptions opts;
  opts.workspace_registry = deps_.session_mgr->defaultAgentOptions().workspace_registry;
  opts.selection.provider = deps_.default_provider;
  opts.selection.model = deps_.default_model;
  opts.selection.reasoning_effort = deps_.default_reasoning_effort;
  if (deps_.auto_compact_tokens > 0) {
    opts.context_gov.auto_compact_trigger_tokens = deps_.auto_compact_tokens;
  }
  agent::applyCompactionBasicConfig(opts.context_gov, deps_.compaction_basic, deps_.compaction_basic_valid,
                                    deps_.compaction_basic_error);
  opts.workspace_root = *hdr->cwd;
  opts.disable_progress_updates = deps_.disable_progress_updates;

  auto attached = deps_.session_mgr->attachForWrite(*log_path, opts);
  if (!attached) {
    throw JsonRpcErrorException::internalError(attached.error().message);
  }
  deps_.session_mgr->pinSession(sid);

  auto rec = std::make_shared<AcpSessionRecord>();
  rec->session_id = sid;
  rec->cwd = *hdr->cwd;
  rec->loop = attached.value();
  rec->selection = rec->loop->options().selection;

  try {
    if (params.contains("mcpServers") && !params["mcpServers"].is_null()) {
      mountSessionMcpServers(rec, params["mcpServers"]);
    }
    bindAcpApprovalCallback(rec);
  } catch (...) {
    teardownSessionRecord(rec, "session/resume failed");
    throw;
  }

  bool closed_during_resume = false;
  {
    std::scoped_lock lk(mu_);
    if (closed_) {
      closed_during_resume = true;
    } else {
      sessions_[sid] = rec;
    }
  }
  if (closed_during_resume) {
    teardownSessionRecord(rec, "ACP bridge closed during session/resume");
    throw JsonRpcErrorException::internalError("connection closed during session/resume");
  }

  nlohmann::json cfg_opts = deps_.providers
                                ? buildAcpConfigOptions(*deps_.providers, rec->selection)
                                : nlohmann::json::array();
  return {{"configOptions", std::move(cfg_opts)}};
}

nlohmann::json AcpServer::handleSessionList(const nlohmann::json& params) {
  {
    std::scoped_lock lk(mu_);
    if (closed_) throw JsonRpcErrorException::internalError("the ACP bridge has been disposed");
  }
  std::optional<std::string> filter_cwd;
  if (params.is_object() && params.contains("cwd") && !params["cwd"].is_null()) {
    if (!params["cwd"].is_string() || !isAbsoluteHostPath(params["cwd"].get<std::string>())) {
      throw JsonRpcErrorException::invalidParams("cwd must be an absolute path");
    }
    filter_cwd = params["cwd"].get<std::string>();
  }

  std::optional<std::pair<int64_t, std::string>> cursor;
  if (params.is_object() && params.contains("cursor") && !params["cursor"].is_null()) {
    if (!params["cursor"].is_string()) {
      throw JsonRpcErrorException::invalidParams("session/list cursor is invalid");
    }
    cursor = decodeAcpSessionCursor(params["cursor"].get<std::string>());
    if (!cursor.has_value()) {
      throw JsonRpcErrorException::invalidParams("session/list cursor is invalid");
    }
  }

  auto listed = deps_.session_store->listSessions();
  if (!listed) {
    throw JsonRpcErrorException::internalError(listed.error().message);
  }

  struct Item {
    std::string session_id;
    std::string cwd;
    int64_t created_at = 0;
  };
  std::vector<Item> entries;

  for (const auto& s : listed.value()) {
    if (compat::isHiddenChildOrigin(s.header.origin)) continue;
    if (!s.header.cwd.has_value() || !isAbsoluteHostPath(*s.header.cwd)) continue;
    {
      std::scoped_lock lk(mu_);
      if (sessions_.contains(s.header.id) || activating_.contains(s.header.id)) continue;
    }
    if (deps_.session_mgr && deps_.session_mgr->findLiveSession(s.header.id) != nullptr) continue;
    if (filter_cwd.has_value() && !samePhysicalDirectory(*s.header.cwd, *filter_cwd)) continue;
    entries.push_back(Item{s.header.id, *s.header.cwd, s.header.created_at_ms});
  }

  std::sort(entries.begin(), entries.end(), [](const Item& a, const Item& b) {
    if (a.created_at != b.created_at) return a.created_at > b.created_at;
    return a.session_id < b.session_id;
  });

  std::vector<Item> remaining;
  for (const auto& e : entries) {
    if (!cursor.has_value()) {
      remaining.push_back(e);
      continue;
    }
    if (e.created_at < cursor->first ||
        (e.created_at == cursor->first && e.session_id > cursor->second)) {
      remaining.push_back(e);
    }
  }

  const size_t page_sz = std::max<size_t>(1, deps_.session_list_page_size);
  const size_t take = std::min(page_sz, remaining.size());
  nlohmann::json page_json = nlohmann::json::array();
  for (size_t i = 0; i < take; ++i) {
    page_json.push_back({
        {"sessionId", remaining[i].session_id},
        {"cwd", remaining[i].cwd},
    });
  }

  nlohmann::json out = {{"sessions", std::move(page_json)}};
  if (remaining.size() > take && take > 0) {
    out["nextCursor"] =
        encodeAcpSessionCursor(remaining[take - 1].created_at, remaining[take - 1].session_id);
  }
  return out;
}

nlohmann::json AcpServer::handleSessionSetConfigOption(const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("sessionId") || !params["sessionId"].is_string() ||
      !params.contains("configId") || !params["configId"].is_string() || !params.contains("value")) {
    throw JsonRpcErrorException::invalidParams(
        "session/set_config_option requires sessionId, configId, and value");
  }
  if (!params["value"].is_string()) {
    throw JsonRpcErrorException::invalidParams("config option requires a string select value");
  }

  const std::string sid = params["sessionId"].get<std::string>();
  const std::string cfg_id = params["configId"].get<std::string>();
  const std::string val = params["value"].get<std::string>();

  std::shared_ptr<AcpSessionRecord> rec;
  {
    std::scoped_lock lk(mu_);
    if (closed_) throw JsonRpcErrorException::internalError("the ACP bridge has been disposed");
    auto it = sessions_.find(sid);
    if (it == sessions_.end()) {
      throw JsonRpcErrorException::invalidParams("unknown session: " + sid);
    }
    rec = it->second;
  }

  llm::ModelSelection next_sel;
  {
    std::scoped_lock lk(mu_);
    next_sel = rec->selection;
  }

  if (cfg_id == "model") {
    auto pm = parseAcpModelValue(val);
    if (!pm.has_value() || !deps_.providers || !deps_.providers->find(pm->first)) {
      throw JsonRpcErrorException::invalidParams("unknown model option: " + val);
    }
    next_sel.provider = pm->first;
    next_sel.model = pm->second;
    if (auto mdef = deps_.providers->findModelDefinition(pm->first, pm->second)) {
      next_sel.max_tokens = mdef->max_tokens;
      if (!mdef->has_reasoning_efforts && mdef->reasoning_efforts.empty()) {
        next_sel.reasoning_effort.clear();
      }
    }
  } else if (cfg_id == "reasoning_effort") {
    bool valid_effort = val.empty() || val == "off" || val == "minimal" || val == "low" ||
                        val == "medium" || val == "high" || val == "xhigh" || val == "max";
    if (!valid_effort && deps_.providers) {
      if (auto mdef = deps_.providers->findModelDefinition(next_sel.provider, next_sel.model)) {
        valid_effort = std::any_of(mdef->reasoning_efforts.begin(), mdef->reasoning_efforts.end(),
                                   [&](const auto& kv) { return kv.first == val; });
      }
    }
    if (!valid_effort) {
      throw JsonRpcErrorException::invalidParams("unknown reasoning effort: " + val);
    }
    next_sel.reasoning_effort = val;
  } else {
    throw JsonRpcErrorException::invalidParams("unknown session config option: " + cfg_id);
  }

  rec->loop->setModelSelection(next_sel);
  {
    std::scoped_lock lk(mu_);
    rec->selection = next_sel;
  }
  return {
      {"configOptions", deps_.providers ? buildAcpConfigOptions(*deps_.providers, next_sel)
                                        : nlohmann::json::array()},
  };
}

nlohmann::json AcpServer::handleSessionClose(const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("sessionId") || !params["sessionId"].is_string()) {
    throw JsonRpcErrorException::invalidParams("session/close requires sessionId");
  }
  const std::string sid = params["sessionId"].get<std::string>();
  std::shared_ptr<AcpSessionRecord> rec;
  {
    std::scoped_lock lk(mu_);
    if (closed_) throw JsonRpcErrorException::internalError("the ACP bridge has been disposed");
    auto it = sessions_.find(sid);
    if (it == sessions_.end()) {
      throw JsonRpcErrorException::invalidParams("unknown session: " + sid);
    }
    rec = it->second;
    sessions_.erase(it);
  }
  teardownSessionRecord(rec, "ACP session closed");
  return nlohmann::json::object();
}

nlohmann::json AcpServer::handleSessionPrompt(const nlohmann::json& params, std::stop_token stop) {
  if (!params.is_object() || !params.contains("sessionId") || !params["sessionId"].is_string() ||
      !params.contains("prompt")) {
    throw JsonRpcErrorException::invalidParams("session/prompt requires sessionId and prompt");
  }
  const std::string sid = params["sessionId"].get<std::string>();
  std::shared_ptr<AcpSessionRecord> rec;
  bool img_enabled = false;
  {
    std::scoped_lock lk(mu_);
    if (closed_) throw JsonRpcErrorException::internalError("the ACP bridge has been disposed");
    auto it = sessions_.find(sid);
    if (it == sessions_.end()) {
      throw JsonRpcErrorException::invalidParams("unknown session: " + sid);
    }
    rec = it->second;
    img_enabled = deps_.providers ? agent::modelSupportsImages(deps_.providers, rec->selection)
                                  : image_prompt_enabled_;
  }

  {
    std::scoped_lock lk(rec->prompt_mu_);
    if (rec->prompt_in_flight) {
      throw JsonRpcErrorException::invalidParams("a prompt is already in flight for this session");
    }
    rec->prompt_in_flight = true;
    rec->explicit_cancel_requested.store(false, std::memory_order_release);
    rec->last_turn_end_reason = nullptr;
  }

  struct InflightGuard {
    std::shared_ptr<AcpSessionRecord> r;
    ~InflightGuard() {
      std::scoped_lock lk(r->prompt_mu_);
      r->prompt_in_flight = false;
    }
  } guard{rec};

  std::string prompt_text;
  std::vector<llm::ContentBlock> extra_blocks;
  parseAcpPromptBlocks(
      params["prompt"], img_enabled, deps_.attachment_store.get(), prompt_text, extra_blocks);

  // 上一轮追加失败会关闭写句柄：这里重开同一个会话并沿用原选项，保证本轮重试能落盘
  if (!rec->loop || !rec->loop->writeHandleValid()) {
    if (!rec->loop) throw JsonRpcErrorException::internalError("ACP session has no live runtime");
    const auto old_opts = rec->loop->options();
    const auto old_log = rec->loop->logPath();
    // 先释放旧实例引用，挂载路径才能回收其租约槽位并重新打开写句柄。
    rec->loop.reset();
    auto fresh = deps_.session_mgr->attachForWrite(old_log, old_opts);
    if (!fresh) throw JsonRpcErrorException::internalError(fresh.error().message);
    rec->loop = fresh.value();
    bindAcpApprovalCallback(rec);
  }

  (void)rec->loop->enqueueMessage(
      std::move(prompt_text), agent::InboxTarget::NextTurn, std::move(extra_blocks));

  std::stop_callback on_req_stop(stop, [rec]() {
    rec->explicit_cancel_requested.store(true, std::memory_order_release);
    rec->loop->cancel({agent::AgentCancelCause::Kind::User, "ACP prompt request cancelled"});
  });

  auto run_res = rec->loop->runPendingTurns(lifetime_stop_.get_token());
  const bool explicit_cancel = rec->explicit_cancel_requested.load(std::memory_order_acquire);
  if (!run_res && !explicit_cancel && run_res.error().domain != ErrorDomain::Cancelled) {
    throw JsonRpcErrorException::internalError(run_res.error().message);
  }

  nlohmann::json end_reason;
  {
    std::scoped_lock lk(rec->prompt_mu_);
    end_reason = rec->last_turn_end_reason;
  }
  if (!explicit_cancel && end_reason.is_object() && end_reason.value("kind", "") == "error") {
    std::string err_msg = "Turn ended with error";
    if (end_reason.contains("error") && end_reason["error"].is_object()) {
      err_msg = end_reason["error"].value("message", err_msg);
    }
    throw JsonRpcErrorException::internalError(err_msg);
  }
  return {{"stopReason", acpTurnEndToStopReason(end_reason, explicit_cancel)}};
}

void AcpServer::handleSessionCancel(const nlohmann::json& params) {
  if (!params.is_object() || !params.contains("sessionId") || !params["sessionId"].is_string()) {
    return;
  }
  const std::string sid = params["sessionId"].get<std::string>();
  std::shared_ptr<AcpSessionRecord> rec;
  {
    std::scoped_lock lk(mu_);
    auto it = sessions_.find(sid);
    if (it == sessions_.end()) return;
    rec = it->second;
  }
  rec->explicit_cancel_requested.store(true, std::memory_order_release);
  rec->loop->cancel({agent::AgentCancelCause::Kind::User, "ACP session/cancel"});
}

void AcpServer::teardownSessionRecord(const std::shared_ptr<AcpSessionRecord>& rec,
                                      std::string_view reason) {
  rec->explicit_cancel_requested.store(true, std::memory_order_release);
  rec->loop->setApprovalCallback(nullptr);
  rec->loop->setInteractionGate(nullptr);
  rec->loop->cancel({agent::AgentCancelCause::Kind::Disposed, std::string(reason)});
  if (deps_.tools && !rec->registered_mcp_tool_names.empty()) {
    std::scoped_lock lk(mu_);
    for (const auto& tname : rec->registered_mcp_tool_names) {
      if (auto it = mcp_routers_.find(tname); it != mcp_routers_.end()) {
        if (it->second->unbindSession(rec->session_id)) {
          mcp_routers_.erase(it);
          deps_.tools->unregisterTool(tname);
        }
      }
    }
  }
  for (auto& c : rec->mcp_clients) {
    if (c) c->close();
  }
  rec->mcp_clients.clear();
  if (deps_.session_mgr) {
    deps_.session_mgr->unpinSession(rec->session_id);
  }
}

void AcpServer::shutdown() {
  std::vector<std::shared_ptr<AcpSessionRecord>> drained;
  {
    std::scoped_lock lk(mu_);
    if (closed_) return;
    closed_ = true;
    for (auto& [_, rec] : sessions_) {
      drained.push_back(rec);
    }
    sessions_.clear();
  }
  lifetime_stop_.request_stop();
  if (bus_guard_) {
    std::scoped_lock blk(bus_guard_->mu);
    bus_guard_->alive = false;
  }
  bus_subs_.clear();
  for (const auto& rec : drained) {
    teardownSessionRecord(rec, "ACP bridge disposed");
  }
}

}  // namespace dsh::proto::rpc
