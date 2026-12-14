#pragma once

#include "base/result.h"
#include "base/thread_pool.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "plugin/services/cli_account_service.h"
#include "plugin/services/upstream_skills_service.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::net {
class IHttpTransport;
}  // namespace dsh::net

namespace dsh::plugin {

// 官方连接器安装进度回调（与 PluginManager::OfficialConnectorProgressCb 签名一致）
using ConnectorInstallProgressCb =
    std::function<void(std::string_view stage, std::string_view detail)>;

// 官方 CLI 连接器高级路径/下载覆盖选项（来自 cordis.patch.yml 对应段，空项使用默认托管策略）
struct CliConnectorOptions {
  std::optional<std::filesystem::path> bin_dir;
  std::optional<std::filesystem::path> skills_dir;
  std::vector<std::string> release_urls;  // 钉钉自定义下载前缀（为空按 GitHub <-> Gitee 探测排序）
  int64_t release_timeout_ms = 300'000;   // 钉钉单源总超时（默认 300s）
};

// 单个 CLI 连接器的账号操作与双语展示规格（供 CliAccountService 注册）
struct CliConnectorAccountSpec {
  std::vector<ConnectorAccountOperationSpec> operations;
  std::vector<std::string> cancellable_phases;
  nlohmann::json initial_account = nlohmann::json{{"state", "unchecked"}};
  ConnectorAccountCopy copy;
  std::function<Result<void>(std::string_view op_kind,
                             CliOperationControl& control,
                             std::stop_token stop)>
      perform;
  std::function<ConnectorAccountDisplay(const CliAccountView& view)> present;
};

// ---------------------------------------------------------------------------
// 1. CLI 原生二进制与技能定位 / 就绪检测 / 安装 / 卸载 / 延迟清理
// ---------------------------------------------------------------------------

// 解析可执行文件绝对路径（支持 binDir 覆盖；未覆盖时返回 $DSH_HOME/cache/connectors/<id>/...）
std::filesystem::path resolveOfficialCliExecutablePath(
    std::string_view connector_id,
    const std::filesystem::path& dsh_home,
    const CliConnectorOptions& opts = {});

// 解析钉钉技能目录绝对路径（默认 $DSH_HOME/cache/connectors/dingtalk/dws-skills-1.0.71/）
std::filesystem::path resolveDingtalkSkillsDir(
    const std::filesystem::path& dsh_home,
    const CliConnectorOptions& opts = {});

// 检测指定 CLI 可执行文件是否已存在且具备执行权限
bool isOfficialCliBinaryInstalled(
    std::string_view connector_id,
    const std::filesystem::path& dsh_home,
    const CliConnectorOptions& opts = {});

// 检测钉钉上游技能目录是否已就绪（默认缓存检查 guides/ 子目录，自定义 skillsDir 检查目录存在）
bool isDingtalkSkillsInstalled(
    const std::filesystem::path& dsh_home,
    const CliConnectorOptions& opts = {});

// 原生安装单个官方 CLI 连接器（零 Node/pnpm 依赖；流式下载 + 精确哈希校验 + 原子发布）
Result<void> installFeishuCli(
    const std::filesystem::path& dsh_home,
    net::IHttpTransport& http,
    const CliConnectorOptions& opts = {},
    const ConnectorInstallProgressCb& progress_cb = {},
    std::stop_token stop = {});

Result<void> installWecomCli(
    const std::filesystem::path& dsh_home,
    net::IHttpTransport& http,
    const CliConnectorOptions& opts = {},
    const ConnectorInstallProgressCb& progress_cb = {},
    std::stop_token stop = {});

Result<void> installDingtalkRelease(
    const std::filesystem::path& dsh_home,
    net::IHttpTransport& http,
    const CliConnectorOptions& opts = {},
    const ConnectorInstallProgressCb& progress_cb = {},
    std::stop_token stop = {});

Result<void> installTencentMeetingCli(
    const std::filesystem::path& dsh_home,
    net::IHttpTransport& http,
    const CliConnectorOptions& opts = {},
    const ConnectorInstallProgressCb& progress_cb = {},
    std::stop_token stop = {});

// 统一按连接器 ID 分发原生安装（feishu / wecom / dingtalk / tencent-meeting）
Result<void> installOfficialCliConnector(
    std::string_view connector_id,
    const std::filesystem::path& dsh_home,
    net::IHttpTransport& http,
    const CliConnectorOptions& opts = {},
    const ConnectorInstallProgressCb& progress_cb = {},
    std::stop_token stop = {});

// 安全卸载官方 CLI 连接器缓存（Windows 遇占用 .exe 改名延迟清理；绝不删除厂商登录凭据）
Result<void> uninstallOfficialCliConnector(
    std::string_view connector_id,
    const std::filesystem::path& dsh_home);

// 清理历史延迟删除标记目录与被新版本取代的旧缓存目录（同步版与启动异步投递版）
void pruneStaleConnectorCaches(const std::filesystem::path& dsh_home);
void schedulePruneStaleConnectorCaches(const std::filesystem::path& dsh_home, ThreadPool* io_pool);

// 组装企微与腾讯会议的 UpstreamSkillsRegistration 参数（供 UpstreamSkillsService::registerSkills）
UpstreamSkillsRegistration makeWecomUpstreamSkillsRegistration(
    std::string entry_markdown,
    const CliConnectorOptions& opts = {});

UpstreamSkillsRegistration makeTencentMeetingUpstreamSkillsRegistration(
    std::string entry_markdown,
    const CliConnectorOptions& opts = {});

// 免 junction 适配钉钉入口 SKILL.md：默认缓存含 guides/ 时原文不变，自定义 skillsDir 无 guides/ 时改写相对路径说明
std::string adaptDingtalkEntrySkillMarkdown(
    std::string_view raw_markdown,
    const std::filesystem::path& skills_root);

// ---------------------------------------------------------------------------
// 2. 4 个 CLI 连接器全状态账号操作与双语展示构建器
// ---------------------------------------------------------------------------

CliConnectorAccountSpec makeFeishuAccountSpec();
CliConnectorAccountSpec makeWecomAccountSpec();
CliConnectorAccountSpec makeDingtalkAccountSpec();
CliConnectorAccountSpec makeTencentMeetingAccountSpec();

ConnectorAccountDisplay presentFeishuAccount(const CliAccountView& view);
ConnectorAccountDisplay presentWecomAccount(const CliAccountView& view);
ConnectorAccountDisplay presentDingtalkAccount(const CliAccountView& view);
ConnectorAccountDisplay presentTencentMeetingAccount(const CliAccountView& view);

// 组装完整的 CliAccountRegistration（调用方仅需注入 executable_fn、prepare 及可选 on_before_perform）
Result<CliAccountRegistration> buildOfficialCliAccountRegistration(
    std::string_view connector_id,
    std::function<std::filesystem::path()> executable_fn,
    std::optional<CliAccountPreparation> prepare = std::nullopt,
    std::function<void()> on_before_perform = {});

}  // namespace dsh::plugin
