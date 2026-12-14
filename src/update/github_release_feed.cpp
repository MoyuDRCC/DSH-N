#include "update/github_release_feed.h"

#include "compat/paths.h"
#include "net/url.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>

namespace dsh::update {

namespace {

std::string toLowerAscii(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

std::string trimAscii(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return std::string(s);
}

// 安全读取 JSON 字符串/布尔/无符号整数字段，避免遇到 null 或错类型时抛出 nlohmann::json::type_error
std::string jsonStringOr(const nlohmann::json& obj, const char* key, std::string_view fallback = {}) {
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_string()) return it->get<std::string>();
  return std::string(fallback);
}

bool jsonBoolOr(const nlohmann::json& obj, const char* key, bool fallback = false) {
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_boolean()) return it->get<bool>();
  return fallback;
}

uint64_t jsonUint64Or(const nlohmann::json& obj, const char* key, uint64_t fallback = 0) {
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_number_unsigned()) return it->get<uint64_t>();
  return fallback;
}

bool isHexSha256(std::string_view s) noexcept {
  if (s.size() != 64) return false;
  for (char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!ok) return false;
  }
  return true;
}

bool isSafeAssetFileName(std::string_view name) noexcept {
  if (name.empty() || name.size() > 180) return false;
  if (name == "." || name == ".." || name.find("..") != std::string_view::npos) return false;
  for (unsigned char c : name) {
    if (c <= 0x20 || c >= 0x7F) return false;
    if (c == '/' || c == '\\' || c == ':' || c == '?' || c == '#' || c == '%' || c == '"' || c == '\'') return false;
  }
  return true;
}

bool isSafeTagName(std::string_view tag) noexcept {
  if (tag.empty() || tag.size() > 128) return false;
  if (tag.find("..") != std::string_view::npos) return false;
  for (unsigned char c : tag) {
    if (c <= 0x20 || c >= 0x7F) return false;
    if (c == '/' || c == '\\' || c == ':' || c == '?' || c == '#' || c == '%' || c == '"' || c == '\'') return false;
  }
  return true;
}

std::string defaultAssetFileName(std::string_view version, UpdateInstallMode mode) {
  switch (mode) {
    case UpdateInstallMode::WindowsNsis:
      return "DSH-N-Setup-" + std::string(version) + "-win64.exe";
    case UpdateInstallMode::WindowsPortable:
      return "DSH-N-win64-" + std::string(version) + ".zip";
    case UpdateInstallMode::LinuxTarGz:
      return "DSH-N-linux-x64-" + std::string(version) + ".tar.gz";
    case UpdateInstallMode::DevBuild:
#ifdef _WIN32
      return "DSH-N-win64-" + std::string(version) + ".zip";
#else
      return "DSH-N-linux-x64-" + std::string(version) + ".tar.gz";
#endif
  }
  return {};
}

struct CachedHttpPayload {
  std::string etag;
  std::string body;
};

std::optional<CachedHttpPayload> readCacheFile(const std::filesystem::path& p) {
  std::error_code ec;
  if (p.empty() || !std::filesystem::is_regular_file(compat::toNativeLongPath(p), ec) || ec) {
    return std::nullopt;
  }
  std::ifstream ifs(compat::toNativeLongPath(p), std::ios::binary);
  if (!ifs) return std::nullopt;
  try {
    const auto j = nlohmann::json::parse(ifs);
    if (!j.is_object()) return std::nullopt;
    CachedHttpPayload out;
    out.etag = jsonStringOr(j, "etag");
    out.body = jsonStringOr(j, "body");
    if (out.etag.empty() || out.body.empty()) return std::nullopt;
    return out;
  } catch (...) {
    return std::nullopt;
  }
}

void removeCacheFile(const std::filesystem::path& p) {
  if (p.empty()) return;
  std::error_code ec;
  std::filesystem::remove(compat::toNativeLongPath(p), ec);
}

void writeCacheFile(const std::filesystem::path& p, std::string_view etag, std::string_view body) {
  if (p.empty() || etag.empty() || body.empty()) return;
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(p.parent_path()), ec);
  if (ec) return;
  auto tmp = p;
  tmp += ".tmp";
  nlohmann::json j = nlohmann::json::object();
  j["etag"] = etag;
  j["body"] = body;
  {
    std::ofstream ofs(compat::toNativeLongPath(tmp), std::ios::binary | std::ios::trunc);
    if (!ofs) return;
    const std::string dump = j.dump();
    ofs.write(dump.data(), static_cast<std::streamsize>(dump.size()));
    ofs.flush();
    if (!ofs) return;
  }
  std::filesystem::rename(compat::toNativeLongPath(tmp), compat::toNativeLongPath(p), ec);
  if (ec) {
    std::filesystem::remove(compat::toNativeLongPath(p), ec);
    ec.clear();
    std::filesystem::rename(compat::toNativeLongPath(tmp), compat::toNativeLongPath(p), ec);
  }
}

// 从 /releases/latest 的 Location 重定向头中提取 tag 名称（如 .../releases/tag/v0.3.1 -> v0.3.1）
std::optional<std::string> extractTagFromLocation(std::string_view location) {
  constexpr std::string_view kMarker = "/releases/tag/";
  const size_t pos = location.find(kMarker);
  if (pos == std::string_view::npos) return std::nullopt;
  std::string_view tail = location.substr(pos + kMarker.size());
  const size_t cut = tail.find_first_of("/?#");
  if (cut != std::string_view::npos) tail = tail.substr(0, cut);
  if (!isSafeTagName(tail)) return std::nullopt;
  return std::string(tail);
}

bool sameOriginEndpoint(const net::ParsedUrl& a, const net::ParsedUrl& b) noexcept {
  return a.scheme == b.scheme && toLowerAscii(a.host) == toLowerAscii(b.host) && a.port == b.port;
}

}  // namespace

std::string_view installModeTargetKey(UpdateInstallMode mode) noexcept {
  switch (mode) {
    case UpdateInstallMode::WindowsNsis: return "win-x64-setup";
    case UpdateInstallMode::WindowsPortable: return "win-x64-portable";
    case UpdateInstallMode::LinuxTarGz: return "linux-x64";
    case UpdateInstallMode::DevBuild:
#ifdef _WIN32
      return "win-x64-portable";
#else
      return "linux-x64";
#endif
  }
  return "win-x64-portable";
}

std::string normalizeMirrorUrl(std::string_view raw) {
  std::string s = trimAscii(raw);
  while (!s.empty() && s.back() == '/') s.pop_back();
  if (s.empty()) return {};
  if (s.find('?') != std::string::npos || s.find('#') != std::string::npos) return {};
  auto parsed = net::parseHttpUrl(s);
  if (!parsed || !parsed.value().is_https) return {};
  return s;
}

Result<void> validateUpdateRedirectUrl(std::string_view url,
                                       std::string_view github_origin,
                                       std::string_view api_origin,
                                       std::string_view normalized_mirror) {
  auto parsed = net::parseHttpUrl(url);
  if (!parsed) {
    return Error::make(ErrorDomain::Network, "UPDATE_URL_INVALID",
                       "Invalid update URL: " + parsed.error().message);
  }
  const auto& u = parsed.value();
  const std::string host = toLowerAscii(u.host);

  if (auto gh = net::parseHttpUrl(github_origin); gh && sameOriginEndpoint(u, gh.value())) {
    return Result<void>::success();
  }
  if (auto api = net::parseHttpUrl(api_origin); api && sameOriginEndpoint(u, api.value())) {
    return Result<void>::success();
  }
  if (!normalized_mirror.empty()) {
    if (auto mir = net::parseHttpUrl(normalized_mirror);
        mir && mir.value().is_https && sameOriginEndpoint(u, mir.value())) {
      return Result<void>::success();
    }
  }

  if (!u.is_https || u.port != 443) {
    return Error::make(ErrorDomain::Network, "UPDATE_REDIRECT_BLOCKED",
                       "Blocked non-HTTPS or non-443 update redirect: " + std::string(url));
  }
  if (host == "github.com" || host == "api.github.com" || host == "objects.githubusercontent.com" ||
      host == "release-assets.githubusercontent.com" || host == "github-releases.githubusercontent.com") {
    return Result<void>::success();
  }

  return Error::make(ErrorDomain::Network, "UPDATE_REDIRECT_BLOCKED",
                     "Blocked untrusted update redirect host: " + host);
}

std::optional<std::string> findSha256InSumsText(std::string_view sums_text, std::string_view file_name) {
  size_t pos = 0;
  while (pos < sums_text.size()) {
    size_t nl = sums_text.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos) ? sums_text.substr(pos) : sums_text.substr(pos, nl - pos);
    pos = (nl == std::string_view::npos) ? sums_text.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.size() < 66) continue;
    std::string_view hash_part = line.substr(0, 64);
    if (!isHexSha256(hash_part)) continue;
    std::string_view rest = line.substr(64);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t' || rest.front() == '*')) {
      rest.remove_prefix(1);
    }
    if (rest.starts_with("./")) rest.remove_prefix(2);
    if (rest == file_name) {
      return toLowerAscii(hash_part);
    }
  }
  return std::nullopt;
}

GitHubReleaseFeed::GitHubReleaseFeed(std::shared_ptr<net::IHttpTransport> transport, ReleaseFeedConfig cfg)
    : transport_(std::move(transport)),
      cfg_(std::move(cfg)),
      normalized_mirror_(normalizeMirrorUrl(cfg_.mirror_url)) {}

void GitHubReleaseFeed::setMirrorUrl(std::string mirror_url) {
  std::lock_guard<std::mutex> lk(mirror_mu_);
  cfg_.mirror_url = std::move(mirror_url);
  normalized_mirror_ = normalizeMirrorUrl(cfg_.mirror_url);
}

std::string GitHubReleaseFeed::snapshotMirrorUrl() const {
  std::lock_guard<std::mutex> lk(mirror_mu_);
  return normalized_mirror_;
}

std::string GitHubReleaseFeed::applyMirrorToGithubUrl(std::string_view github_url, std::string_view mirror) const {
  if (mirror.empty()) return std::string(github_url);
  // 镜像前缀仅作用于 github.com 下载路径，避免错误改写 api.github.com
  if (github_url.starts_with("https://github.com/")) {
    return std::string(mirror) + "/" + std::string(github_url);
  }
  return std::string(github_url);
}

net::HttpRequest GitHubReleaseFeed::makeValidatedGet(std::string url,
                                                     bool is_api,
                                                     std::string_view mirror,
                                                     std::string_view etag) const {
  net::HttpRequest req;
  req.method = "GET";
  req.url = std::move(url);
  req.allow_redirects = true;
  req.max_redirects = 5;
  req.forbid_https_downgrade = true;
  req.block_cloud_metadata = true;
  req.connect_timeout_ms = 15'000;
  req.idle_timeout_ms = 30'000;
  req.total_timeout_ms = 60'000;
  req.headers.emplace_back("user-agent", net::defaultUserAgent());
  if (is_api) {
    req.headers.emplace_back("accept", "application/vnd.github+json");
    req.headers.emplace_back("x-github-api-version", "2022-11-28");
  } else {
    req.headers.emplace_back("accept", "application/json, text/plain, */*");
  }
  if (!etag.empty()) {
    req.headers.emplace_back("if-none-match", std::string(etag));
  }
  const std::string gh = cfg_.github_origin;
  const std::string api = cfg_.api_origin;
  const std::string mir(mirror);
  req.on_redirect = [gh, api, mir](std::string_view next_url) {
    return validateUpdateRedirectUrl(next_url, gh, api, mir);
  };
  return req;
}

net::HttpRequest GitHubReleaseFeed::buildDownloadRequest(const ReleaseAsset& asset) const {
  const std::string mirror = snapshotMirrorUrl();
  net::HttpRequest req = makeValidatedGet(applyMirrorToGithubUrl(asset.download_url, mirror), false, mirror);
  req.idle_timeout_ms = 60'000;
  req.total_timeout_ms = 0;
  return req;
}

Result<ReleaseCandidate> GitHubReleaseFeed::resolveCandidateFromManifest(
    std::string_view manifest_body,
    std::string_view expected_tag,
    const std::optional<SemVer>& expected_ver,
    UpdateInstallMode install_mode) const {
  nlohmann::json j;
  try {
    j = nlohmann::json::parse(manifest_body);
  } catch (const std::exception& e) {
    return Error::make(ErrorDomain::Format, "MANIFEST_PARSE_FAILED",
                       std::string("Invalid release-manifest.json: ") + e.what());
  }
  if (!j.is_object()) {
    return Error::make(ErrorDomain::Format, "MANIFEST_PARSE_FAILED", "release-manifest.json root is not an object");
  }
  const std::string ver_str = jsonStringOr(j, "version");
  const auto ver = parseSemVer(ver_str);
  if (!ver) {
    return Error::make(ErrorDomain::Format, "MANIFEST_INVALID_VERSION", "Invalid version in release-manifest.json");
  }
  if (expected_ver && compareSemVer(*ver, *expected_ver) != 0) {
    return Error::make(ErrorDomain::Format, "MANIFEST_VERSION_MISMATCH",
                       "Manifest version " + ver->raw + " does not match release tag version " + expected_ver->raw);
  }

  // 若上游已确定可信 tag（如 API 或 /releases/latest 重定向），校验清单 tag 不得伪造/失配
  const std::string manifest_tag = jsonStringOr(j, "tag");
  if (!expected_tag.empty() && !manifest_tag.empty() && manifest_tag != expected_tag) {
    return Error::make(ErrorDomain::Format, "MANIFEST_TAG_MISMATCH",
                       "Manifest tag " + manifest_tag + " does not match release tag " + std::string(expected_tag));
  }
  std::string tag = expected_tag.empty() ? manifest_tag : std::string(expected_tag);
  if (tag.empty()) tag = "v" + ver->raw;
  if (!isSafeTagName(tag)) {
    return Error::make(ErrorDomain::Format, "MANIFEST_INVALID_TAG", "Unsafe tag in release-manifest.json");
  }

  const std::string target_key(installModeTargetKey(install_mode));
  const auto targets_it = j.find("targets");
  if (targets_it == j.end() || !targets_it->is_object()) {
    return Error::make(ErrorDomain::Format, "MANIFEST_TARGET_MISSING",
                       "No targets map in release-manifest.json");
  }
  const auto target_it = targets_it->find(target_key);
  if (target_it == targets_it->end() || !target_it->is_object()) {
    return Error::make(ErrorDomain::Format, "MANIFEST_TARGET_MISSING",
                       "No update target for platform: " + target_key);
  }

  const std::string file = jsonStringOr(*target_it, "file");
  const std::string sha = toLowerAscii(jsonStringOr(*target_it, "sha256"));
  const uint64_t size = jsonUint64Or(*target_it, "size", 0u);
  if (!isSafeAssetFileName(file) || !isHexSha256(sha)) {
    return Error::make(ErrorDomain::Format, "MANIFEST_ASSET_INVALID",
                       "Manifest asset missing valid file name or sha256");
  }

  ReleaseCandidate out;
  out.version = ver->raw;
  out.tag = tag;
  out.published_at = jsonStringOr(j, "published_at");
  out.asset.target_key = target_key;
  out.asset.file_name = file;
  out.asset.size = size;
  out.asset.sha256 = sha;
  // 始终存储规范 GitHub 下载地址，下载阶段再动态应用当前镜像
  out.asset.download_url =
      cfg_.github_origin + "/" + cfg_.repo_owner + "/" + cfg_.repo_name + "/releases/download/" + tag + "/" + file;
  return out;
}

Result<ReleaseCandidate> GitHubReleaseFeed::fetchManifestOrSumsForTag(std::string_view tag,
                                                                      const SemVer& ver,
                                                                      std::string_view published_at,
                                                                      UpdateInstallMode install_mode,
                                                                      std::stop_token stop) {
  const std::string mirror = snapshotMirrorUrl();
  const std::string base =
      cfg_.github_origin + "/" + cfg_.repo_owner + "/" + cfg_.repo_name + "/releases/download/" + std::string(tag);
  const std::string manifest_url = applyMirrorToGithubUrl(base + "/release-manifest.json", mirror);
  auto res = transport_->sendBuffered(makeValidatedGet(manifest_url, false, mirror), stop, 1024u * 1024u);
  if (!res) return res.error();

  const auto& [meta, body] = res.value();
  if (meta.status_code >= 200 && meta.status_code < 300) {
    return resolveCandidateFromManifest(body, tag, ver, install_mode);
  }
  if (meta.status_code != 404) {
    return Error::make(ErrorDomain::Network, "HTTP_STATUS_" + std::to_string(meta.status_code),
                       "Manifest request returned HTTP " + std::to_string(meta.status_code));
  }

  // 若该 Release 未附带 release-manifest.json，回退拉取同 Release 的 SHA256SUMS.txt
  const std::string sums_url = applyMirrorToGithubUrl(base + "/SHA256SUMS.txt", mirror);
  auto sums_res = transport_->sendBuffered(makeValidatedGet(sums_url, false, mirror), stop, 512u * 1024u);
  if (!sums_res) return sums_res.error();
  const auto& [s_meta, s_body] = sums_res.value();
  if (s_meta.status_code < 200 || s_meta.status_code >= 300) {
    return Error::make(ErrorDomain::Format, "UPDATE_CHECKSUM_MISSING",
                       "Release has neither release-manifest.json nor SHA256SUMS.txt (HTTP " +
                           std::to_string(s_meta.status_code) + ")");
  }

  const std::string expected_file = defaultAssetFileName(ver.raw, install_mode);
  const auto sha = findSha256InSumsText(s_body, expected_file);
  if (!sha) {
    return Error::make(ErrorDomain::Format, "UPDATE_CHECKSUM_MISSING",
                       "SHA256SUMS.txt does not contain checksum for " + expected_file);
  }

  ReleaseCandidate out;
  out.version = ver.raw;
  out.tag = std::string(tag);
  out.published_at = std::string(published_at);
  out.asset.target_key = std::string(installModeTargetKey(install_mode));
  out.asset.file_name = expected_file;
  out.asset.sha256 = *sha;
  out.asset.download_url = base + "/" + expected_file;
  return out;
}

Result<std::optional<ReleaseCandidate>> GitHubReleaseFeed::checkStableDirect(const SemVer& current,
                                                                             UpdateInstallMode install_mode,
                                                                             std::stop_token stop) {
  const std::string mirror = snapshotMirrorUrl();
  const std::filesystem::path cache_path = cfg_.cache_dir.empty() ? std::filesystem::path{}
                                                                  : (cfg_.cache_dir / "stable-manifest.json");
  const auto cached = readCacheFile(cache_path);
  const std::string url = applyMirrorToGithubUrl(
      cfg_.github_origin + "/" + cfg_.repo_owner + "/" + cfg_.repo_name +
          "/releases/latest/download/release-manifest.json",
      mirror);

  auto res = transport_->sendBuffered(
      makeValidatedGet(url, false, mirror, cached ? std::string_view(cached->etag) : std::string_view{}),
      stop, 1024u * 1024u);
  if (!res) return res.error();

  const auto& [meta, body] = res.value();
  std::string manifest_body;
  bool from_cache = false;
  if (meta.status_code == 304 && cached) {
    manifest_body = cached->body;
    from_cache = true;
  } else if (meta.status_code >= 200 && meta.status_code < 300) {
    manifest_body = body;
  } else if (meta.status_code == 404) {
    // 区分「仓库尚无正式版 Release」与「存在正式版但缺 manifest」（镜像开启时同走镜像探测）
    const std::string probe_url = applyMirrorToGithubUrl(
        cfg_.github_origin + "/" + cfg_.repo_owner + "/" + cfg_.repo_name + "/releases/latest", mirror);
    net::HttpRequest probe = makeValidatedGet(probe_url, false, mirror);
    probe.method = "HEAD";
    probe.allow_redirects = false;
    auto probe_res = transport_->sendBuffered(probe, stop, 16u * 1024u);
    if (!probe_res) return probe_res.error();
    const auto& [p_meta, _] = probe_res.value();
    const int pst = p_meta.status_code;
    if (pst != 404 && (pst < 300 || pst >= 400)) {
      return Error::make(ErrorDomain::Network, "HTTP_STATUS_" + std::to_string(pst),
                         "Stable release probe returned HTTP " + std::to_string(pst));
    }
    const auto tag_opt = extractTagFromLocation(p_meta.headerValue("location"));
    if (!tag_opt) {
      return std::optional<ReleaseCandidate>{std::nullopt};
    }
    const auto remote_ver = parseSemVer(*tag_opt);
    if (!remote_ver || !versionMatchesChannel(*remote_ver, false, UpdateChannel::Stable) ||
        compareSemVer(*remote_ver, current) <= 0) {
      return std::optional<ReleaseCandidate>{std::nullopt};
    }
    auto cand = fetchManifestOrSumsForTag(*tag_opt, *remote_ver, {}, install_mode, stop);
    if (!cand) return cand.error();
    return std::optional<ReleaseCandidate>{std::move(cand.value())};
  } else {
    return Error::make(ErrorDomain::Network, "HTTP_STATUS_" + std::to_string(meta.status_code),
                       "Stable update check returned HTTP " + std::to_string(meta.status_code));
  }

  auto cand = resolveCandidateFromManifest(manifest_body, {}, std::nullopt, install_mode);
  if (!cand) {
    if (from_cache) removeCacheFile(cache_path);
    return cand.error();
  }
  if (!from_cache) {
    writeCacheFile(cache_path, meta.headerValue("etag"), manifest_body);
  }
  const auto remote_ver = parseSemVer(cand.value().version);
  if (!remote_ver || !versionMatchesChannel(*remote_ver, false, UpdateChannel::Stable) ||
      compareSemVer(*remote_ver, current) <= 0) {
    return std::optional<ReleaseCandidate>{std::nullopt};
  }
  return std::optional<ReleaseCandidate>{std::move(cand.value())};
}

Result<std::optional<ReleaseCandidate>> GitHubReleaseFeed::checkChannelViaApi(UpdateChannel channel,
                                                                              const SemVer& current,
                                                                              UpdateInstallMode install_mode,
                                                                              std::stop_token stop) {
  const std::string mirror = snapshotMirrorUrl();
  const std::filesystem::path cache_path = cfg_.cache_dir.empty() ? std::filesystem::path{}
                                                                  : (cfg_.cache_dir / "releases-list.json");
  const auto cached = readCacheFile(cache_path);
  const std::string url =
      cfg_.api_origin + "/repos/" + cfg_.repo_owner + "/" + cfg_.repo_name + "/releases?per_page=100";

  auto res = transport_->sendBuffered(
      makeValidatedGet(url, true, mirror, cached ? std::string_view(cached->etag) : std::string_view{}),
      stop, 2u * 1024u * 1024u);
  if (!res) return res.error();

  const auto& [meta, body] = res.value();
  std::string list_body;
  bool from_cache = false;
  if (meta.status_code == 304 && cached) {
    list_body = cached->body;
    from_cache = true;
  } else if (meta.status_code >= 200 && meta.status_code < 300) {
    list_body = body;
  } else if (meta.status_code == 429 ||
             (meta.status_code == 403 && meta.headerValue("x-ratelimit-remaining") == "0")) {
    const std::string reset = meta.headerValue("x-ratelimit-reset");
    return Error::make(ErrorDomain::Network, "GITHUB_RATE_LIMITED",
                       "GitHub API rate limit exceeded" + (reset.empty() ? "" : (" (reset=" + reset + ")")));
  } else {
    return Error::make(ErrorDomain::Network, "HTTP_STATUS_" + std::to_string(meta.status_code),
                       "GitHub Releases API returned HTTP " + std::to_string(meta.status_code));
  }

  nlohmann::json arr;
  try {
    arr = nlohmann::json::parse(list_body);
  } catch (const std::exception& e) {
    if (from_cache) removeCacheFile(cache_path);
    return Error::make(ErrorDomain::Format, "RELEASES_PARSE_FAILED",
                       std::string("Invalid GitHub Releases JSON: ") + e.what());
  }
  if (!arr.is_array()) {
    if (from_cache) removeCacheFile(cache_path);
    return Error::make(ErrorDomain::Format, "RELEASES_PARSE_FAILED", "GitHub Releases response is not an array");
  }
  if (!from_cache) {
    writeCacheFile(cache_path, meta.headerValue("etag"), list_body);
  }

  std::optional<SemVer> best_ver;
  std::string best_tag;
  std::string best_published;
  for (const auto& item : arr) {
    if (!item.is_object()) continue;
    if (jsonBoolOr(item, "draft", false)) continue;
    const bool prerelease = jsonBoolOr(item, "prerelease", false);
    const std::string tag = jsonStringOr(item, "tag_name");
    if (!isSafeTagName(tag)) continue;
    const auto ver = parseSemVer(tag);
    if (!ver) continue;
    if (!versionMatchesChannel(*ver, prerelease, channel)) continue;
    if (!best_ver || compareSemVer(*ver, *best_ver) > 0) {
      best_ver = *ver;
      best_tag = tag;
      best_published = jsonStringOr(item, "published_at");
    }
  }

  if (!best_ver || compareSemVer(*best_ver, current) <= 0) {
    return std::optional<ReleaseCandidate>{std::nullopt};
  }

  auto cand = fetchManifestOrSumsForTag(best_tag, *best_ver, best_published, install_mode, stop);
  if (!cand) return cand.error();
  return std::optional<ReleaseCandidate>{std::move(cand.value())};
}

Result<std::optional<ReleaseCandidate>> GitHubReleaseFeed::checkLatest(UpdateChannel channel,
                                                                       std::string_view current_version,
                                                                       UpdateInstallMode install_mode,
                                                                       std::stop_token stop) {
  const auto cur_ver = parseSemVer(current_version);
  if (!cur_ver) {
    return Error::make(ErrorDomain::Format, "INVALID_CURRENT_VERSION",
                       "Current app version is not valid SemVer: " + std::string(current_version));
  }
  if (channel == UpdateChannel::Stable) {
    return checkStableDirect(*cur_ver, install_mode, stop);
  }
  return checkChannelViaApi(channel, *cur_ver, install_mode, stop);
}

}  // namespace dsh::update
