#pragma once

#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

struct ParsedRemoteRepo {
  std::string forge_kind;  // "github" | "gitlab"
  std::string host;
  std::string slug;        // "owner/repo" 或 "group/sub/repo"
};

struct ParsedChangeRequestUrl {
  std::string forge_kind;  // "github" | "gitlab"
  std::string host;
  std::string slug;
  int number = 0;
  std::string url;
};

// 解析 Git remote origin URL，结合运行期已探测的自建 GitLab 主机列表识别托管平台类型
std::optional<ParsedRemoteRepo> parseGitRemoteOrigin(
    std::string_view raw_url,
    const std::vector<std::string>& admitted_glab_hosts = {});

// 解析独立 PR / MR 链接（GitHub /pull/<N> 或 GitLab /-/merge_requests/<N>）
std::optional<ParsedChangeRequestUrl> parseChangeRequestUrl(std::string_view raw_url);

enum class GlabHostSignIn : uint8_t {
  Verified = 0,
  Unverified = 1,
  None = 2,
};

struct GlabCliHostEntry {
  std::string host;  // 小写主机名（可含 :port）
  GlabHostSignIn sign_in = GlabHostSignIn::None;
};

// 解析 `glab auth status --all --output json` 输出（过滤含 subfolder 或非法主机名的条目）
std::vector<GlabCliHostEntry> parseGlabAuthStatusJson(std::string_view stdout_json);

// 运行期探测本地 `glab` 已登录主机列表（只读发现，绝不回写 cordis.patch.yml）
std::vector<GlabCliHostEntry> probeGlabSignedInHosts(std::stop_token stop = {});

// 合并上次已接纳主机与本次探测结果：verified 立即接纳，unverified 仅保留既有已接纳主机
std::vector<std::string> mergeAdmittedGlabHosts(
    const std::vector<std::string>& previously_admitted,
    const std::vector<GlabCliHostEntry>& reported);

}  // namespace dsh::plugin
