#include "exec/ssh/ssh_auth.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "exec/ssh/ssh_socket_util.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <span>
#include <vector>

namespace dsh::exec::ssh {

namespace {

std::mutex g_known_hosts_mu;
std::mutex g_kbd_secret_mu;
thread_local std::string g_tls_kbd_password;

const char* hostKeyAlgoLabel(int key_type) noexcept {
  switch (key_type) {
    case LIBSSH2_HOSTKEY_TYPE_ED25519:    return "ssh-ed25519";
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:  return "ecdsa-sha2-nistp256";
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:  return "ecdsa-sha2-nistp384";
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:  return "ecdsa-sha2-nistp521";
    case LIBSSH2_HOSTKEY_TYPE_RSA:        return "ssh-rsa";
    default:                              return "ssh-unknown";
  }
}

int mapHostKeyTypeToKnownHostMask(int key_type) noexcept {
  switch (key_type) {
    case LIBSSH2_HOSTKEY_TYPE_ED25519:    return LIBSSH2_KNOWNHOST_KEY_ED25519;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:  return LIBSSH2_KNOWNHOST_KEY_ECDSA_256;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:  return LIBSSH2_KNOWNHOST_KEY_ECDSA_384;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:  return LIBSSH2_KNOWNHOST_KEY_ECDSA_521;
    case LIBSSH2_HOSTKEY_TYPE_RSA:        return LIBSSH2_KNOWNHOST_KEY_SSHRSA;
    default:                              return LIBSSH2_KNOWNHOST_KEY_UNKNOWN;
  }
}

std::string formatSha256Fingerprint(const char* raw_key, size_t key_len) {
  const std::string_view key_sv(raw_key, key_len);
  const auto digest = crypto::sha256(key_sv);
  std::string b64 = crypto::toBase64(std::span<const uint8_t>(digest.data(), digest.size()));
  while (!b64.empty() && b64.back() == '=') {
    b64.pop_back();
  }
  return "SHA256:" + b64;
}

const char* knownHostMaskToAlgoLabel(int typemask) noexcept {
  switch (typemask & LIBSSH2_KNOWNHOST_KEY_MASK) {
    case LIBSSH2_KNOWNHOST_KEY_ED25519:    return "ssh-ed25519";
    case LIBSSH2_KNOWNHOST_KEY_ECDSA_256:  return "ecdsa-sha2-nistp256";
    case LIBSSH2_KNOWNHOST_KEY_ECDSA_384:  return "ecdsa-sha2-nistp384";
    case LIBSSH2_KNOWNHOST_KEY_ECDSA_521:  return "ecdsa-sha2-nistp521";
    case LIBSSH2_KNOWNHOST_KEY_SSHRSA:     return "ssh-rsa";
    case LIBSSH2_KNOWNHOST_KEY_SSHDSS:     return "ssh-dss";
    default:                               return "ssh-unknown";
  }
}

std::string lowerHostAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

// 判定 known_hosts 单条记录的名称字段是否命中目标 host:port（支持逗号分隔多主机及 [host]:port）
bool matchesKnownHostPattern(const char* raw_name, std::string_view host, uint16_t port) {
  if (raw_name == nullptr || *raw_name == '\0' || host.empty()) return false;
  const std::string host_lc = lowerHostAscii(host);
  const std::string bracketed = "[" + host_lc + "]:" + std::to_string(port);
  const std::string_view field(raw_name);
  size_t pos = 0;
  while (pos <= field.size()) {
    const size_t comma = field.find(',', pos);
    const std::string_view tok =
        (comma == std::string_view::npos) ? field.substr(pos) : field.substr(pos, comma - pos);
    const std::string tok_lc = lowerHostAscii(tok);
    if (tok_lc == bracketed || (port == 22 && tok_lc == host_lc)) {
      return true;
    }
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return false;
}

Result<void> atomicWriteKnownHostsLocked(LIBSSH2_KNOWNHOSTS* nh,
                                         const std::filesystem::path& kh_path) {
  std::error_code ec;
  std::filesystem::create_directories(kh_path.parent_path(), ec);
  const std::filesystem::path tmp_kh = kh_path.wstring() + L".dsh-tmp";
  const std::string tmp_u8 = utf::wideToUtf8(tmp_kh.wstring());
  if (libssh2_knownhost_writefile(nh, tmp_u8.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH) != 0) {
    std::filesystem::remove(tmp_kh, ec);
    return Error::make(ErrorDomain::Io, "SSH_KNOWNHOSTS_SAVE_FAILED",
                       "Failed to write ~/.ssh/known_hosts");
  }
  std::filesystem::rename(tmp_kh, kh_path, ec);
  if (ec) {
    std::filesystem::copy_file(tmp_kh, kh_path,
                               std::filesystem::copy_options::overwrite_existing, ec);
    std::error_code rm_ec;
    std::filesystem::remove(tmp_kh, rm_ec);
    if (ec) {
      return Error::make(ErrorDomain::Io, "SSH_KNOWNHOSTS_SAVE_FAILED",
                         "Failed to replace ~/.ssh/known_hosts");
    }
  }
  return {};
}

void kbdInteractiveCallback(const char* /*name*/,
                            int /*name_len*/,
                            const char* /*instruction*/,
                            int /*instruction_len*/,
                            int num_prompts,
                            const LIBSSH2_USERAUTH_KBDINT_PROMPT* /*prompts*/,
                            LIBSSH2_USERAUTH_KBDINT_RESPONSE* responses,
                            void** /*abstract*/) {
  if (num_prompts <= 0 || responses == nullptr) return;
  for (int i = 0; i < num_prompts; ++i) {
    const size_t n = g_tls_kbd_password.size();
    char* copy = static_cast<char*>(std::malloc(n + 1));
    if (copy != nullptr) {
      if (n > 0) std::memcpy(copy, g_tls_kbd_password.data(), n);
      copy[n] = '\0';
      responses[i].text = copy;
      responses[i].length = static_cast<unsigned int>(n);
    }
  }
}

template <typename StepFn>
int runNonBlockingAuth(StepFn&& fn,
                       const SshSocketWaitFn& wait_socket,
                       std::stop_token stop,
                       int timeout_sec = 20) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_sec);
  for (;;) {
    if (stop.stop_requested()) return LIBSSH2_ERROR_TIMEOUT;
    const int rc = fn();
    if (rc != LIBSSH2_ERROR_EAGAIN) return rc;
    if (std::chrono::steady_clock::now() >= deadline) return LIBSSH2_ERROR_TIMEOUT;
    if (!wait_socket(250, stop)) return LIBSSH2_ERROR_TIMEOUT;
  }
}

bool tryAgentAuthWithPath(LIBSSH2_SESSION* session,
                          const char* username,
                          const char* custom_agent_path,
                          const SshSocketWaitFn& wait_socket,
                          std::stop_token stop) {
  LIBSSH2_AGENT* agent = libssh2_agent_init(session);
  if (agent == nullptr) return false;

  struct AgentGuard {
    LIBSSH2_AGENT* a;
    bool connected = false;
    ~AgentGuard() {
      if (connected) (void)libssh2_agent_disconnect(a);
      libssh2_agent_free(a);
    }
  } guard{agent};

  if (custom_agent_path != nullptr && *custom_agent_path != '\0') {
    libssh2_agent_set_identity_path(agent, custom_agent_path);
  }

  if (runNonBlockingAuth([&]() { return libssh2_agent_connect(agent); }, wait_socket, stop) != 0) {
    return false;
  }
  guard.connected = true;

  if (runNonBlockingAuth([&]() { return libssh2_agent_list_identities(agent); }, wait_socket, stop) != 0) {
    return false;
  }

  struct libssh2_agent_publickey* identity = nullptr;
  struct libssh2_agent_publickey* prev = nullptr;
  for (;;) {
    const int grc = libssh2_agent_get_identity(agent, &identity, prev);
    if (grc == 1 || grc < 0 || identity == nullptr) break;
    const int arc = runNonBlockingAuth(
        [&]() { return libssh2_agent_userauth(agent, username, identity); }, wait_socket, stop);
    if (arc == 0) {
      return true;
    }
    prev = identity;
  }
  return false;
}

bool trySystemSshAgent(LIBSSH2_SESSION* session,
                       const std::string& username,
                       const SshSocketWaitFn& wait_socket,
                       std::stop_token stop) {
  // 1. 先走默认探测（POSIX $SSH_AUTH_SOCK 或 Windows Pageant / 默认管道）
  if (tryAgentAuthWithPath(session, username.c_str(), nullptr, wait_socket, stop)) {
    return true;
  }
#ifdef _WIN32
  // 2. Windows 10/11 原生 OpenSSH Agent 命名管道显式直连
  if (tryAgentAuthWithPath(session, username.c_str(),
                           "\\\\.\\pipe\\openssh-ssh-agent", wait_socket, stop)) {
    return true;
  }
#endif
  return false;
}

bool tryPrivateKeyFiles(LIBSSH2_SESSION* session,
                        const ResolvedSshEndpoint& endpoint,
                        const SshSocketWaitFn& wait_socket,
                        std::stop_token stop) {
  const char* passphrase = endpoint.secret.empty() ? nullptr : endpoint.secret.c_str();
  for (const auto& key_path : endpoint.identity_files) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(key_path, ec)) continue;
    const std::string priv_u8 = utf::wideToUtf8(key_path.wstring());
    std::filesystem::path pub_cand = key_path;
    pub_cand += ".pub";
    const bool has_pub = std::filesystem::is_regular_file(pub_cand, ec);
    const std::string pub_u8 = has_pub ? utf::wideToUtf8(pub_cand.wstring()) : std::string{};

    const int rc = runNonBlockingAuth(
        [&]() {
          return libssh2_userauth_publickey_fromfile_ex(
              session,
              endpoint.user.c_str(),
              static_cast<unsigned int>(endpoint.user.size()),
              has_pub ? pub_u8.c_str() : nullptr,
              priv_u8.c_str(),
              passphrase);
        },
        wait_socket,
        stop);
    if (rc == 0) {
      return true;
    }
  }
  return false;
}

bool tryPasswordOrKbdAuth(LIBSSH2_SESSION* session,
                          const ResolvedSshEndpoint& endpoint,
                          const SshSocketWaitFn& wait_socket,
                          std::stop_token stop) {
  if (endpoint.secret.empty()) return false;

  const int prc = runNonBlockingAuth(
      [&]() {
        return libssh2_userauth_password_ex(
            session,
            endpoint.user.c_str(),
            static_cast<unsigned int>(endpoint.user.size()),
            endpoint.secret.c_str(),
            static_cast<unsigned int>(endpoint.secret.size()),
            nullptr);
      },
      wait_socket,
      stop);
  if (prc == 0) return true;

  std::scoped_lock lk(g_kbd_secret_mu);
  g_tls_kbd_password = endpoint.secret;
  struct WipeKbdGuard {
    ~WipeKbdGuard() {
      crypto::secureWipeMemory(g_tls_kbd_password.data(), g_tls_kbd_password.size());
      g_tls_kbd_password.clear();
    }
  } wipe_guard;
  const int krc = runNonBlockingAuth(
      [&]() {
        return libssh2_userauth_keyboard_interactive_ex(
            session,
            endpoint.user.c_str(),
            static_cast<unsigned int>(endpoint.user.size()),
            &kbdInteractiveCallback);
      },
      wait_socket,
      stop);
  return krc == 0;
}

}  // namespace

Result<std::string> verifyOrTrustHostKey(LIBSSH2_SESSION* session,
                                         const ResolvedSshEndpoint& endpoint,
                                         agent::IUserInteractionGate* interaction_gate,
                                         std::stop_token stop) {
  size_t key_len = 0;
  int key_type = LIBSSH2_HOSTKEY_TYPE_UNKNOWN;
  const char* raw_key = libssh2_session_hostkey(session, &key_len, &key_type);
  if (raw_key == nullptr || key_len == 0) {
    return Error::make(ErrorDomain::Network, "SSH_NO_HOST_KEY",
                       "Remote SSH server did not present a valid host key");
  }

  const std::string fingerprint = formatSha256Fingerprint(raw_key, key_len);
  const int key_mask = mapHostKeyTypeToKnownHostMask(key_type);
  if (key_mask == LIBSSH2_KNOWNHOST_KEY_UNKNOWN) {
    return Error::make(ErrorDomain::Network, "SSH_UNSUPPORTED_HOST_KEY",
                       "Unsupported SSH host key algorithm");
  }

  const std::filesystem::path kh_path = defaultKnownHostsPath();
  const std::string kh_u8 = utf::wideToUtf8(kh_path.wstring());

  int check_rc = LIBSSH2_KNOWNHOST_CHECK_FAILURE;
  {
    std::scoped_lock lk(g_known_hosts_mu);
    LIBSSH2_KNOWNHOSTS* nh = libssh2_knownhost_init(session);
    if (nh == nullptr) {
      return Error::make(ErrorDomain::Network, "SSH_KNOWNHOSTS_INIT_FAILED",
                         "Failed to initialize libssh2 known_hosts verifier");
    }
    std::error_code ec;
    if (std::filesystem::is_regular_file(kh_path, ec)) {
      (void)libssh2_knownhost_readfile(nh, kh_u8.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH);
    }
    struct libssh2_knownhost* matched = nullptr;
    check_rc = libssh2_knownhost_checkp(
        nh,
        endpoint.host.c_str(),
        static_cast<int>(endpoint.port),
        raw_key,
        key_len,
        LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | key_mask,
        &matched);
    libssh2_knownhost_free(nh);
  }

  if (check_rc == LIBSSH2_KNOWNHOST_CHECK_MATCH) {
    return fingerprint;
  }

  if (check_rc == LIBSSH2_KNOWNHOST_CHECK_MISMATCH) {
    return Error::make(
        ErrorDomain::Network,
        "SSH_HOST_KEY_MISMATCH",
        "REMOTE HOST IDENTIFICATION HAS CHANGED for " + endpoint.host + ":" +
            std::to_string(endpoint.port) + " (" + fingerprint +
            "). Connection blocked to prevent MITM attack; verify ~/.ssh/known_hosts.");
  }

  if (interaction_gate == nullptr) {
    return Error::make(
        ErrorDomain::Network,
        "SSH_HOST_KEY_UNTRUSTED",
        "Unknown SSH host key for " + endpoint.host + ":" + std::to_string(endpoint.port) +
            " (" + std::string(hostKeyAlgoLabel(key_type)) + " " + fingerprint +
            "). Test connection in Settings -> SSH first to trust this host.");
  }

  agent::UserQuestionItem prompt_item;
  prompt_item.header = "SSH Host Key";
  prompt_item.question = "首次连接远程主机 " + endpoint.host + ":" + std::to_string(endpoint.port) +
                         "\n算法: " + std::string(hostKeyAlgoLabel(key_type)) +
                         "\n公钥指纹: " + fingerprint + "\n是否信任并写入 ~/.ssh/known_hosts？";
  prompt_item.options = {
      {"Trust and connect", "将公钥指纹保存至 ~/.ssh/known_hosts 并继续连接"},
      {"Reject", "拒绝连接"},
  };

  const auto decision = interaction_gate->askQuestions(
      "ssh-tofu", "ssh_hostkey_" + endpoint.profile_id, {prompt_item}, stop);
  if (decision.cancelled || decision.answers.empty() || decision.answers[0].empty() ||
      decision.answers[0][0] != "Trust and connect") {
    return Error::make(ErrorDomain::Cancelled, "SSH_HOST_KEY_REJECTED",
                       "SSH host key fingerprint was not trusted by user");
  }

  // 原子重读并写回 ~/.ssh/known_hosts
  {
    std::scoped_lock lk(g_known_hosts_mu);
    std::error_code ec;
    std::filesystem::create_directories(kh_path.parent_path(), ec);
    LIBSSH2_KNOWNHOSTS* nh = libssh2_knownhost_init(session);
    if (nh == nullptr) {
      return Error::make(ErrorDomain::Io, "SSH_KNOWNHOSTS_SAVE_FAILED", "knownhost_init failed");
    }
    if (std::filesystem::is_regular_file(kh_path, ec)) {
      (void)libssh2_knownhost_readfile(nh, kh_u8.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH);
    }
    const std::string host_entry = (endpoint.port == 22)
                                       ? endpoint.host
                                       : ("[" + endpoint.host + "]:" + std::to_string(endpoint.port));
    const int add_rc = libssh2_knownhost_addc(
        nh,
        host_entry.c_str(),
        nullptr,
        raw_key,
        key_len,
        "dsh-n",
        5,
        LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW | key_mask,
        nullptr);
    Result<void> write_res;
    if (add_rc != 0) {
      write_res = Error::make(ErrorDomain::Io, "SSH_KNOWNHOSTS_SAVE_FAILED",
                              "Failed to append trusted host key");
    } else {
      write_res = atomicWriteKnownHostsLocked(nh, kh_path);
    }
    libssh2_knownhost_free(nh);
    if (!write_res) return write_res.error();
  }
  return fingerprint;
}

Result<std::vector<KnownHostKeyEntry>> queryKnownHostFingerprints(
    std::string_view host,
    uint16_t port,
    const std::filesystem::path& known_hosts_override) {
  detail::ensureLibssh2Initialized();
  const std::filesystem::path kh_path =
      known_hosts_override.empty() ? defaultKnownHostsPath() : known_hosts_override;
  std::vector<KnownHostKeyEntry> entries;
  if (host.empty()) return entries;

  std::error_code ec;
  if (!std::filesystem::is_regular_file(kh_path, ec)) return entries;

  std::scoped_lock lk(g_known_hosts_mu);
  LIBSSH2_SESSION* tmp_sess = libssh2_session_init();
  if (tmp_sess == nullptr) {
    return Error::make(ErrorDomain::Network, "SSH_SESSION_INIT_FAILED",
                       "Failed to initialize libssh2 session for known_hosts query");
  }
  LIBSSH2_KNOWNHOSTS* nh = libssh2_knownhost_init(tmp_sess);
  if (nh == nullptr) {
    libssh2_session_free(tmp_sess);
    return Error::make(ErrorDomain::Network, "SSH_KNOWNHOSTS_INIT_FAILED",
                       "Failed to initialize libssh2 known_hosts");
  }

  const std::string kh_u8 = utf::wideToUtf8(kh_path.wstring());
  (void)libssh2_knownhost_readfile(nh, kh_u8.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH);

  struct libssh2_knownhost* store = nullptr;
  struct libssh2_knownhost* prev = nullptr;
  while (libssh2_knownhost_get(nh, &store, prev) == 0 && store != nullptr) {
    prev = store;
    if (!matchesKnownHostPattern(store->name, host, port)) continue;
    KnownHostKeyEntry item;
    item.host_pattern = store->name ? store->name : "";
    item.algorithm = knownHostMaskToAlgoLabel(store->typemask);
    if (store->key != nullptr && *store->key != '\0') {
      if (auto decoded = crypto::fromBase64(store->key); decoded.has_value() && !decoded->empty()) {
        item.fingerprint = formatSha256Fingerprint(
            reinterpret_cast<const char*>(decoded->data()), decoded->size());
      } else {
        item.fingerprint = store->key;
      }
    }
    entries.push_back(std::move(item));
  }

  libssh2_knownhost_free(nh);
  libssh2_session_free(tmp_sess);
  return entries;
}

Result<size_t> forgetKnownHostKeys(
    std::string_view host,
    uint16_t port,
    const std::filesystem::path& known_hosts_override) {
  detail::ensureLibssh2Initialized();
  const std::filesystem::path kh_path =
      known_hosts_override.empty() ? defaultKnownHostsPath() : known_hosts_override;
  if (host.empty()) return size_t{0};

  std::error_code ec;
  if (!std::filesystem::is_regular_file(kh_path, ec)) return size_t{0};

  std::scoped_lock lk(g_known_hosts_mu);
  LIBSSH2_SESSION* tmp_sess = libssh2_session_init();
  if (tmp_sess == nullptr) {
    return Error::make(ErrorDomain::Network, "SSH_SESSION_INIT_FAILED",
                       "Failed to initialize libssh2 session for known_hosts removal");
  }
  LIBSSH2_KNOWNHOSTS* nh = libssh2_knownhost_init(tmp_sess);
  if (nh == nullptr) {
    libssh2_session_free(tmp_sess);
    return Error::make(ErrorDomain::Network, "SSH_KNOWNHOSTS_INIT_FAILED",
                       "Failed to initialize libssh2 known_hosts");
  }

  const std::string kh_u8 = utf::wideToUtf8(kh_path.wstring());
  (void)libssh2_knownhost_readfile(nh, kh_u8.c_str(), LIBSSH2_KNOWNHOST_FILE_OPENSSH);

  std::vector<struct libssh2_knownhost*> doomed;
  struct libssh2_knownhost* store = nullptr;
  struct libssh2_knownhost* prev = nullptr;
  while (libssh2_knownhost_get(nh, &store, prev) == 0 && store != nullptr) {
    prev = store;
    if (matchesKnownHostPattern(store->name, host, port)) {
      doomed.push_back(store);
    }
  }

  size_t removed = 0;
  for (auto* target : doomed) {
    if (libssh2_knownhost_del(nh, target) == 0) {
      ++removed;
    }
  }

  Result<void> write_res;
  if (removed > 0) {
    write_res = atomicWriteKnownHostsLocked(nh, kh_path);
  }
  libssh2_knownhost_free(nh);
  libssh2_session_free(tmp_sess);
  if (!write_res) return write_res.error();
  return removed;
}

Result<void> authenticateSshSession(LIBSSH2_SESSION* session,
                                    const ResolvedSshEndpoint& endpoint,
                                    const SshSocketWaitFn& wait_socket,
                                    std::stop_token stop) {
  // 先探测服务端支持的认证列表（有些服务端在 userauth_list 阶段即返回已认证）
  (void)runNonBlockingAuth(
      [&]() -> int {
        char* list = libssh2_userauth_list(
            session, endpoint.user.c_str(), static_cast<unsigned int>(endpoint.user.size()));
        if (list != nullptr || libssh2_userauth_authenticated(session)) return 0;
        const int last_err = libssh2_session_last_errno(session);
        return last_err == LIBSSH2_ERROR_EAGAIN ? LIBSSH2_ERROR_EAGAIN : 0;
      },
      wait_socket,
      stop);

  if (libssh2_userauth_authenticated(session)) {
    return {};
  }

  if (endpoint.auth_kind == "password") {
    if (tryPasswordOrKbdAuth(session, endpoint, wait_socket, stop)) return {};
    if (tryPrivateKeyFiles(session, endpoint, wait_socket, stop)) return {};
    if (trySystemSshAgent(session, endpoint.user, wait_socket, stop)) return {};
  } else if (endpoint.auth_kind == "key") {
    if (tryPrivateKeyFiles(session, endpoint, wait_socket, stop)) return {};
    if (trySystemSshAgent(session, endpoint.user, wait_socket, stop)) return {};
    if (tryPasswordOrKbdAuth(session, endpoint, wait_socket, stop)) return {};
  } else {
    // 默认 agent 优先，依次回退本地私钥与保存口令
    if (trySystemSshAgent(session, endpoint.user, wait_socket, stop)) return {};
    if (tryPrivateKeyFiles(session, endpoint, wait_socket, stop)) return {};
    if (tryPasswordOrKbdAuth(session, endpoint, wait_socket, stop)) return {};
  }

  return Error::make(
      ErrorDomain::Credential,
      "SSH_AUTH_FAILED",
      "SSH authentication failed for " + endpoint.user + "@" + endpoint.host + ":" +
          std::to_string(endpoint.port) + " (method=" + endpoint.auth_kind + ")");
}

}  // namespace dsh::exec::ssh
