#include "account/deepseek_account.h"
#include "account/loopback_callback.h"
#include "base/crypto.h"
#include "compat/credentials.h"
#include "llm/provider.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                   \
  do {                                                                                \
    if (!(cond)) {                                                                    \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " #cond << '\n'; \
      ++g_failures;                                                                   \
    }                                                                                 \
  } while (0)

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    path = std::filesystem::temp_directory_path() /
           ("dsh_acc_test_" + dsh::crypto::randomUuidV4().substr(0, 8));
    std::filesystem::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

class MockHttpTransport final : public dsh::net::IHttpTransport {
public:
  dsh::net::HttpRequest last_req;
  int next_status = 200;
  std::string next_body;

  dsh::Result<dsh::net::HttpResponseMeta> sendStream(
      const dsh::net::HttpRequest& req,
      dsh::net::ByteSink on_chunk,
      std::stop_token) override {
    last_req = req;
    if (!next_body.empty() && on_chunk) {
      on_chunk(next_body);
    }
    dsh::net::HttpResponseMeta meta;
    meta.status_code = next_status;
    return meta;
  }
};

void testPkceRfc7636AndGrantYamlRoundTrip() {
  // RFC 7636 Appendix B 标准 S256 测试向量校验
  const std::string_view rfc_verifier = "dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk";
  CHECK(dsh::crypto::sha256Base64Url(rfc_verifier) == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM");
  CHECK(dsh::crypto::constantTimeEquals("state-abc-123", "state-abc-123"));
  CHECK(!dsh::crypto::constantTimeEquals("state-abc-123", "state-abc-124"));
  CHECK(!dsh::crypto::constantTimeEquals("short", "longer"));

  // 验证与原版 dsh .credentials.yaml 完全一致的多记录共存与无损修改
  TempDir tmp;
  {
    std::ofstream out(tmp.path / ".credentials.yaml");
    out << "version: 1\n"
           "records:\n"
           "  client-connection/browser-session:\n"
           "    kind: grant\n"
           "    payload:\n"
           "      version: 1\n"
           "      secret: keep-browser-secret\n"
           "  deepseek-account-platform/default:\n"
           "    kind: grant\n"
           "    payload:\n"
           "      version: 1\n"
           "      token: existing-dsh-token-64\n"
           "      issuer: https://platform.deepseek.com\n"
           "refs:\n"
           "  DEEPSEEK_API_KEY: sk-existing-ref\n";
  }

  dsh::compat::CredentialStore cs(tmp.path);
  auto grant = cs.readGrantRecord("deepseek-account-platform/default");
  CHECK(grant.ok() && grant.value().has_value());
  CHECK(grant.value()->at("version") == "1");
  CHECK(grant.value()->at("token") == "existing-dsh-token-64");
  CHECK(grant.value()->at("issuer") == "https://platform.deepseek.com");

  // 写入 device 记录不应破坏 default 记录、browser-session 或 refs
  CHECK(cs.writeGrantRecord("deepseek-account-platform/device", {{"id", "uuid-dev-1"}}).ok());
  auto dev = cs.readGrantRecord("deepseek-account-platform/device");
  CHECK(dev.ok() && dev.value().has_value() && dev.value()->at("id") == "uuid-dev-1");
  CHECK(cs.readGrantRecord("client-connection/browser-session").value().has_value());
  CHECK(cs.resolve("DEEPSEEK_API_KEY").value()->secret.expose() == "sk-existing-ref");

  // 删除账号授权记录后，refs 下的手动 API Key 与其他记录仍完好保留
  CHECK(cs.deleteRecord("deepseek-account-platform/default").ok());
  CHECK(!cs.readGrantRecord("deepseek-account-platform/default").value().has_value());
  CHECK(cs.readGrantRecord("client-connection/browser-session").value().has_value());
  CHECK(cs.resolve("DEEPSEEK_API_KEY").value()->secret.expose() == "sk-existing-ref");
}

void testAccountDetailsAndDualTrackAuth() {
  TempDir tmp;
  auto creds = std::make_shared<dsh::compat::CredentialStore>(tmp.path);
  auto transport = std::make_shared<MockHttpTransport>();
  auto acc = std::make_shared<dsh::account::DeepSeekAccountService>(transport, creds);

  CHECK(!acc->snapshot().signed_in);
  CHECK(creds->writeGrantRecord(dsh::account::kAccountGrantKey,
                                {{"version", "1"},
                                 {"token", "tok_live_test_12345"},
                                 {"issuer", "https://platform.deepseek.com"}})
            .ok());
  CHECK(acc->syncFromCredentialsStore());

  // 校验平台资料与双币种钱包解析
  const auto prof_env = dsh::account::DeepSeekAccountService::unwrapPlatformEnvelope(
      200,
      R"({"code":0,"data":{"biz_code":0,"biz_data":{"id":"u-100","mobile":"138****8888","id_profile":{"name":"Alice","picture":"https://platform.deepseek.com/avatar.png"}}}})",
      true);
  CHECK(prof_env.ok());
  const auto prof = dsh::account::DeepSeekAccountService::parseProfilePayload(prof_env.value());
  CHECK(prof.has_value() && prof->name == "Alice" && prof->contact == "138****8888");

  const auto bal_env = dsh::account::DeepSeekAccountService::unwrapPlatformEnvelope(
      200,
      R"({"code":0,"data":{"biz_code":0,"biz_data":{"normal_wallets":[{"currency":"CNY","balance":"58.20"},{"currency":"USD","balance":"2.50"}],"bonus_wallets":[{"currency":"CNY","balance":"10.00"}]}}})",
      true);
  CHECK(bal_env.ok());
  const auto bal = dsh::account::DeepSeekAccountService::parseBalancePayload(bal_env.value());
  CHECK(bal.has_value() && bal->normal_wallets.size() == 2 && bal->bonus_wallets.size() == 1);
  CHECK(bal->normal_wallets[0].balance == "58.20");
  CHECK(dsh::account::DeepSeekAccountService::formatBalance("7.7165016800000000", "CNY") == "¥7.71");
  CHECK(dsh::account::DeepSeekAccountService::formatBalance("0.0042", "CNY") == "<¥0.01");
  CHECK(dsh::account::DeepSeekAccountService::formatBalance("0", "USD") == "$0.00");
  CHECK(dsh::account::DeepSeekAccountService::formatBalance("12345.6", "CNY") == "¥12,345.60");

  // 验证官方推理路由无 DEEPSEEK_API_KEY 时自动附加 x-dsh-auth-token，且自定义第三方中转绝不泄漏账号令牌
  dsh::llm::ProviderRegistry reg(transport, creds, acc);
  CHECK(reg.routeUsesAccountBilling("deepseek-account"));
  CHECK(reg.routeUsesAccountBilling("deepseek-official"));

  dsh::llm::GenerateRequest gen_req;
  gen_req.selection.provider = "deepseek-official";
  gen_req.selection.model = "deepseek-chat";
  transport->next_status = 200;
  transport->next_body =
      "event: content_block_delta\n"
      "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"ok\"}}\n\n"
      "event: message_delta\n"
      "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"}}\n\n";
  CHECK(reg.find("deepseek-official")->generateStream(gen_req, [](const auto&) {}, {}).ok());

  bool found_dsh_header = false;
  for (const auto& [hk, hv] : transport->last_req.headers) {
    if (hk == "x-dsh-auth-token" && hv == "tok_live_test_12345") found_dsh_header = true;
    CHECK(hk != "Authorization");
  }
  CHECK(found_dsh_header);

  // 第三方自定义中转站即使配置相同 env 也绝不可携带官方账号令牌
  dsh::compat::ModelRouteProfile third_party;
  third_party.provider_id = "custom-relay";
  third_party.protocol = "openai-completions";
  third_party.base_url = "https://relay.example.com/v1";
  third_party.api_key_env = "RELAY_UNSET_KEY";
  third_party.models = {dsh::compat::ModelDefinition{"deepseek-chat", "Chat"}};
  dsh::compat::NativeUiConfig ui_cfg;
  ui_cfg.custom_providers.push_back(third_party);
  reg.loadFromConfig(ui_cfg);
  auto relay_res = reg.find("custom-relay")->generateStream(gen_req, [](const auto&) {}, {});
  CHECK(!relay_res.ok() && relay_res.error().code == "MISSING_CREDENTIAL");

  // 模拟 40003 令牌失效：应自动擦除本地过期 grant 并通知过期回调
  bool expired_notified = false;
  acc->setOnSessionExpired([&]() { expired_notified = true; });
  transport->next_status = 403;
  transport->next_body = R"({"code":40003,"msg":"token expired"})";
  auto exp_res = reg.find("deepseek-account")->generateStream(gen_req, [](const auto&) {}, {});
  CHECK(!exp_res.ok() && exp_res.error().code == "ACCOUNT_EXPIRED");
  CHECK(expired_notified);
  CHECK(!acc->snapshot().signed_in);
}

void testLoopbackCallbackHandshake() {
  dsh::account::LoopbackCallbackServer srv;
  CHECK(srv.start().ok());
  CHECK(srv.port() > 0);
  const uint16_t port = srv.port();

  std::jthread client_thread([port]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
#if defined(_WIN32)
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
#else
    int s = ::socket(AF_INET, SOCK_STREAM, 0);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
      const std::string req =
          "GET /oauth/callback?code=auth_code_xyz&state=expected_state_99 HTTP/1.1\r\n"
          "Host: 127.0.0.1:" + std::to_string(port) + "\r\n\r\n";
      ::send(s, req.data(), static_cast<int>(req.size()), 0);
      char resp[512]{};
      ::recv(s, resp, sizeof(resp) - 1, 0);
      CHECK(std::string_view(resp).find("302 Found") != std::string_view::npos);
    }
#if defined(_WIN32)
    ::closesocket(s);
#else
    ::close(s);
#endif
  });

  std::stop_source stop;
  auto code = srv.waitForCode("expected_state_99", 3000, stop.get_token());
  CHECK(code.ok() && code.value() == "auth_code_xyz");
  srv.respondRedirect("https://platform.deepseek.com/dsh/authorized?login_source=desktop");
}

}  // namespace

int main() {
  testPkceRfc7636AndGrantYamlRoundTrip();
  testAccountDetailsAndDualTrackAuth();
  testLoopbackCallbackHandshake();

  if (g_failures > 0) {
    std::cerr << g_failures << " account test(s) failed.\n";
    return 1;
  }
  std::cout << "All account & PKCE tests passed.\n";
  return 0;
}
