#include "compat/ssh_host_store.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/storage_json.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <unordered_map>
#include <unordered_set>

namespace dsh::compat {

namespace {

std::filesystem::path resolveDefaultUserSshConfig() {
#ifdef _WIN32
  if (const wchar_t* up = _wgetenv(L"USERPROFILE"); up && *up) {
    return std::filesystem::path(up) / L".ssh" / L"config";
  }
#else
  if (const char* h = std::getenv("HOME"); h && *h) {
    return std::filesystem::path(h) / ".ssh" / "config";
  }
#endif
  return {};
}

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
    sv.remove_suffix(1);
  }
  return std::string(sv);
}

std::string lowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool hasWildcardChars(std::string_view token) noexcept {
  return token.find('*') != std::string_view::npos ||
         token.find('?') != std::string_view::npos ||
         token.find('!') != std::string_view::npos;
}

nlohmann::json profileToJson(const SshHostProfile& p) {
  return {
      {"id", p.id},
      {"title", p.title},
      {"host", p.host},
      {"port", p.port},
      {"user", p.user},
      {"authKind", p.auth_kind},
      {"identityFile", p.identity_file},
      {"credentialRef", p.credential_ref},
      {"proxyJump", p.proxy_jump},
      {"defaultRemoteDir", p.default_remote_dir},
      {"agentToolEnabled", p.agent_tool_enabled},
      {"readOnly", p.read_only},
      {"fromSshConfig", p.from_ssh_config},
      {"createdAt", p.created_at_ms},
      {"updatedAt", p.updated_at_ms},
  };
}

std::optional<SshHostProfile> profileFromJson(const std::string& key, const nlohmann::json& j) {
  if (!j.is_object()) return std::nullopt;
  SshHostProfile p;
  p.id = j.value("id", key);
  if (!SshHostStore::isValidHostId(p.id)) return std::nullopt;
  p.title = j.value("title", p.id);
  p.host = j.value("host", "");
  if (p.host.empty()) return std::nullopt;
  const int raw_port = j.value("port", 22);
  p.port = (raw_port > 0 && raw_port <= 65535) ? static_cast<uint16_t>(raw_port) : 22;
  p.user = j.value("user", "");
  p.auth_kind = j.value("authKind", "agent");
  if (p.auth_kind != "agent" && p.auth_kind != "key" && p.auth_kind != "password") {
    p.auth_kind = "agent";
  }
  p.identity_file = j.value("identityFile", "");
  p.credential_ref = j.value("credentialRef", "");
  p.proxy_jump = j.value("proxyJump", "");
  p.default_remote_dir = j.value("defaultRemoteDir", "");
  p.from_ssh_config = j.value("fromSshConfig", false);
  p.agent_tool_enabled = j.value("agentToolEnabled", !p.from_ssh_config);
  p.read_only = j.value("readOnly", false);
  p.created_at_ms = j.value("createdAt", int64_t{0});
  p.updated_at_ms = j.value("updatedAt", int64_t{0});
  return p;
}

// 轻量扫描 ~/.ssh/config（含单层 Include）提取所有非通配符 Host 别名作为候选主机
void scanSshConfigFile(const std::filesystem::path& file_path,
                       int depth,
                       std::unordered_set<std::wstring>& visited,
                       std::vector<SshHostProfile>& out_hosts) {
  if (depth > 4 || file_path.empty()) return;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(file_path, ec)) return;
  const auto canon = std::filesystem::weakly_canonical(file_path, ec);
  const std::wstring wkey = (ec ? file_path : canon).wstring();
  if (!visited.insert(wkey).second) return;

  std::ifstream in(toNativeLongPath(file_path), std::ios::binary);
  if (!in.is_open()) return;

  struct Block {
    std::vector<std::string> aliases;
    std::string hostname;
    std::string user;
    uint16_t port = 22;
    std::string identity_file;
    std::string proxy_jump;
  };
  std::vector<Block> blocks;
  Block current;

  auto flushBlock = [&]() {
    if (!current.aliases.empty()) {
      blocks.push_back(std::move(current));
      current = Block{};
    }
  };

  std::string line;
  while (std::getline(in, line)) {
    const size_t hash = line.find('#');
    if (hash != std::string::npos) line.erase(hash);
    std::string trimmed = trimAscii(line);
    if (trimmed.empty()) continue;

    size_t sep = trimmed.find_first_of(" \t=");
    if (sep == std::string::npos) continue;
    const std::string key = lowerAscii(trimAscii(std::string_view(trimmed).substr(0, sep)));
    std::string val = trimAscii(std::string_view(trimmed).substr(sep + 1));
    if (!val.empty() && val.front() == '=') {
      val = trimAscii(std::string_view(val).substr(1));
    }
    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
      val = val.substr(1, val.size() - 2);
    }
    if (val.empty()) continue;

    if (key == "include") {
      std::filesystem::path inc(utf::utf8ToWide(val));
      if (inc.is_relative()) {
        inc = file_path.parent_path() / inc;
      }
      if (val.find('*') == std::string::npos && val.find('?') == std::string::npos) {
        scanSshConfigFile(inc, depth + 1, visited, out_hosts);
      } else {
        const auto parent = inc.parent_path();
        if (std::filesystem::is_directory(parent, ec)) {
          for (const auto& dir_ent : std::filesystem::directory_iterator(parent, ec)) {
            if (dir_ent.is_regular_file(ec)) {
              scanSshConfigFile(dir_ent.path(), depth + 1, visited, out_hosts);
            }
          }
        }
      }
      continue;
    }

    if (key == "host") {
      flushBlock();
      size_t pos = 0;
      while (pos < val.size()) {
        while (pos < val.size() && (val[pos] == ' ' || val[pos] == '\t')) ++pos;
        if (pos >= val.size()) break;
        const size_t end = val.find_first_of(" \t", pos);
        const std::string_view tok = std::string_view(val).substr(
            pos, end == std::string::npos ? std::string_view::npos : end - pos);
        if (!tok.empty() && !hasWildcardChars(tok) && SshHostStore::isValidHostId(tok)) {
          current.aliases.emplace_back(tok);
        }
        if (end == std::string::npos) break;
        pos = end + 1;
      }
      continue;
    }

    if (key == "match") {
      flushBlock();
      continue;
    }

    if (current.aliases.empty()) continue;
    if (key == "hostname" && current.hostname.empty()) {
      current.hostname = val;
    } else if (key == "user" && current.user.empty()) {
      current.user = val;
    } else if (key == "port") {
      const int p = std::atoi(val.c_str());
      if (p > 0 && p <= 65535) current.port = static_cast<uint16_t>(p);
    } else if (key == "identityfile" && current.identity_file.empty()) {
      current.identity_file = val;
    } else if (key == "proxyjump" && current.proxy_jump.empty()) {
      current.proxy_jump = val;
    }
  }
  flushBlock();

  std::unordered_set<std::string> seen_ids;
  for (const auto& existing : out_hosts) seen_ids.insert(existing.id);

  for (const auto& b : blocks) {
    for (const auto& alias : b.aliases) {
      if (!seen_ids.insert(alias).second) continue;
      SshHostProfile p;
      p.id = alias;
      p.title = alias;
      p.host = b.hostname.empty() ? alias : b.hostname;
      p.port = b.port;
      p.user = b.user;
      p.auth_kind = b.identity_file.empty() ? "agent" : "key";
      p.identity_file = b.identity_file;
      p.proxy_jump = b.proxy_jump;
      p.from_ssh_config = true;
      // 系统自动发现的主机默认不对普通会话 AI 工具开放，需用户显式勾选授权
      p.agent_tool_enabled = false;
      p.read_only = false;
      out_hosts.push_back(std::move(p));
    }
  }
}

}  // namespace

SshHostStore::SshHostStore(std::filesystem::path dsh_home)
    : native_dir_(nativeDataDir(dsh_home)),
      default_ssh_config_path_(resolveDefaultUserSshConfig()),
      credentials_(CredentialStore::managedFileOnly(native_dir_ / ".ssh-credentials.yaml")) {
  (void)reload();
}

bool SshHostStore::isValidHostId(std::string_view id) noexcept {
  if (id.empty() || id.size() > 128) return false;
  for (char c : id) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    if (!ok) return false;
  }
  return id != "." && id != "..";
}

std::string SshHostStore::makeSecretCredentialRef(std::string_view id) {
  // 凭据 ref 命名规则 REF_PATTERN（^[A-Za-z_][A-Za-z0-9_]*$）：
  // 纯字母/数字/下划线标识保持 "ssh_secret_<id>"；含 '.'/'-' 等字符时规范化并附 FNV-1a 哈希防碰撞
  bool all_posix = true;
  for (char c : id) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_';
    if (!ok) {
      all_posix = false;
      break;
    }
  }
  if (all_posix) {
    return "ssh_secret_" + std::string(id);
  }

  std::string out;
  out.reserve(11 + id.size() + 9);
  out.append("ssh_secret_");
  uint32_t h = 2166136261u;
  for (unsigned char uc : id) {
    h ^= uc;
    h *= 16777619u;
    const bool ok = (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') ||
                    (uc >= '0' && uc <= '9') || uc == '_';
    out.push_back(ok ? static_cast<char>(uc) : '_');
  }
  out.push_back('_');
  static constexpr char kHex[] = "0123456789abcdef";
  for (int shift = 28; shift >= 0; shift -= 4) {
    out.push_back(kHex[(h >> shift) & 0xFu]);
  }
  return out;
}

Result<void> SshHostStore::reload() {
  std::vector<SshHostProfile> loaded_explicit;
  auto doc = loadSingleJsonUnit(native_dir_, "ssh_hosts", 1);
  if (doc) {
    if (auto tit = doc->tables.find("hosts"); tit != doc->tables.end()) {
      for (const auto& [k, v] : tit->second) {
        if (auto parsed = profileFromJson(k, v); parsed.has_value()) {
          loaded_explicit.push_back(std::move(*parsed));
        }
      }
    }
  }
  std::sort(loaded_explicit.begin(), loaded_explicit.end(),
            [](const SshHostProfile& a, const SshHostProfile& b) { return a.id < b.id; });

  std::vector<SshHostProfile> discovered;
  std::unordered_set<std::wstring> visited;
  scanSshConfigFile(default_ssh_config_path_, 0, visited, discovered);

  std::unordered_set<std::string> loaded_secret_refs;
  if (auto refs = credentials_.listManagedRefs(); refs) {
    loaded_secret_refs.insert(refs->begin(), refs->end());
  }

  {
    std::scoped_lock lk(mu_);
    explicit_hosts_ = std::move(loaded_explicit);
    discovered_hosts_ = std::move(discovered);
    cached_secret_refs_ = std::move(loaded_secret_refs);
    refreshAtomicFlagLocked();
  }
  return {};
}

void SshHostStore::refreshAtomicFlagLocked() noexcept {
  bool any = false;
  std::unordered_set<std::string> explicit_ids;
  for (const auto& p : explicit_hosts_) {
    explicit_ids.insert(p.id);
    if (p.agent_tool_enabled) {
      any = true;
    }
  }
  if (!any) {
    for (const auto& d : discovered_hosts_) {
      if (!explicit_ids.contains(d.id) && d.agent_tool_enabled) {
        any = true;
        break;
      }
    }
  }
  has_agent_enabled_host_.store(any, std::memory_order_release);
}

std::vector<SshHostProfile> SshHostStore::listAll() const {
  std::scoped_lock lk(mu_);
  std::vector<SshHostProfile> out = explicit_hosts_;
  std::unordered_set<std::string> seen;
  for (const auto& p : explicit_hosts_) seen.insert(p.id);
  for (const auto& d : discovered_hosts_) {
    if (!seen.contains(d.id)) {
      out.push_back(d);
    }
  }
  return out;
}

std::vector<SshHostProfile> SshHostStore::listAgentEnabled() const {
  std::vector<SshHostProfile> all = listAll();
  std::vector<SshHostProfile> out;
  for (auto& p : all) {
    if (p.agent_tool_enabled) {
      out.push_back(std::move(p));
    }
  }
  return out;
}

std::optional<SshHostProfile> SshHostStore::findById(std::string_view id) const {
  std::scoped_lock lk(mu_);
  for (const auto& p : explicit_hosts_) {
    if (p.id == id) return p;
  }
  for (const auto& d : discovered_hosts_) {
    if (d.id == id) return d;
  }
  return std::nullopt;
}

Result<void> SshHostStore::persistLocked() {
  JsonUnitDocument doc;
  doc.name = "ssh_hosts";
  doc.version = 1;
  doc.global = nlohmann::json::object();
  auto& tbl = doc.tables["hosts"];
  for (const auto& p : explicit_hosts_) {
    tbl[p.id] = profileToJson(p);
  }
  return saveSingleJsonUnit(native_dir_, doc);
}

Result<SshHostProfile> SshHostStore::upsert(SshHostProfile profile,
                                            std::optional<std::string> secret_value) {
  if (!isValidHostId(profile.id)) {
    return Error::make(ErrorDomain::Format, "SSH_INVALID_HOST_ID",
                       "SSH host id must match [A-Za-z0-9._-]+: " + profile.id);
  }
  if (profile.host.empty()) {
    return Error::make(ErrorDomain::Format, "SSH_EMPTY_HOST",
                       "SSH hostname or IP must not be empty");
  }
  if (profile.port == 0) profile.port = 22;
  if (profile.title.empty()) profile.title = profile.id;
  if (profile.auth_kind != "agent" && profile.auth_kind != "key" &&
      profile.auth_kind != "password") {
    profile.auth_kind = "agent";
  }

  std::string old_ref;
  {
    std::scoped_lock lk(mu_);
    auto it = std::find_if(explicit_hosts_.begin(), explicit_hosts_.end(),
                           [&](const SshHostProfile& x) { return x.id == profile.id; });
    if (it != explicit_hosts_.end()) {
      old_ref = it->credential_ref;
    }
  }

  const int64_t now_ms = nowEpochMs();
  std::string added_secret_ref;
  std::vector<std::string> removed_secret_refs;
  if (secret_value.has_value()) {
    const std::string ref = makeSecretCredentialRef(profile.id);
    if (secret_value->empty()) {
      (void)credentials_.unsetRef(ref);
      removed_secret_refs.push_back(ref);
      if (!old_ref.empty() && old_ref != ref) {
        (void)credentials_.unsetRef(old_ref);
        removed_secret_refs.push_back(old_ref);
      }
      profile.credential_ref.clear();
    } else {
      if (auto sr = credentials_.setRef(ref, *secret_value); !sr) {
        return sr.error();
      }
      added_secret_ref = ref;
      // 迁移或更换凭据键时清理历史旧键，避免残留无效键名
      if (!old_ref.empty() && old_ref != ref) {
        (void)credentials_.unsetRef(old_ref);
        removed_secret_refs.push_back(old_ref);
      }
      profile.credential_ref = ref;
    }
  } else if (profile.auth_kind == "agent") {
    // 切换为 SSH Agent 认证时同步清除历史保存的密码/口令，防止残留明文与界面误报
    if (!old_ref.empty()) {
      (void)credentials_.unsetRef(old_ref);
      removed_secret_refs.push_back(old_ref);
    }
    profile.credential_ref.clear();
  }

  {
    std::scoped_lock lk(mu_);
    for (const auto& rm : removed_secret_refs) {
      cached_secret_refs_.erase(rm);
    }
    if (!added_secret_ref.empty()) {
      cached_secret_refs_.insert(added_secret_ref);
    }
    auto it = std::find_if(explicit_hosts_.begin(), explicit_hosts_.end(),
                           [&](const SshHostProfile& x) { return x.id == profile.id; });
    if (it != explicit_hosts_.end()) {
      if (profile.created_at_ms <= 0) profile.created_at_ms = it->created_at_ms;
      if (profile.credential_ref.empty() && !secret_value.has_value() &&
          profile.auth_kind != "agent") {
        profile.credential_ref = it->credential_ref;
      }
      profile.updated_at_ms = now_ms;
      *it = profile;
    } else {
      if (profile.created_at_ms <= 0) profile.created_at_ms = now_ms;
      profile.updated_at_ms = now_ms;
      explicit_hosts_.push_back(profile);
      std::sort(explicit_hosts_.begin(), explicit_hosts_.end(),
                [](const SshHostProfile& a, const SshHostProfile& b) { return a.id < b.id; });
    }
    if (auto pr = persistLocked(); !pr) {
      return pr.error();
    }
    refreshAtomicFlagLocked();
  }
  return profile;
}

Result<bool> SshHostStore::remove(std::string_view id) {
  std::string secret_ref;
  bool removed = false;
  {
    std::scoped_lock lk(mu_);
    auto it = std::find_if(explicit_hosts_.begin(), explicit_hosts_.end(),
                           [&](const SshHostProfile& x) { return x.id == id; });
    if (it != explicit_hosts_.end()) {
      secret_ref = it->credential_ref;
      explicit_hosts_.erase(it);
      removed = true;
      if (auto pr = persistLocked(); !pr) {
        return pr.error();
      }
      refreshAtomicFlagLocked();
    }
  }
  if (!secret_ref.empty()) {
    (void)credentials_.unsetRef(secret_ref);
    std::scoped_lock lk(mu_);
    cached_secret_refs_.erase(secret_ref);
  }
  return removed;
}

Result<size_t> SshHostStore::syncSystemSshConfig(const std::filesystem::path& ssh_config_override) {
  const auto cfg_path =
      ssh_config_override.empty() ? default_ssh_config_path_ : ssh_config_override;
  std::vector<SshHostProfile> discovered;
  std::unordered_set<std::wstring> visited;
  scanSshConfigFile(cfg_path, 0, visited, discovered);
  const size_t count = discovered.size();
  {
    std::scoped_lock lk(mu_);
    discovered_hosts_ = std::move(discovered);
    refreshAtomicFlagLocked();
  }
  return count;
}

bool SshHostStore::hasSecret(std::string_view host_id) const {
  if (host_id.empty()) return false;
  std::scoped_lock lk(mu_);
  for (const auto& p : explicit_hosts_) {
    if (p.id == host_id) {
      return !p.credential_ref.empty() && cached_secret_refs_.contains(p.credential_ref);
    }
  }
  return false;
}

std::optional<std::string> SshHostStore::readSecret(const SshHostProfile& profile) const {
  if (profile.credential_ref.empty()) return std::nullopt;
  auto res = credentials_.resolve(profile.credential_ref);
  if (!res || !res->has_value()) return std::nullopt;
  return std::string((*res)->secret.expose());
}

}  // namespace dsh::compat
