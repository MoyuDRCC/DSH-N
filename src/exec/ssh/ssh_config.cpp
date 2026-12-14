#include "exec/ssh/ssh_config.h"

#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <unordered_set>

namespace dsh::exec::ssh {

namespace {

std::filesystem::path userHomeDir() {
#ifdef _WIN32
  if (const wchar_t* up = _wgetenv(L"USERPROFILE"); up && *up) {
    return std::filesystem::path(up);
  }
#else
  if (const char* h = std::getenv("HOME"); h && *h) {
    return std::filesystem::path(h);
  }
#endif
  return std::filesystem::current_path();
}

std::string currentSystemUsername() {
#ifdef _WIN32
  if (const wchar_t* u = _wgetenv(L"USERNAME"); u && *u) {
    return utf::wideToUtf8(u);
  }
#else
  if (const char* u = std::getenv("USER"); u && *u) {
    return u;
  }
#endif
  return "root";
}

std::filesystem::path expandTildePath(std::string_view raw) {
  if (raw == "~") return userHomeDir();
  if (raw.starts_with("~/") || raw.starts_with("~\\")) {
    return userHomeDir() / std::filesystem::path(utf::utf8ToWide(raw.substr(2)));
  }
  return std::filesystem::path(utf::utf8ToWide(raw));
}

std::string trimWs(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
    sv.remove_suffix(1);
  }
  return std::string(sv);
}

std::string toLowerAscii(std::string_view sv) {
  std::string s(sv);
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

bool wildcardMatch(std::string_view pattern, std::string_view text) noexcept {
  size_t p = 0;
  size_t t = 0;
  size_t star_p = std::string_view::npos;
  size_t star_t = 0;

  while (t < text.size()) {
    if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == text[t])) {
      ++p;
      ++t;
    } else if (p < pattern.size() && pattern[p] == '*') {
      star_p = p++;
      star_t = t;
    } else if (star_p != std::string_view::npos) {
      p = star_p + 1;
      t = ++star_t;
    } else {
      return false;
    }
  }
  while (p < pattern.size() && pattern[p] == '*') ++p;
  return p == pattern.size();
}

bool hostRuleMatches(const std::vector<std::string>& patterns, std::string_view target) noexcept {
  bool matched_positive = false;
  for (const auto& pat : patterns) {
    if (pat.empty()) continue;
    if (pat.front() == '!') {
      if (wildcardMatch(std::string_view(pat).substr(1), target)) {
        return false;
      }
    } else if (wildcardMatch(pat, target)) {
      matched_positive = true;
    }
  }
  return matched_positive;
}

struct SshConfigOptions {
  std::optional<std::string> hostname;
  std::optional<std::string> user;
  std::optional<uint16_t> port;
  std::vector<std::string> identity_files;
  std::optional<std::string> proxy_jump;
  std::optional<int> server_alive_interval;
};

void applySshConfigFile(const std::filesystem::path& cfg_path,
                        std::string_view target_alias,
                        int depth,
                        std::unordered_set<std::wstring>& visited,
                        SshConfigOptions& acc) {
  if (depth > 5 || cfg_path.empty()) return;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(cfg_path, ec)) return;
  const auto canon = std::filesystem::weakly_canonical(cfg_path, ec);
  if (!visited.insert((ec ? cfg_path : canon).wstring()).second) return;

  std::ifstream in(compat::toNativeLongPath(cfg_path), std::ios::binary);
  if (!in.is_open()) return;

  bool active_section = true;  // Host 块之前的顶层全局指令默认生效
  std::string line;
  while (std::getline(in, line)) {
    const size_t comment = line.find('#');
    if (comment != std::string::npos) line.erase(comment);
    std::string trimmed = trimWs(line);
    if (trimmed.empty()) continue;

    const size_t sep = trimmed.find_first_of(" \t=");
    if (sep == std::string::npos) continue;
    const std::string key = toLowerAscii(trimWs(std::string_view(trimmed).substr(0, sep)));
    std::string val = trimWs(std::string_view(trimmed).substr(sep + 1));
    if (!val.empty() && val.front() == '=') {
      val = trimWs(std::string_view(val).substr(1));
    }
    if (val.empty()) continue;

    // 引号感知分词器（供 Host / Match 多参数子句使用，保留引号内空格与大小写）
    auto splitSshTokens = [](std::string_view s) {
      std::vector<std::string> out;
      size_t p = 0;
      while (p < s.size()) {
        while (p < s.size() && (s[p] == ' ' || s[p] == '\t')) ++p;
        if (p >= s.size()) break;
        std::string tok;
        bool in_quote = false;
        while (p < s.size()) {
          if (s[p] == '"') {
            in_quote = !in_quote;
            ++p;
            continue;
          }
          if (!in_quote && (s[p] == ' ' || s[p] == '\t')) break;
          tok.push_back(s[p++]);
        }
        if (!tok.empty()) out.push_back(std::move(tok));
      }
      return out;
    };

    if (key == "host") {
      active_section = hostRuleMatches(splitSshTokens(val), target_alias);
      continue;
    }

    if (key == "match") {
      // 解析 OpenSSH Match 条件子句（支持 all / host / originalhost / user 与 ! 取反，保留值大小写）
      const std::vector<std::string> tokens = splitSshTokens(val);
      auto splitCsv = [](std::string_view csv) {
        std::vector<std::string> out;
        size_t s = 0;
        while (s <= csv.size()) {
          const size_t c = csv.find(',', s);
          std::string item(c == std::string_view::npos ? csv.substr(s) : csv.substr(s, c - s));
          if (!item.empty()) out.push_back(std::move(item));
          if (c == std::string_view::npos) break;
          s = c + 1;
        }
        return out;
      };
      bool matched = !tokens.empty();
      for (size_t i = 0; i < tokens.size() && matched; ++i) {
        const std::string& raw_tok = tokens[i];
        const size_t eq = raw_tok.find('=');
        std::string crit = toLowerAscii(eq == std::string::npos ? raw_tok : raw_tok.substr(0, eq));
        bool negate = false;
        if (!crit.empty() && crit.front() == '!') {
          negate = true;
          crit.erase(crit.begin());
        }
        if (crit == "all") {
          matched = !negate;
          continue;
        }
        if (crit == "canonical" || crit == "final") {
          if (negate) matched = false;
          continue;
        }
        std::string crit_val;
        if (eq != std::string::npos) {
          crit_val = raw_tok.substr(eq + 1);
        } else if (i + 1 < tokens.size()) {
          crit_val = tokens[++i];
        } else {
          matched = false;
          break;
        }
        bool clause_ok = false;
        if (crit == "host" || crit == "originalhost") {
          const std::string target_h =
              (crit == "host" && acc.hostname.has_value()) ? *acc.hostname : std::string(target_alias);
          clause_ok = hostRuleMatches(splitCsv(crit_val), target_h);
        } else if (crit == "user") {
          const std::string eff_user = acc.user.value_or(currentSystemUsername());
          clause_ok = hostRuleMatches(splitCsv(crit_val), eff_user);
        } else {
          // 未知 Match 条件（如 exec）安全按不匹配处理，避免误套配置
          clause_ok = false;
        }
        if (negate) clause_ok = !clause_ok;
        if (!clause_ok) matched = false;
      }
      active_section = matched;
      continue;
    }

    if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
      val = val.substr(1, val.size() - 2);
    }

    if (!active_section) continue;

    if (key == "include") {
      std::filesystem::path inc = expandTildePath(val);
      if (inc.is_relative()) {
        inc = cfg_path.parent_path() / inc;
      }
      if (val.find('*') == std::string::npos && val.find('?') == std::string::npos) {
        applySshConfigFile(inc, target_alias, depth + 1, visited, acc);
      } else {
        const auto dir = inc.parent_path();
        const std::string fname_pat = utf::wideToUtf8(inc.filename().wstring());
        if (std::filesystem::is_directory(dir, ec)) {
          std::vector<std::filesystem::path> files;
          for (const auto& dent : std::filesystem::directory_iterator(dir, ec)) {
            if (dent.is_regular_file(ec) &&
                wildcardMatch(fname_pat, utf::wideToUtf8(dent.path().filename().wstring()))) {
              files.push_back(dent.path());
            }
          }
          std::sort(files.begin(), files.end());
          for (const auto& f : files) {
            applySshConfigFile(f, target_alias, depth + 1, visited, acc);
          }
        }
      }
      continue;
    }

    // OpenSSH 首匹配原则（first-match-wins）
    if (key == "hostname" && !acc.hostname.has_value()) {
      acc.hostname = val;
    } else if (key == "user" && !acc.user.has_value()) {
      acc.user = val;
    } else if (key == "port" && !acc.port.has_value()) {
      const int p = std::atoi(val.c_str());
      if (p > 0 && p <= 65535) acc.port = static_cast<uint16_t>(p);
    } else if (key == "identityfile") {
      acc.identity_files.push_back(val);
    } else if (key == "proxyjump" && !acc.proxy_jump.has_value()) {
      if (toLowerAscii(val) != "none") acc.proxy_jump = val;
    } else if (key == "serveraliveinterval" && !acc.server_alive_interval.has_value()) {
      const int sec = std::atoi(val.c_str());
      if (sec >= 0) acc.server_alive_interval = sec;
    }
  }
}

std::string expandSshTokens(std::string_view raw,
                            std::string_view host,
                            uint16_t port,
                            std::string_view remote_user) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '%' && i + 1 < raw.size()) {
      const char code = raw[i + 1];
      if (code == '%') {
        out.push_back('%');
        ++i;
        continue;
      }
      if (code == 'h') {
        out.append(host);
        ++i;
        continue;
      }
      if (code == 'p') {
        out.append(std::to_string(port));
        ++i;
        continue;
      }
      if (code == 'r') {
        out.append(remote_user);
        ++i;
        continue;
      }
    }
    out.push_back(raw[i]);
  }
  return out;
}

}  // namespace

bool isSshWorkspaceUri(std::string_view uri) noexcept {
  return uri.starts_with("ssh://") && uri.size() > 6;
}

std::optional<SshWorkspaceUri> parseSshWorkspaceUri(std::string_view uri) {
  if (!isSshWorkspaceUri(uri)) return std::nullopt;
  std::string_view rest = uri.substr(6);
  const size_t slash = rest.find('/');
  const std::string_view host_id =
      (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
  if (!compat::SshHostStore::isValidHostId(host_id)) {
    return std::nullopt;
  }
  std::string remote_path = "/";
  if (slash != std::string_view::npos) {
    const std::string_view tail = rest.substr(slash);
    if (tail == "/~") {
      remote_path = "~";
    } else if (tail.starts_with("/~/")) {
      remote_path = normalizeRemotePosixPath(tail.substr(1), "/");
    } else {
      remote_path = normalizeRemotePosixPath(tail, "/");
    }
  }
  return SshWorkspaceUri{std::string(host_id), std::move(remote_path)};
}

std::string formatSshWorkspaceUri(std::string_view host_id, std::string_view remote_path) {
  const std::string norm = normalizeRemotePosixPath(remote_path, "/");
  if (!norm.empty() && norm.front() == '~') {
    return "ssh://" + std::string(host_id) + "/" + norm;
  }
  return "ssh://" + std::string(host_id) + norm;
}

std::string normalizeRemotePosixPath(std::string_view raw_path, std::string_view base_dir) {
  std::string combined;
  if (raw_path.empty()) {
    combined = base_dir.empty() ? "/" : std::string(base_dir);
  } else if (raw_path.front() == '/' || raw_path == "~" || raw_path.starts_with("~/")) {
    combined = std::string(raw_path);
  } else {
    combined = std::string(base_dir.empty() ? "/" : base_dir);
    if (combined.back() != '/') combined.push_back('/');
    combined.append(raw_path);
  }

  for (char& c : combined) {
    if (c == '\\') c = '/';
  }

  const bool tilde_rel = combined.starts_with("~/") || combined == "~";
  std::vector<std::string_view> stack;
  size_t pos = tilde_rel ? 1 : 0;
  while (pos < combined.size()) {
    while (pos < combined.size() && combined[pos] == '/') ++pos;
    if (pos >= combined.size()) break;
    const size_t next = combined.find('/', pos);
    const std::string_view seg = std::string_view(combined).substr(
        pos, next == std::string::npos ? std::string_view::npos : next - pos);
    if (seg == ".") {
      // 忽略当前目录段
    } else if (seg == "..") {
      if (!stack.empty()) stack.pop_back();
    } else if (!seg.empty()) {
      stack.push_back(seg);
    }
    if (next == std::string::npos) break;
    pos = next + 1;
  }

  std::string out = tilde_rel ? "~" : "";
  if (stack.empty()) {
    return tilde_rel ? "~" : "/";
  }
  for (const auto& s : stack) {
    out.push_back('/');
    out.append(s);
  }
  return out;
}

bool isRemotePosixSubpath(std::string_view candidate_abs, std::string_view root_abs) noexcept {
  if (root_abs == "/") return !candidate_abs.empty() && candidate_abs.front() == '/';
  if (!candidate_abs.starts_with(root_abs)) return false;
  if (candidate_abs.size() == root_abs.size()) return true;
  return candidate_abs[root_abs.size()] == '/';
}

std::string shellQuotePosixSingle(std::string_view arg) {
  std::string out = "'";
  for (char c : arg) {
    if (c == '\'') {
      out.append("'\\''");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

Result<ResolvedSshEndpoint> resolveSshEndpoint(
    const compat::SshHostStore& store,
    std::string_view host_id_or_jump,
    const std::filesystem::path& ssh_config_override) {
  if (host_id_or_jump.empty()) {
    return Error::make(ErrorDomain::Format, "SSH_EMPTY_TARGET", "Empty SSH target host");
  }

  const auto stored = store.findById(host_id_or_jump);
  const std::filesystem::path ssh_cfg = ssh_config_override.empty()
                                            ? (userHomeDir() / ".ssh" / "config")
                                            : ssh_config_override;

  // 非已保存主机（如 ProxyJump 的 user@bastion:2222）先剥离 user@ 与 :port 再查 ~/.ssh/config
  std::string lookup_alias(host_id_or_jump);
  std::string explicit_user;
  uint16_t explicit_port = 0;
  if (!stored.has_value()) {
    if (const size_t at = lookup_alias.find('@'); at != std::string::npos) {
      explicit_user = lookup_alias.substr(0, at);
      lookup_alias.erase(0, at + 1);
    }
    if (const size_t colon = lookup_alias.rfind(':');
        colon != std::string::npos && lookup_alias.find(':') == colon) {
      const int p = std::atoi(lookup_alias.substr(colon + 1).c_str());
      if (p > 0 && p <= 65535) explicit_port = static_cast<uint16_t>(p);
      lookup_alias.erase(colon);
    }
  }

  SshConfigOptions cfg_opts;
  std::unordered_set<std::wstring> visited;
  applySshConfigFile(ssh_cfg, lookup_alias, 0, visited, cfg_opts);

  ResolvedSshEndpoint out;
  out.profile_id = std::string(host_id_or_jump);

  if (stored.has_value()) {
    out.host = stored->host;
    out.port = stored->port != 0 ? stored->port : cfg_opts.port.value_or(22);
    out.user = !stored->user.empty() ? stored->user : cfg_opts.user.value_or(currentSystemUsername());
    out.auth_kind = stored->auth_kind;
    out.proxy_jump = !stored->proxy_jump.empty() ? stored->proxy_jump : cfg_opts.proxy_jump.value_or("");
    out.default_remote_dir = stored->default_remote_dir;
    out.read_only = stored->read_only;
    out.agent_tool_enabled = stored->agent_tool_enabled;
    if (auto sec = store.readSecret(*stored); sec.has_value()) {
      out.secret = std::move(*sec);
    }
    if (!stored->identity_file.empty()) {
      out.identity_files.push_back(expandTildePath(
          expandSshTokens(stored->identity_file, out.host, out.port, out.user)));
    }
  } else {
    out.host = cfg_opts.hostname.value_or(lookup_alias);
    out.port = explicit_port != 0 ? explicit_port : cfg_opts.port.value_or(22);
    out.user = !explicit_user.empty() ? explicit_user : cfg_opts.user.value_or(currentSystemUsername());
    out.proxy_jump = cfg_opts.proxy_jump.value_or("");
  }

  out.host = expandSshTokens(out.host, lookup_alias, out.port, out.user);

  for (const auto& idf : cfg_opts.identity_files) {
    auto p = expandTildePath(expandSshTokens(idf, out.host, out.port, out.user));
    std::error_code ec;
    if (std::filesystem::is_regular_file(p, ec)) {
      out.identity_files.push_back(std::move(p));
    }
  }

  // 追加常规默认私钥候选（~/.ssh/id_ed25519, id_ecdsa, id_rsa）
  const auto ssh_dir = userHomeDir() / ".ssh";
  for (const char* def_key : {"id_ed25519", "id_ecdsa", "id_rsa"}) {
    std::error_code ec;
    const auto cand = ssh_dir / def_key;
    if (std::filesystem::is_regular_file(cand, ec)) {
      if (std::find(out.identity_files.begin(), out.identity_files.end(), cand) ==
          out.identity_files.end()) {
        out.identity_files.push_back(cand);
      }
    }
  }

  if (cfg_opts.server_alive_interval.has_value() && *cfg_opts.server_alive_interval > 0) {
    out.keepalive_interval_sec = *cfg_opts.server_alive_interval;
  }

  if (out.host.empty()) {
    return Error::make(ErrorDomain::Network, "SSH_HOST_UNRESOLVED",
                       "Unable to resolve SSH hostname for: " + std::string(host_id_or_jump));
  }
  return out;
}

std::filesystem::path defaultKnownHostsPath() {
  return userHomeDir() / ".ssh" / "known_hosts";
}

}  // namespace dsh::exec::ssh
