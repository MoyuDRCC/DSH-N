#include "base/crypto.h"
#include "compat/config_store.h"
#include "compat/cordis_mcp_patch.h"
#include "compat/credentials.h"
#include "proto/mcp_oauth.h"
#include "proto/mcp_oauth_session.h"
#include "proto/mcp_config_importer.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include "common/test_harness.h"

namespace proto = dsh::proto;

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                     \
  do {                                                                                  \
    if (!(expr)) {                                                                      \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << '\n'; \
      ++g_failures;                                                                     \
    }                                                                                   \
  } while (0)

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    path = std::filesystem::temp_directory_path() /
           ("dsh_conn_t_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

void writeTextFile(const std::filesystem::path& p, std::string_view content) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string readTextFile(const std::filesystem::path& p) {
  std::ifstream ifs(p, std::ios::binary);
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

const dsh::compat::McpServerConfig* findServerByName(
    const std::vector<dsh::compat::McpServerConfig>& rows, std::string_view name) {
  for (const auto& r : rows) {
    if (r.name == name) return &r;
  }
  return nullptr;
}

// 轻量 URL 百分比解码（供单测从授权 URL 中解析 redirect_uri 与 state）
std::string urlDecode(std::string_view in) {
  auto hexVal = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size()) {
      const int hi = hexVal(in[i + 1]);
      const int lo = hexVal(in[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(in[i] == '+' ? ' ' : in[i]);
  }
  return out;
}

std::string extractQueryParam(std::string_view url, std::string_view key) {
  const size_t q = url.find('?');
  if (q == std::string_view::npos) return {};
  std::string_view qs = url.substr(q + 1);
  if (const size_t hash = qs.find('#'); hash != std::string_view::npos) qs = qs.substr(0, hash);
  while (!qs.empty()) {
    const size_t amp = qs.find('&');
    const std::string_view part = (amp == std::string_view::npos) ? qs : qs.substr(0, amp);
    const size_t eq = part.find('=');
    if (eq != std::string_view::npos && part.substr(0, eq) == key) {
      return urlDecode(part.substr(eq + 1));
    }
    if (amp == std::string_view::npos) break;
    qs.remove_prefix(amp + 1);
  }
  return {};
}

// 向本地回环回调服务发送一次原生 HTTP GET 请求，并返回响应首行与正文片段
std::string sendLoopbackGet(uint16_t port, std::string_view path_and_query) {
#if defined(_WIN32)
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == INVALID_SOCKET) return {};
#else
  int s = ::socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return {};
#endif
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  std::string resp;
  if (::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
    const std::string req =
        "GET " + std::string(path_and_query) + " HTTP/1.1\r\n"
        "Host: 127.0.0.1:" + std::to_string(port) + "\r\n"
        "Connection: close\r\n\r\n";
    (void)::send(s, req.data(), static_cast<int>(req.size()), 0);
    char buf[1024]{};
    const int n = ::recv(s, buf, static_cast<int>(sizeof(buf) - 1), 0);
    if (n > 0) resp.assign(buf, static_cast<size_t>(n));
  }
#if defined(_WIN32)
  ::closesocket(s);
#else
  ::close(s);
#endif
  return resp;
}

bool parseLoopbackRedirectUri(std::string_view redirect_uri, uint16_t& out_port, std::string& out_path) {
  constexpr std::string_view kPrefix = "http://127.0.0.1:";
  if (!redirect_uri.starts_with(kPrefix)) return false;
  const std::string_view rest = redirect_uri.substr(kPrefix.size());
  const size_t slash = rest.find('/');
  if (slash == std::string_view::npos) return false;
  try {
    const int p = std::stoi(std::string(rest.substr(0, slash)));
    if (p <= 0 || p > 65535) return false;
    out_port = static_cast<uint16_t>(p);
    out_path = std::string(rest.substr(slash));
    return true;
  } catch (...) {
    return false;
  }
}

// 可编程 Mock HTTP 传输（用于完整测试 OAuth 元数据发现、动态注册、换码与被动刷新）
class MockOAuthHttpTransport final : public dsh::net::IHttpTransport {
public:
  struct Response {
    int status = 404;
    std::string body;
    std::vector<std::pair<std::string, std::string>> headers;
  };
  using Handler = std::function<Response(const dsh::net::HttpRequest&)>;

  explicit MockOAuthHttpTransport(Handler handler) : handler_(std::move(handler)) {}

  dsh::Result<dsh::net::HttpResponseMeta> sendStream(
      const dsh::net::HttpRequest& req, dsh::net::ByteSink on_chunk, std::stop_token) override {
    {
      std::scoped_lock lk(mu_);
      requests_.push_back(req);
    }
    const Response resp = handler_ ? handler_(req) : Response{};
    dsh::net::HttpResponseMeta meta;
    meta.status_code = resp.status;
    meta.headers = resp.headers;
    if (!resp.body.empty() && on_chunk) {
      on_chunk(resp.body);
    }
    return meta;
  }

  std::vector<dsh::net::HttpRequest> snapshotRequests() const {
    std::scoped_lock lk(mu_);
    return requests_;
  }

  void clearRequests() {
    std::scoped_lock lk(mu_);
    requests_.clear();
  }

private:
  Handler handler_;
  mutable std::mutex mu_;
  std::vector<dsh::net::HttpRequest> requests_;
};

// -----------------------------------------------------------------------------
// 1. cordis.patch.yml 层叠合并、官方连接器配置解析与 uneditable 字节级保留
// -----------------------------------------------------------------------------
void testCordisLayeredMergeAndUneditablePreservation() {
  TempDir tmp;
  const auto home_patch = tmp.path / "cordis.patch.yml";
  const auto desktop_patch = tmp.path / "profiles" / "desktop" / "cordis.patch.yml";

  // Home 继承层：包含可编辑服务器、含 !!js/function 的不可编辑服务器，以及官方连接器与 upstream-skills 配置
  writeTextFile(home_patch,
      "# home shared patch\n"
      "- insert:\n"
      "    - id: mcp-server-home-api\n"
      "      name: '@deepseek-ai/dsh-mcp-manager/server'\n"
      "      config:\n"
      "        serverName: home-api\n"
      "        transport: streamable-http\n"
      "        url: https://home.example.com/mcp\n"
      "        headers:\n"
      "          X-Layer: home\n"
      "        toolLoading: on-demand\n"
      "    - id: mcp-server-js-locked\n"
      "      name: '@deepseek-ai/dsh-mcp-manager/server'\n"
      "      config:\n"
      "        serverName: js-locked\n"
      "        transport: streamable-http\n"
      "        url: !!js/function '() => \"https://dynamic.example.com\"'\n"
      "- id: feishu\n"
      "  config:\n"
      "    binDir: /opt/feishu/bin\n"
      "- id: dingtalk\n"
      "  config:\n"
      "    binDir: /opt/dingtalk/bin\n"
      "    skillsDir: /opt/dingtalk/skills\n"
      "    releaseUrls:\n"
      "      - https://mirror-a.example.com/dt\n"
      "      - https://mirror-b.example.com/dt\n"
      "    releaseTimeoutMs: 18000\n"
      "- id: upstream-skills\n"
      "  config:\n"
      "    skillsUrls:\n"
      "      - https://skills-mirror.example.com\n"
      "    skillsTimeoutMs: 12345\n");

  // Desktop 配置层：覆盖继承行 + 新增本地 stdio 行 + 不可编辑行 + 未知第三方段与注释
  const std::string preserved_unknown_block =
      "# keep custom plugin verbatim\n"
      "- id: custom-third-party-plugin\n"
      "  config:\n"
      "    nested:\n"
      "      flag: true\n"
      "      note: keep-me-exact\n";
  const std::string desktop_uneditable_block =
      "- insert:\n"
      "    - id: mcp-server-desktop-js\n"
      "      name: '@deepseek-ai/dsh-mcp-manager/server'\n"
      "      config:\n"
      "        serverName: desktop-js\n"
      "        transport: streamable-http\n"
      "        url: !!js/regexp /https:\\/\\/example\\.com/\n";

  writeTextFile(desktop_patch,
      preserved_unknown_block +
      "- id: mcp-server-home-api\n"
      "  disabled: true\n"
      "  config:\n"
      "    serverName: home-api\n"
      "    transport: streamable-http\n"
      "    url: https://override.example.com/mcp\n"
      "    headers:\n"
      "      X-Layer: home\n"
      "    toolLoading: on-demand\n"
      "- insert:\n"
      "    - id: mcp-server-local-stdio\n"
      "      name: '@deepseek-ai/dsh-mcp-manager/server'\n"
      "      config:\n"
      "        serverName: local-stdio\n"
      "        transport: stdio\n"
      "        command: node\n"
      "        args:\n"
      "          - server.js\n"
      "          - '--verbose'\n"
      "        env:\n"
      "          API_KEY: '${{ credentials.MCP_LOCAL_KEY }}'\n"
      "- id: mcp-server-local-stdio\n"
      "  disabled: true\n" +
      desktop_uneditable_block);

  // 1) 验证层叠读取语义
  auto snap_res = dsh::compat::loadLayeredMcpPatch(home_patch, desktop_patch);
  CHECK(snap_res.ok());
  if (!snap_res) return;
  const auto& snap = snap_res.value();
  CHECK(snap.revision.size() == 64);

  const auto* home_api = findServerByName(snap.rows, "home-api");
  CHECK(home_api != nullptr);
  if (home_api) {
    CHECK(home_api->inherited);
    CHECK(!home_api->uneditable);
    CHECK(home_api->disabled);
    CHECK(home_api->url == "https://override.example.com/mcp");
    CHECK(home_api->tool_loading == "on-demand");
  }

  const auto* js_locked = findServerByName(snap.rows, "js-locked");
  CHECK(js_locked != nullptr && js_locked->inherited && js_locked->uneditable);

  const auto* desktop_js = findServerByName(snap.rows, "desktop-js");
  CHECK(desktop_js != nullptr && !desktop_js->inherited && desktop_js->uneditable);

  const auto* local_stdio = findServerByName(snap.rows, "local-stdio");
  CHECK(local_stdio != nullptr);
  if (local_stdio) {
    CHECK(!local_stdio->inherited);
    CHECK(!local_stdio->uneditable);
    CHECK(local_stdio->disabled);
    CHECK(local_stdio->transport == "stdio");
    CHECK(local_stdio->command == "node");
    CHECK(local_stdio->args.size() == 2 && local_stdio->args[0] == "server.js");
    CHECK(local_stdio->env.size() == 1 &&
          local_stdio->env[0].first == "API_KEY" &&
          local_stdio->env[0].second == "${{ credentials.MCP_LOCAL_KEY }}");
  }

  // 2) 验证官方连接器与 upstream-skills（含 skillsTimeoutMs）配置解析
  dsh::compat::NativeUiConfig parsed_cfg;
  dsh::compat::parseOfficialConnectorConfigsFromPatch(home_patch, parsed_cfg);
  CHECK(parsed_cfg.plugins["feishu"].config["binDir"] == "/opt/feishu/bin");
  CHECK(parsed_cfg.plugins["dingtalk"].config["releaseTimeoutMs"] == 18000);
  CHECK(parsed_cfg.plugins["dingtalk"].config["releaseUrls"].size() == 2);
  CHECK(parsed_cfg.plugins["upstream-skills"].config["skillsUrls"].size() == 1);
  CHECK(parsed_cfg.plugins["upstream-skills"].config["skillsTimeoutMs"] == 12345);

  // 3) 修改、新增、删除并写回 desktop 层，校验合并清理与无损保留
  std::vector<dsh::compat::McpServerConfig> desired = snap.rows;
  for (auto& r : desired) {
    if (r.name == "home-api") {
      r.disabled = false;
      r.url = "https://override2.example.com/mcp";
    }
  }
  // 删除非继承行 local-stdio（应连带移除其 - insert: 及陈旧顶层 - id: override）
  std::erase_if(desired, [](const auto& r) { return r.name == "local-stdio"; });

  // 新增本地 OAuth MCP 行
  dsh::compat::McpServerConfig added;
  added.name = "brand-new";
  added.transport = "streamable-http";
  added.url = "https://brandnew.example.com/mcp";
  added.auth_mode = "oauth";
  added.oauth_scopes = {"read", "write"};
  added.tool_loading = "on-demand";
  added.disabled = false;
  added.inherited = false;
  desired.push_back(std::move(added));

  CHECK(dsh::compat::writeLayeredMcpPatch(home_patch, desktop_patch, desired).ok());

  const std::string rewritten = readTextFile(desktop_patch);
  CHECK(rewritten.find("custom-third-party-plugin") != std::string::npos);
  CHECK(rewritten.find("note: keep-me-exact") != std::string::npos);
  CHECK(rewritten.find("!!js/regexp /https:\\/\\/example\\.com/") != std::string::npos);
  CHECK(rewritten.find("mcp-server-local-stdio") == std::string::npos);

  auto reloaded_res = dsh::compat::loadLayeredMcpPatch(home_patch, desktop_patch);
  CHECK(reloaded_res.ok());
  if (reloaded_res) {
    const auto& r2 = reloaded_res.value();
    CHECK(r2.revision != snap.revision);
    CHECK(findServerByName(r2.rows, "local-stdio") == nullptr);
    const auto* home2 = findServerByName(r2.rows, "home-api");
    CHECK(home2 != nullptr && home2->inherited && !home2->disabled &&
          home2->url == "https://override2.example.com/mcp");
    const auto* bn = findServerByName(r2.rows, "brand-new");
    CHECK(bn != nullptr && !bn->inherited && bn->auth_mode == "oauth" &&
          bn->oauth_scopes.size() == 2 && bn->tool_loading == "on-demand");
  }
}

// -----------------------------------------------------------------------------
// 2. ConfigStore::mutateMcpPatch 乐观锁 CONFLICT 与双文件热变更检测
// -----------------------------------------------------------------------------
void testConfigStoreOptimisticRevisionAndExternalReload() {
  TempDir tmp;
  dsh::compat::ConfigStore store(tmp.path);

  auto loaded = store.load();
  CHECK(loaded.ok());
  dsh::compat::NativeUiConfig cfg = loaded.value();
  cfg.sidebar_width = 333.f;
  cfg.custom_shortcuts["session.new"] = "Ctrl+Shift+N";
  CHECK(store.save(cfg).ok());

  auto snap0 = store.loadMcpPatchSnapshot();
  CHECK(snap0.ok());
  const std::string rev0 = snap0.value().revision;

  // 基于 rev0 写入首个自定义服务器成功并推进 revision
  auto snap1 = store.mutateMcpPatch(rev0, [](std::vector<dsh::compat::McpServerConfig>& rows) {
    dsh::compat::McpServerConfig s;
    s.name = "alpha";
    s.transport = "streamable-http";
    s.url = "https://alpha.example.com/mcp";
    rows.push_back(std::move(s));
    return dsh::Result<void>::success();
  });
  CHECK(snap1.ok());
  const std::string rev1 = snap1.value().revision;
  CHECK(rev1 != rev0);

  // 使用过期 rev0 再次写入必须触发 CONFLICT 且不污染磁盘
  auto conflict = store.mutateMcpPatch(rev0, [](std::vector<dsh::compat::McpServerConfig>& rows) {
    rows.clear();
    return dsh::Result<void>::success();
  });
  CHECK(!conflict.ok() && conflict.error().code == "CONFLICT");

  // 使用最新 rev1 切换 disabled 成功
  auto snap2 = store.mutateMcpPatch(rev1, [](std::vector<dsh::compat::McpServerConfig>& rows) {
    for (auto& r : rows) {
      if (r.name == "alpha") r.disabled = true;
    }
    return dsh::Result<void>::success();
  });
  CHECK(snap2.ok() && snap2.value().revision != rev1);
  CHECK(findServerByName(snap2.value().rows, "alpha") != nullptr &&
        findServerByName(snap2.value().rows, "alpha")->disabled);

  // 外部直接修改 home 层 cordis.patch.yml，验证 reloadSharedIfModified 检出并保留原生独有配置
  writeTextFile(store.homeCordisPatchPath(),
      "- insert:\n"
      "    - id: mcp-server-ext-home\n"
      "      name: '@deepseek-ai/dsh-mcp-manager/server'\n"
      "      config:\n"
      "        serverName: ext-home\n"
      "        transport: sse\n"
      "        url: https://ext.example.com/sse\n");
  auto reloaded = store.reloadSharedIfModified(cfg);
  CHECK(reloaded.ok() && reloaded.value());
  CHECK(findServerByName(cfg.mcp_servers, "ext-home") != nullptr);
  CHECK(cfg.sidebar_width == 333.f);
  CHECK(cfg.custom_shortcuts["session.new"] == "Ctrl+Shift+N");
}

// -----------------------------------------------------------------------------
// 3. MCP OAuth 元数据路径优先发现（RFC 9728 §3.1 + RFC 8414）与 clientKey 隔离
// -----------------------------------------------------------------------------
void testMcpOAuthMetadataDiscoveryAndClientKeyIsolation() {
  TempDir tmp;
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);

  auto http = std::make_shared<MockOAuthHttpTransport>([](const dsh::net::HttpRequest& req) {
    MockOAuthHttpTransport::Response r;
    if (req.url == "https://docs.qq.com/.well-known/oauth-protected-resource/openapi/mcp") {
      r.status = 200;
      r.body = nlohmann::json{
          {"resource", "https://docs.qq.com/openapi/mcp"},
          {"authorization_servers", {"https://auth.docs.qq.com"}},
      }.dump();
      return r;
    }
    if (req.url == "https://auth.docs.qq.com/.well-known/oauth-authorization-server") {
      r.status = 200;
      r.body = nlohmann::json{
          {"issuer", "https://auth.docs.qq.com"},
          {"authorization_endpoint", "https://auth.docs.qq.com/oauth/authorize"},
          {"token_endpoint", "https://auth.docs.qq.com/oauth/token"},
          {"registration_endpoint", "https://auth.docs.qq.com/oauth/register"},
          {"authorization_response_iss_parameter_supported", true},
      }.dump();
      return r;
    }
    r.status = 404;
    return r;
  });

  dsh::compat::McpServerConfig cfg;
  cfg.name = "tencent-docs";
  cfg.transport = "streamable-http";
  cfg.url = "https://docs.qq.com/openapi/mcp";
  cfg.auth_mode = "oauth";
  cfg.oauth_credential_key = "mcp-client/tencent-docs";

  dsh::proto::McpOAuthClient oauth(cfg, http, creds);
  auto meta_res = oauth.discoverMetadata("Bearer realm=\"mcp\", scope=\"docs.read\"", {});
  CHECK(meta_res.ok());
  if (meta_res) {
    const auto& m = meta_res.value();
    CHECK(m.issuer == "https://auth.docs.qq.com");
    CHECK(m.authorization_endpoint == "https://auth.docs.qq.com/oauth/authorize");
    CHECK(m.token_endpoint == "https://auth.docs.qq.com/oauth/token");
    CHECK(m.registration_endpoint == "https://auth.docs.qq.com/oauth/register");
    CHECK(m.resource_uri == "https://docs.qq.com/openapi/mcp");
    CHECK(m.challenge_scope == "docs.read");
    CHECK(m.authorization_response_iss_parameter_supported);
  }

  // 确认路径级 PRM 先命中，不会多余回退探测根路径 PRM
  const auto reqs = http->snapshotRequests();
  CHECK(reqs.size() == 2);
  if (reqs.size() >= 2) {
    CHECK(reqs[0].url == "https://docs.qq.com/.well-known/oauth-protected-resource/openapi/mcp");
    CHECK(reqs[1].url == "https://auth.docs.qq.com/.well-known/oauth-authorization-server");
  }

  // 确认 clientKey 按完整 redirect_uri（含回环端口）隔离
  const std::string ck1 = oauth.computeClientKey(
      "https://docs.qq.com/openapi/mcp", "https://auth.docs.qq.com", "http://127.0.0.1:41001/cb");
  const std::string ck2 = oauth.computeClientKey(
      "https://docs.qq.com/openapi/mcp", "https://auth.docs.qq.com", "http://127.0.0.1:41002/cb");
  CHECK(!ck1.empty() && ck1 != ck2);
  CHECK(dsh::proto::McpOAuthClient::isInsufficientScopeChallenge(
      "Bearer error=\"insufficient_scope\", scope=\"docs.write\""));
  CHECK(!dsh::proto::McpOAuthClient::isInsufficientScopeChallenge("Bearer error=\"invalid_token\""));
}

// -----------------------------------------------------------------------------
// 4. MCP OAuth 交互状态机：完整成功流 + RFC 9207 iss 防伪造 + can_commit 锁内原子取消 + access_denied
// -----------------------------------------------------------------------------
void testMcpOAuthInteractiveSessionStateMachine() {
  TempDir tmp;
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);

  std::atomic<int> reg_calls{0};
  std::atomic<int> tok_calls{0};
  auto makeMockHttp = [&]() {
    return std::make_shared<MockOAuthHttpTransport>(
        [&reg_calls, &tok_calls](const dsh::net::HttpRequest& req) {
          MockOAuthHttpTransport::Response r;
          if (req.url == "https://mcp.oauth.test/rpc") {
            r.status = 401;
            r.headers.emplace_back(
                "WWW-Authenticate",
                "Bearer resource_metadata=\"https://mcp.oauth.test/.well-known/oauth-protected-resource\", scope=\"read\"");
            return r;
          }
          if (req.url == "https://mcp.oauth.test/.well-known/oauth-protected-resource") {
            r.status = 200;
            r.body = nlohmann::json{
                {"resource", "https://mcp.oauth.test/rpc"},
                {"authorization_servers", {"https://auth.oauth.test"}},
            }.dump();
            return r;
          }
          if (req.url == "https://auth.oauth.test/.well-known/oauth-authorization-server") {
            r.status = 200;
            r.body = nlohmann::json{
                {"issuer", "https://auth.oauth.test"},
                {"authorization_endpoint", "https://auth.oauth.test/authorize"},
                {"token_endpoint", "https://auth.oauth.test/token"},
                {"registration_endpoint", "https://auth.oauth.test/register"},
                {"authorization_response_iss_parameter_supported", true},
            }.dump();
            return r;
          }
          if (req.method == "POST" && req.url == "https://auth.oauth.test/register") {
            const int idx = ++reg_calls;
            const auto body = nlohmann::json::parse(req.body);
            r.status = 201;
            r.body = nlohmann::json{
                {"client_id", "dyn-client-" + std::to_string(idx)},
                {"redirect_uris", body["redirect_uris"]},
                {"token_endpoint_auth_method", "none"},
            }.dump();
            return r;
          }
          if (req.method == "POST" && req.url == "https://auth.oauth.test/token") {
            const int idx = ++tok_calls;
            r.status = 200;
            r.body = nlohmann::json{
                {"access_token", "at_live_" + std::to_string(idx)},
                {"refresh_token", "rt_live_" + std::to_string(idx)},
                {"token_type", "Bearer"},
                {"expires_in", 3600},
                {"scope", "read"},
            }.dump();
            return r;
          }
          r.status = 404;
          return r;
        });
  };

  dsh::compat::McpServerConfig cfg;
  cfg.name = "oauth-srv";
  cfg.transport = "streamable-http";
  cfg.url = "https://mcp.oauth.test/rpc";
  cfg.auth_mode = "oauth";
  cfg.oauth_credential_key = "mcp-client/oauth-srv";
  cfg.oauth_scopes = {"read"};

  // Case 4a：完整交互授权 + 伪造 iss 拒绝不中止会话 + 正常回调落盘
  {
    auto http = makeMockHttp();
    std::vector<dsh::proto::McpOAuthPhase> phases;
    std::mutex phase_mu;
    std::thread browser_sim;
    std::string observed_client_key;

    dsh::proto::McpOAuthSession session(
        cfg, http, creds,
        [&](dsh::proto::McpOAuthPhase p, const std::string& auth_url, const std::string&) {
          {
            std::scoped_lock lk(phase_mu);
            phases.push_back(p);
          }
          if (p == dsh::proto::McpOAuthPhase::WaitingBrowser) {
            // 校验动态客户端尚未在等待浏览器阶段提前落盘（防取消遗留孤儿）
            const std::string redir = extractQueryParam(auth_url, "redirect_uri");
            const std::string state = extractQueryParam(auth_url, "state");
            CHECK(extractQueryParam(auth_url, "code_challenge_method") == "S256");
            CHECK(!extractQueryParam(auth_url, "code_challenge").empty());
            dsh::proto::McpOAuthClient helper(cfg, http, creds);
            observed_client_key = helper.computeClientKey(cfg.url, "https://auth.oauth.test", redir);
            auto pre_client = creds->readGrantJsonRecord(observed_client_key);
            CHECK(pre_client.ok() && !pre_client.value().has_value());

            uint16_t port = 0;
            std::string path;
            CHECK(parseLoopbackRedirectUri(redir, port, path));
            browser_sim = std::thread([port, path, state]() {
              // 1) 先发伪造 iss 回调：服务端应拒绝且继续等待合法回调，不误杀会话
              (void)sendLoopbackGet(
                  port, path + "?code=evil_code&state=" + state + "&iss=https%3A%2F%2Fevil.test");
              std::this_thread::sleep_for(std::chrono::milliseconds(20));
              // 2) 再发合法回调
              const std::string ok_resp = sendLoopbackGet(
                  port, path + "?code=good_code&state=" + state + "&iss=https%3A%2F%2Fauth.oauth.test");
              CHECK(ok_resp.find("200 OK") != std::string::npos);
            });
          }
        });

    const auto res = session.run({}, {}, 10'000);
    if (browser_sim.joinable()) browser_sim.join();

    CHECK(res.succeeded());
    CHECK(res.access_token == "at_live_1");
    CHECK(phases.size() == 5);
    if (phases.size() == 5) {
      CHECK(phases[0] == dsh::proto::McpOAuthPhase::Starting);
      CHECK(phases[1] == dsh::proto::McpOAuthPhase::WaitingBrowser);
      CHECK(phases[2] == dsh::proto::McpOAuthPhase::Exchanging);
      CHECK(phases[3] == dsh::proto::McpOAuthPhase::Committing);
      CHECK(phases[4] == dsh::proto::McpOAuthPhase::Succeeded);
    }
    // 成功后 Grant 与伴随动态客户端记录均已落盘
    auto saved_grant = creds->readGrantJsonRecord(cfg.oauth_credential_key);
    CHECK(saved_grant.ok() && saved_grant.value().has_value());
    auto saved_client = creds->readGrantJsonRecord(observed_client_key);
    CHECK(saved_client.ok() && saved_client.value().has_value());
  }

  // Case 4b：Committing 阶段 commitGrant 文件锁内 can_commit 翻转为 false 时，原子放弃写 Grant 并回滚新动态客户端
  {
    TempDir tmp_abort;
    auto abort_creds = std::make_shared<dsh::compat::CredentialStore>(tmp_abort.path);
    auto http = makeMockHttp();
    std::thread browser_sim;
    std::string abort_client_key;
    // 前 3 次外层检查（Exchanging 后、Committing 前、persist 后）均放行，第 4 次在 commitGrant 30s 文件锁内拒绝
    std::atomic<int> guard_calls{0};
    auto can_commit = [&guard_calls]() { return ++guard_calls <= 3; };

    dsh::proto::McpOAuthSession session(
        cfg, http, abort_creds,
        [&](dsh::proto::McpOAuthPhase p, const std::string& auth_url, const std::string&) {
          if (p == dsh::proto::McpOAuthPhase::WaitingBrowser) {
            const std::string redir = extractQueryParam(auth_url, "redirect_uri");
            const std::string state = extractQueryParam(auth_url, "state");
            dsh::proto::McpOAuthClient helper(cfg, http, abort_creds);
            abort_client_key = helper.computeClientKey(cfg.url, "https://auth.oauth.test", redir);
            uint16_t port = 0;
            std::string path;
            CHECK(parseLoopbackRedirectUri(redir, port, path));
            browser_sim = std::thread([port, path, state]() {
              (void)sendLoopbackGet(
                  port, path + "?code=abort_code&state=" + state + "&iss=https%3A%2F%2Fauth.oauth.test");
            });
          }
        });

    const auto res = session.run({}, {}, 10'000, can_commit);
    if (browser_sim.joinable()) browser_sim.join();

    CHECK(res.cancelled());
    CHECK(guard_calls.load() == 4);
    auto g = abort_creds->readGrantJsonRecord(cfg.oauth_credential_key);
    CHECK(g.ok() && !g.value().has_value());
    auto c = abort_creds->readGrantJsonRecord(abort_client_key);
    CHECK(c.ok() && !c.value().has_value());
  }

  // Case 4c：用户浏览器拒绝（error=access_denied）返回 Cancelled 且不残留任何记录
  {
    TempDir tmp_deny;
    auto deny_creds = std::make_shared<dsh::compat::CredentialStore>(tmp_deny.path);
    auto http = makeMockHttp();
    std::thread browser_sim;

    dsh::proto::McpOAuthSession session(
        cfg, http, deny_creds,
        [&](dsh::proto::McpOAuthPhase p, const std::string& auth_url, const std::string&) {
          if (p == dsh::proto::McpOAuthPhase::WaitingBrowser) {
            const std::string redir = extractQueryParam(auth_url, "redirect_uri");
            const std::string state = extractQueryParam(auth_url, "state");
            uint16_t port = 0;
            std::string path;
            CHECK(parseLoopbackRedirectUri(redir, port, path));
            browser_sim = std::thread([port, path, state]() {
              (void)sendLoopbackGet(
                  port, path + "?error=access_denied&state=" + state + "&iss=https%3A%2F%2Fauth.oauth.test");
            });
          }
        });

    const auto res = session.run({}, {}, 10'000);
    if (browser_sim.joinable()) browser_sim.join();
    CHECK(res.cancelled());
    auto g = deny_creds->readGrantJsonRecord(cfg.oauth_credential_key);
    CHECK(g.ok() && !g.value().has_value());
  }
}

// -----------------------------------------------------------------------------
// 5. MCP OAuth 被动解析、绑定校验、锁内自动刷新、401 双重检查复用与 clearGrantOnly
// -----------------------------------------------------------------------------
void testMcpOAuthPassiveResolutionAndRefresh() {
  TempDir tmp;
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);

  std::atomic<bool> fail_refresh_with_invalid_grant{false};
  auto http = std::make_shared<MockOAuthHttpTransport>(
      [&fail_refresh_with_invalid_grant](const dsh::net::HttpRequest& req) {
        MockOAuthHttpTransport::Response r;
        if (req.method == "POST" && req.url == "https://auth.passive.test/token") {
          if (fail_refresh_with_invalid_grant.load()) {
            r.status = 400;
            r.body = R"({"error":"invalid_grant"})";
            return r;
          }
          r.status = 200;
          r.body = nlohmann::json{
              {"access_token", "at_refreshed_2"},
              {"refresh_token", "rt_refreshed_2"},
              {"token_type", "Bearer"},
              {"expires_in", 7200},
          }.dump();
          return r;
        }
        r.status = 404;
        return r;
      });

  dsh::compat::McpServerConfig cfg;
  cfg.name = "passive-srv";
  cfg.transport = "streamable-http";
  cfg.url = "https://mcp.passive.test/rpc";
  cfg.auth_mode = "oauth";
  cfg.oauth_credential_key = "mcp-client/passive-srv";
  cfg.oauth_scopes = {"read"};

  dsh::proto::McpOAuthClient oauth(cfg, http, creds);
  dsh::proto::McpOAuthMetadata meta;
  meta.issuer = "https://auth.passive.test";
  meta.authorization_endpoint = "https://auth.passive.test/authorize";
  meta.token_endpoint = "https://auth.passive.test/token";
  meta.resource_uri = cfg.url;

  const std::string client_key =
      oauth.computeClientKey(cfg.url, meta.issuer, "http://127.0.0.1:45555/cb");

  // 写入伴随动态客户端记录 + 有效 Grant
  dsh::proto::McpOAuthClientInfo cinfo;
  cinfo.client_id = "cid-passive";
  cinfo.client_key = client_key;
  cinfo.issuer = meta.issuer;
  cinfo.redirect_uris = {"http://127.0.0.1:45555/cb"};
  cinfo.token_endpoint_auth_method = "none";
  cinfo.dynamically_registered = true;
  cinfo.pending_persist = true;
  CHECK(oauth.persistDynamicClientInfo(cinfo).ok());

  const nlohmann::json initial_tok = {
      {"access_token", "at_initial_1"},
      {"refresh_token", "rt_initial_1"},
      {"token_type", "Bearer"},
      {"expires_in", 3600},
      {"scope", "read"},
  };
  CHECK(oauth.commitGrant(meta, cinfo.client_id, client_key, initial_tok).ok());

  // 1) 未过期直接零网络命中缓存
  http->clearRequests();
  const auto r_cached = oauth.resolveAccessTokenPassive();
  CHECK(r_cached.ok() && r_cached.access_token == "at_initial_1");
  CHECK(http->snapshotRequests().empty());

  // 2) 配置 scopes 变更后触发 Binding 失配
  {
    auto scope_cfg = cfg;
    scope_cfg.oauth_scopes = {"read", "admin"};
    dsh::proto::McpOAuthClient scope_oauth(scope_cfg, http, creds);
    const auto r_bind = scope_oauth.resolveAccessTokenPassive();
    CHECK(!r_bind.ok() && r_bind.reason == dsh::proto::McpAuthorizationReason::Binding);
  }

  // 3) 过期且有 refresh_token：自动在锁内刷新并落盘新令牌
  CHECK(creds->modifyGrantJsonRecord(
      cfg.oauth_credential_key,
      [](const std::optional<nlohmann::json>& cur) -> dsh::Result<std::optional<nlohmann::json>> {
        auto j = cur.value();
        j["expiresAt"] = 1000LL;
        return std::optional<nlohmann::json>(std::move(j));
      }).ok());
  http->clearRequests();
  const auto r_ref = oauth.resolveAccessTokenPassive();
  CHECK(r_ref.ok() && r_ref.access_token == "at_refreshed_2");
  CHECK(http->snapshotRequests().size() == 1);

  // 4) 401 refreshOnUnauthorizedPassive 双重检查：若传入旧令牌而磁盘已被并发刷新，零网络直接复用新令牌
  http->clearRequests();
  const auto r_reused = oauth.refreshOnUnauthorizedPassive("at_initial_1");
  CHECK(r_reused.ok() && r_reused.access_token == "at_refreshed_2");
  CHECK(http->snapshotRequests().empty());

  // 5) 401 针对当前新令牌刷新遇到 invalid_grant -> 返回 Rejected
  fail_refresh_with_invalid_grant.store(true);
  const auto r_rej = oauth.refreshOnUnauthorizedPassive("at_refreshed_2");
  CHECK(!r_rej.ok() && r_rej.reason == dsh::proto::McpAuthorizationReason::Rejected);

  // 6) 过期且无 refresh_token -> 返回 Expired（绝不发网也不弹浏览器）
  CHECK(creds->modifyGrantJsonRecord(
      cfg.oauth_credential_key,
      [](const std::optional<nlohmann::json>& cur) -> dsh::Result<std::optional<nlohmann::json>> {
        auto j = cur.value();
        j["expiresAt"] = 1000LL;
        j["tokens"].erase("refresh_token");
        return std::optional<nlohmann::json>(std::move(j));
      }).ok());
  const auto r_exp = oauth.resolveAccessTokenPassive();
  CHECK(!r_exp.ok() && r_exp.reason == dsh::proto::McpAuthorizationReason::Expired);

  // 7) clearGrantOnly 仅删 Grant 记录，严格保留伴随动态客户端记录
  CHECK(oauth.clearGrantOnly().ok());
  const auto insp = dsh::proto::McpOAuthClient::inspectGrantStatus(cfg, *creds);
  CHECK(!insp.has_grant && insp.reason == dsh::proto::McpAuthorizationReason::Missing);
  const auto kept_client = creds->readGrantJsonRecord(client_key);
  CHECK(kept_client.ok() && kept_client.value().has_value());
}

// -----------------------------------------------------------------------------
// 6. Antigravity 第五来源：定位、空文件、字段白名单与类型阻断、跨源冲突与已持有跳过
// -----------------------------------------------------------------------------
void testMcpImporterAntigravityAndHeldSkip() {
  using proto::McpImportSource;
  TempDir tmp;
  const auto ag_path = tmp.path / "antigravity_mcp_config.json";
  const auto missing = tmp.path / "missing_config.json";

  auto path_utf8 = [](const std::filesystem::path& p) {
#if defined(_WIN32)
    return dsh::utf::wideToUtf8(p.wstring());
#else
    return p.string();
#endif
  };
  auto expected_ag_path = [](const std::filesystem::path& base) {
    return std::filesystem::absolute(base / ".gemini" / "config" / "mcp_config.json").lexically_normal();
  };

  // 1) 定位：HOME 优先，其次 USERPROFILE，最后回退用户主目录；不读 Antigravity 专属变量
  const auto home_named = tmp.path / "home_named";
  const auto profile = tmp.path / "profile";
  {
    dsh::test::ScopedEnvVar home_var("HOME", path_utf8(home_named));
    dsh::test::ScopedEnvVar up_var("USERPROFILE", path_utf8(profile));
    dsh::test::ScopedEnvVar codex_var("CODEX_HOME", path_utf8(tmp.path / "codex"));
    CHECK(proto::locateExternalMcpConfig(McpImportSource::Antigravity) == expected_ag_path(home_named));
  }
  {
    dsh::test::ScopedEnvVar home_var("HOME", " \t");
    dsh::test::ScopedEnvVar up_var("USERPROFILE", path_utf8(profile));
    CHECK(proto::locateExternalMcpConfig(McpImportSource::Antigravity) == expected_ag_path(profile));
  }
  {
    const auto dsh_home = tmp.path / "home_fallback_dsh";
    dsh::test::ScopedEnvVar dsh_var("DSH_HOME", path_utf8(dsh_home));
    dsh::test::ScopedEnvVar home_var("HOME", "");
    dsh::test::ScopedEnvVar up_var("USERPROFILE", " ");
    CHECK(proto::locateExternalMcpConfig(McpImportSource::Antigravity) ==
          expected_ag_path(dsh_home.parent_path()));
  }

  auto scan_ag = [&](std::string_view text) {
    writeTextFile(ag_path, text);
    return proto::discoverAllExternalMcpServers({}, {}, "hmac-key", missing, missing, missing, missing, ag_path);
  };
  auto scan_entries = [&](std::string_view entries) {
    return scan_ag(std::string("{\"mcpServers\":{") + std::string(entries) + "}}");
  };

  // 2) 空文件与无服务器文档合法为 0 项；非法 JSON 或非对象文档归语法错误且严格脱敏
  for (const std::string_view text : {std::string_view(""), std::string_view(" \n\t"),
                                      std::string_view("\xEF\xBB\xBF \n"), std::string_view("{}"),
                                      std::string_view(R"({"plugins":{}})"),
                                      std::string_view(R"({"mcpServers":null})"),
                                      std::string_view(R"({"mcpServers":{}})")}) {
    const auto scan = scan_ag(text);
    CHECK(scan.antigravity.state == proto::McpImportFileState::Read);
    CHECK(scan.antigravity.items.empty() && scan.antigravity.resolved.empty());
    CHECK(scan.antigravity.held_count == 0);
  }
  for (const std::string_view text : {std::string_view(R"({ "mcpServers": )"), std::string_view("[]"),
                                      std::string_view("null"), std::string_view(R"({"mcpServers":[]})"),
                                      std::string_view(R"({"mcpServers":"x"})")}) {
    const auto scan = scan_ag(text);
    CHECK(scan.antigravity.state == proto::McpImportFileState::UnreadableSyntax);
    CHECK(scan.antigravity.access_error.empty());
    CHECK(scan.antigravity.items.empty() && scan.antigravity.resolved.empty());
  }
  {
    const auto scan = scan_ag("\xEF\xBB\xBF{\"mcpServers\":{\"docs\":{\"command\":\"npx\"}}}");
    CHECK(scan.antigravity.state == proto::McpImportFileState::Read);
    CHECK(scan.antigravity.items.size() == 1 && scan.antigravity.items[0].importable() &&
          scan.antigravity.items[0].transport == "stdio");
  }

  // 3) command 优先于 URL，url 优先于 serverUrl；白名单之外字段（env/headers/oauth 等）不泄露
  const auto mixed = scan_ag(R"JSON({
    "mcpServers": {
      "files": {
        "command": "npx",
        "args": ["-y", "server-filesystem", "/tmp"],
        "cwd": "/work/app",
        "env": {"MODE": "fast", "API_TOKEN": "literal-token"},
        "disabledTools": ["write_file"],
        "timeoutSeconds": 60
      },
      "docs": {
        "url": "https://docs.example/mcp",
        "headers": {"Authorization": "Bearer abc123"},
        "oauth": {"clientId": "client-1", "clientSecret": "s-live-secret"},
        "authProviderType": "google_credentials"
      },
      "wiki": {"serverUrl": "https://wiki.example/mcp", "disabled": true},
      "both": {"url": "https://docs.example/mcp", "serverUrl": "https://wiki.example/mcp"},
      "cmd_both": {"command": "npx", "url": "https://docs.example/mcp", "serverUrl": "https://wiki.example/mcp"}
    }
  })JSON");
  CHECK(mixed.antigravity.state == proto::McpImportFileState::Read);
  CHECK(mixed.antigravity.items.size() == 5 && mixed.antigravity.resolved.size() == 5);
  if (mixed.antigravity.items.size() == 5 && mixed.antigravity.resolved.size() == 5) {
    const char* names[] = {"files", "docs", "wiki", "both", "cmd_both"};
    for (size_t i = 0; i < 5; ++i) CHECK(mixed.antigravity.items[i].name == names[i]);

    const auto& f = mixed.antigravity.resolved[0];
    CHECK(f.preview.importable() && f.preview.source == McpImportSource::Antigravity &&
          f.preview.transport == "stdio");
    CHECK(f.preview.stdio_command_line == "npx -y server-filesystem /tmp");
    CHECK(f.draft.has_value());
    if (f.draft) {
      CHECK(f.draft->command == "npx" && f.draft->args.size() == 3 && f.draft->args[2] == "/tmp");
      CHECK(f.draft->cwd == "/work/app" && f.draft->auth == "none");
    }
    CHECK(f.server.has_value() && f.server->env.empty() && f.server->headers.empty());

    const auto& d = mixed.antigravity.resolved[1];
    CHECK(d.preview.importable() && d.preview.transport == "streamable-http");
    CHECK(d.draft.has_value() && d.draft->url == "https://docs.example/mcp");
    CHECK(d.server.has_value() && d.server->headers.empty() && d.server->env.empty());

    CHECK(mixed.antigravity.items[2].in_source_disabled);
    CHECK(mixed.antigravity.items[2].importable() &&
          mixed.antigravity.resolved[2].draft.has_value() &&
          mixed.antigravity.resolved[2].draft->url == "https://wiki.example/mcp");
    CHECK(mixed.antigravity.resolved[3].draft.has_value() &&
          mixed.antigravity.resolved[3].draft->url == "https://docs.example/mcp");
    CHECK(mixed.antigravity.items[4].transport == "stdio" &&
          mixed.antigravity.resolved[4].draft.has_value() &&
          mixed.antigravity.resolved[4].draft->command == "npx" &&
          mixed.antigravity.resolved[4].draft->args.empty() &&
          mixed.antigravity.resolved[4].draft->cwd.empty());
  }

  // 4) 字段类型错误按读取顺序记录首个错误字段；blocked 条目强制未停用
  struct BlockCase {
    const char* entry;
    const char* detail;
  };
  const BlockCase blocked_cases[] = {
      {R"JSON("docs":{})JSON", "command"},
      {R"JSON("docs":{"disabled":true})JSON", "command"},
      {R"JSON("docs":{"command":["npx"]})JSON", "command"},
      {R"JSON("docs":{"command":5,"url":"https://docs.example/mcp"})JSON", "command"},
      {R"JSON("docs":{"url":["x"]})JSON", "url"},
      {R"JSON("docs":{"url":5,"serverUrl":"https://docs.example/mcp"})JSON", "url"},
      {R"JSON("docs":{"serverUrl":5})JSON", "serverUrl"},
      {R"JSON("docs":{"url":"https://docs.example/mcp","disabled":0})JSON", "disabled"},
      {R"JSON("docs":{"command":"npx","args":"x"})JSON", "args"},
      {R"JSON("docs":{"command":"npx","args":["x",5]})JSON", "args"},
      {R"JSON("docs":{"command":"npx","cwd":5})JSON", "cwd"},
      {R"JSON("docs":{"command":"npx","disabled":"yes","args":5})JSON", "disabled"},
      {R"JSON("docs":"npx")JSON", "mcpServers.docs"},
      {R"JSON("docs":["npx"])JSON", "mcpServers.docs"},
      {R"JSON("docs":null)JSON", "mcpServers.docs"},
  };
  for (const auto& c : blocked_cases) {
    const auto scan = scan_entries(c.entry);
    CHECK(scan.antigravity.state == proto::McpImportFileState::Read);
    CHECK(scan.antigravity.items.size() == 1);
    if (scan.antigravity.items.size() == 1) {
      const auto& item = scan.antigravity.items[0];
      CHECK(item.name == "docs" && !item.importable());
      CHECK(item.blocked.has_value());
      if (item.blocked) {
        CHECK(item.blocked->kind == "entry");
        CHECK(item.blocked->detail == c.detail);
      }
      CHECK(!item.in_source_disabled);
    }
  }

  // 5) 未被读取的备选字段类型错误不阻断：command 优先时忽略 url/serverUrl，url 有效时忽略 serverUrl
  struct ValidCase {
    const char* entry;
    const char* transport;
    const char* url;
  };
  const ValidCase valid_cases[] = {
      {R"JSON("docs":{"command":"npx","url":5})JSON", "stdio", ""},
      {R"JSON("docs":{"command":"npx","serverUrl":5})JSON", "stdio", ""},
      {R"JSON("docs":{"url":"https://docs.example/mcp","serverUrl":5})JSON", "streamable-http",
       "https://docs.example/mcp"},
      {R"JSON("docs":{"serverUrl":"https://wiki.example/mcp","disabled":false})JSON", "streamable-http",
       "https://wiki.example/mcp"},
  };
  for (const auto& c : valid_cases) {
    const auto scan = scan_entries(c.entry);
    CHECK(scan.antigravity.items.size() == 1);
    if (scan.antigravity.items.size() == 1) {
      CHECK(scan.antigravity.items[0].importable() && scan.antigravity.items[0].transport == c.transport);
      CHECK(scan.antigravity.resolved.size() == 1 && scan.antigravity.resolved[0].draft.has_value());
      if (scan.antigravity.resolved.size() == 1 && scan.antigravity.resolved[0].draft) {
        CHECK(scan.antigravity.resolved[0].draft->url == c.url);
      }
    }
  }

  // 6) 已持有跳过：同名且核心连接字段一致的可编辑行不入列表并计入 held_count；核心字段不同仍参与撞名阻断
  writeTextFile(ag_path, R"JSON({"mcpServers":{
    "files":{"command":"npx","args":["-y","server-filesystem","/tmp"],"cwd":"/work/app"},
    "docs":{"url":"https://docs.example/mcp"},
    "changed":{"command":"node"}
  }})JSON");
  dsh::compat::McpServerConfig held_files;
  held_files.name = "Files";
  held_files.transport = "stdio";
  held_files.command = "npx";
  held_files.args = {"-y", "server-filesystem", "/tmp"};
  held_files.cwd = "/work/app";
  dsh::compat::McpServerConfig held_docs;
  held_docs.name = "docs";
  held_docs.transport = "streamable-http";
  held_docs.url = "https://docs.example/mcp";
  dsh::compat::McpServerConfig changed_row;
  changed_row.name = "changed";
  changed_row.transport = "stdio";
  changed_row.command = "other";
  const auto held_scan = proto::discoverAllExternalMcpServers(
      {held_files, held_docs, changed_row}, {}, "hmac-key", missing, missing, missing, missing, ag_path);
  CHECK(held_scan.antigravity.state == proto::McpImportFileState::Read);
  CHECK(held_scan.antigravity.held_count == 2);
  CHECK(held_scan.antigravity.items.size() == 1 && held_scan.antigravity.resolved.size() == 1);
  if (held_scan.antigravity.items.size() == 1) {
    const auto& item = held_scan.antigravity.items[0];
    CHECK(item.name == "changed" && !item.importable() && item.blocked.has_value());
    if (item.blocked) {
      CHECK(item.blocked->kind == "name-taken" && item.blocked->detail == "changed");
    }
  }

  // 7) 跨源同名冲突与默认勾选：Codex 先占用默认项，Antigravity 同名项标冲突且不默认勾选
  const auto codex_path = tmp.path / "codex.toml";
  writeTextFile(codex_path,
                "[mcp_servers.shared_srv]\n"
                "command = \"npx\"\n"
                "args = [\"-y\", \"@demo/srv\"]\n"
                "[mcp_servers.codex_only]\n"
                "command = \"node\"\n");
  writeTextFile(ag_path, R"JSON({
    "mcpServers": {
      "shared_srv": {"url": "https://docs.example/mcp"},
      "antigravity_only": {"serverUrl": "https://wiki.example/mcp"},
      "off_srv": {"command": "node", "disabled": true},
      "bad_srv": {"url": 5}
    }
  })JSON");
  const auto all_scan = proto::discoverAllExternalMcpServers(
      {}, {}, "hmac-key", codex_path, tmp.path / "missing_claude.json", tmp.path / "missing_kimi.json",
      tmp.path / "missing_zcode.json", ag_path);
  CHECK(all_scan.codex.state == proto::McpImportFileState::Read);
  CHECK(all_scan.antigravity.state == proto::McpImportFileState::Read);
  auto find_preview = [](const proto::McpImportSourceScan& s,
                         std::string_view name) -> const proto::McpImportPreviewItem* {
    for (const auto& item : s.items) {
      if (item.name == name) return &item;
    }
    return nullptr;
  };
  const auto* cx_shared = find_preview(all_scan.codex, "shared_srv");
  CHECK(cx_shared != nullptr);
  if (cx_shared) CHECK(cx_shared->same_name_conflict && cx_shared->default_selected);
  const auto* ag_shared = find_preview(all_scan.antigravity, "shared_srv");
  CHECK(ag_shared != nullptr);
  if (ag_shared) {
    CHECK(ag_shared->same_name_conflict && !ag_shared->default_selected);
    CHECK(ag_shared->source == McpImportSource::Antigravity);
    CHECK(ag_shared->id == R"JSON(["antigravity",null,"shared_srv"])JSON");
  }
  CHECK(proto::mcpImportSourceName(McpImportSource::Antigravity) == "antigravity");
  const auto* ag_only = find_preview(all_scan.antigravity, "antigravity_only");
  CHECK(ag_only != nullptr);
  if (ag_only) CHECK(ag_only->importable() && !ag_only->same_name_conflict && ag_only->default_selected);
  const auto* ag_off = find_preview(all_scan.antigravity, "off_srv");
  CHECK(ag_off != nullptr);
  if (ag_off) CHECK(ag_off->importable() && ag_off->in_source_disabled && !ag_off->default_selected);
  const auto* ag_bad = find_preview(all_scan.antigravity, "bad_srv");
  CHECK(ag_bad != nullptr);
  if (ag_bad) {
    CHECK(!ag_bad->importable() && ag_bad->blocked.has_value() && ag_bad->blocked->detail == "url" &&
          !ag_bad->default_selected);
  }
}

}  // namespace

int main() {
#if defined(_WIN32)
  WSADATA wsa{};
  (void)WSAStartup(MAKEWORD(2, 2), &wsa);
#endif

  testCordisLayeredMergeAndUneditablePreservation();
  testConfigStoreOptimisticRevisionAndExternalReload();
  testMcpOAuthMetadataDiscoveryAndClientKeyIsolation();
  testMcpOAuthInteractiveSessionStateMachine();
  testMcpOAuthPassiveResolutionAndRefresh();
  testMcpImporterAntigravityAndHeldSkip();

#if defined(_WIN32)
  WSACleanup();
#endif

  if (g_failures == 0) {
    std::cout << "[PASS] All Connectors cordis.patch.yml & MCP OAuth tests passed!\n";
    return 0;
  }
  std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
  return 1;
}
