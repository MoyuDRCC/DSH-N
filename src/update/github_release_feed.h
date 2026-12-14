#pragma once

#include "base/result.h"
#include "net/http_transport.h"
#include "update/semver.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

namespace dsh::update {

// 当前应用运行与升级安装模式
enum class UpdateInstallMode : uint8_t {
  WindowsNsis,
  WindowsPortable,
  LinuxTarGz,
  DevBuild,
};

std::string_view installModeTargetKey(UpdateInstallMode mode) noexcept;

// 待下载的发行资产元数据（download_url 始终保留规范 GitHub 地址，下载时动态套用当前镜像前缀）
struct ReleaseAsset {
  std::string target_key;    // "win-x64-setup" | "win-x64-portable" | "linux-x64"
  std::string file_name;     // 纯净文件名（不含路径分隔符）
  uint64_t size = 0;         // 清单声明字节数（回退模式可为 0）
  std::string sha256;        // 64 位小写十六进制 SHA-256
  std::string download_url;  // 客户端拼装的规范 GitHub 下载地址
};

// 已通过渠道与版本筛选的候选更新目标
struct ReleaseCandidate {
  std::string version;
  std::string tag;
  std::string published_at;
  ReleaseAsset asset;
};

// GitHub Releases 更新源配置
struct ReleaseFeedConfig {
  std::string repo_owner = "MoyuDRCC";
  std::string repo_name = "DSH-N";
  std::string github_origin = "https://github.com";
  std::string api_origin = "https://api.github.com";
  std::string mirror_url;             // 可选 HTTPS 下载镜像前缀（仅改写 github.com 路径）
  std::filesystem::path cache_dir;    // ETag 与元数据缓存目录（$DSH_HOME/updates/cache）
};

// 校验并规范化可选镜像 URL（仅允许无 query/fragment/控制字符的 https:// 前缀）；非法输入返回空串
std::string normalizeMirrorUrl(std::string_view raw);

// 校验下载地址或重定向目标是否命中允许的 HTTPS 白名单主机与端口
Result<void> validateUpdateRedirectUrl(std::string_view url,
                                       std::string_view github_origin,
                                       std::string_view api_origin,
                                       std::string_view normalized_mirror);

// 解析 SHA256SUMS.txt 文本并查找指定文件名的 64 位小写 SHA-256
std::optional<std::string> findSha256InSumsText(std::string_view sums_text, std::string_view file_name);

// GitHub Releases 三渠道更新源客户端（线程安全支持运行期热更新镜像前缀）
class GitHubReleaseFeed {
public:
  GitHubReleaseFeed(std::shared_ptr<net::IHttpTransport> transport, ReleaseFeedConfig cfg);

  // 查询指定渠道下是否存在严格高于 current_version 的可安装更新；无更新或渠道尚无发行版时返回 std::nullopt
  Result<std::optional<ReleaseCandidate>> checkLatest(UpdateChannel channel,
                                                      std::string_view current_version,
                                                      UpdateInstallMode install_mode,
                                                      std::stop_token stop);

  // 构造流式下载所需的受信任 HttpRequest（动态套用当前镜像前缀并挂载逐跳 HTTPS 白名单校验）
  net::HttpRequest buildDownloadRequest(const ReleaseAsset& asset) const;

  void setMirrorUrl(std::string mirror_url);

private:
  std::string snapshotMirrorUrl() const;
  std::string applyMirrorToGithubUrl(std::string_view github_url, std::string_view mirror) const;
  net::HttpRequest makeValidatedGet(std::string url,
                                    bool is_api,
                                    std::string_view mirror,
                                    std::string_view etag = {}) const;

  Result<std::optional<ReleaseCandidate>> checkStableDirect(const SemVer& current,
                                                            UpdateInstallMode install_mode,
                                                            std::stop_token stop);
  Result<std::optional<ReleaseCandidate>> checkChannelViaApi(UpdateChannel channel,
                                                             const SemVer& current,
                                                             UpdateInstallMode install_mode,
                                                             std::stop_token stop);
  Result<ReleaseCandidate> resolveCandidateFromManifest(std::string_view manifest_body,
                                                        std::string_view expected_tag,
                                                        const std::optional<SemVer>& expected_ver,
                                                        UpdateInstallMode install_mode) const;
  Result<ReleaseCandidate> fetchManifestOrSumsForTag(std::string_view tag,
                                                     const SemVer& ver,
                                                     std::string_view published_at,
                                                     UpdateInstallMode install_mode,
                                                     std::stop_token stop);

  std::shared_ptr<net::IHttpTransport> transport_;
  ReleaseFeedConfig cfg_;
  mutable std::mutex mirror_mu_;
  std::string normalized_mirror_;
};

}  // namespace dsh::update
