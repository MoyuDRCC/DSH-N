#pragma once

#include "base/result.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::net {

struct HttpResponseMeta {
  int status_code = 0;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string final_url;  // 经历重定向后最终命中的请求 URL

  std::string headerValue(std::string_view lower_name) const;
};

struct HttpRequest {
  std::string method = "GET";
  std::string url;
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;
  int64_t connect_timeout_ms = 15'000;
  int64_t idle_timeout_ms = 60'000;
  int64_t total_timeout_ms = 0;             // 请求总超时预算（毫秒，0 表示不启用总超时上限）
  bool allow_redirects = false;             // LLM 带凭据请求必须为 false
  bool same_origin_redirects_only = false;  // web_fetch 置 true：跨源重定向立即拒绝 WEB_REDIRECT_BLOCKED
  bool forbid_https_downgrade = true;       // 重定向默认禁止 https:// 降级为 http://
  int max_redirects = 5;
  bool enforce_public_ip = false;           // web_fetch 必须为 true（全路径公网 IP 校验与 Socket 级钉扎）
  bool block_cloud_metadata = false;        // 跨重定向与 DNS 解析全链路阻断云厂商元数据 IMDS 端点
  std::function<Result<void>(std::string_view next_url)> on_redirect;  // 可选逐跳重定向目标校验钩子
  std::function<void(const HttpResponseMeta&)> on_headers;  // 最终响应头到达即回调（早于首个正文分片）
};

using ByteSink = std::function<bool(std::string_view chunk)>;

class IHttpTransport {
public:
  virtual ~IHttpTransport() = default;

  // 同步流式发送 HTTP 请求，收到响应体块即刻喂给 on_chunk；支持 std::stop_token 即时中止
  virtual Result<HttpResponseMeta> sendStream(
      const HttpRequest& req, ByteSink on_chunk, std::stop_token stop) = 0;

  // 便捷缓冲接口（用于小型 JSON 接口，如模型目录、文件上传索引）
  Result<std::pair<HttpResponseMeta, std::string>> sendBuffered(
      const HttpRequest& req, std::stop_token stop, size_t max_bytes = 16u * 1024u * 1024u) {
    std::string body;
    bool overflow = false;
    auto meta = sendStream(
        req,
        [&](std::string_view chunk) {
          if (body.size() + chunk.size() > max_bytes) {
            overflow = true;
            return false;
          }
          body.append(chunk);
          return true;
        },
        stop);
    if (!meta) return meta.error();
    if (overflow) {
      return Error::make(ErrorDomain::Network, "RESPONSE_TOO_LARGE",
                         "HTTP response exceeded configured buffer limit");
    }
    return std::make_pair(std::move(meta.value()), std::move(body));
  }
};

std::unique_ptr<IHttpTransport> createDefaultHttpTransport();

// 构造统一产品 User-Agent 字符串（支持通过 DSH_USER_AGENT_SUFFIX 环境变量追加后缀）
std::string defaultUserAgent();

}  // namespace dsh::net
