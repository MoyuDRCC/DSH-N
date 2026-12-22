#pragma once

#include "compat/authorization.h"
#include "compat/credentials.h"
#include "net/http_transport.h"

#include <optional>
#include <string_view>

namespace dsh::llm {

// 注册 pi-ai OAuth provider 的登录 flow（对齐 rc.4 llm-pi-ai/login.ts 与 pi-ai 各 provider 的 login 实现）。
// 每个 flow 以凭据记录键 llm-pi-ai/<providerId> 注册，登录成功后由 AuthorizationSession::commit 写入 grant。
void registerPiAiLoginFlows(compat::AuthorizationService& auth, net::IHttpTransport& transport);

// 读取 OAuth 登录写入的 grant 记录（records.llm-pi-ai/<provider>），返回 access 令牌。
// 未登录、非 oauth 记录或缺少 access → nullopt。
// 令牌临近过期（<5 分钟）且给了 transport 时在记录锁内刷新并写回（copilot / codex）。
Result<std::optional<std::string>> oauthGrantAccessToken(compat::CredentialStore& store,
                                                         std::string_view provider_id,
                                                         net::IHttpTransport* transport = nullptr,
                                                         std::stop_token stop = {});

}  // namespace dsh::llm
