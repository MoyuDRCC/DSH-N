#pragma once

#include <string>
#include <utility>
#include <vector>

namespace dsh::account {

// 返回当前客户端平台标识（对齐原版 deepseek-account/src/client-identity.ts）
inline const char* clientPlatformHeaderValue(bool is_desktop = true) noexcept {
  if (!is_desktop) return "web";
#if defined(_WIN32)
  return "desktop-win";
#elif defined(__APPLE__)
  return "desktop-mac";
#elif defined(__linux__)
  return "desktop-linux";
#else
  return "web";
#endif
}

// 构造 DeepSeek 账号与平台接口共用的客户端身份头（x-client-platform / x-client-version）
inline std::vector<std::pair<std::string, std::string>> clientIdentityHeaders(bool is_desktop = true) {
  const char* app_ver =
#ifdef DSH_APP_VERSION
      DSH_APP_VERSION;
#else
      "0.3.0-rc.2";
#endif
  return {
      {"x-client-platform", clientPlatformHeaderValue(is_desktop)},
      {"x-client-version", app_ver},
  };
}

}  // namespace dsh::account
