#pragma once

#include "compat/authorization.h"
#include "net/http_transport.h"

namespace dsh::llm {

// 注册 pi-ai OAuth provider 的登录 flow（对齐 rc.4 llm-pi-ai/login.ts 与 pi-ai 各 provider 的 login 实现）。
// 每个 flow 以凭据记录键 llm-pi-ai/<providerId> 注册，登录成功后由 AuthorizationSession::commit 写入 grant。
void registerPiAiLoginFlows(compat::AuthorizationService& auth, net::IHttpTransport& transport);

}  // namespace dsh::llm
