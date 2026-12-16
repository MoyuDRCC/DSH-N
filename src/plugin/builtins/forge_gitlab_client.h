#pragma once

#include "agent/execution_world.h"
#include "plugin/builtins/forge_glab_hosts.h"
#include "plugin/services/forge_service.h"

#include <nlohmann/json.hpp>

#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin {

// 远程 Unified Diff 拉取上限（512 KiB），防止超大补丁阻塞界面渲染
inline constexpr size_t kForgeMaxDiffBytes = 512u * 1024u;

struct ForgeHostRoutingConfig {
  std::vector<std::string> github_hosts;
  std::vector<std::string> gitlab_hosts;
};

std::string forgeTrimAscii(std::string_view sv);
std::string forgeLowerAscii(std::string_view sv);
std::string forgeUpperAscii(std::string_view sv);
std::string forgeShellSingleQuote(std::string_view s, bool is_remote);
std::string forgeNormalizeCheckState(std::string_view raw);
bool forgeIsHexCommitSha(std::string_view s) noexcept;
bool forgeParseStrictPositiveInt(std::string_view raw, std::string& out_digits);
std::string forgeGitSafePrefix(bool is_remote);
ForgeHostRoutingConfig forgeReadHostRoutingConfig(const nlohmann::json& cfg);
std::optional<ParsedRemoteRepo> forgeResolveRemoteRepo(std::string_view raw_url,
                                                       const std::vector<std::string>& admitted_glab_hosts,
                                                       const ForgeHostRoutingConfig& routing);
std::optional<ParsedRemoteRepo> forgeDetectWorkspaceRemote(agent::IExecutionWorld& world,
                                                           const std::vector<std::string>& admitted_glab_hosts,
                                                           const ForgeHostRoutingConfig& routing,
                                                           std::stop_token stop,
                                                           std::string* err_out = nullptr);
std::string forgeCliErrText(const Result<agent::ProcessResult>& r);
Result<agent::ProcessResult> forgeRunCli(agent::IExecutionWorld& world,
                                         std::string cmd,
                                         int timeout_ms,
                                         bool allow_network,
                                         std::stop_token stop,
                                         size_t max_output_bytes = 256u * 1024u);

// 探测指定 GitHub / GitLab 主机的 CLI 安装状态与当前登录账号
ForgeHostProbeResult probeForgeHostAuthSync(std::string_view platform,
                                            std::string_view host,
                                            std::stop_token stop);

// 查询 GitLab MR 快照（含变更文件统计、讨论备注及当前仓库 OPEN MR 列表）
ForgePrView fetchGitLabSnapshotSync(agent::IExecutionWorld& world,
                                    const ParsedRemoteRepo& repo,
                                    std::string_view current_head,
                                    std::optional<int> explicit_mr_iid,
                                    std::stop_token stop);

// 按状态/排序/作者查询 GitLab MR 列表
ForgePrListResult fetchGitLabMrListSync(agent::IExecutionWorld& world,
                                        const ParsedRemoteRepo& repo,
                                        const ForgePrListFilter& filter,
                                        std::stop_token stop);

// 拉取并拼接 GitLab MR 远程 Unified Diff
std::string fetchGitLabMrDiffSync(agent::IExecutionWorld& world,
                                  const ForgePrView& prior,
                                  std::stop_token stop,
                                  std::string* err_out);

// 执行 GitLab MR 写操作（merge/ready/rerun/review/line_comment/reply_comment/checkout/close/reopen/auto_merge/set_viewed）
std::string runGitLabWriteActionSync(agent::IExecutionWorld& world,
                                     const ForgePrView& prior,
                                     std::string_view action,
                                     std::string_view param,
                                     std::stop_token stop);

}  // namespace dsh::plugin
