#include "plugin/builtins/cli_connector_installers.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/tar_gz_archive.h"
#include "compat/zip_archive.h"
#include "net/http_transport.h"

#include <algorithm>
#include <fstream>
#include <unordered_set>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace dsh::plugin {

namespace {

constexpr int64_t kDefaultCliDownloadTimeoutMs = 120'000;
constexpr int64_t kDefaultDingtalkTimeoutMs = 300'000;
constexpr uint64_t kDefaultMaxDownloadBytes = 128ULL * 1024ULL * 1024ULL;
constexpr std::string_view kStaleDeletePrefix = ".stale-delete-";

constexpr std::string_view kFeishuBinDirName = "bin-1.0.100";
constexpr std::string_view kWecomBinDirName = "bin-1.3.4";
constexpr std::string_view kTmeetBinDirName = "bin-1.1.3";
constexpr std::string_view kDingtalkSkillsDirName = "dws-skills-1.0.71";

std::string executableFileNameForProgram(std::string_view program) {
#if defined(_WIN32)
  return std::string(program) + ".exe";
#else
  return std::string(program);
#endif
}

std::string dingtalkBinDirName() {
  return "dws-1.0.71-" + std::string(currentOfficialHostPlatformArch());
}

std::filesystem::path connectorsCacheRoot(const std::filesystem::path& dsh_home) {
  return dsh_home / "cache" / "connectors";
}

std::filesystem::path connectorCacheDir(const std::filesystem::path& dsh_home,
                                        std::string_view connector_id) {
  return connectorsCacheRoot(dsh_home) / utf::utf8ToWide(connector_id);
}

bool isExecutablePresent(const std::filesystem::path& exe_path) {
  if (exe_path.empty()) return false;
  std::error_code ec;
  const auto native = compat::toNativeLongPath(exe_path);
  if (!std::filesystem::is_regular_file(native, ec) || ec) return false;
#if !defined(_WIN32)
  return ::access(exe_path.c_str(), X_OK) == 0;
#else
  return true;
#endif
}

void emitProgress(const ConnectorInstallProgressCb& cb,
                  std::string_view stage,
                  std::string_view detail) {
  if (cb) cb(stage, detail);
}

struct FileCleanupGuard {
  std::filesystem::path path;
  ~FileCleanupGuard() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove(compat::toNativeLongPath(path), ec);
    }
  }
};

struct DirCleanupGuard {
  std::filesystem::path path;
  ~DirCleanupGuard() {
    if (!path.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(compat::toNativeLongPath(path), ec);
    }
  }
};

// 安全删除目录：Windows 遇运行中 .exe 文件锁时，将占用文件及目录改名为 .stale-delete-* 留待下次启动清理
void safeRemoveDirectoryWithDelayedDelete(const std::filesystem::path& dir) {
  if (dir.empty()) return;
  std::error_code ec;
  const auto native_dir = compat::toNativeLongPath(dir);
  if (!std::filesystem::exists(native_dir, ec) || ec) return;
  std::filesystem::remove_all(native_dir, ec);
  if (!ec) return;

  std::vector<std::filesystem::path> entries;
  ec.clear();
  for (const auto& item : std::filesystem::recursive_directory_iterator(
           native_dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
    if (ec) break;
    entries.push_back(item.path());
  }
  std::reverse(entries.begin(), entries.end());
  for (const auto& p : entries) {
    std::error_code rm_ec;
    std::filesystem::remove(p, rm_ec);
    if (!rm_ec) continue;
    const std::string fname = utf::wideToUtf8(p.filename().wstring());
    if (fname.starts_with(kStaleDeletePrefix)) continue;
    const std::string renamed =
        std::string(kStaleDeletePrefix) + fname + "-" + crypto::randomUuidV4().substr(0, 8);
    std::error_code ren_ec;
    std::filesystem::rename(p, p.parent_path() / utf::utf8ToWide(renamed), ren_ec);
  }

  ec.clear();
  std::filesystem::remove_all(native_dir, ec);
  if (!ec || !std::filesystem::exists(native_dir, ec)) return;

  const std::string dir_name = utf::wideToUtf8(dir.filename().wstring());
  if (!dir_name.starts_with(kStaleDeletePrefix) && !dir.parent_path().empty()) {
    const std::string stale_name =
        std::string(kStaleDeletePrefix) + dir_name + "-" + crypto::randomUuidV4().substr(0, 8);
    std::error_code ren_ec;
    std::filesystem::rename(
        native_dir, compat::toNativeLongPath(dir.parent_path() / utf::utf8ToWide(stale_name)), ren_ec);
  }
}

bool isValidHttpsReleaseBase(std::string_view url) noexcept {
  if (url.size() < 9 || !url.starts_with("https://")) return false;
  for (unsigned char c : url) {
    if (c <= 0x20u || c == 0x7Fu || c == '?' || c == '#' || c == '@') return false;
  }
  const std::string_view rest = url.substr(8);
  const size_t slash = rest.find('/');
  const std::string_view host_port = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
  return !host_port.empty() && host_port.front() != '[';
}

std::string trimTrailingSlashes(std::string_view base) {
  std::string out(base);
  while (!out.empty() && out.back() == '/') out.pop_back();
  return out;
}

bool isSafeRelativeSubpath(std::string_view rel) noexcept {
  if (rel.empty() || rel.front() == '/' || rel.back() == '/' ||
      rel.find('\\') != std::string_view::npos || rel.find(':') != std::string_view::npos ||
      rel.find('\0') != std::string_view::npos) {
    return false;
  }
  size_t pos = 0;
  while (pos < rel.size()) {
    const size_t sl = rel.find('/', pos);
    const std::string_view seg = (sl == std::string_view::npos) ? rel.substr(pos) : rel.substr(pos, sl - pos);
    if (seg.empty() || seg == "." || seg == "..") return false;
    if (sl == std::string_view::npos) break;
    pos = sl + 1;
  }
  return true;
}

struct VerifiedDownloadSpec {
  std::string log_tag;
  std::vector<std::string> urls;
  int64_t total_timeout_ms = kDefaultCliDownloadTimeoutMs;
  uint64_t exact_bytes = 0;  // >0 时经 on_headers 强校验 Content-Length 与实收长度
  std::string_view expected_sha256_hex;
  std::string_view expected_sha512_sri;
};

// 多源流式下载并增量校验 SHA-256 / SHA-512 SRI，单源失败自动回退下一源，遇取消立即中止
Result<void> downloadVerifiedArchive(const VerifiedDownloadSpec& spec,
                                     const std::filesystem::path& dest_file,
                                     net::IHttpTransport& http,
                                     std::stop_token stop) {
  if (spec.urls.empty()) {
    return Error::make(ErrorDomain::Network, "CLI_DOWNLOAD_NO_URLS",
                       spec.log_tag + ": no download URL configured");
  }

  const uint64_t size_limit = spec.exact_bytes > 0 ? spec.exact_bytes : kDefaultMaxDownloadBytes;
  const std::string expected_len_str = spec.exact_bytes > 0 ? std::to_string(spec.exact_bytes) : std::string{};
  const bool check_sha256 = !spec.expected_sha256_hex.empty();
  const bool check_sha512 = !spec.expected_sha512_sri.empty();

  std::optional<Error> last_err;
  for (const auto& url : spec.urls) {
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "CLI_DOWNLOAD_CANCELLED",
                         spec.log_tag + ": download cancelled");
    }

    std::ofstream fout(compat::toNativeLongPath(dest_file), std::ios::binary | std::ios::trunc);
    if (!fout.is_open()) {
      return Error::make(ErrorDomain::Io, "CLI_TEMP_WRITE_FAILED",
                         spec.log_tag + ": cannot create temporary archive file");
    }

    crypto::Sha256 sha256_hasher;
    crypto::Sha512 sha512_hasher;
    uint64_t downloaded_bytes = 0;
    int http_status = 0;
    bool headers_rejected = false;
    bool content_length_mismatch = false;
    bool size_overflow = false;
    bool write_failed = false;

    net::HttpRequest req;
    req.method = "GET";
    req.url = url;
    req.headers = {{"User-Agent", net::defaultUserAgent()}};
    req.connect_timeout_ms = 15'000;
    req.idle_timeout_ms = 30'000;
    req.total_timeout_ms = spec.total_timeout_ms;
    req.allow_redirects = true;
    req.forbid_https_downgrade = true;
    req.max_redirects = 5;
    req.on_headers = [&](const net::HttpResponseMeta& meta) {
      http_status = meta.status_code;
      if (meta.status_code < 200 || meta.status_code >= 300) {
        headers_rejected = true;
      } else if (spec.exact_bytes > 0 && meta.headerValue("content-length") != expected_len_str) {
        content_length_mismatch = true;
        headers_rejected = true;
      }
    };

    auto meta = http.sendStream(
        req,
        [&](std::string_view chunk) -> bool {
          if (stop.stop_requested() || headers_rejected) return false;
          if (chunk.size() > size_limit || downloaded_bytes > size_limit - chunk.size()) {
            size_overflow = true;
            return false;
          }
          fout.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
          if (!fout) {
            write_failed = true;
            return false;
          }
          if (check_sha256) sha256_hasher.update(chunk);
          if (check_sha512) sha512_hasher.update(chunk);
          downloaded_bytes += chunk.size();
          return true;
        },
        stop);
    fout.close();

    auto failSource = [&](ErrorDomain dom, std::string code, std::string msg) {
      DSH_LOG_WARN(spec.log_tag, msg);
      last_err = Error::make(dom, std::move(code), std::move(msg));
    };

    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "CLI_DOWNLOAD_CANCELLED",
                         spec.log_tag + ": download cancelled");
    }
    if (content_length_mismatch) {
      failSource(ErrorDomain::Network, "CLI_CONTENT_LENGTH_MISMATCH", "Content-Length mismatch from " + url);
      continue;
    }
    if (size_overflow) {
      failSource(ErrorDomain::Network, "CLI_ARCHIVE_TOO_LARGE", "Archive exceeded size limit from " + url);
      continue;
    }
    if (write_failed || !fout) {
      failSource(ErrorDomain::Io, "CLI_TEMP_WRITE_FAILED", "Disk write failed for " + url);
      continue;
    }
    if (http_status != 0 && (http_status < 200 || http_status >= 300)) {
      failSource(ErrorDomain::Network, "CLI_HTTP_ERROR",
                 "HTTP " + std::to_string(http_status) + " from " + url);
      continue;
    }
    if (!meta) {
      failSource(meta.error().domain, meta.error().code,
                 "Download failed from " + url + ": " + meta.error().message);
      continue;
    }
    if (spec.exact_bytes > 0 && downloaded_bytes != spec.exact_bytes) {
      failSource(ErrorDomain::Network, "CLI_DOWNLOAD_TRUNCATED", "Downloaded byte count mismatch from " + url);
      continue;
    }
    if (check_sha256 &&
        !crypto::constantTimeEquals(crypto::toHexLower(sha256_hasher.finalize()), spec.expected_sha256_hex)) {
      failSource(ErrorDomain::Sandbox, "CLI_SHA256_MISMATCH", "SHA-256 mismatch from " + url);
      continue;
    }
    if (check_sha512 &&
        !crypto::constantTimeEquals("sha512-" + sha512_hasher.finalizeBase64(), spec.expected_sha512_sri)) {
      failSource(ErrorDomain::Sandbox, "CLI_SHA512_MISMATCH", "SHA-512 SRI mismatch from " + url);
      continue;
    }
    return Result<void>::success();
  }

  return last_err.value_or(Error::make(ErrorDomain::Network, "CLI_ALL_SOURCES_FAILED",
                                       spec.log_tag + ": all download sources failed"));
}

Result<void> extractSingleBinaryFromArchive(const std::filesystem::path& archive_path,
                                            bool is_zip,
                                            std::string_view entry_name,
                                            const std::filesystem::path& dest_file) {
  if (is_zip) {
    auto reader = compat::ZipFileReader::open(archive_path);
    if (!reader) return reader.error();
    const auto* entry = reader->findEntry(entry_name);
    if (entry == nullptr) {
      return Error::make(ErrorDomain::Format, "ZIP_BINARY_NOT_FOUND",
                         "Executable entry not found in ZIP: " + std::string(entry_name));
    }
    auto r = reader->extractEntryToFile(*entry, dest_file);
    if (!r) return r.error();
#if !defined(_WIN32)
    std::error_code ec;
    std::filesystem::permissions(
        dest_file,
        std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
            std::filesystem::perms::group_exec | std::filesystem::perms::others_read |
            std::filesystem::perms::others_exec,
        std::filesystem::perm_options::replace, ec);
#endif
    return Result<void>::success();
  }

  compat::TarGzExtractOptions opts;
  opts.strip_single_top_dir = false;
  opts.single_file_remap = compat::TarGzSingleFileRemap{std::string(entry_name), dest_file, true};
  return compat::TarGzArchive::extractFiltered(archive_path, {}, opts);
}

// 免 junction 解压钉钉 dws-skills.zip：multi/... -> guides/...，LICENSE / NOTICE 放根目录
Result<void> extractDingtalkSkillsZip(const std::filesystem::path& zip_path,
                                      const std::filesystem::path& target_dir) {
  compat::ZipLimits limits;
  limits.max_entries = 10'000;
  auto reader = compat::ZipFileReader::open(zip_path, limits);
  if (!reader) return reader.error();

  size_t guide_files = 0;
  for (const auto& entry : reader->entries()) {
    if (entry.name.empty() || entry.name.back() == '/') continue;
    std::string dest_rel;
    if (entry.name.starts_with("multi/") && entry.name.size() > 6) {
      const std::string_view sub = std::string_view(entry.name).substr(6);
      if (!isSafeRelativeSubpath(sub)) {
        return Error::make(ErrorDomain::Sandbox, "DINGTALK_SKILLS_UNSAFE_PATH",
                           "Unsafe path in dws-skills.zip: " + entry.name);
      }
      dest_rel = "guides/" + std::string(sub);
      ++guide_files;
    } else if (entry.name == "LICENSE" || entry.name == "NOTICE") {
      dest_rel = entry.name;
    } else {
      continue;
    }

    const std::filesystem::path dest_file = target_dir / std::filesystem::path(utf::utf8ToWide(dest_rel));
    std::error_code ec;
    std::filesystem::create_directories(compat::toNativeLongPath(dest_file.parent_path()), ec);
    if (ec) return Error::make(ErrorDomain::Io, "DINGTALK_SKILLS_MKDIR_FAILED", ec.message());
    if (auto r = reader->extractEntryToFile(entry, dest_file); !r) return r.error();
  }

  if (guide_files == 0) {
    return Error::make(ErrorDomain::Format, "DINGTALK_SKILLS_EMPTY",
                       "dws-skills.zip contains no files under multi/");
  }
  return Result<void>::success();
}

// 同磁盘临时 staging 目录解压 + 原子 rename 发布（兼容并发进程竞态发布）
template <typename FillFn, typename PresentFn>
Result<void> publishDirectoryAtomically(const std::filesystem::path& target_dir,
                                        PresentFn&& is_present,
                                        FillFn&& fill_staging,
                                        std::stop_token stop) {
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(target_dir.parent_path()), ec);
  if (ec) return Error::make(ErrorDomain::Io, "CLI_CACHE_MKDIR_FAILED", ec.message());

  const std::string dir_name = utf::wideToUtf8(target_dir.filename().wstring());
  const std::filesystem::path staging =
      target_dir.parent_path() /
      utf::utf8ToWide(".stage-" + dir_name + "-" + crypto::randomUuidV4().substr(0, 8));
  DirCleanupGuard stage_guard{staging};

  std::filesystem::create_directories(compat::toNativeLongPath(staging), ec);
  if (ec) return Error::make(ErrorDomain::Io, "CLI_STAGE_MKDIR_FAILED", ec.message());

  if (auto r = fill_staging(staging); !r) return r.error();
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CLI_INSTALL_CANCELLED", "Installation cancelled");
  }
  if (is_present()) return Result<void>::success();

  safeRemoveDirectoryWithDelayedDelete(target_dir);
  std::filesystem::rename(compat::toNativeLongPath(staging),
                          compat::toNativeLongPath(target_dir), ec);
  if (!ec) {
    stage_guard.path.clear();
    return Result<void>::success();
  }
  if (is_present()) return Result<void>::success();
  return Error::make(ErrorDomain::Io, "CLI_ATOMIC_PUBLISH_FAILED", ec.message());
}

// 4 个 CLI 共用的单二进制流式下载、校验与原子落盘管线
Result<void> downloadAndPublishSingleBinary(std::string_view program,
                                            const std::filesystem::path& cache_dir,
                                            const std::filesystem::path& target_dir,
                                            const std::filesystem::path& exe_path,
                                            const OfficialCliBinaryAsset& asset,
                                            VerifiedDownloadSpec dl,
                                            net::IHttpTransport& http,
                                            const ConnectorInstallProgressCb& progress_cb,
                                            std::stop_token stop) {
  std::error_code ec;
  std::filesystem::create_directories(compat::toNativeLongPath(cache_dir), ec);
  if (ec) return Error::make(ErrorDomain::Io, "CLI_CACHE_MKDIR_FAILED", ec.message());

  const bool is_zip = asset.archive_name.ends_with(".zip");
  const std::filesystem::path tmp_archive =
      cache_dir / utf::utf8ToWide(".download-" + std::string(program) + "-" +
                                  crypto::randomUuidV4().substr(0, 8) + (is_zip ? ".zip" : ".tar.gz"));
  FileCleanupGuard tmp_guard{tmp_archive};

  emitProgress(progress_cb, "download", "Downloading " + std::string(program));
  if (auto r = downloadVerifiedArchive(dl, tmp_archive, http, stop); !r) return r.error();

  emitProgress(progress_cb, "extract", "Extracting " + std::string(program));
  const std::string exe_name = executableFileNameForProgram(program);
  return publishDirectoryAtomically(
      target_dir,
      [&]() { return isExecutablePresent(exe_path); },
      [&](const std::filesystem::path& staging) {
        return extractSingleBinaryFromArchive(
            tmp_archive, is_zip, asset.entry_in_archive, staging / utf::utf8ToWide(exe_name));
      },
      stop);
}

// 校验并安装单个 npm tarball 承载的 CLI（企业微信 / 腾讯会议共用）
Result<void> installNpmTarballCli(std::string_view connector_id,
                                  std::string_view program,
                                  std::string_view bin_dir_name,
                                  const std::filesystem::path& dsh_home,
                                  net::IHttpTransport& http,
                                  const CliConnectorOptions& opts,
                                  const ConnectorInstallProgressCb& progress_cb,
                                  std::stop_token stop) {
  const std::filesystem::path exe_path = resolveOfficialCliExecutablePath(connector_id, dsh_home, opts);
  if (isExecutablePresent(exe_path)) {
    emitProgress(progress_cb, "done", std::string(program) + " ready");
    return Result<void>::success();
  }
  if (opts.bin_dir.has_value()) {
    return Error::make(ErrorDomain::Io, "CLI_BINDIR_MISSING_EXECUTABLE",
                       std::string(connector_id) + ": configured binDir has no executable " +
                           executableFileNameForProgram(program));
  }
  const auto* asset = findOfficialCliBinaryAsset(connector_id);
  if (asset == nullptr) {
    return Error::make(ErrorDomain::Internal, "CLI_UNSUPPORTED_PLATFORM",
                       std::string(connector_id) + ": no native binary for " +
                           std::string(currentOfficialHostPlatformArch()));
  }

  const bool prefer_china = probePreferChinaMirror(http, stop);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CLI_INSTALL_CANCELLED", "Installation cancelled");
  }

  const std::string npmjs_url = "https://registry.npmjs.org" + std::string(asset->archive_name);
  const std::string mirror_url = "https://registry.npmmirror.com" + std::string(asset->archive_name);
  VerifiedDownloadSpec dl;
  dl.log_tag = std::string(connector_id);
  dl.urls = prefer_china ? std::vector<std::string>{mirror_url, npmjs_url}
                         : std::vector<std::string>{npmjs_url, mirror_url};
  dl.total_timeout_ms = kDefaultCliDownloadTimeoutMs;
  dl.expected_sha512_sri = asset->sha512_sri;

  const std::filesystem::path cache_dir = connectorCacheDir(dsh_home, connector_id);
  auto pub = downloadAndPublishSingleBinary(
      program, cache_dir, cache_dir / utf::utf8ToWide(bin_dir_name),
      exe_path, *asset, std::move(dl), http, progress_cb, stop);
  if (!pub) return pub.error();
  emitProgress(progress_cb, "done", std::string(program) + " installed");
  return Result<void>::success();
}

void removeStaleEntriesInDir(const std::filesystem::path& dir, bool recurse_once) {
  std::error_code ec;
  const auto native = compat::toNativeLongPath(dir);
  if (!std::filesystem::is_directory(native, ec) || ec) return;

  for (const auto& item : std::filesystem::directory_iterator(native, ec)) {
    if (ec) break;
    const std::string fname = utf::wideToUtf8(item.path().filename().wstring());
    if (fname.starts_with(kStaleDeletePrefix)) {
      std::error_code rm_ec;
      std::filesystem::remove_all(item.path(), rm_ec);
    } else if (recurse_once && item.is_directory(ec)) {
      removeStaleEntriesInDir(item.path(), false);
    }
  }
}

void pruneOldVersionsInDir(const std::filesystem::path& dir,
                           const std::unordered_set<std::string>& keep_names,
                           std::string_view prefix_a,
                           std::string_view prefix_b = {}) {
  std::error_code ec;
  const auto native = compat::toNativeLongPath(dir);
  if (!std::filesystem::is_directory(native, ec) || ec) return;

  for (const auto& item : std::filesystem::directory_iterator(native, ec)) {
    if (ec) break;
    const std::string fname = utf::wideToUtf8(item.path().filename().wstring());
    if (keep_names.contains(fname)) continue;
    if ((!prefix_a.empty() && fname.starts_with(prefix_a)) ||
        (!prefix_b.empty() && fname.starts_with(prefix_b))) {
      std::error_code rm_ec;
      std::filesystem::remove_all(item.path(), rm_ec);
    }
  }
}

}  // namespace

std::filesystem::path resolveOfficialCliExecutablePath(std::string_view connector_id,
                                                       const std::filesystem::path& dsh_home,
                                                       const CliConnectorOptions& opts) {
  const auto* spec = findOfficialConnectorById(connector_id);
  if (spec == nullptr || spec->kind != OfficialConnectorKind::Cli) return {};

  const std::string exe_name = executableFileNameForProgram(spec->cli_program);
  if (opts.bin_dir.has_value() && !opts.bin_dir->empty()) {
    return *opts.bin_dir / utf::utf8ToWide(exe_name);
  }
  const std::filesystem::path base = connectorCacheDir(dsh_home, connector_id);
  if (connector_id == "feishu") return base / utf::utf8ToWide(kFeishuBinDirName) / utf::utf8ToWide(exe_name);
  if (connector_id == "wecom") return base / utf::utf8ToWide(kWecomBinDirName) / utf::utf8ToWide(exe_name);
  if (connector_id == "dingtalk") return base / utf::utf8ToWide(dingtalkBinDirName()) / utf::utf8ToWide(exe_name);
  if (connector_id == "tencent-meeting") return base / utf::utf8ToWide(kTmeetBinDirName) / utf::utf8ToWide(exe_name);
  return {};
}

std::filesystem::path resolveDingtalkSkillsDir(const std::filesystem::path& dsh_home,
                                               const CliConnectorOptions& opts) {
  if (opts.skills_dir.has_value() && !opts.skills_dir->empty()) return *opts.skills_dir;
  return connectorCacheDir(dsh_home, "dingtalk") / utf::utf8ToWide(kDingtalkSkillsDirName);
}

bool isOfficialCliBinaryInstalled(std::string_view connector_id,
                                  const std::filesystem::path& dsh_home,
                                  const CliConnectorOptions& opts) {
  return isExecutablePresent(resolveOfficialCliExecutablePath(connector_id, dsh_home, opts));
}

bool isDingtalkSkillsInstalled(const std::filesystem::path& dsh_home,
                               const CliConnectorOptions& opts) {
  std::error_code ec;
  const std::filesystem::path dir = resolveDingtalkSkillsDir(dsh_home, opts);
  const std::filesystem::path check_dir =
      (opts.skills_dir.has_value() && !opts.skills_dir->empty()) ? dir : (dir / "guides");
  return std::filesystem::is_directory(compat::toNativeLongPath(check_dir), ec) && !ec;
}

Result<void> installFeishuCli(const std::filesystem::path& dsh_home,
                              net::IHttpTransport& http,
                              const CliConnectorOptions& opts,
                              const ConnectorInstallProgressCb& progress_cb,
                              std::stop_token stop) {
  const std::filesystem::path exe_path = resolveOfficialCliExecutablePath("feishu", dsh_home, opts);
  if (isExecutablePresent(exe_path)) {
    emitProgress(progress_cb, "done", "lark-cli ready");
    return Result<void>::success();
  }
  if (opts.bin_dir.has_value()) {
    return Error::make(ErrorDomain::Io, "CLI_BINDIR_MISSING_EXECUTABLE",
                       "feishu: configured binDir has no executable " +
                           executableFileNameForProgram("lark-cli"));
  }
  const auto* asset = findOfficialCliBinaryAsset("feishu");
  if (asset == nullptr) {
    return Error::make(ErrorDomain::Internal, "CLI_UNSUPPORTED_PLATFORM",
                       "feishu: lark-cli 1.0.100 has no archive for " +
                           std::string(currentOfficialHostPlatformArch()));
  }

  const bool prefer_china = probePreferChinaMirror(http, stop);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CLI_INSTALL_CANCELLED", "Installation cancelled");
  }

  const std::string github_url =
      "https://github.com/larksuite/cli/releases/download/v1.0.100/" + std::string(asset->archive_name);
  const std::string mirror_url =
      "https://registry.npmmirror.com/-/binary/lark-cli/v1.0.100/" + std::string(asset->archive_name);
  VerifiedDownloadSpec dl{"feishu",
                          prefer_china ? std::vector<std::string>{mirror_url, github_url}
                                       : std::vector<std::string>{github_url, mirror_url},
                          kDefaultCliDownloadTimeoutMs, 0, asset->sha256_hex, {}};

  const std::filesystem::path cache_dir = connectorCacheDir(dsh_home, "feishu");
  auto pub = downloadAndPublishSingleBinary(
      "lark-cli", cache_dir, cache_dir / utf::utf8ToWide(kFeishuBinDirName),
      exe_path, *asset, std::move(dl), http, progress_cb, stop);
  if (!pub) return pub.error();
  emitProgress(progress_cb, "done", "lark-cli installed");
  return Result<void>::success();
}

Result<void> installWecomCli(const std::filesystem::path& dsh_home,
                             net::IHttpTransport& http,
                             const CliConnectorOptions& opts,
                             const ConnectorInstallProgressCb& progress_cb,
                             std::stop_token stop) {
  return installNpmTarballCli("wecom", "wecom-cli", kWecomBinDirName,
                              dsh_home, http, opts, progress_cb, stop);
}

Result<void> installDingtalkRelease(const std::filesystem::path& dsh_home,
                                    net::IHttpTransport& http,
                                    const CliConnectorOptions& opts,
                                    const ConnectorInstallProgressCb& progress_cb,
                                    std::stop_token stop) {
  const std::filesystem::path exe_path = resolveOfficialCliExecutablePath("dingtalk", dsh_home, opts);
  const std::filesystem::path skills_dir = resolveDingtalkSkillsDir(dsh_home, opts);
  const bool bin_ready = isExecutablePresent(exe_path);
  const bool skills_ready = isDingtalkSkillsInstalled(dsh_home, opts);
  if (bin_ready && skills_ready) {
    emitProgress(progress_cb, "done", "dws ready");
    return Result<void>::success();
  }

  std::vector<std::string> base_urls;
  if (!opts.release_urls.empty()) {
    for (const auto& u : opts.release_urls) {
      if (isValidHttpsReleaseBase(u)) base_urls.push_back(trimTrailingSlashes(u));
    }
    if (base_urls.empty()) {
      return Error::make(ErrorDomain::Format, "DINGTALK_BAD_RELEASE_URLS",
                         "dingtalk: releaseUrls contains no valid HTTPS prefix");
    }
  } else {
    const bool prefer_china = probePreferChinaMirror(http, stop);
    if (stop.stop_requested()) {
      return Error::make(ErrorDomain::Cancelled, "CLI_INSTALL_CANCELLED", "Installation cancelled");
    }
    const std::string github = "https://github.com/DingTalk-Real-AI/dingtalk-workspace-cli/releases/download";
    const std::string gitee = "https://gitee.com/dingtalk-real-ai/dingtalk-workspace-cli/releases/download";
    base_urls = prefer_china ? std::vector<std::string>{gitee, github}
                             : std::vector<std::string>{github, gitee};
  }

  const int64_t timeout_ms = opts.release_timeout_ms > 0 ? opts.release_timeout_ms : kDefaultDingtalkTimeoutMs;
  const std::filesystem::path cache_dir = connectorCacheDir(dsh_home, "dingtalk");
  auto buildAssetUrls = [&](std::string_view asset_name) {
    std::vector<std::string> urls;
    urls.reserve(base_urls.size());
    for (const auto& b : base_urls) urls.push_back(b + "/v1.0.71/" + std::string(asset_name));
    return urls;
  };

  if (!bin_ready) {
    if (opts.bin_dir.has_value()) {
      return Error::make(ErrorDomain::Io, "CLI_BINDIR_MISSING_EXECUTABLE",
                         "dingtalk: configured binDir has no executable " + executableFileNameForProgram("dws"));
    }
    const auto* asset = findOfficialCliBinaryAsset("dingtalk");
    if (asset == nullptr) {
      return Error::make(ErrorDomain::Internal, "CLI_UNSUPPORTED_PLATFORM",
                         "dingtalk: dws 1.0.71 has no release archive for " +
                             std::string(currentOfficialHostPlatformArch()));
    }
    VerifiedDownloadSpec dl{"dingtalk", buildAssetUrls(asset->archive_name),
                            timeout_ms, asset->exact_bytes, asset->sha256_hex, {}};
    auto pub = downloadAndPublishSingleBinary(
        "dws", cache_dir, cache_dir / utf::utf8ToWide(dingtalkBinDirName()),
        exe_path, *asset, std::move(dl), http, progress_cb, stop);
    if (!pub) return pub.error();
  }

  if (!skills_ready) {
    if (opts.skills_dir.has_value()) {
      return Error::make(ErrorDomain::Io, "DINGTALK_SKILLS_DIR_MISSING",
                         "dingtalk: configured skillsDir is not an existing directory");
    }
    std::error_code ec;
    std::filesystem::create_directories(compat::toNativeLongPath(cache_dir), ec);
    if (ec) return Error::make(ErrorDomain::Io, "CLI_CACHE_MKDIR_FAILED", ec.message());

    const auto& sk = officialDingtalkSkillsAsset();
    VerifiedDownloadSpec dl{"dingtalk", buildAssetUrls(sk.archive_name),
                            timeout_ms, sk.exact_bytes, sk.sha256_hex, {}};
    const std::filesystem::path tmp_skills =
        cache_dir / utf::utf8ToWide(".download-dws-skills-" + crypto::randomUuidV4().substr(0, 8) + ".zip");
    FileCleanupGuard skills_guard{tmp_skills};

    emitProgress(progress_cb, "download", "Downloading dws skills");
    if (auto r = downloadVerifiedArchive(dl, tmp_skills, http, stop); !r) return r.error();

    emitProgress(progress_cb, "extract", "Extracting dws skills");
    auto pub = publishDirectoryAtomically(
        skills_dir,
        [&]() { return isDingtalkSkillsInstalled(dsh_home, opts); },
        [&](const std::filesystem::path& staging) { return extractDingtalkSkillsZip(tmp_skills, staging); },
        stop);
    if (!pub) return pub.error();
  }

  emitProgress(progress_cb, "done", "dws and skills installed");
  return Result<void>::success();
}

Result<void> installTencentMeetingCli(const std::filesystem::path& dsh_home,
                                      net::IHttpTransport& http,
                                      const CliConnectorOptions& opts,
                                      const ConnectorInstallProgressCb& progress_cb,
                                      std::stop_token stop) {
  return installNpmTarballCli("tencent-meeting", "tmeet", kTmeetBinDirName,
                              dsh_home, http, opts, progress_cb, stop);
}

Result<void> installOfficialCliConnector(std::string_view connector_id,
                                         const std::filesystem::path& dsh_home,
                                         net::IHttpTransport& http,
                                         const CliConnectorOptions& opts,
                                         const ConnectorInstallProgressCb& progress_cb,
                                         std::stop_token stop) {
  if (connector_id == "feishu") return installFeishuCli(dsh_home, http, opts, progress_cb, stop);
  if (connector_id == "wecom") return installWecomCli(dsh_home, http, opts, progress_cb, stop);
  if (connector_id == "dingtalk") return installDingtalkRelease(dsh_home, http, opts, progress_cb, stop);
  if (connector_id == "tencent-meeting") return installTencentMeetingCli(dsh_home, http, opts, progress_cb, stop);
  return Error::make(ErrorDomain::Format, "UNKNOWN_CLI_CONNECTOR",
                     "Unknown official CLI connector: " + std::string(connector_id));
}

Result<void> uninstallOfficialCliConnector(std::string_view connector_id,
                                           const std::filesystem::path& dsh_home) {
  const auto* spec = findOfficialConnectorById(connector_id);
  if (spec == nullptr || spec->kind != OfficialConnectorKind::Cli) {
    return Error::make(ErrorDomain::Format, "UNKNOWN_CLI_CONNECTOR",
                       "Unknown official CLI connector: " + std::string(connector_id));
  }
  // 仅清理托管二进制与上游技能缓存，严格保留用户本机各厂商 CLI 登录态
  safeRemoveDirectoryWithDelayedDelete(connectorCacheDir(dsh_home, connector_id));
  if (connector_id == "wecom" || connector_id == "tencent-meeting") {
    safeRemoveDirectoryWithDelayedDelete(dsh_home / "cache" / utf::utf8ToWide(connector_id) / "desktop");
  }
  return Result<void>::success();
}

void pruneStaleConnectorCaches(const std::filesystem::path& dsh_home) {
  removeStaleEntriesInDir(connectorsCacheRoot(dsh_home), false);
  static constexpr std::string_view kCliIds[] = {"feishu", "wecom", "dingtalk", "tencent-meeting"};
  for (std::string_view id : kCliIds) {
    const std::filesystem::path cdir = connectorCacheDir(dsh_home, id);
    removeStaleEntriesInDir(cdir, true);
    if (id == "feishu" && isOfficialCliBinaryInstalled(id, dsh_home)) {
      pruneOldVersionsInDir(cdir, {std::string(kFeishuBinDirName)}, "bin-");
    } else if (id == "wecom" && isOfficialCliBinaryInstalled(id, dsh_home)) {
      pruneOldVersionsInDir(cdir, {std::string(kWecomBinDirName)}, "bin-");
    } else if (id == "tencent-meeting" && isOfficialCliBinaryInstalled(id, dsh_home)) {
      pruneOldVersionsInDir(cdir, {std::string(kTmeetBinDirName)}, "bin-");
    } else if (id == "dingtalk" && isOfficialCliBinaryInstalled(id, dsh_home) &&
               isDingtalkSkillsInstalled(dsh_home)) {
      pruneOldVersionsInDir(cdir, {dingtalkBinDirName(), std::string(kDingtalkSkillsDirName)},
                            "dws-", "skill-");
    }
  }
  removeStaleEntriesInDir(dsh_home / "cache" / "wecom", true);
  removeStaleEntriesInDir(dsh_home / "cache" / "tencent-meeting", true);
}

void schedulePruneStaleConnectorCaches(const std::filesystem::path& dsh_home, ThreadPool* io_pool) {
  if (dsh_home.empty()) return;
  if (io_pool != nullptr) {
    io_pool->post([dsh_home]() { pruneStaleConnectorCaches(dsh_home); });
  } else {
    pruneStaleConnectorCaches(dsh_home);
  }
}

UpstreamSkillsRegistration makeWecomUpstreamSkillsRegistration(std::string entry_markdown,
                                                               const CliConnectorOptions& opts) {
  UpstreamSkillsRegistration reg;
  reg.name = "wecom";
  reg.entry_markdown = std::move(entry_markdown);
  reg.set = officialWecomUpstreamSkillSet();
  reg.skills_dir = opts.skills_dir;
  return reg;
}

UpstreamSkillsRegistration makeTencentMeetingUpstreamSkillsRegistration(std::string entry_markdown,
                                                                        const CliConnectorOptions& opts) {
  UpstreamSkillsRegistration reg;
  reg.name = "tencent-meeting";
  reg.entry_markdown = std::move(entry_markdown);
  reg.set = officialTencentMeetingUpstreamSkillSet();
  reg.skills_dir = opts.skills_dir;
  return reg;
}

std::string adaptDingtalkEntrySkillMarkdown(std::string_view raw_markdown,
                                            const std::filesystem::path& skills_root) {
  std::error_code ec;
  if (!skills_root.empty() &&
      std::filesystem::is_directory(compat::toNativeLongPath(skills_root / "guides"), ec) && !ec) {
    return std::string(raw_markdown);
  }
  // 自定义 skillsDir 直接按 multi/ 展开而无 guides/ 子目录时，去除相对路径说明中的 guides/ 前缀
  std::string out(raw_markdown);
  constexpr std::string_view kNeedle = "`guides/";
  size_t pos = 0;
  while ((pos = out.find(kNeedle, pos)) != std::string::npos) {
    out.replace(pos, kNeedle.size(), "`");
    pos += 1;
  }
  return out;
}

}  // namespace dsh::plugin
