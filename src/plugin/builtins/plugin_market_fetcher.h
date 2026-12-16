#pragma once

#include "base/result.h"
#include "net/http_transport.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::plugin::market {

inline constexpr const char* kGitSafePrefix =
#if defined(_WIN32)
    "git -c core.hooksPath=NUL -c core.fsmonitor=false ";
#else
    "git -c core.hooksPath=/dev/null -c core.fsmonitor=false ";
#endif

struct ParsedGitIndexSource {
  std::string clone_url;   // https://<host>/<owner>/<repo>.git
  std::string host;        // github.com / gitlab.com / ...
  std::string repo_slug;   // <owner>/<repo>
  std::string ref = "HEAD";
  std::string path = "index.json";
};

std::string trimAscii(std::string_view sv);
std::string lowerAscii(std::string_view sv);
std::pair<std::string, std::string> parseLocalizedText(const nlohmann::json& val,
                                                       std::string_view fallback = {});
std::string sanitizeBundleId(std::string_view raw);
std::string shellSingleQuoteLocal(std::string_view s);
bool isSafeGitUrlToken(std::string_view sv) noexcept;
bool isSafeRelativeIndexPath(std::string_view p);
bool isSafeGitRefToken(std::string_view r);
std::string urlDecodeSimple(std::string_view in);
std::optional<ParsedGitIndexSource> tryParseGitIndexUrl(std::string_view raw_url);
std::vector<std::string> extractConfigIndexes(const nlohmann::json& cfg);

// 比较语义化版本号（返回 <0 / 0 / >0）
int compareSemver(std::string_view a, std::string_view b) noexcept;

struct SemverCompatResult {
  bool compatible = true;
  std::string reason;
};

// 评估当前运行版本是否满足 engines.dsh 语义化版本区间（支持 >= / > / <= / < / = / ^ / ~ / * 及 || 并集）
SemverCompatResult evaluateSemverRange(std::string_view current_ver, std::string_view range_expr);

// 根据 readme_url 或 GitHub/GitLab 仓库地址推导远程 README 候选拉取地址
std::vector<std::string> deriveRemoteReadmeCandidateUrls(std::string_view readme_url,
                                                         std::string_view repository_url,
                                                         std::string_view repo_subdir = {});

struct RemoteReadmeResult {
  bool found = false;
  std::string markdown;
  std::string error;
};

// 按候选地址顺序拉取远程 README Markdown（带磁盘 TTL 缓存与 512 KiB 响应上限）
RemoteReadmeResult fetchRemoteReadmeMarkdown(net::IHttpTransport& http,
                                             const std::vector<std::string>& candidate_urls,
                                             const std::filesystem::path& cache_dir,
                                             int64_t ttl_ms,
                                             std::stop_token stop);

// 从远程 HTTPS URL 下载 .dshn/.zip 插件包并校验可选 SHA-256 摘要
Result<std::filesystem::path> downloadAndVerifyRemotePackage(
    net::IHttpTransport& http,
    std::string_view url,
    std::string_view expected_sha256_hex,
    const std::filesystem::path& dest_path,
    std::stop_token stop);

// 从 Git 仓库浅克隆指定分支与子目录用于插件安装
Result<std::filesystem::path> checkoutGitSubdirPackage(
    std::string_view git_url,
    std::string_view ref,
    std::string_view subdir,
    const std::filesystem::path& work_dir,
    std::stop_token stop);

// 带 TTL 的本地磁盘资产缓存读写（用于市场索引、README 与图标的离线缓存）
std::optional<std::string> readFreshDiskCache(const std::filesystem::path& cache_dir,
                                              std::string_view cache_key,
                                              int64_t ttl_ms);
void writeDiskCache(const std::filesystem::path& cache_dir,
                    std::string_view cache_key,
                    std::string_view payload);

}  // namespace dsh::plugin::market
