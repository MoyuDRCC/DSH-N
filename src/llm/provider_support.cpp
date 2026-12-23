#include "llm/provider_internal.h"
#include "llm/protocol_wire.h"
#include "llm/provider_catalog.h"
#include "llm/provider_login.h"
#include "llm/extended_protocols.h"

#include "account/client_identity.h"
#include "base/crypto.h"
#include "base/log.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdint>
#include <ctime>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "base/utf.h"

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <csignal>
#  include <poll.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

namespace dsh::llm::detail {

void upsertHeader(std::vector<std::pair<std::string, std::string>>& headers,
                  std::string_view name, std::string value) {
  for (auto& [existing_name, existing_value] : headers) {
    if (detail::eqAsciiIgnoreCase(existing_name, name)) {
      existing_value = std::move(value);
      return;
    }
  }
  headers.emplace_back(std::string(name), std::move(value));
}

std::string readTextFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) return {};
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string trimAsciiCopy(std::string_view text) {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) text.remove_prefix(1);
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
  return std::string(text);
}

std::string formUrlEncode(std::string_view value) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(value.size() * 3);
  for (unsigned char c : value) {
    if (std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0f]);
    }
  }
  return out;
}

std::string xmlTagText(std::string_view xml, std::string_view tag) {
  const std::string open = "<" + std::string(tag) + ">";
  const std::string close = "</" + std::string(tag) + ">";
  const size_t begin = xml.find(open);
  if (begin == std::string_view::npos) return {};
  const size_t start = begin + open.size();
  const size_t end = xml.find(close, start);
  if (end == std::string_view::npos) return {};
  return std::string(xml.substr(start, end - start));
}

int64_t unixNowSeconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch()).count();
}

// 解析 ISO8601 基本格式（2026-01-02T03:04:05Z / 带小数秒），统一转 UTC 秒。
bool parseUtcDateTime(std::string_view text, int64_t& out) {
  int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
  const std::string value(text);
  if (std::sscanf(value.c_str(), "%d-%d-%dT%d:%d:%d", &year, &month, &day, &hour, &minute, &second) != 6) {
    return false;
  }
  std::tm tm{};
  tm.tm_year = year - 1900;
  tm.tm_mon = month - 1;
  tm.tm_mday = day;
  tm.tm_hour = hour;
  tm.tm_min = minute;
  tm.tm_sec = second;
#ifdef _WIN32
  const std::time_t seconds = _mkgmtime(&tm);
#else
  const std::time_t seconds = timegm(&tm);
#endif
  if (seconds == static_cast<std::time_t>(-1)) return false;
  out = static_cast<int64_t>(seconds);
  return true;
}

std::string base64UrlNoPad(std::span<const uint8_t> bytes) {
  return crypto::toBase64Url(bytes);
}

void warnOnce(const std::string& key, const std::string& message) {
  static std::mutex mu;
  static std::vector<std::string> seen;
  std::scoped_lock lk(mu);
  if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
  seen.push_back(key);
  DSH_LOG_WARN("llm", message);
}

// cacheRetention:none 时只清除 Anthropic 消息体自身会携带断点的固定位置，
// 不能递归进工具 JSON Schema，否则会误删模型可见的 cache_control 属性。
void eraseAnthropicCacheControl(nlohmann::json& body) {
  auto eraseBlocks = [](nlohmann::json& blocks) {
    if (blocks.is_object()) {
      blocks.erase("cache_control");
    } else if (blocks.is_array()) {
      for (auto& block : blocks) {
        if (block.is_object()) block.erase("cache_control");
      }
    }
  };
  if (!body.is_object()) return;
  if (body.contains("system")) eraseBlocks(body["system"]);
  if (body.contains("tools") && body["tools"].is_array()) {
    for (auto& tool : body["tools"]) {
      if (tool.is_object()) tool.erase("cache_control");
    }
  }
  if (body.contains("messages") && body["messages"].is_array()) {
    for (auto& message : body["messages"]) {
      if (message.is_object() && message.contains("content")) eraseBlocks(message["content"]);
    }
  }
}

// 将 thinkingBudgets 映射到当前 canonical effort（xhigh/max 归入 high）。
std::optional<int64_t> pickThinkingBudget(const compat::ThinkingBudgets& tb, std::string_view canonical_effort) {
  if (canonical_effort == "minimal") return tb.minimal;
  if (canonical_effort == "low") return tb.low;
  if (canonical_effort == "medium") return tb.medium;
  if (canonical_effort == "high" || canonical_effort == "xhigh" || canonical_effort == "max") return tb.high;
  return std::nullopt;
}

namespace {

// 取模型 ID 中 gemini(-live)?-<major> 的主版本号；允许厂商前缀。
int geminiMajorVersion(std::string_view lower_id) {
  size_t pos = 0;
  while ((pos = lower_id.find("gemini", pos)) != std::string_view::npos) {
    size_t p = pos + 6;
    if (lower_id.compare(p, 5, "-live") == 0) p += 5;
    if (p < lower_id.size() && lower_id[p] == '-') {
      ++p;
      const size_t begin = p;
      int major = 0;
      while (p < lower_id.size() && lower_id[p] >= '0' && lower_id[p] <= '9') {
        major = major * 10 + (lower_id[p] - '0');
        ++p;
      }
      if (p > begin) return major;
    }
    pos += 6;
  }
  return -1;
}

}  // namespace

// 无目录 compat.thinkingConfig 时的回退，与 pi-ai 1.11 的 usesThinkingLevelById 一致：
// Gemini 3 Pro/Flash、Gemini 4+、flash-latest、Gemma 4 用离散 thinkingLevel，其余走 thinkingBudget。
bool usesGeminiThinkingLevel(std::string_view model_id) {
  std::string id(model_id);
  for (char& c : id) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (id == "gemini-flash-latest" || id == "gemini-flash-lite-latest") return true;
  if (id.find("gemma-4") != std::string::npos || id.find("gemma4") != std::string::npos) return true;
  const int major = geminiMajorVersion(id);
  if (major >= 4) return true;
  if (major == 3) {
    size_t pos = 0;
    while ((pos = id.find("gemini-3", pos)) != std::string::npos) {
      size_t p = pos + 8;
      if (p < id.size() && id[p] == '.') {
        ++p;
        while (p < id.size() && id[p] >= '0' && id[p] <= '9') ++p;
      }
      if (p < id.size() && id[p] == '-' &&
          (id.compare(p + 1, 3, "pro") == 0 || id.compare(p + 1, 5, "flash") == 0)) {
        return true;
      }
      pos += 8;
    }
  }
  return false;
}

// 无目录 compat.requiresToolCallId 时的回退，与 pi-ai 1.11 的 requiresToolCallId 一致。
bool geminiRequiresToolCallId(std::string_view model_id) {
  std::string id(model_id);
  for (char& c : id) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (id.starts_with("claude-") || id.starts_with("gpt-oss-")) return true;
  return geminiMajorVersion(id) >= 3;
}

// Azure 主机上的裸路径/错误路径归一为 /openai/v1。
// 保留端口与查询串（仅在把 Azure 主机归一为 /openai/v1 时清空 search）；host:port 的主机名判定忽略端口。
std::string normalizeAzureBaseUrl(std::string base) {
  base = trimAsciiCopy(base);
  const size_t scheme = base.find("://");
  if (scheme == std::string::npos) return base;
  const size_t host_begin = scheme + 3;
  size_t host_end = base.find_first_of("/?#", host_begin);
  if (host_end == std::string::npos) host_end = base.size();
  const std::string host_port = base.substr(host_begin, host_end - host_begin);
  const size_t port_colon = host_port.find(':');
  const std::string host = port_colon == std::string::npos ? host_port : host_port.substr(0, port_colon);
  std::string rest = base.substr(host_end);
  const size_t query = rest.find_first_of("?#");
  const std::string suffix = query == std::string::npos ? std::string{} : rest.substr(query);
  std::string path = query == std::string::npos ? rest : rest.substr(0, query);
  while (!path.empty() && path.back() == '/') path.pop_back();
  auto endsWith = [](std::string_view s, std::string_view suffix_view) {
    return s.size() >= suffix_view.size() && s.substr(s.size() - suffix_view.size()) == suffix_view;
  };
  const bool azure_host = endsWith(host, ".openai.azure.com") || endsWith(host, ".cognitiveservices.azure.com") ||
                          endsWith(host, ".ai.azure.com");
  if (azure_host && (path.empty() || path == "/openai" || path == "/openai/v1/responses")) {
    return base.substr(0, host_end) + "/openai/v1";
  }
  return base.substr(0, host_end) + path + suffix;
}

}  // namespace dsh::llm::detail
