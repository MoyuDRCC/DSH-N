#include "net/tls_socket.h"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

namespace dsh::net {

namespace {

// 进程级共享只读系统根证书包（首次 HTTPS 请求时按标准 Linux 发行版路径加载一次）
struct SharedSystemCaStore {
  mbedtls_x509_crt cacert{};
  bool loaded = false;

  SharedSystemCaStore() {
    (void)::psa_crypto_init();
    mbedtls_x509_crt_init(&cacert);

    auto tryFile = [&](const char* path) -> bool {
      if (!path || *path == '\0') return false;
      std::error_code ec;
      if (!std::filesystem::is_regular_file(path, ec)) return false;
      return mbedtls_x509_crt_parse_file(&cacert, path) >= 0;
    };

    static constexpr const char* kBundleCandidates[] = {
        "/etc/ssl/certs/ca-certificates.crt",                 // Debian / Ubuntu / UOS / Kylin
        "/etc/pki/tls/certs/ca-bundle.crt",                   // RHEL / CentOS / Fedora / OpenEuler
        "/etc/ssl/ca-bundle.pem",                             // openSUSE
        "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",  // Alma / Rocky
        "/etc/ssl/cert.pem",                                  // Alpine
    };

    if (const char* env_file = std::getenv("SSL_CERT_FILE"); tryFile(env_file)) {
      loaded = true;
      return;
    }
    for (const char* p : kBundleCandidates) {
      if (tryFile(p)) {
        loaded = true;
        return;
      }
    }
    if (const char* env_dir = std::getenv("SSL_CERT_DIR"); env_dir && *env_dir != '\0') {
      if (mbedtls_x509_crt_parse_path(&cacert, env_dir) >= 0) loaded = true;
    } else if (mbedtls_x509_crt_parse_path(&cacert, "/etc/ssl/certs") >= 0) {
      loaded = true;
    }
  }

  ~SharedSystemCaStore() { mbedtls_x509_crt_free(&cacert); }
};

SharedSystemCaStore& systemCaStore() {
  static SharedSystemCaStore g_store;
  return g_store;
}

class MbedTlsStream final : public ISocketStream {
public:
  explicit MbedTlsStream(std::unique_ptr<ISocketStream> inner) : inner_(std::move(inner)) {
    mbedtls_ssl_init(&ssl_);
    mbedtls_ssl_config_init(&conf_);
    mbedtls_ctr_drbg_init(&ctr_drbg_);
    mbedtls_entropy_init(&entropy_);
  }

  ~MbedTlsStream() override {
    close();
    mbedtls_ssl_free(&ssl_);
    mbedtls_ssl_config_free(&conf_);
    mbedtls_ctr_drbg_free(&ctr_drbg_);
    mbedtls_entropy_free(&entropy_);
  }

  Result<void> handshake(std::string_view sni_hostname, int64_t timeout_ms, std::stop_token stop) {
    auto& ca = systemCaStore();
    if (!ca.loaded) {
      return Error::make(ErrorDomain::Network, "TLS_CA_MISSING",
                         "No system CA bundle found (set SSL_CERT_FILE if using custom root store)");
    }

    static constexpr const char kPers[] = "dsh_native_tls";
    if (mbedtls_ctr_drbg_seed(&ctr_drbg_, mbedtls_entropy_func, &entropy_,
                              reinterpret_cast<const unsigned char*>(kPers), sizeof(kPers) - 1) != 0) {
      return Error::make(ErrorDomain::Network, "TLS_RNG_FAILED", "mbedtls_ctr_drbg_seed failed");
    }

    if (mbedtls_ssl_config_defaults(&conf_, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
      return Error::make(ErrorDomain::Network, "TLS_CONFIG_FAILED", "mbedtls_ssl_config_defaults failed");
    }

    mbedtls_ssl_conf_authmode(&conf_, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&conf_, &ca.cacert, nullptr);
    mbedtls_ssl_conf_rng(&conf_, mbedtls_ctr_drbg_random, &ctr_drbg_);

    if (mbedtls_ssl_setup(&ssl_, &conf_) != 0) {
      return Error::make(ErrorDomain::Network, "TLS_SETUP_FAILED", "mbedtls_ssl_setup failed");
    }

    const std::string host_str(sni_hostname);
    if (mbedtls_ssl_set_hostname(&ssl_, host_str.c_str()) != 0) {
      return Error::make(ErrorDomain::Network, "TLS_SNI_FAILED", "mbedtls_ssl_set_hostname failed");
    }

    mbedtls_ssl_set_bio(&ssl_, this, &MbedTlsStream::bioSend, &MbedTlsStream::bioRecv, nullptr);

    cur_timeout_ms_ = timeout_ms;
    cur_stop_ = stop;
    last_io_err_.reset();

    while (true) {
      const int rc = mbedtls_ssl_handshake(&ssl_);
      if (rc == 0) break;
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE ||
          rc == MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS || rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
        continue;
      }
      if (last_io_err_.has_value()) return *last_io_err_;
      char err_buf[160]{};
      mbedtls_strerror(rc, err_buf, sizeof(err_buf));
      const bool cert_err = (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED);
      return Error::make(ErrorDomain::Network, cert_err ? "TLS_CERT_INVALID" : "TLS_HANDSHAKE_FAILED",
                         std::string("mbedTLS handshake failed: ") + err_buf, !cert_err);
    }
    return Result<void>::success();
  }

  Result<size_t> readSome(std::span<char> buf, int64_t timeout_ms, std::stop_token stop) override {
    if (buf.empty()) return size_t{0};
    cur_timeout_ms_ = timeout_ms;
    cur_stop_ = stop;
    last_io_err_.reset();

    while (true) {
      const int rc = mbedtls_ssl_read(&ssl_, reinterpret_cast<unsigned char*>(buf.data()), buf.size());
      if (rc > 0) return static_cast<size_t>(rc);
      if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return size_t{0};
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE ||
          rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
        continue;
      }
      if (last_io_err_.has_value()) return *last_io_err_;
      return Error::make(ErrorDomain::Network, "TLS_READ_FAILED",
                         "mbedtls_ssl_read failed (rc=" + std::to_string(rc) + ")", true);
    }
  }

  Result<void> writeAll(std::string_view data, int64_t timeout_ms, std::stop_token stop) override {
    cur_timeout_ms_ = timeout_ms;
    cur_stop_ = stop;
    last_io_err_.reset();

    size_t sent = 0;
    while (sent < data.size()) {
      const int rc = mbedtls_ssl_write(
          &ssl_, reinterpret_cast<const unsigned char*>(data.data() + sent), data.size() - sent);
      if (rc > 0) {
        sent += static_cast<size_t>(rc);
        continue;
      }
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
      if (last_io_err_.has_value()) return *last_io_err_;
      return Error::make(ErrorDomain::Network, "TLS_WRITE_FAILED",
                         "mbedtls_ssl_write failed (rc=" + std::to_string(rc) + ")", true);
    }
    return Result<void>::success();
  }

  void close() noexcept override {
    if (inner_) {
      inner_->close();
    }
  }

private:
  static int bioSend(void* ctx, const unsigned char* buf, size_t len) {
    auto* self = static_cast<MbedTlsStream*>(ctx);
    auto r = self->inner_->writeAll(std::string_view(reinterpret_cast<const char*>(buf), len),
                                   self->cur_timeout_ms_, self->cur_stop_);
    if (!r) {
      self->last_io_err_ = r.error();
      return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return static_cast<int>(len);
  }

  static int bioRecv(void* ctx, unsigned char* buf, size_t len) {
    auto* self = static_cast<MbedTlsStream*>(ctx);
    auto r = self->inner_->readSome(std::span<char>(reinterpret_cast<char*>(buf), len),
                                    self->cur_timeout_ms_, self->cur_stop_);
    if (!r) {
      self->last_io_err_ = r.error();
      return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    return static_cast<int>(r.value());
  }

  std::unique_ptr<ISocketStream> inner_;
  mbedtls_ssl_context ssl_{};
  mbedtls_ssl_config conf_{};
  mbedtls_ctr_drbg_context ctr_drbg_{};
  mbedtls_entropy_context entropy_{};
  int64_t cur_timeout_ms_ = 15'000;
  std::stop_token cur_stop_{};
  std::optional<Error> last_io_err_;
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
  auto tls = std::make_unique<MbedTlsStream>(std::move(transport));
  auto hs = tls->handshake(sni_hostname, handshake_timeout_ms, stop);
  if (!hs) return hs.error();
  return std::unique_ptr<ISocketStream>(std::move(tls));
}

}  // namespace dsh::net
