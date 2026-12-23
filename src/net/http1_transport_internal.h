#pragma once

// HTTP/1.1 传输层的解析、代理隧道与正文编解码辅助（http1_transport_helpers.cpp）。
#include "base/result.h"
#include "net/http_transport.h"
#include "net/proxy_policy.h"
#include "net/tls_socket.h"
#include "net/url.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <zlib.h>

namespace dsh::net::http1 {

std::string toLowerAscii(std::string_view s);
std::string_view trimHttpWs(std::string_view s);
std::vector<std::string> headerValues(const HttpResponseMeta& meta, std::string_view lower_name);
std::vector<std::string> splitHeaderList(std::string_view v);
std::string normalizeDotSegments(std::string_view path);
std::string formatHostHeader(const ParsedUrl& u);
std::string resolveRedirectTargetUrl(const ParsedUrl& base, std::string_view raw_loc);
bool isInternalHostname(std::string_view host);
bool isSensitiveRedirectHeader(std::string_view lower_name);
Result<HttpResponseMeta> parseResponseHeaderBlock(std::string_view hdr_block);

// RFC 9112 §7.1 流式 Transfer-Encoding: chunked 有限状态解码器
class ChunkedBodyDecoder {
public:
  enum class Status : uint8_t { NeedMore, Done, AbortedBySink, Malformed };

  // 本次 feed 恰好消费的字节数（仅在返回 Done 时有效）：调用方据此判断同一缓冲里是否还有多余字节。
  size_t consumed() const noexcept { return consumed_; }

  Status feed(std::string_view data, const ByteSink& sink) {
    size_t i = 0;
    consumed_ = 0;
    while (i < data.size()) {
      switch (state_) {
        case State::ReadSizeLine: {
          const size_t nl = data.find('\n', i);
          if (nl == std::string_view::npos) {
            line_buf_.append(data.substr(i));
            if (line_buf_.size() > 1024) return Status::Malformed;
            return Status::NeedMore;
          }
          line_buf_.append(data.substr(i, nl - i + 1));
          i = nl + 1;
          if (line_buf_.size() < 2 || line_buf_[line_buf_.size() - 2] != '\r') {
            return Status::Malformed;
          }
          std::string_view sz_view(line_buf_.data(), line_buf_.size() - 2);
          const size_t semi = sz_view.find(';');
          if (semi != std::string_view::npos) sz_view = sz_view.substr(0, semi);
          sz_view = trimHttpWs(sz_view);
          if (sz_view.empty()) return Status::Malformed;

          uint64_t chunk_len = 0;
          for (char c : sz_view) {
            uint64_t v = 0;
            if (c >= '0' && c <= '9') v = static_cast<uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v = static_cast<uint64_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v = static_cast<uint64_t>(c - 'A' + 10);
            else return Status::Malformed;
            if (chunk_len > (UINT64_MAX >> 4)) return Status::Malformed;
            chunk_len = (chunk_len << 4) | v;
          }
          line_buf_.clear();
          remaining_ = chunk_len;
          state_ = (chunk_len == 0) ? State::ReadTrailers : State::ReadChunkData;
          break;
        }
        case State::ReadChunkData: {
          const size_t take = static_cast<size_t>(std::min<uint64_t>(remaining_, data.size() - i));
          if (take > 0 && sink) {
            if (!sink(data.substr(i, take))) return Status::AbortedBySink;
          }
          i += take;
          remaining_ -= take;
          if (remaining_ == 0) state_ = State::ReadChunkCr;
          break;
        }
        case State::ReadChunkCr: {
          if (data[i++] != '\r') return Status::Malformed;
          state_ = State::ReadChunkLf;
          break;
        }
        case State::ReadChunkLf: {
          if (data[i++] != '\n') return Status::Malformed;
          state_ = State::ReadSizeLine;
          break;
        }
        case State::ReadTrailers: {
          const size_t nl = data.find('\n', i);
          if (nl == std::string_view::npos) {
            const size_t n = data.size() - i;
            if (trailer_bytes_ + n > 65536) return Status::Malformed;
            trailer_bytes_ += n;
            line_buf_.append(data.substr(i));
            if (line_buf_.size() > 16384) return Status::Malformed;
            return Status::NeedMore;
          }
          const size_t n = nl - i + 1;
          if (trailer_bytes_ + n > 65536) return Status::Malformed;
          trailer_bytes_ += n;
          line_buf_.append(data.substr(i, n));
          i = nl + 1;
          if (line_buf_ == "\r\n") {
            state_ = State::Finished;
            consumed_ = i;
            return Status::Done;
          }
          line_buf_.clear();
          break;
        }
        case State::Finished:
          return Status::Done;
      }
    }
    return Status::NeedMore;
  }

private:
  enum class State : uint8_t { ReadSizeLine, ReadChunkData, ReadChunkCr, ReadChunkLf, ReadTrailers, Finished };
  State state_ = State::ReadSizeLine;
  uint64_t remaining_ = 0;
  size_t trailer_bytes_ = 0;
  size_t consumed_ = 0;
  std::string line_buf_;
};

// 单次 HTTP 请求的总超时预算控制（total_timeout_ms <= 0 时不启用总超时）
struct RequestBudget {
  bool enabled = false;
  std::chrono::steady_clock::time_point deadline{};

  static RequestBudget start(int64_t total_timeout_ms) noexcept {
    RequestBudget b;
    if (total_timeout_ms > 0) {
      b.enabled = true;
      b.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(total_timeout_ms);
    }
    return b;
  }

  // 将本次单步等待超时钳制为 min(cap_ms, remaining_ms)，若总预算已耗尽立即返回 TIMEOUT
  Result<int64_t> clampTimeout(int64_t cap_ms) const {
    if (!enabled) return cap_ms;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return Error::make(ErrorDomain::Network, "TIMEOUT",
                         "HTTP request exceeded total timeout budget", true);
    }
    const int64_t rem_ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
    return std::min(cap_ms, rem_ms);
  }
};

Result<std::unique_ptr<ISocketStream>> dialResolvedEndpoints(
    const std::vector<ResolvedEndpoint>& endpoints,
    uint16_t port,
    int64_t connect_timeout_ms,
    const RequestBudget& budget,
    std::stop_token stop);

Result<std::unique_ptr<ISocketStream>> establishSocks5Tunnel(
    std::unique_ptr<ISocketStream> proxy_stream,
    const ProxyEndpoint& proxy,
    const ParsedUrl& target,
    int64_t timeout_ms,
    const RequestBudget& budget,
    std::stop_token stop);

Result<std::unique_ptr<ISocketStream>> establishConnectTunnel(
    std::unique_ptr<ISocketStream> proxy_stream,
    const ProxyEndpoint& proxy,
    const ParsedUrl& target,
    int64_t timeout_ms,
    const RequestBudget& budget,
    std::stop_token stop);

// gzip 响应体流式解码（zlib inflate，16+MAX_WBITS 即 gzip 容器）；feed 返回 false 表示下游中止或出错
class GzipStreamDecoder {
public:
  explicit GzipStreamDecoder(ByteSink sink) : sink_(std::move(sink)) {
    ok_ = (inflateInit2(&strm_, 16 + MAX_WBITS) == Z_OK);
  }
  ~GzipStreamDecoder() {
    if (ok_) inflateEnd(&strm_);
  }
  GzipStreamDecoder(const GzipStreamDecoder&) = delete;
  GzipStreamDecoder& operator=(const GzipStreamDecoder&) = delete;

  bool feed(std::string_view in) {
    if (!ok_) {
      fail("GZIP_INIT_FAILED", "gzip decoder init failed");
      return false;
    }
    if (failed_) return false;
    if (aborted_) return false;
    if (in.empty()) return true;
    strm_.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    strm_.avail_in = static_cast<uInt>(in.size());
    char out[16384];
    while (true) {
      if (stream_end_) {
        // RFC 1952 允许 gzip 成员拼接：上一成员结束后还有数据就按下一个成员继续解。
        // 成员之间/末尾的全零是常见填充，先跳过；非零且不是合法 gzip 头会在 inflate 里报损坏。
        while (strm_.avail_in > 0 && *strm_.next_in == 0) {
          ++strm_.next_in;
          --strm_.avail_in;
        }
        if (strm_.avail_in == 0) return true;
        if (inflateReset2(&strm_, 16 + MAX_WBITS) != Z_OK) {
          fail("GZIP_INFLATE_FAILED", "gzip decoder reset failed");
          return false;
        }
        stream_end_ = false;
      }
      strm_.next_out = reinterpret_cast<Bytef*>(out);
      strm_.avail_out = sizeof(out);
      const int rc = inflate(&strm_, Z_NO_FLUSH);
      const size_t produced = sizeof(out) - strm_.avail_out;
      if (produced > 0 && sink_ && !sink_(std::string_view(out, produced))) {
        aborted_ = true;  // 下游主动中止（如缓冲上限），不是 gzip 流错误
        return false;
      }
      if (rc == Z_STREAM_END) {
        stream_end_ = true;
        continue;  // 同一段输入里可能还有后续成员
      }
      if (rc != Z_OK && rc != Z_BUF_ERROR) {
        fail("GZIP_INFLATE_FAILED", "gzip response body is corrupt");
        return false;
      }
      if (rc == Z_BUF_ERROR && produced == 0) return true;  // 需要更多输入
      if (strm_.avail_in == 0 && strm_.avail_out > 0) return true;
    }
  }

  Result<void> finish() const {
    if (failed_) return err_;
    if (!ok_) return Error::make(ErrorDomain::Network, "GZIP_INIT_FAILED", "gzip decoder init failed");
    if (aborted_) return Result<void>::success();
    if (!stream_end_) {
      return Error::make(ErrorDomain::Network, "GZIP_TRUNCATED",
                         "gzip response body ended before stream trailer", true);
    }
    return Result<void>::success();
  }

private:
  void fail(const char* code, std::string msg) {
    failed_ = true;
    err_ = Error::make(ErrorDomain::Network, code, std::move(msg), true);
  }
  ByteSink sink_;
  z_stream strm_{};
  bool ok_ = false;
  bool stream_end_ = false;
  bool aborted_ = false;
  bool failed_ = false;
  Error err_;
};

}  // namespace dsh::net::http1
