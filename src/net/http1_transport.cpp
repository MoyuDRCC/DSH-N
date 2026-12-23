#include "net/http_transport.h"

#include "net/proxy_policy.h"
#include "net/tls_socket.h"
#include "net/url.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <zlib.h>

#if defined(_WIN32)
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#endif
#include "net/http1_transport_internal.h"

namespace dsh::net {

using namespace http1;

namespace {

class Http1Transport final : public IHttpTransport {
public:
  // 空闲 keep-alive 连接池：key = scheme://host:port|proxy host:port|public/any；每 key 最多 2 条、全池最多 8 条；空闲超过 60s 丢弃
  struct IdleStream {
    std::unique_ptr<ISocketStream> stream;
    std::chrono::steady_clock::time_point since;
  };
  static constexpr std::chrono::seconds kIdleTtl{60};
  std::mutex pool_mu_;
  std::unordered_map<std::string, std::vector<IdleStream>> idle_;

  Result<HttpResponseMeta> sendStream(
      const HttpRequest& initial_req, ByteSink on_chunk, std::stop_token stop) override {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "ABORTED", "HTTP request cancelled before start");
    }

    ProxyPolicy proxy_policy;
    std::string cur_url = initial_req.url;
    std::string cur_method = initial_req.method;
    std::string cur_body = initial_req.body;
    auto cur_headers = initial_req.headers;

    const RequestBudget budget = RequestBudget::start(initial_req.total_timeout_ms);
    const int max_hops = initial_req.allow_redirects ? std::clamp(initial_req.max_redirects, 0, 16) : 0;

    for (int hop = 0; hop <= max_hops; ++hop) {
      if (auto check_ms = budget.clampTimeout(1); !check_ms) return check_ms.error();

      auto parsed_res = parseHttpUrl(cur_url);
      if (!parsed_res) return parsed_res.error();
      const ParsedUrl& target = parsed_res.value();

      // 云元数据 (IMDS) 与内网主机名 SSRF 预检（覆盖初始 URL 与每一跳 30x 重定向目标）
      const bool check_imds = initial_req.block_cloud_metadata || initial_req.enforce_public_ip;
      if (check_imds && isCloudMetadataHostOrIp(target.host)) {
        return Error::make(ErrorDomain::Sandbox, "SSRF_BLOCKED",
                           "Cloud metadata endpoint is forbidden");
      }
      if (initial_req.enforce_public_ip && isInternalHostname(target.host)) {
        return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                           "Blocked request to non-public internal hostname: " + target.host);
      }

      const int64_t conn_ms = std::clamp<int64_t>(initial_req.connect_timeout_ms, 1000, 300'000);
      const int64_t idle_ms = std::clamp<int64_t>(initial_req.idle_timeout_ms, 1000, 600'000);

      const auto proxy_opt = proxy_policy.selectFor(target);
      std::unique_ptr<ISocketStream> stream;
      // 连接池：只复用 Content-Length 精确读尽、服务端同意 keep-alive 的连接；chunked/EOF 帧不池化
      // key 要覆盖影响连接形态/安全校验的全部维度：目标 origin、代理类型与身份、公网 IP 与 IMDS 校验开关
      const std::string pool_key =
          target.scheme + "://" + toLowerAscii(target.host) + ":" + std::to_string(target.port) + "|" +
          (proxy_opt ? std::to_string(static_cast<int>(proxy_opt->kind)) + ":" + proxy_opt->host + ":" +
                           std::to_string(proxy_opt->port) + ":" + (proxy_opt->is_https ? "tls" : "plain") +
                           ":" + proxy_opt->proxy_auth_header
                     : std::string("direct")) +
          "|" + (initial_req.enforce_public_ip ? "public" : "any") + "|" +
          (initial_req.block_cloud_metadata ? "imds" : "-");
      {
        std::scoped_lock lk(pool_mu_);
        auto it = idle_.find(pool_key);
        if (it != idle_.end()) {
          const auto now = std::chrono::steady_clock::now();
          // 空闲过久的连接已被服务端回收：整桶清掉过期项，不留占位的死 socket
          std::erase_if(it->second, [&](const IdleStream& e) { return now - e.since > kIdleTtl; });
          if (!it->second.empty()) {
            stream = std::move(it->second.back().stream);
            it->second.pop_back();
          }
          if (it->second.empty()) idle_.erase(it);
        }
      }
      bool reused_idle = stream != nullptr;
      bool send_absolute_form = proxy_opt && !proxy_opt->isSocks5() && !target.is_https &&
                                !initial_req.enforce_public_ip;
      auto openFresh = [&]() -> Result<void> {
        bool absolute_form = false;
        if (!proxy_opt.has_value()) {
        // 直连路径：DNS 仅解析一次并校验全部端点 IP 后直接钉扎连接（消除 DNS Rebinding）
        auto dns_ms = budget.clampTimeout(conn_ms);
        if (!dns_ms) return dns_ms.error();
        auto eps = resolveHost(target.host, target.port, /*require_public=*/false, dns_ms.value(), stop);
        if (!eps) return eps.error();
        if (check_imds) {
          for (const auto& ep : eps.value()) {
            if (isCloudMetadataHostOrIp(ep.ip)) {
              return Error::make(ErrorDomain::Sandbox, "SSRF_BLOCKED",
                                 "Cloud metadata endpoint is forbidden");
            }
          }
        }
        if (initial_req.enforce_public_ip) {
          for (const auto& ep : eps.value()) {
            if (!isPublicIpLiteral(ep.ip)) {
              return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                                 "Blocked connection to non-public IP address");
            }
          }
        }
        auto tcp = dialResolvedEndpoints(eps.value(), target.port, conn_ms, budget, stop);
        if (!tcp) return tcp.error();
        stream = std::move(tcp.value());
        if (target.is_https) {
          auto tls_ms = budget.clampTimeout(conn_ms);
          if (!tls_ms) return tls_ms.error();
          auto tls = upgradeClientTls(std::move(stream), target.host, tls_ms.value(), stop);
          if (!tls) return tls.error();
          stream = std::move(tls.value());
        }
      } else {
        // 代理路径：socks5h 禁止本地 DNS 泄漏（仅校验字面量主机）；非 socks5h 执行本地 IMDS/公网 IP 校验
        const ProxyEndpoint& px = *proxy_opt;
        ParsedUrl tunnel_target = target;
        if (check_imds && (px.kind != ProxyKind::Socks5h || initial_req.enforce_public_ip)) {
          auto dns_ms = budget.clampTimeout(conn_ms);
          if (!dns_ms) return dns_ms.error();
          auto check_eps = resolveHost(target.host, target.port, /*require_public=*/false, dns_ms.value(), stop);
          if (!check_eps) {
            if (initial_req.enforce_public_ip) return check_eps.error();
          } else {
            for (const auto& ep : check_eps.value()) {
              if (isCloudMetadataHostOrIp(ep.ip)) {
                return Error::make(ErrorDomain::Sandbox, "SSRF_BLOCKED",
                                   "Cloud metadata endpoint is forbidden");
              }
              if (initial_req.enforce_public_ip && !isPublicIpLiteral(ep.ip)) {
                return Error::make(ErrorDomain::Network, "SSRF_BLOCKED",
                                   "Blocked connection to non-public IP address");
              }
            }
            if (initial_req.enforce_public_ip && !check_eps->empty()) {
              tunnel_target.host = check_eps->front().ip;
            }
          }
        }
        auto px_dns_ms = budget.clampTimeout(conn_ms);
        if (!px_dns_ms) return px_dns_ms.error();
        auto px_eps = resolveHost(px.host, px.port, /*require_public=*/false, px_dns_ms.value(), stop);
        if (!px_eps) return px_eps.error();
        auto tcp = dialResolvedEndpoints(px_eps.value(), px.port, conn_ms, budget, stop);
        if (!tcp) return tcp.error();
        stream = std::move(tcp.value());
        if (px.isSocks5()) {
          auto tunnel = establishSocks5Tunnel(std::move(stream), px, tunnel_target, conn_ms, budget, stop);
          if (!tunnel) return tunnel.error();
          stream = std::move(tunnel.value());
          if (target.is_https) {
            auto tls_ms = budget.clampTimeout(conn_ms);
            if (!tls_ms) return tls_ms.error();
            auto tls = upgradeClientTls(std::move(stream), target.host, tls_ms.value(), stop);
            if (!tls) return tls.error();
            stream = std::move(tls.value());
          }
        } else {
          if (px.is_https) {
            auto px_tls_ms = budget.clampTimeout(conn_ms);
            if (!px_tls_ms) return px_tls_ms.error();
            auto px_tls = upgradeClientTls(std::move(stream), px.host, px_tls_ms.value(), stop);
            if (!px_tls) return px_tls.error();
            stream = std::move(px_tls.value());
          }
          if (target.is_https) {
            auto tunnel = establishConnectTunnel(std::move(stream), px, tunnel_target, conn_ms, budget, stop);
            if (!tunnel) return tunnel.error();
            auto tls_ms = budget.clampTimeout(conn_ms);
            if (!tls_ms) return tls_ms.error();
            auto tls = upgradeClientTls(std::move(tunnel.value()), target.host, tls_ms.value(), stop);
            if (!tls) return tls.error();
            stream = std::move(tls.value());
          } else if (initial_req.enforce_public_ip) {
            auto tunnel = establishConnectTunnel(std::move(stream), px, tunnel_target, conn_ms, budget, stop);
            if (!tunnel) return tunnel.error();
            stream = std::move(tunnel.value());
          } else {
            absolute_form = true;
          }
        }
        }
        send_absolute_form = absolute_form;
        return Result<void>::success();
      };
      if (!stream) {
        auto opened = openFresh();
        if (!opened) return opened.error();
      }

      // 组装 HTTP/1.1 请求报文
      const std::string req_target = send_absolute_form
                                         ? (target.scheme + "://" + formatHostHeader(target) + target.path_and_query)
                                         : target.path_and_query;
      std::string wire;
      wire.reserve(512 + cur_body.size());
      wire.append(cur_method).append(" ").append(req_target).append(" HTTP/1.1\r\n");

      bool has_host = false;
      bool has_conn = false;
      bool has_clen = false;
      bool has_accept_enc = false;
      bool has_user_agent = false;
      for (const auto& [k, v] : cur_headers) {
        const std::string lk = toLowerAscii(k);
        if (lk == "host") has_host = true;
        else if (lk == "connection") has_conn = true;
        else if (lk == "content-length") has_clen = true;
        else if (lk == "accept-encoding") has_accept_enc = true;
        else if (lk == "user-agent") has_user_agent = true;
      }
      if (!has_host) wire.append("Host: ").append(formatHostHeader(target)).append("\r\n");
      if (!has_conn) wire.append("Connection: keep-alive\r\n");
      if (!has_accept_enc) wire.append("Accept-Encoding: gzip, identity\r\n");
      if (!has_user_agent) wire.append("User-Agent: ").append(defaultUserAgent()).append("\r\n");
      // 剔除请求头键值中的 CR/LF 控制字符，防止 HTTP 请求头注入
      auto stripCrLf = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) {
          if (c != '\r' && c != '\n') out.push_back(c);
        }
        return out;
      };
      if (send_absolute_form && !proxy_opt->proxy_auth_header.empty()) {
        wire.append("Proxy-Authorization: ").append(stripCrLf(proxy_opt->proxy_auth_header)).append("\r\n");
      }
      for (const auto& [k, v] : cur_headers) {
        const std::string sk = stripCrLf(k);
        if (sk.empty()) continue;
        wire.append(sk).append(": ").append(stripCrLf(v)).append("\r\n");
      }
      if (!has_clen && (!cur_body.empty() || cur_method == "POST" || cur_method == "PUT" || cur_method == "PATCH")) {
        wire.append("Content-Length: ").append(std::to_string(cur_body.size())).append("\r\n");
      }
      wire.append("\r\n");
      wire.append(cur_body);

      std::string raw_buf;
      HttpResponseMeta meta;
      size_t body_start = 0;
      std::vector<char> io_buf(16384);
      std::string http_version;
      bool saw_any_bytes = false;  // 是否收到过任何响应字节（含 1xx）；收到过就不算陈旧连接，不重试
      // 读取状态行与响应头（处理 1xx 信息响应）
      auto readHeaders = [&]() -> Result<void> {
        while (true) {
          const size_t sep = raw_buf.find("\r\n\r\n", body_start);
          if (sep != std::string::npos) {
            const std::string_view block(raw_buf.data() + body_start, sep - body_start);
            auto parsed_meta = parseResponseHeaderBlock(block);
            if (!parsed_meta) return parsed_meta.error();
            body_start = sep + 4;
            if (parsed_meta.value().status_code >= 100 && parsed_meta.value().status_code < 200 &&
                parsed_meta.value().status_code != 101) {
              // 已消费的 1xx 头块移出缓冲，避免服务端无限发 1xx 撑爆 raw_buf
              raw_buf.erase(0, body_start);
              body_start = 0;
              continue;
            }
            http_version = block.starts_with("HTTP/1.1") ? "1.1"
                                                     : (block.starts_with("HTTP/1.0") ? "1.0" : "");
            meta = std::move(parsed_meta.value());
            return Result<void>::success();
          }
          if (raw_buf.size() - body_start > 65536) {
            return Error::make(ErrorDomain::Network, "HEADERS_TOO_LARGE", "HTTP response headers exceeded 64KB");
          }
          auto hdr_read_ms = budget.clampTimeout(idle_ms);
          if (!hdr_read_ms) return hdr_read_ms.error();
          auto n = stream->readSome(io_buf, hdr_read_ms.value(), stop);
          if (!n) return n.error();
          if (n.value() == 0) {
            return Error::make(ErrorDomain::Network, "TRUNCATED_RESPONSE",
                               "Connection closed before HTTP headers completed", true);
          }
          saw_any_bytes = true;
          raw_buf.append(io_buf.data(), n.value());
        }
      };
      // 池中空闲连接可能已被对端关闭：未收到任何响应字节且未被取消时换一条新连接重试一次
      //（写失败仅在幂等的 GET/HEAD 上重试，避免 POST 等有副作用的请求重复执行）
      while (true) {
        saw_any_bytes = false;
        auto write_ms = budget.clampTimeout(idle_ms);
        if (!write_ms) return write_ms.error();
        auto wr = stream->writeAll(wire, write_ms.value(), stop);
        if (wr.ok()) {
          auto hdr = readHeaders();
          if (hdr.ok()) break;
          // 仅幂等方法在池连接上重试；POST/PATCH 已把请求发出，可能已被服务端受理，
          // 交给上层（LLM 重试层）决定是否重试，避免非幂等请求重复执行。
          const bool idempotent = cur_method == "GET" || cur_method == "HEAD" || cur_method == "OPTIONS" ||
                                  cur_method == "PUT" || cur_method == "DELETE";
          // 只有“连接级”错误（对端关闭/复位）才像是复用了陈旧连接；超时、头过大等重试没有意义
          const bool stale_conn = hdr.error().domain == ErrorDomain::Network &&
                                  (hdr.error().code == "TRUNCATED_RESPONSE" || hdr.error().code == "READ_FAILED");
          if (!(reused_idle && idempotent && stale_conn && !saw_any_bytes && !stop.stop_requested())) return hdr.error();
        } else {
          const bool safe_method = cur_method == "GET" || cur_method == "HEAD";
          if (!(reused_idle && safe_method && !stop.stop_requested())) return wr.error();
        }
        reused_idle = false;
        raw_buf.clear();
        meta = HttpResponseMeta{};
        body_start = 0;
        auto opened = openFresh();
        if (!opened) return opened.error();
      }

      // 处理重定向
      const int st = meta.status_code;
      const bool is_redirect = (st == 301 || st == 302 || st == 303 || st == 307 || st == 308);
      if (is_redirect && initial_req.allow_redirects) {
        const std::string loc = meta.headerValue("location");
        if (!loc.empty()) {
          if (hop >= max_hops) {
            return Error::make(ErrorDomain::Network, "TOO_MANY_REDIRECTS",
                               "Exceeded maximum HTTP redirects (" + std::to_string(max_hops) + ")");
          }
          const std::string next_url = resolveRedirectTargetUrl(target, loc);
          auto next_parsed = parseHttpUrl(next_url);
          if (!next_parsed) return next_parsed.error();

          // 禁止重定向从 HTTPS 降级为明文 HTTP
          if (initial_req.forbid_https_downgrade && target.is_https && !next_parsed.value().is_https) {
            return Error::make(ErrorDomain::Network, "HTTPS_DOWNGRADE_BLOCKED",
                               "Blocked HTTPS to HTTP redirect downgrade: " + next_url);
          }

          const bool same_origin =
              (next_parsed.value().scheme == target.scheme) &&
              (toLowerAscii(next_parsed.value().host) == toLowerAscii(target.host)) &&
              (next_parsed.value().port == target.port);

          if (initial_req.same_origin_redirects_only && !same_origin) {
            return Error::make(ErrorDomain::Sandbox, "WEB_REDIRECT_BLOCKED",
                               "Cross-origin redirect blocked: " + next_url);
          }

          if (initial_req.on_redirect) {
            if (auto vr = initial_req.on_redirect(next_url); !vr) {
              return vr.error();
            }
          }

          if (!same_origin) {
            std::erase_if(cur_headers, [](const auto& kv) {
              return isSensitiveRedirectHeader(toLowerAscii(kv.first));
            });
          }

          if (st == 303 || ((st == 301 || st == 302) && cur_method == "POST")) {
            cur_method = "GET";
            cur_body.clear();
            std::erase_if(cur_headers, [](const auto& kv) {
              const std::string lk = toLowerAscii(kv.first);
              return lk.starts_with("content-");
            });
          }

          cur_url = next_url;
          stream->close();
          if (auto check_ms = budget.clampTimeout(1); !check_ms) return check_ms.error();
          continue;
        }
      }

      // 回填最终命中的请求 URL（含经历 30x 重定向后的最终地址）
      meta.final_url = cur_url;

      // 通知调用方最终响应头已到达（供流式下载提前获知 Content-Length 总长度）
      if (initial_req.on_headers) {
        initial_req.on_headers(meta);
      }

      // HEAD / 101 / 204 / 205 / 304 无响应体
      if (cur_method == "HEAD" || st == 101 || st == 204 || st == 205 || st == 304) {
        return meta;
      }

      // 内容编码：仅 identity 与 gzip/x-gzip；gzip 边收边解压（压缩流未到 Z_STREAM_END 视为截断）
      // 取全部 Content-Encoding 头（重复头也合并），去掉 identity 后只允许唯一 gzip/x-gzip
      std::vector<std::string> ce_tokens;
      for (const auto& v : headerValues(meta, "content-encoding")) {
        for (auto& t : splitHeaderList(v)) {
          if (t != "identity") ce_tokens.push_back(std::move(t));
        }
      }
      const bool is_gzip = (ce_tokens.size() == 1 && (ce_tokens[0] == "gzip" || ce_tokens[0] == "x-gzip"));
      if (!ce_tokens.empty() && !is_gzip) {
        return Error::make(ErrorDomain::Network, "UNSUPPORTED_CONTENT_ENCODING",
                           "Unsupported Content-Encoding", true);
      }
      std::optional<GzipStreamDecoder> gzip;
      if (is_gzip) {
        // 调用方不消费正文时也要解码校验：截断/损坏的 gzip 响应不能因为 on_chunk 为空而静默成功
        gzip.emplace(on_chunk ? on_chunk : ByteSink([](std::string_view) { return true; }));
      }
      auto emit = [&](std::string_view chunk) -> bool {
        if (gzip) return gzip->feed(chunk);
        return on_chunk ? on_chunk(chunk) : true;
      };
      auto finishBody = [&]() -> Result<HttpResponseMeta> {
        if (gzip) {
          auto fin = gzip->finish();
          if (!fin) return fin.error();
        }
        return meta;
      };

      // RFC 9112 §6.3：TE 与 CL 同时出现、重复 CL 不一致、TE 的 coding 不只 chunked 一律拒绝
      bool is_chunked = false;
      std::optional<uint64_t> content_length;
      {
        std::vector<std::string> te_tokens;
        for (const auto& v : headerValues(meta, "transfer-encoding")) {
          for (auto& t : splitHeaderList(v)) te_tokens.push_back(std::move(t));
        }
        for (const auto& v : headerValues(meta, "content-length")) {
          for (const auto& t : splitHeaderList(v)) {
            uint64_t val = 0;
            for (char c : t) {
              if (!std::isdigit(static_cast<unsigned char>(c))) {
                return Error::make(ErrorDomain::Network, "MALFORMED_CONTENT_LENGTH",
                                   "Invalid Content-Length header", true);
              }
              const uint64_t digit = static_cast<uint64_t>(c - '0');
              if (val > (UINT64_MAX - digit) / 10u) {
                return Error::make(ErrorDomain::Network, "MALFORMED_CONTENT_LENGTH",
                                   "Content-Length header overflow", true);
              }
              val = val * 10u + digit;
            }
            if (content_length.has_value() && *content_length != val) {
              return Error::make(ErrorDomain::Network, "MALFORMED_CONTENT_LENGTH",
                                 "Conflicting Content-Length headers", true);
            }
            content_length = val;
          }
        }
        if (!te_tokens.empty()) {
          if (content_length.has_value()) {
            return Error::make(ErrorDomain::Network, "MALFORMED_TRANSFER_ENCODING",
                               "Transfer-Encoding and Content-Length must not both be present", true);
          }
          if (te_tokens.size() != 1 || te_tokens.back() != "chunked") {
            return Error::make(ErrorDomain::Network, "UNSUPPORTED_TRANSFER_ENCODING",
                               "Unsupported Transfer-Encoding (only chunked is handled)", true);
          }
          is_chunked = true;
        }
      }

      const std::string_view initial_body(raw_buf.data() + body_start, raw_buf.size() - body_start);

      // 响应正文读尽（Content-Length 精确匹配，或 chunked 终止块 + trailer 读尽）且双方同意 keep-alive 时把连接放回池。
      // SSE（text/event-stream）是长连接事件流：不归池，连接随请求结束关闭。
      bool is_event_stream = false;
      for (const auto& hv : headerValues(meta, "content-type")) {
        if (toLowerAscii(hv).find("text/event-stream") != std::string::npos) is_event_stream = true;
      }
      auto returnConnectionToPool = [&]() {
        if (is_event_stream) return;
        bool keep_alive = http_version == "1.1";
        bool saw_close = false;  // close 是终态，不能被后面的 keep-alive 覆盖
        for (const auto& v : headerValues(meta, "connection")) {
          for (const auto& t : splitHeaderList(v)) {
            if (t == "close") saw_close = true;
            else if (t == "keep-alive") keep_alive = true;
          }
        }
        for (const auto& [hk, hv] : cur_headers) {
          if (toLowerAscii(hk) != "connection") continue;
          for (const auto& t : splitHeaderList(hv)) {
            if (t == "close") saw_close = true;
          }
        }
        if (saw_close) keep_alive = false;
        if (!keep_alive) return;
        std::scoped_lock lk(pool_mu_);
        const auto now = std::chrono::steady_clock::now();
        size_t total_idle = 0;
        for (auto it = idle_.begin(); it != idle_.end();) {
          std::erase_if(it->second, [&](const IdleStream& e) { return now - e.since > kIdleTtl; });
          if (it->second.empty()) {
            it = idle_.erase(it);
          } else {
            total_idle += it->second.size();
            ++it;
          }
        }
        auto& bucket = idle_[pool_key];
        if (bucket.size() < 2 && total_idle < 8) bucket.push_back(IdleStream{std::move(stream), now});
      };

      if (is_chunked) {
        ChunkedBodyDecoder decoder;
        if (!initial_body.empty()) {
          const auto ds = decoder.feed(initial_body, emit);
          if (ds == ChunkedBodyDecoder::Status::Done) {
            // 只有本次喂入的字节被恰好读完（无余量）才可归池，否则余量会被丢弃导致复用失帧
            if (decoder.consumed() == initial_body.size()) returnConnectionToPool();
            return finishBody();
          }
          if (ds == ChunkedBodyDecoder::Status::AbortedBySink) return finishBody();
          if (ds == ChunkedBodyDecoder::Status::Malformed) {
            return Error::make(ErrorDomain::Network, "MALFORMED_CHUNKED_BODY",
                               "Invalid HTTP chunked encoding", true);
          }
        }
        while (true) {
          auto read_ms = budget.clampTimeout(idle_ms);
          if (!read_ms) return read_ms.error();
          auto n = stream->readSome(io_buf, read_ms.value(), stop);
          if (!n) return n.error();
          if (n.value() == 0) {
            return Error::make(ErrorDomain::Network, "TRUNCATED_CHUNKED_BODY",
                               "Connection closed before terminal 0-length chunk", true);
          }
          const auto ds = decoder.feed(std::string_view(io_buf.data(), n.value()), emit);
          if (ds == ChunkedBodyDecoder::Status::Done) {
            if (decoder.consumed() == n.value()) returnConnectionToPool();
            return finishBody();
          }
          if (ds == ChunkedBodyDecoder::Status::AbortedBySink) return finishBody();
          if (ds == ChunkedBodyDecoder::Status::Malformed) {
            return Error::make(ErrorDomain::Network, "MALFORMED_CHUNKED_BODY",
                               "Invalid HTTP chunked encoding", true);
          }
        }
      }

      if (content_length.has_value()) {
        uint64_t rem = *content_length;
        if (!initial_body.empty() && rem > 0) {
          const size_t take = static_cast<size_t>(std::min<uint64_t>(rem, initial_body.size()));
          if (!emit(initial_body.substr(0, take))) return finishBody();
          rem -= take;
        }
        while (rem > 0) {
          auto read_ms = budget.clampTimeout(idle_ms);
          if (!read_ms) return read_ms.error();
          const size_t ask = static_cast<size_t>(std::min<uint64_t>(rem, io_buf.size()));
          auto n = stream->readSome(std::span<char>(io_buf.data(), ask), read_ms.value(), stop);
          if (!n) return n.error();
          if (n.value() == 0) {
            return Error::make(ErrorDomain::Network, "TRUNCATED_BODY",
                               "Connection closed before Content-Length satisfied", true);
          }
          if (!emit(std::string_view(io_buf.data(), n.value()))) return finishBody();
          rem -= n.value();
        }
        auto fin = finishBody();
        if (!fin) return fin.error();
        // 正文与 Content-Length 精确匹配（头部读缓冲里没有多余字节）时才放回池
        if (initial_body.size() <= *content_length) returnConnectionToPool();
        return fin;
      }

      // 无 Content-Length 且非 chunked：读至连接关闭（EOF）
      if (!initial_body.empty()) {
        if (!emit(initial_body)) return finishBody();
      }
      while (true) {
        auto read_ms = budget.clampTimeout(idle_ms);
        if (!read_ms) return read_ms.error();
        auto n = stream->readSome(io_buf, read_ms.value(), stop);
        if (!n) return n.error();
        if (n.value() == 0) break;
        if (!emit(std::string_view(io_buf.data(), n.value()))) break;
      }
      return finishBody();
    }

    return Error::make(ErrorDomain::Network, "TOO_MANY_REDIRECTS", "Exceeded maximum HTTP redirects");
  }
};

}  // namespace

std::string HttpResponseMeta::headerValue(std::string_view lower_name) const {
  for (const auto& [k, v] : headers) {
    if (k == lower_name) return v;
  }
  return {};
}

std::unique_ptr<IHttpTransport> createDefaultHttpTransport() {
  return std::make_unique<Http1Transport>();
}

std::string defaultUserAgent() {
  // 统一产品 User-Agent 格式：deepseek-harness/<version> (+url) [suffix]
  static constexpr std::string_view kBaseUa =
      "deepseek-harness/" DSH_APP_VERSION " (+https://github.com/deepseek-ai/deepseek-harness)";
  const char* suffix_env = std::getenv("DSH_USER_AGENT_SUFFIX");
  if (suffix_env == nullptr || *suffix_env == '\0') {
    return std::string(kBaseUa);
  }
  const std::string_view suffix(suffix_env);
  auto isTchar = [](unsigned char c) noexcept {
    if (std::isalnum(c)) return true;
    switch (c) {
      case '!': case '#': case '$': case '%': case '&': case '\'': case '*':
      case '+': case '-': case '.': case '^': case '_': case '`': case '|': case '~':
        return true;
      default:
        return false;
    }
  };
  // 校验 RFC 9110 §10.1.5 product = token ["/" product-version]
  size_t slash_pos = std::string_view::npos;
  bool valid = !suffix.empty();
  for (size_t i = 0; i < suffix.size() && valid; ++i) {
    const unsigned char c = static_cast<unsigned char>(suffix[i]);
    if (c == '/') {
      if (slash_pos != std::string_view::npos || i == 0 || i + 1 == suffix.size()) {
        valid = false;
      } else {
        slash_pos = i;
      }
    } else if (!isTchar(c)) {
      valid = false;
    }
  }
  if (!valid) return std::string(kBaseUa);
  std::string out;
  out.reserve(kBaseUa.size() + 1 + suffix.size());
  out.append(kBaseUa).push_back(' ');
  out.append(suffix);
  return out;
}

}  // namespace dsh::net