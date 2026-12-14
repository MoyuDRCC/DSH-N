#include "proto/mcp_client.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/credential_template.h"

#include <algorithm>
#include <chrono>

namespace dsh::proto {

namespace {

std::string safeJsonStr(const nlohmann::json& obj, const char* key, std::string fallback = {}) {
  if (obj.is_object() && obj.contains(key) && obj[key].is_string()) {
    return obj[key].get<std::string>();
  }
  return fallback;
}

bool safeJsonBool(const nlohmann::json& obj, const char* key, bool fallback = false) {
  if (obj.is_object() && obj.contains(key) && obj[key].is_boolean()) {
    return obj[key].get<bool>();
  }
  return fallback;
}

class McpToolAdapter final : public agent::ITool {
public:
  McpToolAdapter(std::shared_ptr<McpClient> client, McpToolDef def)
      : client_(std::move(client)), def_(std::move(def)) {}

  llm::ToolSchema schema() const override {
    return {
        McpClient::formatQualifiedToolName(client_->serverName(), def_.name),
        "[MCP:" + client_->serverName() + "] " + def_.description,
        def_.input_schema,
    };
  }

  // 对齐原版 @deepseek-ai/dsh-mcp-client：统一暴露 { content, structuredContent? } 结构化输出契约
  nlohmann::json outputSchema() const override {
    const bool has_structured = def_.output_schema.is_object() && !def_.output_schema.empty();
    nlohmann::json required = has_structured
                                  ? nlohmann::json::array({"content", "structuredContent"})
                                  : nlohmann::json::array({"content"});
    return {
        {"type", "object"},
        {"additionalProperties", false},
        {"properties", {
            {"content", {{"type", "array"},
                         {"items", nlohmann::json::object()},
                         {"description", "MCP content blocks in order."}}},
            {"structuredContent", has_structured ? def_.output_schema : nlohmann::json::object()},
        }},
        {"required", std::move(required)},
    };
  }

  bool isMutating() const noexcept override { return !def_.read_only_hint; }

  int64_t defaultTimeoutMs() const noexcept override {
    return client_ ? (client_->toolCallTimeoutMs() + 15'000) : 75'000;
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto res = client_->callToolRich(def_.name, args, ctx.stop);
    if (!res) return {res.error().message, true, std::nullopt};
    agent::ToolResult tr;
    tr.output = std::move(res.value().text);
    tr.is_error = res.value().is_error;
    tr.meta = nlohmann::json{{"mcpServer", client_->serverName()}, {"tool", def_.name}};
    std::vector<nlohmann::json> stored_image_refs;
    if (ctx.attachments) {
      stored_image_refs.reserve(res.value().images.size());
      for (const auto& img : res.value().images) {
        if (img.bytes.empty()) {
          stored_image_refs.push_back(nullptr);
          continue;
        }
        if (auto sha = ctx.attachments->putBytes(img.bytes); sha) {
          const std::string canonical_id = compat::canonicalAttachmentId(sha.value());
          llm::ContentBlock blk;
          blk.type = llm::ContentBlock::Type::Image;
          blk.image_hash = canonical_id;
          blk.image_media_type = img.mime_type.empty() ? "image/png" : img.mime_type;
          blk.file_bytes = static_cast<int64_t>(img.bytes.size());
          nlohmann::json ref = {
              {"attachmentId", canonical_id},
              {"mediaType", blk.image_media_type},
              {"bytes", blk.file_bytes},
          };
          if (auto info = compat::inspectImageBytes(img.bytes); info.has_value()) {
            blk.image_media_type = info->media_type;
            blk.image_width = info->width;
            blk.image_height = info->height;
            blk.file_bytes = info->bytes;
            ref["mediaType"] = info->media_type;
            ref["width"] = info->width;
            ref["height"] = info->height;
          }
          stored_image_refs.push_back(std::move(ref));
          tr.extra_blocks.push_back(std::move(blk));
        } else {
          stored_image_refs.push_back(nullptr);
        }
      }
    }
    if (ctx.for_program && !tr.is_error) {
      nlohmann::json content_blocks = nlohmann::json::array();
      if (res.value().raw_content.is_array() && !res.value().raw_content.empty()) {
        size_t img_idx = 0;
        for (const auto& blk : res.value().raw_content) {
          if (blk.is_object() && safeJsonStr(blk, "type") == "image" && blk.contains("data")) {
            // 剥离大体积原始 base64，避免撑爆 QuickJS 堆并防止 inspect(res) 外泄海量编码文本
            nlohmann::json slim = {
                {"type", "image"},
                {"mimeType", safeJsonStr(blk, "mimeType", "image/png")},
            };
            bool valid_b64 = false;
            if (blk["data"].is_string()) {
              auto decoded = crypto::fromBase64(blk["data"].get<std::string>());
              valid_b64 = decoded.has_value() && !decoded->empty();
            }
            if (valid_b64) {
              if (img_idx < stored_image_refs.size() && stored_image_refs[img_idx].is_object()) {
                slim["attachment"] = stored_image_refs[img_idx];
              }
              ++img_idx;
            }
            content_blocks.push_back(std::move(slim));
          } else {
            content_blocks.push_back(blk);
          }
        }
      } else {
        content_blocks.push_back({{"type", "text"}, {"text", tr.output}});
      }
      nlohmann::json pv = {{"content", std::move(content_blocks)}};
      if (!res.value().structured_content.is_null()) {
        pv["structuredContent"] = res.value().structured_content;
      }
      tr.program_value = std::move(pv);
    }
    return tr;
  }

private:
  std::shared_ptr<McpClient> client_;
  McpToolDef def_;
};

}  // namespace

std::string McpClient::formatQualifiedToolName(std::string_view server_name, std::string_view tool_name) {
  // 严格对齐原版 @deepseek-ai/dsh-mcp-client/src/tools.ts publicToolName：
  // 仅允许 [A-Za-z0-9_-] 且最长 64 字符；凡发生字符替换或超长，均基于 serverName\0toolName 追加 12 位 SHA-256
  std::string joined;
  joined.reserve(7 + server_name.size() + tool_name.size());
  joined.append("mcp__");
  joined.append(server_name);
  joined.append("__");
  joined.append(tool_name);

  const std::u16string u16 = utf::utf8ToUtf16(joined);
  std::string normalized;
  normalized.reserve(u16.size());
  for (char16_t c : u16) {
    const bool ok = (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') ||
                    (c >= u'0' && c <= u'9') || c == u'_' || c == u'-';
    normalized.push_back(ok ? static_cast<char>(c) : '_');
  }
  if (normalized == joined && normalized.size() <= 64) {
    return normalized;
  }
  std::string identity;
  identity.reserve(server_name.size() + 1 + tool_name.size());
  identity.append(server_name);
  identity.push_back('\0');
  identity.append(tool_name);
  const std::string hash12 = crypto::sha256Hex(identity).substr(0, 12);
  return normalized.substr(0, std::min<size_t>(normalized.size(), 51)) + "_" + hash12;
}

McpClient::McpClient(compat::McpServerConfig cfg,
                     std::shared_ptr<net::IHttpTransport> http,
                     std::shared_ptr<compat::CredentialStore> creds)
    : cfg_(std::move(cfg)), http_(std::move(http)), creds_(std::move(creds)) {}

McpClient::~McpClient() {
  close(/*skip_http_delete=*/false, {});
}

int64_t McpClient::toolCallTimeoutMs() const noexcept {
  return std::clamp<int64_t>(cfg_.tool_call_timeout_ms > 0 ? cfg_.tool_call_timeout_ms : 60'000,
                             5'000, 600'000);
}

void McpClient::setOnToolsListChanged(ToolsChangedCallback cb) {
  std::lock_guard<std::mutex> lk(callback_mu_);
  on_tools_changed_ = std::move(cb);
}

void McpClient::setOnTransportClosed(TransportClosedCallback cb) {
  std::lock_guard<std::mutex> lk(callback_mu_);
  on_transport_closed_ = std::move(cb);
}

std::optional<McpAuthorizationReason> McpClient::lastAuthReason() const {
  std::lock_guard<std::mutex> lk(session_mu_);
  return last_auth_reason_;
}

std::string McpClient::lastWwwAuthenticate() const {
  std::lock_guard<std::mutex> lk(session_mu_);
  return last_www_authenticate_;
}

void McpClient::setOperationDeadline(std::chrono::steady_clock::time_point deadline) {
  std::lock_guard<std::mutex> lk(session_mu_);
  operation_deadline_ = deadline;
}

void McpClient::clearOperationDeadline() {
  std::lock_guard<std::mutex> lk(session_mu_);
  operation_deadline_.reset();
}

int64_t McpClient::effectiveBudgetMs(int64_t default_ms) const {
  std::lock_guard<std::mutex> lk(session_mu_);
  if (!operation_deadline_.has_value()) return default_ms;
  const auto now = std::chrono::steady_clock::now();
  if (now >= *operation_deadline_) return 1;
  const int64_t rem =
      std::chrono::duration_cast<std::chrono::milliseconds>(*operation_deadline_ - now).count();
  return std::max<int64_t>(1, std::min<int64_t>(default_ms, rem));
}

bool McpClient::isOperationDeadlineExpired() const {
  std::lock_guard<std::mutex> lk(session_mu_);
  return operation_deadline_.has_value() && std::chrono::steady_clock::now() >= *operation_deadline_;
}

void McpClient::recordAuthFailure(McpAuthorizationReason reason, std::string_view www_auth) {
  std::lock_guard<std::mutex> lk(session_mu_);
  last_auth_reason_ = reason;
  if (!www_auth.empty()) last_www_authenticate_ = std::string(www_auth);
}

void McpClient::clearAuthFailure() {
  std::lock_guard<std::mutex> lk(session_mu_);
  last_auth_reason_.reset();
  last_www_authenticate_.clear();
}

void McpClient::notifyToolsListChanged() {
  if (closing_.load(std::memory_order_acquire)) return;
  ToolsChangedCallback cb;
  {
    std::lock_guard<std::mutex> lk(callback_mu_);
    cb = on_tools_changed_;
  }
  if (cb) cb();
}

void McpClient::notifyTransportClosed(std::string_view reason) {
  if (closing_.load(std::memory_order_acquire)) return;
  TransportClosedCallback cb;
  {
    std::lock_guard<std::mutex> lk(callback_mu_);
    cb = on_transport_closed_;
  }
  if (cb) cb(reason);
}

Result<std::string> McpClient::resolveTemplateValue(std::string_view raw) const {
  if (creds_) {
    return compat::resolveCredentialTemplates(raw, *creds_);
  }
  const auto refs = compat::extractCredentialRefsFromString(raw);
  if (!refs.empty()) {
    return Error::make(ErrorDomain::Credential, "MISSING_CREDENTIAL", refs.front());
  }
  return std::string(raw);
}

void McpClient::close(bool skip_http_delete, std::stop_token stop) {
  closing_.store(true, std::memory_order_release);
  // 立即广播内部关闭取消信号，打断 SSE 建链阶段在途的 OAuth 刷新/发现请求
  close_stop_src_.request_stop();

  // Streamable HTTP 会话退出时按 MCP 2025-06-18 规范发送短超时 DELETE（1.5s），支持跳过与快速取消
  if ((cfg_.transport == "http" || cfg_.transport == "streamable-http") && http_ && !cfg_.url.empty()) {
    std::string sid;
    std::string proto_ver;
    {
      std::lock_guard<std::mutex> slk(session_mu_);
      sid = std::move(session_header_);
      session_header_.clear();
      proto_ver = std::move(negotiated_protocol_version_);
      negotiated_protocol_version_.clear();
    }
    if (!sid.empty() && !skip_http_delete && !stop.stop_requested()) {
      auto resolved_url = resolveTemplateValue(cfg_.url);
      if (resolved_url) {
        net::HttpRequest del_req;
        del_req.method = "DELETE";
        del_req.url = std::move(resolved_url.value());
        del_req.allow_redirects = false;
        del_req.connect_timeout_ms = 1'500;
        del_req.idle_timeout_ms = 1'500;
        del_req.total_timeout_ms = 1'500;
        del_req.headers.emplace_back("Mcp-Session-Id", sid);
        if (!proto_ver.empty()) del_req.headers.emplace_back("MCP-Protocol-Version", proto_ver);
        if (appendConfiguredHeaders(del_req)) {
          try {
            (void)http_->sendBuffered(del_req, stop, 4096u);
          } catch (...) {
          }
        }
      }
    }
  }

  {
    std::unique_lock slk(sse_connect_mu_);
    sse_connect_cv_.notify_all();
    sse_connect_cv_.wait(slk, [this]() { return !sse_connecting_; });
  }
  closeSseSession();
  closeStdioSession();
  initialized_.store(false, std::memory_order_release);
}

Result<nlohmann::json> McpClient::sendJsonRpc(std::string_view method,
                                              const nlohmann::json& params,
                                              std::stop_token stop) {
  if (cfg_.disabled) {
    return Error::make(ErrorDomain::Mcp, "MCP_DISABLED", "MCP server is disabled: " + cfg_.name);
  }
  if (isOperationDeadlineExpired()) {
    return Error::make(ErrorDomain::Mcp, "MCP_TIMEOUT",
                       "Operation budget exceeded for MCP server: " + cfg_.name);
  }
  if (cfg_.transport == "stdio") {
    return sendStdioJsonRpc(method, params, stop);
  }
  if (cfg_.transport == "sse") {
    return sendSseJsonRpc(method, params, stop);
  }
  if (cfg_.transport == "http" || cfg_.transport == "streamable-http") {
    return sendHttpJsonRpc(method, params, stop, /*allow_session_retry=*/true);
  }
  return Error::make(ErrorDomain::Mcp, "MCP_UNSUPPORTED_TRANSPORT",
                     "Unsupported MCP transport '" + cfg_.transport + "' for server: " + cfg_.name);
}

Result<void> McpClient::initialize(std::stop_token stop) {
  nlohmann::json params = {
      {"protocolVersion", "2025-06-18"},
      {"capabilities", nlohmann::json::object()},
      {"clientInfo", {{"name", "dsh-native"}, {"version", DSH_APP_VERSION}}},
  };
  auto res = sendJsonRpc("initialize", params, stop);
  if (!res) return res.error();

  std::string negotiated = "2025-06-18";
  bool no_tools = false;
  if (res.value().is_object()) {
    if (res.value().contains("protocolVersion") && res.value()["protocolVersion"].is_string() &&
        !res.value()["protocolVersion"].get<std::string>().empty()) {
      negotiated = res.value()["protocolVersion"].get<std::string>();
    }
    if (res.value().contains("instructions") && res.value()["instructions"].is_string()) {
      instructions_ = res.value()["instructions"].get<std::string>();
    }
    if (res.value().contains("capabilities") && res.value()["capabilities"].is_object() &&
        !res.value()["capabilities"].empty() && !res.value()["capabilities"].contains("tools")) {
      no_tools = true;
    }
  }
  server_advertised_no_tools_.store(no_tools, std::memory_order_release);
  {
    std::lock_guard<std::mutex> slk(session_mu_);
    negotiated_protocol_version_ = negotiated;
  }

  if (cfg_.transport == "stdio") {
    (void)sendStdioNotification("notifications/initialized", nullptr);
  } else if (cfg_.transport == "sse") {
    sendSseNotification("notifications/initialized", nullptr, stop);
  } else if (http_ && !cfg_.url.empty()) {
    auto resolved_url = resolveTemplateValue(cfg_.url);
    if (resolved_url) {
      net::HttpRequest notif;
      notif.method = "POST";
      notif.url = std::move(resolved_url.value());
      notif.body = nlohmann::json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}}.dump();
      notif.allow_redirects = false;
      const int64_t budget = effectiveBudgetMs(10'000);
      notif.idle_timeout_ms = budget;
      notif.total_timeout_ms = budget;
      notif.headers.emplace_back("Content-Type", "application/json");
      notif.headers.emplace_back("Accept", "application/json, text/event-stream");
      if (appendConfiguredHeaders(notif)) {
        {
          std::lock_guard<std::mutex> slk(session_mu_);
          if (!negotiated_protocol_version_.empty()) {
            notif.headers.emplace_back("MCP-Protocol-Version", negotiated_protocol_version_);
          }
          if (!session_header_.empty()) {
            notif.headers.emplace_back("Mcp-Session-Id", session_header_);
          }
        }
        (void)http_->sendBuffered(notif, stop, 65536u);
      }
    }
  }

  initialized_.store(true, std::memory_order_release);
  return Result<void>::success();
}

Result<McpToolListPage> McpClient::listToolsPage(std::string_view cursor, std::stop_token stop) {
  nlohmann::json params = nlohmann::json::object();
  if (!cursor.empty()) params["cursor"] = std::string(cursor);
  auto res = sendJsonRpc("tools/list", params, stop);
  if (!res) return res.error();

  McpToolListPage page;
  if (res.value().contains("tools") && res.value()["tools"].is_array()) {
    for (const auto& t : res.value()["tools"]) {
      if (!t.is_object() || !t.contains("name") || !t["name"].is_string()) continue;
      McpToolDef d;
      d.name = t["name"].get<std::string>();
      if (t.contains("description") && t["description"].is_string()) {
        d.description = t["description"].get<std::string>();
      }
      if (t.contains("inputSchema") && t["inputSchema"].is_object()) {
        d.input_schema = t["inputSchema"];
      }
      if (t.contains("outputSchema") && t["outputSchema"].is_object()) {
        d.output_schema = t["outputSchema"];
      }
      if (t.contains("annotations") && safeJsonBool(t["annotations"], "readOnlyHint", false)) {
        d.read_only_hint = true;
      }
      page.tools.push_back(std::move(d));
    }
  }
  if (res.value().contains("nextCursor") && res.value()["nextCursor"].is_string()) {
    page.next_cursor = res.value()["nextCursor"].get<std::string>();
  }
  return page;
}

Result<std::vector<McpToolDef>> McpClient::listTools(std::stop_token stop) {
  std::vector<McpToolDef> tools;
  std::string cursor;
  for (int page = 0; page < 64; ++page) {
    auto page_res = listToolsPage(cursor, stop);
    if (!page_res) return page_res.error();
    for (auto& d : page_res.value().tools) {
      tools.push_back(std::move(d));
    }
    if (page_res.value().next_cursor.empty()) break;
    cursor = std::move(page_res.value().next_cursor);
  }
  return tools;
}

Result<McpCallResult> McpClient::callToolRich(std::string_view tool_name,
                                              const nlohmann::json& arguments,
                                              std::stop_token stop) {
  nlohmann::json params = {
      {"name", std::string(tool_name)},
      {"arguments", arguments.is_object() ? arguments : nlohmann::json::object()},
  };
  auto res = sendJsonRpc("tools/call", params, stop);
  if (!res) return res.error();

  McpCallResult out;
  out.is_error = safeJsonBool(res.value(), "isError", false);
  if (res.value().is_object() && res.value().contains("structuredContent") &&
      !res.value()["structuredContent"].is_null()) {
    out.structured_content = res.value()["structuredContent"];
  }
  if (res.value().contains("content") && res.value()["content"].is_array()) {
    out.raw_content = res.value()["content"];
    for (const auto& c : res.value()["content"]) {
      if (!c.is_object()) continue;
      const std::string ctype = safeJsonStr(c, "type", "text");
      if (ctype == "image" && c.contains("data") && c["data"].is_string()) {
        if (auto raw = crypto::fromBase64(c["data"].get<std::string>()); raw.has_value() && !raw->empty()) {
          out.images.push_back({safeJsonStr(c, "mimeType", "image/png"), std::move(*raw)});
        }
      } else if (c.contains("text") && c["text"].is_string()) {
        if (!out.text.empty()) out.text.push_back('\n');
        out.text.append(c["text"].get<std::string>());
      } else if (ctype == "resource" && c.contains("resource") && c["resource"].is_object()) {
        const auto& r = c["resource"];
        if (r.contains("text") && r["text"].is_string()) {
          if (!out.text.empty()) out.text.push_back('\n');
          out.text.append(r["text"].get<std::string>());
        }
      }
    }
  }
  if (out.text.empty() && out.images.empty()) out.text = res.value().dump();
  if (out.text.empty() && !out.images.empty()) {
    out.text = "[Returned " + std::to_string(out.images.size()) + " image(s)]";
  }
  return out;
}

Result<std::string> McpClient::callTool(std::string_view tool_name,
                                        const nlohmann::json& arguments,
                                        std::stop_token stop) {
  auto r = callToolRich(tool_name, arguments, stop);
  if (!r) return r.error();
  if (r.value().is_error) {
    return Error::make(ErrorDomain::Mcp, "MCP_TOOL_ERROR", r.value().text);
  }
  return r.value().text;
}

Result<std::vector<McpResourceDef>> McpClient::listResources(std::stop_token stop) {
  std::vector<McpResourceDef> out;
  std::string cursor;
  for (int page = 0; page < 64; ++page) {
    nlohmann::json params = nlohmann::json::object();
    if (!cursor.empty()) params["cursor"] = cursor;
    auto res = sendJsonRpc("resources/list", params, stop);
    if (!res) return res.error();
    if (res.value().contains("resources") && res.value()["resources"].is_array()) {
      for (const auto& r : res.value()["resources"]) {
        if (!r.is_object() || !r.contains("uri") || !r["uri"].is_string()) continue;
        McpResourceDef d;
        d.uri = r["uri"].get<std::string>();
        if (r.contains("name") && r["name"].is_string()) d.name = r["name"].get<std::string>();
        if (r.contains("mimeType") && r["mimeType"].is_string()) d.mime_type = r["mimeType"].get<std::string>();
        out.push_back(std::move(d));
      }
    }
    if (res.value().contains("nextCursor") && res.value()["nextCursor"].is_string() &&
        !res.value()["nextCursor"].get<std::string>().empty()) {
      cursor = res.value()["nextCursor"].get<std::string>();
    } else {
      break;
    }
  }
  return out;
}

Result<std::vector<McpResourceTemplateDef>> McpClient::listResourceTemplates(std::stop_token stop) {
  std::vector<McpResourceTemplateDef> out;
  std::string cursor;
  for (int page = 0; page < 64; ++page) {
    nlohmann::json params = nlohmann::json::object();
    if (!cursor.empty()) params["cursor"] = cursor;
    auto res = sendJsonRpc("resources/templates/list", params, stop);
    if (!res) return res.error();
    if (res.value().contains("resourceTemplates") && res.value()["resourceTemplates"].is_array()) {
      for (const auto& r : res.value()["resourceTemplates"]) {
        if (!r.is_object() || !r.contains("uriTemplate") || !r["uriTemplate"].is_string()) continue;
        McpResourceTemplateDef d;
        d.uri_template = r["uriTemplate"].get<std::string>();
        if (r.contains("name") && r["name"].is_string()) d.name = r["name"].get<std::string>();
        if (r.contains("description") && r["description"].is_string()) {
          d.description = r["description"].get<std::string>();
        }
        if (r.contains("mimeType") && r["mimeType"].is_string()) d.mime_type = r["mimeType"].get<std::string>();
        out.push_back(std::move(d));
      }
    }
    if (res.value().contains("nextCursor") && res.value()["nextCursor"].is_string() &&
        !res.value()["nextCursor"].get<std::string>().empty()) {
      cursor = res.value()["nextCursor"].get<std::string>();
    } else {
      break;
    }
  }
  return out;
}

Result<std::vector<McpPromptDef>> McpClient::listPrompts(std::stop_token stop) {
  std::vector<McpPromptDef> out;
  std::string cursor;
  for (int page = 0; page < 64; ++page) {
    nlohmann::json params = nlohmann::json::object();
    if (!cursor.empty()) params["cursor"] = cursor;
    auto res = sendJsonRpc("prompts/list", params, stop);
    if (!res) return res.error();
    if (res.value().contains("prompts") && res.value()["prompts"].is_array()) {
      for (const auto& p : res.value()["prompts"]) {
        if (!p.is_object() || !p.contains("name") || !p["name"].is_string()) continue;
        McpPromptDef d;
        d.name = p["name"].get<std::string>();
        d.description = safeJsonStr(p, "description");
        if (p.contains("arguments") && p["arguments"].is_array()) {
          for (const auto& a : p["arguments"]) {
            if (!a.is_object() || !a.contains("name") || !a["name"].is_string()) continue;
            d.arguments.push_back({a["name"].get<std::string>(), safeJsonStr(a, "description"),
                                   safeJsonBool(a, "required", false)});
          }
        }
        out.push_back(std::move(d));
      }
    }
    if (res.value().contains("nextCursor") && res.value()["nextCursor"].is_string() &&
        !res.value()["nextCursor"].get<std::string>().empty()) {
      cursor = res.value()["nextCursor"].get<std::string>();
    } else {
      break;
    }
  }
  return out;
}

Result<std::string> McpClient::getPrompt(std::string_view prompt_name,
                                         const nlohmann::json& arguments,
                                         std::stop_token stop) {
  nlohmann::json params = {{"name", std::string(prompt_name)}};
  if (arguments.is_object() && !arguments.empty()) params["arguments"] = arguments;
  auto res = sendJsonRpc("prompts/get", params, stop);
  if (!res) return res.error();

  std::string out;
  if (res.value().contains("messages") && res.value()["messages"].is_array()) {
    for (const auto& m : res.value()["messages"]) {
      if (!m.is_object() || !m.contains("content")) continue;
      const auto& c = m["content"];
      if (c.is_object() && c.contains("text") && c["text"].is_string()) {
        if (!out.empty()) out.append("\n\n");
        out.append(c["text"].get<std::string>());
      } else if (c.is_string()) {
        if (!out.empty()) out.append("\n\n");
        out.append(c.get<std::string>());
      }
    }
  }
  if (out.empty()) out = res.value().dump();
  return out;
}

Result<std::string> McpClient::readResource(std::string_view uri, std::stop_token stop) {
  auto res = sendJsonRpc("resources/read", nlohmann::json{{"uri", std::string(uri)}}, stop);
  if (!res) return res.error();
  std::string out;
  if (res.value().contains("contents") && res.value()["contents"].is_array()) {
    for (const auto& c : res.value()["contents"]) {
      if (!c.is_object()) continue;
      if (c.contains("text") && c["text"].is_string()) {
        if (!out.empty()) out.push_back('\n');
        out.append(c["text"].get<std::string>());
      } else if (c.contains("blob") && c["blob"].is_string()) {
        if (!out.empty()) out.push_back('\n');
        out.append(c["blob"].get<std::string>());
      }
    }
  }
  if (out.empty()) out = res.value().dump();
  return out;
}

Result<size_t> McpClient::mountToolsInto(agent::ToolRegistry& registry, std::stop_token stop) {
  if (!initialized()) {
    auto init = initialize(stop);
    if (!init) return init.error();
  }
  auto list = listTools(stop);
  if (!list) return list.error();

  auto self = shared_from_this();
  for (auto& def : list.value()) {
    registry.registerTool(std::make_shared<McpToolAdapter>(self, std::move(def)));
  }
  return list.value().size();
}

}  // namespace dsh::proto
