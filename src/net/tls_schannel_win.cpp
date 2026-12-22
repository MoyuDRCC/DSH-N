#include "net/tls_socket.h"

#include "base/utf.h"

#define SECURITY_WIN32
#define CERT_CHAIN_PARA_HAS_EXTRA_FIELDS
// schannel.h 把 TLS_PARAMETERS / SCH_CREDENTIALS（TLS1.3 必需）放在这个开关内
#define SCHANNEL_USE_BLACKLISTS
#include <windows.h>
#include <winternl.h>
#include <wincrypt.h>
#include <security.h>
#include <schannel.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <vector>

#ifndef SP_PROT_TLS1_3_CLIENT
#  define SP_PROT_TLS1_3_CLIENT 0x00002000
#endif

namespace dsh::net {

namespace {

// 验证远端证书信任链与原始域名 SAN/CN 匹配（即使底层 Socket 连接的是已钉扎 IP 字面量）
Result<void> verifyServerCertificate(CtxtHandle& ctx, const std::wstring& sni_host) {
  PCCERT_CONTEXT remote_cert = nullptr;
  const SECURITY_STATUS qst =
      ::QueryContextAttributesW(&ctx, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &remote_cert);
  if (qst != SEC_E_OK || !remote_cert) {
    return Error::make(ErrorDomain::Network, "TLS_CERT_MISSING",
                       "Failed to retrieve server certificate from SChannel");
  }

  CERT_CHAIN_PARA chain_para{};
  chain_para.cbSize = sizeof(chain_para);
  // 限制 CryptoAPI 离线/断网环境下 AIA/CTL 远端拉取总耗时上限 3s，防止 TLS 握手长时卡死
  chain_para.dwUrlRetrievalTimeout = 3000;
  PCCERT_CHAIN_CONTEXT chain_ctx = nullptr;
  if (!::CertGetCertificateChain(nullptr, remote_cert, nullptr, remote_cert->hCertStore,
                                 &chain_para,
                                 CERT_CHAIN_CACHE_END_CERT | CERT_CHAIN_REVOCATION_ACCUMULATIVE_TIMEOUT,
                                 nullptr, &chain_ctx)) {
    ::CertFreeCertificateContext(remote_cert);
    return Error::make(ErrorDomain::Network, "TLS_CHAIN_BUILD_FAILED",
                       "CertGetCertificateChain failed");
  }

  HTTPSPolicyCallbackData ssl_policy{};
  ssl_policy.cbStruct = sizeof(ssl_policy);
  ssl_policy.dwAuthType = AUTHTYPE_SERVER;
  std::wstring mutable_host = sni_host;
  ssl_policy.pwszServerName = mutable_host.data();

  CERT_CHAIN_POLICY_PARA policy_para{};
  policy_para.cbSize = sizeof(policy_para);
  policy_para.pvExtraPolicyPara = &ssl_policy;

  CERT_CHAIN_POLICY_STATUS policy_status{};
  policy_status.cbSize = sizeof(policy_status);

  const BOOL verified = ::CertVerifyCertificateChainPolicy(
      CERT_CHAIN_POLICY_SSL, chain_ctx, &policy_para, &policy_status);
  const DWORD err_code = policy_status.dwError;

  ::CertFreeCertificateChain(chain_ctx);
  ::CertFreeCertificateContext(remote_cert);

  if (!verified || err_code != ERROR_SUCCESS) {
    return Error::make(ErrorDomain::Network, "TLS_CERT_INVALID",
                       "TLS certificate verification failed (err=" + std::to_string(err_code) + ")");
  }
  return Result<void>::success();
}

class SchannelTlsStream final : public ISocketStream {
public:
  SchannelTlsStream(std::unique_ptr<ISocketStream> inner, std::wstring sni_host)
      : inner_(std::move(inner)), sni_host_(std::move(sni_host)) {
    SecInvalidateHandle(&cred_);
    SecInvalidateHandle(&ctx_);
  }

  ~SchannelTlsStream() override { close(); }

  Result<void> handshake(int64_t timeout_ms, std::stop_token stop) {
    // TLS 1.3 只有通过 SCH_CREDENTIALS 才生效（旧 SCHANNEL_CRED 只能协商到 TLS 1.2）
    TLS_PARAMETERS tls_params{};
    // 显式禁用 TLS1.2 以下的旧协议：grbitDisabledProtocols=0 表示不禁止任何协议，
    // 在系统默认启用旧版的机器上会协商回落（SCH_USE_STRONG_CRYPTO 只限制密码套件不限版本）
    tls_params.grbitDisabledProtocols = SP_PROT_PCT1_CLIENT | SP_PROT_SSL2_CLIENT | SP_PROT_SSL3_CLIENT |
                                        SP_PROT_TLS1_0_CLIENT | SP_PROT_TLS1_1_CLIENT;
    SCH_CREDENTIALS creds{};
    creds.dwVersion = SCH_CREDENTIALS_VERSION;
    creds.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
    creds.cTlsParameters = 1;
    creds.pTlsParameters = &tls_params;

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 1));
    TimeStamp expiry{};
    SECURITY_STATUS st = ::AcquireCredentialsHandleW(
        nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND, nullptr,
        &creds, nullptr, nullptr, &cred_, &expiry);
    if (st != SEC_E_OK) {
      // 旧系统不支持 SCH_CREDENTIALS：回退到 SCHANNEL_CRED（TLS 1.2）
      SCHANNEL_CRED legacy{};
      legacy.dwVersion = SCHANNEL_CRED_VERSION;
      legacy.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
      legacy.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_USE_STRONG_CRYPTO;
      st = ::AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND,
                                       nullptr, &legacy, nullptr, nullptr, &cred_, &expiry);
    }
    if (st != SEC_E_OK) {
      return Error::make(ErrorDomain::Network, "TLS_CRED_FAILED",
                         "AcquireCredentialsHandleW failed (st=" + std::to_string(st) + ")");
    }
    has_cred_ = true;

    auto step = runHandshakeLoop(/*initial=*/true, remainMs(deadline), stop);
    if (!step) return step.error();

    auto cert_ok = verifyServerCertificate(ctx_, sni_host_);
    if (!cert_ok) return cert_ok.error();

    st = ::QueryContextAttributesW(&ctx_, SECPKG_ATTR_STREAM_SIZES, &sizes_);
    if (st != SEC_E_OK || sizes_.cbMaximumMessage == 0) {
      return Error::make(ErrorDomain::Network, "TLS_STREAM_SIZES_FAILED",
                         "QueryContextAttributes(SECPKG_ATTR_STREAM_SIZES) failed");
    }
    return Result<void>::success();
  }

  Result<size_t> readSome(std::span<char> out, int64_t timeout_ms, std::stop_token stop) override {
    if (out.empty()) return size_t{0};
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 1));

    // 1. 优先排空上一帧已解密但上层尚未读完的明文余量
    if (plain_off_ < plain_buf_.size()) {
      return drainPlain(out);
    }
    if (eof_) return size_t{0};

    // 2. 循环解密 cipher_buf_（含握手或上次 DecryptMessage 留下的 SECBUFFER_EXTRA 拼包密文）
    while (true) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "TLS read cancelled");
      }

      if (!cipher_buf_.empty()) {
        SecBuffer bufs[4]{};
        bufs[0].pvBuffer = cipher_buf_.data();
        bufs[0].cbBuffer = static_cast<unsigned long>(cipher_buf_.size());
        bufs[0].BufferType = SECBUFFER_DATA;
        bufs[1].BufferType = SECBUFFER_EMPTY;
        bufs[2].BufferType = SECBUFFER_EMPTY;
        bufs[3].BufferType = SECBUFFER_EMPTY;

        SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
        const SECURITY_STATUS st = ::DecryptMessage(&ctx_, &desc, 0, nullptr);

        if (st == SEC_E_OK || st == SEC_I_RENEGOTIATE) {
          SecBuffer* data_buf = nullptr;
          SecBuffer* extra_buf = nullptr;
          for (auto& b : bufs) {
            if (!data_buf && b.BufferType == SECBUFFER_DATA && b.cbBuffer > 0) data_buf = &b;
            if (!extra_buf && b.BufferType == SECBUFFER_EXTRA && b.cbBuffer > 0) extra_buf = &b;
          }

          // 先拷贝解密出的明文（因为下面 memmove 会覆写 cipher_buf_ 原地内存）
          if (data_buf) {
            plain_buf_.assign(static_cast<const char*>(data_buf->pvBuffer),
                              static_cast<const char*>(data_buf->pvBuffer) + data_buf->cbBuffer);
            plain_off_ = 0;
          }

          if (extra_buf) {
            const size_t rem = extra_buf->cbBuffer;
            std::memmove(cipher_buf_.data(), extra_buf->pvBuffer, rem);
            cipher_buf_.resize(rem);
          } else {
            cipher_buf_.clear();
          }

          // TLS 1.3 服务端握手后发送 NewSessionTicket 或 TLS 1.2 重协商会返回 SEC_I_RENEGOTIATE
          if (st == SEC_I_RENEGOTIATE) {
            const int64_t rem = remainMs(deadline);
            if (rem <= 0) return tlsTimeoutError();
            auto reneg = runHandshakeLoop(/*initial=*/false, rem, stop);
            if (!reneg) return reneg.error();
            auto cert_ok = verifyServerCertificate(ctx_, sni_host_);
            if (!cert_ok) return cert_ok.error();
            const SECURITY_STATUS qst =
                ::QueryContextAttributesW(&ctx_, SECPKG_ATTR_STREAM_SIZES, &sizes_);
            if (qst != SEC_E_OK || sizes_.cbMaximumMessage == 0) {
              return Error::make(ErrorDomain::Network, "TLS_STREAM_SIZES_FAILED",
                                 "QueryContextAttributes after renegotiation failed");
            }
          }

          if (plain_off_ < plain_buf_.size()) {
            return drainPlain(out);
          }
          continue;
        }

        if (st == SEC_I_CONTEXT_EXPIRED) {
          cipher_buf_.clear();
          eof_ = true;
          return size_t{0};
        }

        if (st != SEC_E_INCOMPLETE_MESSAGE) {
          return Error::make(ErrorDomain::Network, "TLS_DECRYPT_FAILED",
                             "DecryptMessage failed (st=" + std::to_string(st) + ")", true);
        }
      }

      // 3. 密文不足一整条 TLS 记录，从底层 Socket 追加读取
      const int64_t rem = remainMs(deadline);
      if (rem <= 0) return tlsTimeoutError();
      char tmp[16384];
      auto n = inner_->readSome(tmp, rem, stop);
      if (!n) return n.error();
      if (n.value() == 0) {
        if (cipher_buf_.empty()) {
          eof_ = true;
          return size_t{0};
        }
        return Error::make(ErrorDomain::Network, "TLS_TRUNCATED",
                           "Underlying socket closed mid-TLS record", true);
      }
      cipher_buf_.insert(cipher_buf_.end(), tmp, tmp + n.value());
    }
  }

  Result<void> writeAll(std::string_view data, int64_t timeout_ms, std::stop_token stop) override {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 1));
    const size_t max_chunk = std::max<size_t>(sizes_.cbMaximumMessage, 1024);
    std::vector<char> packet(sizes_.cbHeader + max_chunk + sizes_.cbTrailer);

    size_t offset = 0;
    while (offset < data.size()) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "TLS write cancelled");
      }
      const size_t chunk = std::min(data.size() - offset, max_chunk);
      std::memcpy(packet.data() + sizes_.cbHeader, data.data() + offset, chunk);

      SecBuffer bufs[4]{};
      bufs[0].pvBuffer = packet.data();
      bufs[0].cbBuffer = sizes_.cbHeader;
      bufs[0].BufferType = SECBUFFER_STREAM_HEADER;

      bufs[1].pvBuffer = packet.data() + sizes_.cbHeader;
      bufs[1].cbBuffer = static_cast<unsigned long>(chunk);
      bufs[1].BufferType = SECBUFFER_DATA;

      bufs[2].pvBuffer = packet.data() + sizes_.cbHeader + chunk;
      bufs[2].cbBuffer = sizes_.cbTrailer;
      bufs[2].BufferType = SECBUFFER_STREAM_TRAILER;

      bufs[3].BufferType = SECBUFFER_EMPTY;

      SecBufferDesc desc{SECBUFFER_VERSION, 4, bufs};
      const SECURITY_STATUS st = ::EncryptMessage(&ctx_, 0, &desc, 0);
      if (st != SEC_E_OK) {
        return Error::make(ErrorDomain::Network, "TLS_ENCRYPT_FAILED",
                           "EncryptMessage failed (st=" + std::to_string(st) + ")", true);
      }

      const size_t total_wire = bufs[0].cbBuffer + bufs[1].cbBuffer + bufs[2].cbBuffer;
      const int64_t rem = remainMs(deadline);
      if (rem <= 0) return tlsTimeoutError();
      auto wr = inner_->writeAll(std::string_view(packet.data(), total_wire), rem, stop);
      if (!wr) return wr.error();
      offset += chunk;
    }
    return Result<void>::success();
  }

  void close() noexcept override {
    if (has_ctx_) {
      ::DeleteSecurityContext(&ctx_);
      SecInvalidateHandle(&ctx_);
      has_ctx_ = false;
    }
    if (has_cred_) {
      ::FreeCredentialsHandle(&cred_);
      SecInvalidateHandle(&cred_);
      has_cred_ = false;
    }
    if (inner_) {
      inner_->close();
    }
  }

private:
  // 总超时预算：内层读写每次都按剩余时间传参，避免慢速对端逐次重置超时
  static int64_t remainMs(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
  }
  static Error tlsTimeoutError() {
    return Error::make(ErrorDomain::Network, "TIMEOUT", "TLS operation timed out", true);
  }

  size_t drainPlain(std::span<char> out) noexcept {
    const size_t avail = plain_buf_.size() - plain_off_;
    const size_t take = std::min(avail, out.size());
    std::memcpy(out.data(), plain_buf_.data() + plain_off_, take);
    plain_off_ += take;
    if (plain_off_ >= plain_buf_.size()) {
      plain_buf_.clear();
      plain_off_ = 0;
    }
    return take;
  }

  Result<void> runHandshakeLoop(bool initial, int64_t timeout_ms, std::stop_token stop) {
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(std::max<int64_t>(timeout_ms, 1));
    const ULONG req_flags = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT |
                            ISC_REQ_CONFIDENTIALITY | ISC_REQ_EXTENDED_ERROR |
                            ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM |
                            ISC_REQ_MANUAL_CRED_VALIDATION;

    bool first_call = initial;
    while (true) {
      if (stop.stop_requested()) {
        return Error::make(ErrorDomain::Cancelled, "ABORTED", "TLS handshake cancelled");
      }

      SecBuffer in_bufs[2]{};
      in_bufs[0].pvBuffer = cipher_buf_.empty() ? nullptr : cipher_buf_.data();
      in_bufs[0].cbBuffer = static_cast<unsigned long>(cipher_buf_.size());
      in_bufs[0].BufferType = SECBUFFER_TOKEN;
      in_bufs[1].BufferType = SECBUFFER_EMPTY;
      SecBufferDesc in_desc{SECBUFFER_VERSION, 2, in_bufs};

      SecBuffer out_buf{};
      out_buf.BufferType = SECBUFFER_TOKEN;
      SecBufferDesc out_desc{SECBUFFER_VERSION, 1, &out_buf};

      ULONG out_attrs = 0;
      TimeStamp ts{};
      const SECURITY_STATUS st = ::InitializeSecurityContextW(
          &cred_,
          first_call ? nullptr : &ctx_,
          sni_host_.data(),
          req_flags,
          0,
          0,
          first_call ? nullptr : &in_desc,
          0,
          &ctx_,
          &out_desc,
          &out_attrs,
          &ts);

      if (first_call && (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED)) {
        has_ctx_ = true;
      }
      first_call = false;

      if (out_buf.pvBuffer != nullptr) {
        Result<void> wr = Result<void>::success();
        if (out_buf.cbBuffer > 0) {
          const int64_t rem = remainMs(deadline);
          if (rem <= 0) {
            ::FreeContextBuffer(out_buf.pvBuffer);
            return tlsTimeoutError();
          }
          std::string_view tok(static_cast<const char*>(out_buf.pvBuffer), out_buf.cbBuffer);
          wr = inner_->writeAll(tok, rem, stop);
        }
        ::FreeContextBuffer(out_buf.pvBuffer);
        if (!wr) return wr.error();
      }

      if (st == SEC_E_INCOMPLETE_MESSAGE) {
        const int64_t rem = remainMs(deadline);
        if (rem <= 0) return tlsTimeoutError();
        char tmp[16384];
        auto n = inner_->readSome(tmp, rem, stop);
        if (!n) return n.error();
        if (n.value() == 0) {
          return Error::make(ErrorDomain::Network, "TLS_HANDSHAKE_EOF",
                             "Connection closed during TLS handshake", true);
        }
        cipher_buf_.insert(cipher_buf_.end(), tmp, tmp + n.value());
        continue;
      }

      // 保留握手包后粘连的加密应用数据（SECBUFFER_EXTRA）供后续 DecryptMessage 消费
      if (in_bufs[1].BufferType == SECBUFFER_EXTRA && in_bufs[1].cbBuffer > 0) {
        const size_t rem = in_bufs[1].cbBuffer;
        const size_t off = cipher_buf_.size() - rem;
        std::memmove(cipher_buf_.data(), cipher_buf_.data() + off, rem);
        cipher_buf_.resize(rem);
      } else if (!first_call) {
        cipher_buf_.clear();
      }

      if (st == SEC_E_OK) {
        return Result<void>::success();
      }
      if (st == SEC_I_CONTINUE_NEEDED) {
        if (cipher_buf_.empty()) {
          const int64_t rem = remainMs(deadline);
          if (rem <= 0) return tlsTimeoutError();
          char tmp[16384];
          auto n = inner_->readSome(tmp, rem, stop);
          if (!n) return n.error();
          if (n.value() == 0) {
            return Error::make(ErrorDomain::Network, "TLS_HANDSHAKE_EOF",
                               "Connection closed awaiting server TLS flight", true);
          }
          cipher_buf_.insert(cipher_buf_.end(), tmp, tmp + n.value());
        }
        continue;
      }

      return Error::make(ErrorDomain::Network, "TLS_HANDSHAKE_FAILED",
                         "SChannel handshake failed (st=" + std::to_string(st) + ")");
    }
  }

  std::unique_ptr<ISocketStream> inner_;
  std::wstring sni_host_;
  CredHandle cred_{};
  CtxtHandle ctx_{};
  SecPkgContext_StreamSizes sizes_{};
  bool has_cred_ = false;
  bool has_ctx_ = false;
  bool eof_ = false;
  std::vector<char> cipher_buf_;
  std::vector<char> plain_buf_;
  size_t plain_off_ = 0;
};

}  // namespace

Result<std::unique_ptr<ISocketStream>> upgradeClientTls(
    std::unique_ptr<ISocketStream> transport,
    std::string_view sni_hostname,
    int64_t handshake_timeout_ms,
    std::stop_token stop) {
  if (!transport) {
    return Error::make(ErrorDomain::Network, "TLS_NO_TRANSPORT", "Underlying socket stream is null");
  }
  auto tls = std::make_unique<SchannelTlsStream>(std::move(transport), utf::utf8ToWide(sni_hostname));
  auto hs = tls->handshake(handshake_timeout_ms, stop);
  if (!hs) return hs.error();
  return std::unique_ptr<ISocketStream>(std::move(tls));
}

}  // namespace dsh::net
