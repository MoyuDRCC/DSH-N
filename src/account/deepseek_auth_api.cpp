#include "account/deepseek_auth_api.h"

#include "account/client_identity.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "net/url.h"

#include <cstring>
#include <ctime>
#include <fstream>

#if defined(_WIN32)
#  include <windows.h>
#  include <shellapi.h>
#else
#  include <cstdlib>
#  include <sys/utsname.h>
#endif

namespace dsh::account {

namespace {

// 安全读取可能为 null 或类型不匹配的 JSON 字段，防止 nlohmann::json::type_error
std::string jsonStrOr(const nlohmann::json& j, const char* key, std::string_view def = {}) {
  if (!j.is_object()) return std::string(def);
  auto it = j.find(key);
  return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string(def);
}

int jsonIntOr(const nlohmann::json& j, const char* key, int def = 0) noexcept {
  if (!j.is_object()) return def;
  auto it = j.find(key);
  if (it == j.end()) return def;
  if (it->is_number_integer()) return static_cast<int>(it->get<int64_t>());
  if (it->is_number_unsigned()) return static_cast<int>(it->get<uint64_t>());
  return def;
}

// 计算当前系统时区相对 UTC 的秒数偏移（如东八区为 "28800"）
std::string currentTimezoneOffsetSeconds() {
#if defined(_WIN32)
  DYNAMIC_TIME_ZONE_INFORMATION tzi{};
  const DWORD res = ::GetDynamicTimeZoneInformation(&tzi);
  long bias_minutes = tzi.Bias;
  if (res == TIME_ZONE_ID_STANDARD) bias_minutes += tzi.StandardBias;
  else if (res == TIME_ZONE_ID_DAYLIGHT) bias_minutes += tzi.DaylightBias;
  return std::to_string(-bias_minutes * 60L);
#else
  std::time_t now = std::time(nullptr);
  std::tm local_tm{};
  localtime_r(&now, &local_tm);
  return std::to_string(static_cast<long>(local_tm.tm_gmtoff));
#endif
}

std::vector<WalletEntry> parseWalletArray(const nlohmann::json& arr) {
  std::vector<WalletEntry> out;
  if (!arr.is_array()) return out;
  for (const auto& item : arr) {
    if (!item.is_object()) continue;
    const std::string currency = jsonStrOr(item, "currency");
    if (currency != "CNY" && currency != "USD") continue;
    std::string bal;
    if (item.contains("balance")) {
      if (item["balance"].is_string()) {
        bal = item["balance"].get<std::string>();
      } else if (item["balance"].is_number()) {
        bal = item["balance"].dump();
      }
    }
    if (!bal.empty()) {
      out.push_back(WalletEntry{currency, std::move(bal)});
    }
  }
  return out;
}

}  // namespace

std::string stripTrailingSlashes(std::string s) {
  while (!s.empty() && s.back() == '/') s.pop_back();
  return s;
}

std::string wireLocale(std::string_view ui_locale) {
  // 对齐原版 client-metadata.ts：仅中文区域映射为 zh_CN，其余语言统一映射为 en_US
  if (ui_locale.size() >= 2 &&
      (ui_locale[0] == 'z' || ui_locale[0] == 'Z') &&
      (ui_locale[1] == 'h' || ui_locale[1] == 'H')) {
    return "zh_CN";
  }
  return "en_US";
}

std::string deviceModelString() {
#if defined(_WIN32)
  return "win32-x64";
#else
  return "linux-x64";
#endif
}

std::string deviceOsVersionString() {
#if defined(_WIN32)
  return "win32 10.0";
#else
  struct utsname un{};
  if (::uname(&un) == 0) {
    return std::string("linux ") + un.release;
  }
  return "linux";
#endif
}

bool isValidTokenAscii(std::string_view token) noexcept {
  if (token.empty()) return false;
  for (unsigned char c : token) {
    if (c < 0x21u || c > 0x7Eu) return false;
  }
  return true;
}

bool startsWithExpectedOriginAndPath(std::string_view candidate_url,
                                     std::string_view expected_origin,
                                     std::string_view required_path_prefix) {
  auto cand = net::parseHttpUrl(candidate_url);
  auto orig = net::parseHttpUrl(expected_origin);
  if (!cand || !orig) return false;
  if (cand.value().scheme != orig.value().scheme ||
      cand.value().host != orig.value().host ||
      cand.value().port != orig.value().port) {
    return false;
  }
  return cand.value().path_and_query.starts_with(required_path_prefix);
}

std::string appendQueryParam(std::string url, std::string_view key, std::string_view val) {
  const size_t hash_pos = url.find('#');
  std::string fragment;
  if (hash_pos != std::string::npos) {
    fragment = url.substr(hash_pos);
    url.erase(hash_pos);
  }
  url.push_back(url.find('?') == std::string::npos ? '?' : '&');
  url.append(key).push_back('=');
  url.append(val);
  url.append(fragment);
  return url;
}

Result<void> openExternalHttpsUrl(std::string_view url) {
  if (url.empty()) {
    return Error::make(ErrorDomain::Format, "EMPTY_URL", "External URL is empty");
  }
  for (unsigned char c : url) {
    if (c <= 0x20u || c == 0x7Fu) {
      return Error::make(ErrorDomain::Format, "UNSAFE_URL", "External URL contains control/whitespace characters");
    }
  }
  auto parsed = net::parseHttpUrl(url);
  if (!parsed || parsed.value().scheme != "https") {
    return Error::make(ErrorDomain::Format, "HTTPS_REQUIRED", "Only https:// URLs may be opened in browser");
  }

#if defined(_WIN32)
  const std::wstring wurl = utf::utf8ToWide(url);
  const INT_PTR rc = reinterpret_cast<INT_PTR>(
      ::ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
  if (rc <= 32) {
    return Error::make(ErrorDomain::Io, "BROWSER_LAUNCH_FAILED",
                       "ShellExecuteW failed to open default browser");
  }
  return Result<void>::success();
#else
  const std::string cmd = "xdg-open '" + std::string(url) + "' >/dev/null 2>&1 &";
  if (std::system(cmd.c_str()) != 0) {
    return Error::make(ErrorDomain::Io, "BROWSER_LAUNCH_FAILED", "xdg-open failed");
  }
  return Result<void>::success();
#endif
}

bool isAccountTokenUnauthorized(int status_code, std::string_view body) {
  if (status_code == 401) return true;
  if (body.empty()) return false;
  try {
    const auto j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_object()) {
      if (jsonIntOr(j, "code", 0) == 40003) return true;
      if (j.contains("error") && j["error"].is_object() && jsonIntOr(j["error"], "code", 0) == 40003) {
        return true;
      }
    }
  } catch (...) {
  }
  return false;
}

Result<nlohmann::json> unwrapPlatformEnvelopeJson(int status_code,
                                                  std::string_view raw_body,
                                                  bool sent_account_token) {
  if (sent_account_token && status_code == 401) {
    return Error::make(ErrorDomain::Credential, "ACCOUNT_EXPIRED",
                       "DeepSeek account session expired (HTTP 401)");
  }
  if (status_code < 200 || status_code >= 300) {
    return Error::make(ErrorDomain::Network, "PLATFORM_HTTP_ERROR",
                       "Platform request failed with HTTP " + std::to_string(status_code));
  }
  if (raw_body.size() > 65'536) {
    return Error::make(ErrorDomain::Format, "PLATFORM_BODY_TOO_LARGE",
                       "Platform response exceeded 64 KiB limit");
  }

  const auto root = nlohmann::json::parse(raw_body, nullptr, false);
  if (!root.is_object()) {
    return Error::make(ErrorDomain::Format, "PLATFORM_INVALID_JSON",
                       "Platform response is not a JSON object");
  }
  const int top_code = jsonIntOr(root, "code", -1);
  if (sent_account_token && top_code == 40003) {
    return Error::make(ErrorDomain::Credential, "ACCOUNT_EXPIRED",
                       "DeepSeek account token expired (code 40003)");
  }
  if (top_code != 0 || !root.contains("data") || !root["data"].is_object()) {
    return Error::make(ErrorDomain::Format, "PLATFORM_ENVELOPE_ERROR",
                       "Platform envelope rejected with code " + std::to_string(top_code));
  }
  const auto& data = root["data"];
  const int biz_code = jsonIntOr(data, "biz_code", -1);
  if (biz_code != 0) {
    return Error::make(ErrorDomain::Format, "PLATFORM_BIZ_ERROR",
                       "Platform business code " + std::to_string(biz_code));
  }
  return data.contains("biz_data") ? data["biz_data"] : nlohmann::json::object();
}

std::optional<AccountProfile> parseAccountProfileJson(const nlohmann::json& biz_data) {
  if (!biz_data.is_object()) return std::nullopt;
  AccountProfile p;
  if (biz_data.contains("id") && biz_data["id"].is_string()) {
    p.id = biz_data["id"].get<std::string>();
  }

  if (biz_data.contains("id_profile") && biz_data["id_profile"].is_object()) {
    const auto& idp = biz_data["id_profile"];
    if (idp.contains("name") && idp["name"].is_string()) p.name = idp["name"].get<std::string>();
    if (idp.contains("picture") && idp["picture"].is_string()) {
      const std::string pic = idp["picture"].get<std::string>();
      auto u = net::parseHttpUrl(pic);
      if (u && u.value().scheme == "https") p.avatar_url = pic;
    }
  }
  if (p.avatar_url.empty() && biz_data.contains("avatar") && biz_data["avatar"].is_string()) {
    const std::string pic = biz_data["avatar"].get<std::string>();
    auto u = net::parseHttpUrl(pic);
    if (u && u.value().scheme == "https") p.avatar_url = pic;
  }

  for (const char* field : {"mobile", "mobile_number", "email"}) {
    if (biz_data.contains(field) && biz_data[field].is_string()) {
      const std::string val = biz_data[field].get<std::string>();
      if (!val.empty()) {
        p.contact = val;
        break;
      }
    }
  }
  if (p.id.empty() && p.name.empty() && p.contact.empty()) return std::nullopt;
  return p;
}

std::optional<AccountBalance> parseAccountBalanceJson(const nlohmann::json& biz_data) {
  if (!biz_data.is_object()) return std::nullopt;
  AccountBalance b;
  if (biz_data.contains("normal_wallets")) {
    b.normal_wallets = parseWalletArray(biz_data["normal_wallets"]);
  }
  if (biz_data.contains("bonus_wallets")) {
    b.bonus_wallets = parseWalletArray(biz_data["bonus_wallets"]);
  }
  return b;
}

std::string formatAccountBalance(std::string_view amount, std::string_view currency) {
  const std::string_view sym = (currency == "USD") ? "$" : "¥";
  size_t pos = 0;
  while (pos < amount.size() && amount[pos] == ' ') ++pos;
  bool neg = false;
  if (pos < amount.size() && (amount[pos] == '-' || amount[pos] == '+')) {
    neg = (amount[pos] == '-');
    ++pos;
  }

  std::string int_part;
  std::string frac_part;
  bool in_frac = false;
  for (; pos < amount.size(); ++pos) {
    const char c = amount[pos];
    if (c == '.') {
      if (in_frac) break;
      in_frac = true;
    } else if (c >= '0' && c <= '9') {
      if (in_frac) frac_part.push_back(c);
      else int_part.push_back(c);
    } else {
      break;
    }
  }

  // 解析科学计数法指数并按十进制精确平移小数点（避免浮点精度误差）
  if (pos < amount.size() && (amount[pos] == 'e' || amount[pos] == 'E') &&
      (!int_part.empty() || !frac_part.empty())) {
    size_t epos = pos + 1;
    bool exp_neg = false;
    if (epos < amount.size() && (amount[epos] == '-' || amount[epos] == '+')) {
      exp_neg = (amount[epos] == '-');
      ++epos;
    }
    int exp_val = 0;
    bool has_exp_digits = false;
    while (epos < amount.size() && amount[epos] >= '0' && amount[epos] <= '9') {
      has_exp_digits = true;
      if (exp_val < 1000) exp_val = exp_val * 10 + (amount[epos] - '0');
      ++epos;
    }
    if (has_exp_digits) {
      if (exp_neg) {
        if (static_cast<size_t>(exp_val) >= int_part.size()) {
          const size_t pad = static_cast<size_t>(exp_val) - int_part.size();
          frac_part = std::string(pad, '0') + int_part + frac_part;
          int_part.clear();
        } else {
          const size_t split = int_part.size() - static_cast<size_t>(exp_val);
          frac_part = int_part.substr(split) + frac_part;
          int_part.erase(split);
        }
      } else {
        if (static_cast<size_t>(exp_val) >= frac_part.size()) {
          const size_t pad = static_cast<size_t>(exp_val) - frac_part.size();
          int_part += frac_part + std::string(pad, '0');
          frac_part.clear();
        } else {
          int_part += frac_part.substr(0, static_cast<size_t>(exp_val));
          frac_part.erase(0, static_cast<size_t>(exp_val));
        }
      }
    }
  }

  size_t nz = 0;
  while (nz < int_part.size() && int_part[nz] == '0') ++nz;
  int_part.erase(0, nz);
  if (int_part.empty()) int_part = "0";

  bool all_zero = (int_part == "0");
  if (all_zero) {
    for (char c : frac_part) {
      if (c != '0') {
        all_zero = false;
        break;
      }
    }
  }
  if (all_zero) return std::string(sym) + "0.00";

  while (frac_part.size() < 2) frac_part.push_back('0');
  const bool sub_cent = (int_part == "0" && frac_part[0] == '0' && frac_part[1] == '0');

  auto groupCommas = [](std::string_view digits) {
    std::string grouped;
    grouped.reserve(digits.size() + digits.size() / 3);
    for (size_t i = 0; i < digits.size(); ++i) {
      if (i > 0 && (digits.size() - i) % 3 == 0) grouped.push_back(',');
      grouped.push_back(digits[i]);
    }
    return grouped;
  };

  if (neg) {
    if (sub_cent) return "-" + std::string(sym) + "0.01";
    // 负数走四舍五入至 2 位小数
    std::string f2 = frac_part.substr(0, 2);
    if (frac_part.size() > 2 && frac_part[2] >= '5') {
      int carry = 1;
      for (int i = 1; i >= 0 && carry; --i) {
        int d = (f2[static_cast<size_t>(i)] - '0') + carry;
        f2[static_cast<size_t>(i)] = static_cast<char>('0' + (d % 10));
        carry = d / 10;
      }
      if (carry) {
        for (int i = static_cast<int>(int_part.size()) - 1; i >= 0 && carry; --i) {
          int d = (int_part[static_cast<size_t>(i)] - '0') + carry;
          int_part[static_cast<size_t>(i)] = static_cast<char>('0' + (d % 10));
          carry = d / 10;
        }
        if (carry) int_part.insert(int_part.begin(), '1');
      }
    }
    return "-" + std::string(sym) + groupCommas(int_part) + "." + f2;
  }

  if (sub_cent) {
    return "<" + std::string(sym) + "0.01";
  }
  // 正数走截断至 2 位小数
  return std::string(sym) + groupCommas(int_part) + "." + frac_part.substr(0, 2);
}

std::vector<std::pair<std::string, std::string>> buildPlatformClientHeaders(std::string_view ui_locale) {
  std::vector<std::pair<std::string, std::string>> hdrs = {
      {"x-client-bundle-id", ""},
  };
  for (auto& kv : clientIdentityHeaders(true)) {
    hdrs.push_back(std::move(kv));
  }
  hdrs.emplace_back("x-client-locale", wireLocale(ui_locale));
  hdrs.emplace_back("x-client-timezone-offset", currentTimezoneOffsetSeconds());
  return hdrs;
}

Result<nlohmann::json> postPlatformDshEndpoint(net::IHttpTransport& transport,
                                               std::string_view platform_origin,
                                               std::string_view method,
                                               const nlohmann::json& body,
                                               std::string_view ui_locale,
                                               std::stop_token stop) {
  net::HttpRequest req;
  req.method = "POST";
  req.url = std::string(platform_origin) + "/auth-api/v0/dsh/" + std::string(method);
  req.headers = buildPlatformClientHeaders(ui_locale);
  req.headers.emplace_back("Content-Type", "application/json");
  req.headers.emplace_back("Accept", "application/json");
  req.body = body.dump();
  req.connect_timeout_ms = 10'000;
  req.idle_timeout_ms = 15'000;
  req.allow_redirects = false;

  auto res = transport.sendBuffered(req, stop, 65'536);
  if (!res) return res.error();
  return unwrapPlatformEnvelopeJson(res.value().first.status_code, res.value().second, false);
}

Result<nlohmann::json> getPlatformAccountEndpoint(net::IHttpTransport& transport,
                                                  std::string_view platform_origin,
                                                  std::string_view path,
                                                  std::string_view token,
                                                  std::string_view ui_locale,
                                                  std::stop_token stop) {
  net::HttpRequest req;
  req.method = "GET";
  req.url = std::string(platform_origin) + std::string(path);
  req.headers = buildPlatformClientHeaders(ui_locale);
  req.headers.emplace_back(std::string(kAccountTokenHeader), std::string(token));
  req.headers.emplace_back("Accept", "application/json");
  req.connect_timeout_ms = 10'000;
  req.idle_timeout_ms = 15'000;
  req.allow_redirects = false;

  auto res = transport.sendBuffered(req, stop, 65'536);
  if (!res) return res.error();
  return unwrapPlatformEnvelopeJson(res.value().first.status_code, res.value().second, true);
}

std::filesystem::path fetchAndCacheAccountAvatar(net::IHttpTransport* transport,
                                                 const std::filesystem::path& cache_dir,
                                                 std::string_view avatar_url,
                                                 std::stop_token stop) {
  if (avatar_url.empty() || cache_dir.empty() || !transport) return {};
  const std::string hash16 = crypto::sha256Hex(avatar_url).substr(0, 16);
  std::error_code ec;
  std::filesystem::create_directories(cache_dir, ec);

  for (const char* ext : {".png", ".jpg", ".gif", ".bmp", ".webp"}) {
    const auto existing = cache_dir / ("account_avatar_" + hash16 + ext);
    if (std::filesystem::exists(existing, ec) && std::filesystem::file_size(existing, ec) > 32) {
      return existing;
    }
  }

  auto parsed_avatar = net::parseHttpUrl(avatar_url);
  if (!parsed_avatar || parsed_avatar.value().scheme != "https" ||
      parsed_avatar.value().host == "localhost" ||
      parsed_avatar.value().host.starts_with("127.") ||
      parsed_avatar.value().host == "::1") {
    return {};
  }

  net::HttpRequest req;
  req.method = "GET";
  req.url = std::string(avatar_url);
  req.headers.emplace_back("Accept", "image/*,*/*;q=0.8");
  req.connect_timeout_ms = 8'000;
  req.idle_timeout_ms = 10'000;
  req.allow_redirects = true;
  req.enforce_public_ip = true;

  auto res = transport->sendBuffered(req, stop, 2u * 1024u * 1024u);
  if (!res || res.value().first.status_code < 200 || res.value().first.status_code >= 300) {
    return {};
  }
  const std::string& bytes = res.value().second;
  if (bytes.size() < 32) return {};

  const char* ext = ".png";
  const auto* u = reinterpret_cast<const unsigned char*>(bytes.data());
  if (u[0] == 0xFF && u[1] == 0xD8) ext = ".jpg";
  else if (u[0] == 'G' && u[1] == 'I' && u[2] == 'F') ext = ".gif";
  else if (u[0] == 'B' && u[1] == 'M') ext = ".bmp";
  else if (bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
           std::memcmp(bytes.data() + 8, "WEBP", 4) == 0) {
    ext = ".webp";
  }

  const auto out_path = cache_dir / ("account_avatar_" + hash16 + ext);
  std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) return {};
  ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  ofs.close();
  return ofs.good() ? out_path : std::filesystem::path{};
}

namespace {

std::string urlEncodeQueryComponent(std::string_view raw) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(raw.size());
  for (unsigned char c : raw) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0Fu]);
      out.push_back(kHex[c & 0x0Fu]);
    }
  }
  return out;
}

std::optional<AccountNotification> parseAccountNotificationJson(const nlohmann::json& item) {
  if (!item.is_object()) return std::nullopt;
  if (!item.contains("id") || !item["id"].is_string() ||
      !item.contains("created_at") || !item["created_at"].is_string() ||
      !item.contains("display_until") || !(item["display_until"].is_string() || item["display_until"].is_null()) ||
      !item.contains("title") || !item["title"].is_string() ||
      !item.contains("body") || !item["body"].is_string() ||
      !item.contains("actions") || !item["actions"].is_array()) {
    return std::nullopt;
  }
  AccountNotification n;
  n.id = item["id"].get<std::string>();
  n.created_at = item["created_at"].get<std::string>();
  if (item["display_until"].is_string()) {
    n.display_until = item["display_until"].get<std::string>();
  }
  n.title = item["title"].get<std::string>();
  n.body = item["body"].get<std::string>();
  for (const auto& aj : item["actions"]) {
    if (!aj.is_object() || !aj.contains("label") || !aj["label"].is_string() ||
        !aj.contains("style") || !aj["style"].is_string() ||
        !aj.contains("target") || !aj["target"].is_object()) {
      return std::nullopt;
    }
    const std::string style = aj["style"].get<std::string>();
    if (style != "primary" && style != "secondary") return std::nullopt;
    const auto& tj = aj["target"];
    const std::string ttype = jsonStrOr(tj, "type");
    AccountNotificationAction act;
    act.label = aj["label"].get<std::string>();
    act.style = style;
    act.target_type = ttype;
    if (ttype == "app_route") {
      act.target_name = jsonStrOr(tj, "name");
      if (act.target_name != "account") return std::nullopt;
    } else if (ttype != "dismiss") {
      return std::nullopt;
    }
    n.actions.push_back(std::move(act));
  }
  if (item.contains("data")) {
    n.data = item["data"];
  }
  return n;
}

}  // namespace

Result<AccountNotificationBatch> fetchAccountNotifications(
    net::IHttpTransport& transport,
    std::string_view harness_origin,
    std::string_view token,
    std::string_view ui_locale,
    std::stop_token stop) {
  const std::string origin = stripTrailingSlashes(
      harness_origin.empty() ? std::string(kDefaultHarnessOrigin) : std::string(harness_origin));
  auto res = getPlatformAccountEndpoint(transport, origin, "/api/v0/users/notifications/list",
                                        token, ui_locale, stop);
  if (!res) return res.error();
  const auto& biz = res.value();
  if (!biz.is_object() || !biz.contains("next_poll_after") || !biz["next_poll_after"].is_number() ||
      !biz.contains("notifications") || !biz["notifications"].is_array()) {
    return Error::make(ErrorDomain::Format, "PLATFORM_NOTIFICATION_SCHEMA",
                       "Invalid notifications list payload");
  }
  const double next_poll = biz["next_poll_after"].get<double>();
  if (!(next_poll > 0.0) || next_poll > 2'147'483.647) {
    return Error::make(ErrorDomain::Format, "PLATFORM_NOTIFICATION_SCHEMA",
                       "Invalid next_poll_after value");
  }
  AccountNotificationBatch batch;
  batch.next_poll_after_seconds = next_poll;
  for (const auto& item : biz["notifications"]) {
    if (auto parsed = parseAccountNotificationJson(item)) {
      batch.notifications.push_back(std::move(*parsed));
    }
  }
  return batch;
}

Result<void> reportAccountNotificationEvent(net::IHttpTransport& transport,
                                            std::string_view harness_origin,
                                            std::string_view token,
                                            std::string_view notification_id,
                                            std::string_view event_type,
                                            std::string_view ui_locale,
                                            std::stop_token stop) {
  if (token.empty() || notification_id.empty()) return Result<void>::success();
  if (event_type != "displayed" && event_type != "cta_clicked" && event_type != "dismissed") {
    return Error::make(ErrorDomain::Format, "INVALID_NOTIFICATION_EVENT",
                       "Unsupported notification event type");
  }
  const std::string origin = stripTrailingSlashes(
      harness_origin.empty() ? std::string(kDefaultHarnessOrigin) : std::string(harness_origin));
  net::HttpRequest req;
  req.method = "POST";
  req.url = origin + "/api/v0/users/notifications/events";
  req.body = nlohmann::json{
      {"notification_id", std::string(notification_id)},
      {"type", std::string(event_type)},
  }.dump();
  req.headers = buildPlatformClientHeaders(ui_locale);
  req.headers.emplace_back("Content-Type", "application/json");
  req.headers.emplace_back("Accept", "application/json");
  req.headers.emplace_back(std::string(kAccountTokenHeader), std::string(token));
  req.connect_timeout_ms = 10'000;
  req.idle_timeout_ms = 15'000;
  req.allow_redirects = false;
  auto res = transport.sendBuffered(req, stop, 65'536);
  if (!res) return res.error();
  auto unwrapped = unwrapPlatformEnvelopeJson(res.value().first.status_code, res.value().second, true);
  if (!unwrapped) return unwrapped.error();
  if (!unwrapped.value().is_object() || !unwrapped.value().contains("acked") ||
      !unwrapped.value()["acked"].is_boolean()) {
    return Error::make(ErrorDomain::Format, "PLATFORM_NOTIFICATION_SCHEMA",
                       "Notification event response missing boolean acked field");
  }
  return Result<void>::success();
}

}  // namespace dsh::account
