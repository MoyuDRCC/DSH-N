#pragma once

#include "base/result.h"
#include "net/http_transport.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::account {

inline constexpr std::string_view kDefaultPlatformOrigin = "https://platform.deepseek.com";
inline constexpr std::string_view kDefaultHarnessOrigin = "https://harness.deepseek.com";
inline constexpr std::string_view kDefaultInferenceOrigin = "https://api.deepseek.com";
inline constexpr std::string_view kAccountGrantKey = "deepseek-account-platform/default";
inline constexpr std::string_view kDeviceGrantKey = "deepseek-account-platform/device";
inline constexpr std::string_view kAccountTokenHeader = "x-dsh-auth-token";

struct AccountProfile {
  std::string id;
  std::string name;
  std::string contact;
  std::string avatar_url;
};

struct WalletEntry {
  std::string currency;  // "CNY" | "USD"
  std::string balance;   // 原样十进制字符串，例如 "12.34"
};

struct AccountBalance {
  std::vector<WalletEntry> normal_wallets;
  std::vector<WalletEntry> bonus_wallets;
};

std::string stripTrailingSlashes(std::string s);
std::string wireLocale(std::string_view ui_locale);
std::string deviceModelString();
std::string deviceOsVersionString();
bool isValidTokenAscii(std::string_view token) noexcept;
bool startsWithExpectedOriginAndPath(std::string_view candidate_url,
                                     std::string_view expected_origin,
                                     std::string_view required_path_prefix);
std::string appendQueryParam(std::string url, std::string_view key, std::string_view val);

// 安全拉起系统默认浏览器打开 https:// 链接（拒绝非 https 或含控制字符的 URL）
Result<void> openExternalHttpsUrl(std::string_view url);

// 检查响应是否为账号令牌失效（HTTP 401 或 JSON 顶层 code == 40003）
bool isAccountTokenUnauthorized(int status_code, std::string_view body);

// 解包官方平台标准信封并提取 biz_data
Result<nlohmann::json> unwrapPlatformEnvelopeJson(int status_code,
                                                  std::string_view raw_body,
                                                  bool sent_account_token);
std::optional<AccountProfile> parseAccountProfileJson(const nlohmann::json& biz_data);
std::optional<AccountBalance> parseAccountBalanceJson(const nlohmann::json& biz_data);

// 精确十进制余额格式化（正数截断至 2 位小数 + 千分位分隔，(0, 0.01) 显示 <¥0.01）
std::string formatAccountBalance(std::string_view amount, std::string_view currency);

// 平台客户端标准请求头与端点请求封装
std::vector<std::pair<std::string, std::string>> buildPlatformClientHeaders(std::string_view ui_locale);

Result<nlohmann::json> postPlatformDshEndpoint(net::IHttpTransport& transport,
                                               std::string_view platform_origin,
                                               std::string_view method,
                                               const nlohmann::json& body,
                                               std::string_view ui_locale,
                                               std::stop_token stop);

Result<nlohmann::json> getPlatformAccountEndpoint(net::IHttpTransport& transport,
                                                  std::string_view platform_origin,
                                                  std::string_view path,
                                                  std::string_view token,
                                                  std::string_view ui_locale,
                                                  std::stop_token stop);

struct AccountNotificationAction {
  std::string label;
  std::string style;        // "primary" | "secondary"
  std::string target_type;  // "app_route" | "dismiss"
  std::string target_name;  // "account" (仅 target_type == "app_route")
};

struct AccountNotification {
  std::string id;
  std::string created_at;
  std::optional<std::string> display_until;
  std::string title;
  std::string body;
  std::vector<AccountNotificationAction> actions;
  std::optional<nlohmann::json> data;
};

struct AccountNotificationBatch {
  double next_poll_after_seconds = 0.0;
  std::vector<AccountNotification> notifications;
};

// 拉取 DeepSeek Harness 账号未消费通知列表（GET /api/v0/users/notifications/list）
Result<AccountNotificationBatch> fetchAccountNotifications(
    net::IHttpTransport& transport,
    std::string_view harness_origin,
    std::string_view token,
    std::string_view ui_locale,
    std::stop_token stop);

// 上报通知交互事件（POST /api/v0/users/notifications/events，event_type: "displayed" | "cta_clicked" | "dismissed"）
Result<void> reportAccountNotificationEvent(net::IHttpTransport& transport,
                                            std::string_view harness_origin,
                                            std::string_view token,
                                            std::string_view notification_id,
                                            std::string_view event_type,
                                            std::string_view ui_locale,
                                            std::stop_token stop);

std::filesystem::path fetchAndCacheAccountAvatar(net::IHttpTransport* transport,
                                                 const std::filesystem::path& cache_dir,
                                                 std::string_view avatar_url,
                                                 std::stop_token stop);

}  // namespace dsh::account
