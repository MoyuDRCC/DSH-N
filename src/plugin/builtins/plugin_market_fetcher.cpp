#include "plugin/builtins/plugin_market_fetcher.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "exec/world/local_world.h"
#include "llm/types.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <fstream>
#include <sstream>

namespace dsh::plugin::market {

std::string trimAscii(std::string_view sv) {
  size_t b = 0;
  size_t e = sv.size();
  while (b < e && std::isspace(static_cast<unsigned char>(sv[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(sv[e - 1]))) --e;
  return std::string(sv.substr(b, e - b));
}

std::string lowerAscii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::pair<std::string, std::string> parseLocalizedText(const nlohmann::json& val,
                                                       std::string_view fallback) {
  if (val.is_string()) {
    const std::string s = val.get<std::string>();
    return {s, s};
  }
  if (val.is_object()) {
    std::string en = llm::jsonStrOr(val, "en");
    std::string zh = llm::jsonStrOr(val, "zh");
    if (zh.empty()) zh = en;
    if (en.empty()) en = zh;
    if (!zh.empty() || !en.empty()) return {std::move(zh), std::move(en)};
  }
  const std::string fb(fallback);
  return {fb, fb};
}

std::string sanitizeBundleId(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (unsigned char c : raw) {
    if (c == '@') continue;
    if (c == '/') {
      if (!out.empty() && out.back() != '.') out.push_back('.');
    } else if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
      out.push_back(static_cast<char>(c));
    }
  }
  while (!out.empty() && !std::isalnum(static_cast<unsigned char>(out.front()))) {
    out.erase(out.begin());
  }
  while (!out.empty() && out.back() == '.') out.pop_back();
  return out;
}

std::string shellSingleQuoteLocal(std::string_view s) {
  std::string out = "'";
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\'') {
#if defined(_WIN32)
      out += "''";
#else
      out += "'\\''";
#endif
    } else {
      out.push_back(c);
    }
  }
  out.push_back('\'');
  return out;
}

bool isSafeGitUrlToken(std::string_view sv) noexcept {
  if (sv.empty() || sv.front() == '-') return false;
  for (unsigned char c : sv) {
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '.' || c == '_' || c == '~' || c == ':' || c == '@' || c == '/' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool isSafeRelativeIndexPath(std::string_view p) {
  if (p.empty() || p.front() == '/' || p.back() == '/' || p.find('\\') != std::string_view::npos ||
      p.find(':') != std::string_view::npos || !isSafeGitUrlToken(p)) {
    return false;
  }
  size_t s = 0;
  while (s <= p.size()) {
    const size_t sl = p.find('/', s);
    const std::string_view seg = (sl == std::string_view::npos) ? p.substr(s) : p.substr(s, sl - s);
    if (seg.empty() || seg == "." || seg == ".." || seg.front() == '-') return false;
    if (sl == std::string_view::npos) break;
    s = sl + 1;
  }
  return true;
}

bool isSafeGitRefToken(std::string_view r) {
  if (r.empty() || r.front() == '-' || r.find("..") != std::string_view::npos ||
      r.find("@{") != std::string_view::npos) {
    return false;
  }
  for (unsigned char c : r) {
    if (c <= 0x20 || c == 0x7F || c == '\\' || c == '"' || c == '\'' || c == '`' || c == '$' ||
        c == ';' || c == '&' || c == '|' || c == '<' || c == '>' || c == '*' || c == '?' || c == '[') {
      return false;
    }
  }
  return true;
}

std::string urlDecodeSimple(std::string_view in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '%' && i + 2 < in.size() &&
        std::isxdigit(static_cast<unsigned char>(in[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
      const auto hexVal = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        return ch - 'A' + 10;
      };
      out.push_back(static_cast<char>((hexVal(in[i + 1]) << 4) | hexVal(in[i + 2])));
      i += 2;
    } else {
      out.push_back(in[i]);
    }
  }
  return out;
}

std::optional<ParsedGitIndexSource> tryParseGitIndexUrl(std::string_view raw_url) {
  std::string u = trimAscii(raw_url);
  bool explicit_git = false;
  if (u.starts_with("git+https://") || u.starts_with("git+http://") || u.starts_with("git+ssh://")) {
    explicit_git = true;
    u.erase(0, 4);
  }
  if (!u.starts_with("https://") && !u.starts_with("http://") && !u.starts_with("ssh://")) {
    return std::nullopt;
  }

  std::string query_part;
  std::string frag_part;
  const size_t qpos = u.find('?');
  const size_t fpos = u.find('#');
  std::string base_url = u;
  if (qpos != std::string::npos && fpos != std::string::npos) {
    if (qpos < fpos) {
      base_url = u.substr(0, qpos);
      query_part = u.substr(qpos + 1, fpos - qpos - 1);
      frag_part = u.substr(fpos + 1);
    } else {
      base_url = u.substr(0, fpos);
      frag_part = u.substr(fpos + 1, qpos - fpos - 1);
      query_part = u.substr(qpos + 1);
    }
  } else if (qpos != std::string::npos) {
    base_url = u.substr(0, qpos);
    query_part = u.substr(qpos + 1);
  } else if (fpos != std::string::npos) {
    base_url = u.substr(0, fpos);
    frag_part = u.substr(fpos + 1);
  }

  const size_t scheme_end = base_url.find("://");
  if (scheme_end == std::string::npos) return std::nullopt;
  const std::string scheme = lowerAscii(std::string_view(base_url).substr(0, scheme_end));
  const std::string_view rest = std::string_view(base_url).substr(scheme_end + 3);
  const size_t slash = rest.find('/');
  if (slash == std::string_view::npos) return std::nullopt;

  const std::string_view authority = rest.substr(0, slash);
  if (!isSafeGitUrlToken(authority)) return std::nullopt;
  std::string host;
  if (scheme == "ssh") {
    const size_t at = authority.rfind('@');
    if (at == 0) return std::nullopt;
    host = lowerAscii(at == std::string_view::npos ? authority : authority.substr(at + 1));
  } else {
    if (authority.find('@') != std::string_view::npos) return std::nullopt;
    host = lowerAscii(authority);
  }
  if (!isSafeGitUrlToken(host)) return std::nullopt;
  std::string repo_path(rest.substr(slash + 1));
  while (!repo_path.empty() && repo_path.back() == '/') repo_path.pop_back();

  if (!explicit_git) {
    const bool ends_git = repo_path.size() > 4 && repo_path.ends_with(".git");
    const size_t s1 = repo_path.find('/');
    const bool two_seg_gh = (host == "github.com" && s1 != std::string::npos &&
                             repo_path.find('/', s1 + 1) == std::string_view::npos &&
                             !repo_path.ends_with(".json"));
    if (!ends_git && !two_seg_gh) return std::nullopt;
  }

  std::string slug = repo_path;
  if (slug.size() > 4 && slug.ends_with(".git")) slug.resize(slug.size() - 4);
  if (slug.empty() || slug.find('/') == std::string::npos || !isSafeRelativeIndexPath(slug)) {
    return std::nullopt;
  }

  ParsedGitIndexSource out;
  out.host = host;
  out.repo_slug = slug;
  out.clone_url = scheme + "://" + std::string(authority) + "/" + slug + ".git";

  if (!frag_part.empty()) {
    const std::string decoded_ref = urlDecodeSimple(frag_part);
    if (!isSafeGitRefToken(decoded_ref)) return std::nullopt;
    out.ref = decoded_ref;
  }

  size_t qs = 0;
  while (!query_part.empty() && qs <= query_part.size()) {
    const size_t amp = query_part.find('&', qs);
    const std::string_view kv = (amp == std::string::npos)
                                    ? std::string_view(query_part).substr(qs)
                                    : std::string_view(query_part).substr(qs, amp - qs);
    if (const size_t eq = kv.find('='); eq != std::string::npos) {
      const std::string k = urlDecodeSimple(kv.substr(0, eq));
      const std::string v = urlDecodeSimple(kv.substr(eq + 1));
      if (k == "path" && !v.empty()) {
        if (!isSafeRelativeIndexPath(v)) return std::nullopt;
        out.path = v;
      } else if (k == "ref" && !v.empty()) {
        if (!isSafeGitRefToken(v)) return std::nullopt;
        out.ref = v;
      }
    }
    if (amp == std::string::npos) break;
    qs = amp + 1;
  }
  return out;
}

std::vector<std::string> extractConfigIndexes(const nlohmann::json& cfg) {
  std::vector<std::string> urls;
  if (!cfg.is_object()) return urls;
  auto pushUnique = [&](std::string raw) {
    raw = trimAscii(raw);
    if (!raw.empty() && std::find(urls.begin(), urls.end(), raw) == urls.end()) {
      urls.push_back(std::move(raw));
    }
  };
  if (cfg.contains("indexes") && cfg["indexes"].is_array()) {
    for (const auto& u : cfg["indexes"]) {
      if (u.is_string()) pushUnique(u.get<std::string>());
    }
  }
  const std::string legacy = llm::jsonStrOr(cfg, "index_url");
  if (!legacy.empty()) pushUnique(legacy);
  return urls;
}

int compareSemver(std::string_view a, std::string_view b) noexcept {
  auto parseTriple = [](std::string_view s) {
    std::array<int, 3> v{0, 0, 0};
    if (!s.empty() && (s.front() == 'v' || s.front() == 'V')) s.remove_prefix(1);
    size_t idx = 0;
    size_t pos = 0;
    while (idx < 3 && pos < s.size()) {
      int n = 0;
      while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
        n = n * 10 + (s[pos] - '0');
        ++pos;
      }
      v[idx++] = n;
      if (pos < s.size() && s[pos] == '.') ++pos;
      else break;
    }
    return v;
  };
  const auto va = parseTriple(a);
  const auto vb = parseTriple(b);
  for (size_t i = 0; i < 3; ++i) {
    if (va[i] != vb[i]) return (va[i] < vb[i]) ? -1 : 1;
  }
  return 0;
}

Result<std::filesystem::path> downloadAndVerifyRemotePackage(
    net::IHttpTransport& http,
    std::string_view url,
    std::string_view expected_sha256_hex,
    const std::filesystem::path& dest_path,
    std::stop_token stop) {
  if (!url.starts_with("https://") && !url.starts_with("http://")) {
    return Error::make(ErrorDomain::Format, "INVALID_PKG_URL", "Package URL must start with https:// or http://");
  }
  if (url.starts_with("http://") && trimAscii(expected_sha256_hex).empty()) {
    return Error::make(ErrorDomain::Format, "INSECURE_PKG_URL",
                       "Plaintext http:// package download requires expected SHA-256 verification");
  }
  net::HttpRequest req;
  req.method = "GET";
  req.url = std::string(url);
  req.allow_redirects = true;
  req.block_cloud_metadata = true;
  req.connect_timeout_ms = 15'000;
  req.idle_timeout_ms = 60'000;
  auto res = http.sendBuffered(req, stop, 64u * 1024u * 1024u);
  if (!res) return res.error();
  if (res->first.status_code < 200 || res->first.status_code >= 300) {
    return Error::make(ErrorDomain::Network, "PKG_DOWNLOAD_HTTP",
                       "HTTP " + std::to_string(res->first.status_code) + " downloading " + std::string(url));
  }
  const std::string& body = res->second;
  if (!expected_sha256_hex.empty()) {
    const std::string actual = lowerAscii(crypto::sha256Hex(body));
    const std::string want = lowerAscii(trimAscii(expected_sha256_hex));
    if (actual != want) {
      return Error::make(ErrorDomain::Format, "PKG_SHA256_MISMATCH",
                         "Package SHA-256 mismatch: expected " + want + ", got " + actual);
    }
  }
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(dest_path.parent_path()), ec);
  const std::filesystem::path part_path = dest_path.wstring() + L".part";
  struct PartCleanup {
    std::filesystem::path p;
    bool keep = false;
    ~PartCleanup() {
      if (!keep) {
        std::error_code rem_ec;
        std::filesystem::remove(compat::toNativeLongPath(p), rem_ec);
      }
    }
  } part_guard{part_path, false};
  {
    std::ofstream ofs(compat::toNativeLongPath(part_path), std::ios::binary | std::ios::trunc);
    if (!ofs) {
      return Error::make(ErrorDomain::Io, "PKG_WRITE_FAILED", "Cannot write downloaded package file");
    }
    if (!body.empty()) ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
    ofs.flush();
    if (!ofs) {
      return Error::make(ErrorDomain::Io, "PKG_WRITE_FAILED", "Disk write failed for package");
    }
  }
  std::filesystem::rename(compat::toNativeLongPath(part_path), compat::toNativeLongPath(dest_path), ec);
  if (ec) {
    std::filesystem::remove(compat::toNativeLongPath(dest_path), ec);
    ec.clear();
    std::filesystem::rename(compat::toNativeLongPath(part_path), compat::toNativeLongPath(dest_path), ec);
    if (ec) return Error::make(ErrorDomain::Io, "PKG_RENAME_FAILED", ec.message());
  }
  part_guard.keep = true;
  return dest_path;
}

Result<std::filesystem::path> checkoutGitSubdirPackage(
    std::string_view git_url,
    std::string_view ref,
    std::string_view subdir,
    const std::filesystem::path& work_dir,
    std::stop_token stop) {
  // 严格限制远程协议（拒绝 file:// 与本地路径，并显式禁掉 protocol.file.allow）
  if (!(git_url.starts_with("https://") || git_url.starts_with("ssh://")) || !isSafeGitUrlToken(git_url)) {
    return Error::make(ErrorDomain::Format, "UNSAFE_GIT_URL", "Git repository URL must use https:// or ssh://");
  }
  if (!ref.empty() && !isSafeGitRefToken(ref)) {
    return Error::make(ErrorDomain::Format, "UNSAFE_GIT_REF", "Invalid Git ref");
  }
  if (!subdir.empty() && !isSafeRelativeIndexPath(subdir)) {
    return Error::make(ErrorDomain::Format, "UNSAFE_GIT_SUBDIR", "Invalid Git subdir path");
  }
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(work_dir.parent_path()), ec);
  exec::LocalWorld world(work_dir.parent_path(), agent::SandboxMode::DangerFullAccess);

  const std::string safe_prefix = std::string(kGitSafePrefix) + "-c protocol.file.allow=never ";
  const bool is_sha40 =
      ref.size() == 40 &&
      std::all_of(ref.begin(), ref.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });

  const std::string q_url = shellSingleQuoteLocal(git_url);
  const std::string q_dir = shellSingleQuoteLocal(utf::wideToUtf8(work_dir.wstring()));
  if (is_sha40) {
    std::filesystem::create_directories(compat::toNativeLongPath(work_dir), ec);
    exec::LocalWorld repo_world(work_dir, agent::SandboxMode::DangerFullAccess);
    const std::string q_ref = shellSingleQuoteLocal(ref);
    auto r1 = repo_world.runCommand({safe_prefix + "init --quiet", {}, 15'000, 1024u * 1024u, true}, stop);
    auto r2 = (r1 && r1->exit_code == 0)
                  ? repo_world.runCommand({safe_prefix + "remote add origin " + q_url, {}, 15'000, 1024u * 1024u, true}, stop)
                  : r1;
    auto r3 = (r2 && r2->exit_code == 0)
                  ? repo_world.runCommand({safe_prefix + "fetch --quiet --depth 1 origin " + q_ref, {}, 45'000, 4u * 1024u * 1024u, true}, stop)
                  : r2;
    auto r4 = (r3 && r3->exit_code == 0)
                  ? repo_world.runCommand({safe_prefix + "checkout --quiet FETCH_HEAD", {}, 15'000, 1024u * 1024u, true}, stop)
                  : r3;
    if (!r4 || r4->exit_code != 0) {
      return Error::make(ErrorDomain::Network, "GIT_CLONE_FAILED",
                         "Failed fetching commit " + std::string(ref) + " from " + std::string(git_url));
    }
  } else {
    std::string cmd = safe_prefix + "clone --quiet --depth 1 ";
    if (!ref.empty() && ref != "HEAD") {
      cmd += "--branch " + shellSingleQuoteLocal(ref) + " ";
    }
    cmd += "-- " + q_url + " " + q_dir;
    auto cr = world.runCommand({std::move(cmd), {}, 45'000, 4u * 1024u * 1024u, true}, stop);
    if (!cr || cr->exit_code != 0) {
      return Error::make(ErrorDomain::Network, "GIT_CLONE_FAILED",
                         "Failed cloning plugin repo: " + std::string(git_url));
    }
  }
  const std::filesystem::path target = subdir.empty() ? work_dir : (work_dir / utf::utf8ToWide(subdir));
  if (!std::filesystem::exists(compat::toNativeLongPath(target), ec)) {
    return Error::make(ErrorDomain::Io, "GIT_SUBDIR_MISSING", "Plugin subdir not found: " + std::string(subdir));
  }
  return target;
}

std::optional<std::string> readFreshDiskCache(const std::filesystem::path& cache_dir,
                                              std::string_view cache_key,
                                              int64_t ttl_ms) {
  const std::filesystem::path p = cache_dir / (crypto::sha256Hex(cache_key).substr(0, 24) + ".cache");
  std::error_code ec;
  if (!std::filesystem::exists(compat::toNativeLongPath(p), ec)) return std::nullopt;
  if (ttl_ms > 0) {
    const auto wt = std::filesystem::last_write_time(compat::toNativeLongPath(p), ec);
    if (!ec) {
      const auto age = std::chrono::file_clock::now() - wt;
      if (std::chrono::duration_cast<std::chrono::milliseconds>(age).count() > ttl_ms) {
        return std::nullopt;
      }
    }
  }
  std::ifstream ifs(compat::toNativeLongPath(p), std::ios::binary);
  if (!ifs) return std::nullopt;
  std::ostringstream oss;
  oss << ifs.rdbuf();
  return oss.str();
}

void writeDiskCache(const std::filesystem::path& cache_dir,
                    std::string_view cache_key,
                    std::string_view payload) {
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(cache_dir), ec);
  const std::filesystem::path p = cache_dir / (crypto::sha256Hex(cache_key).substr(0, 24) + ".cache");
  std::ofstream ofs(compat::toNativeLongPath(p), std::ios::binary | std::ios::trunc);
  if (ofs && !payload.empty()) {
    ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
  }
}

}  // namespace dsh::plugin::market
