#pragma once

#include "plugin/services/connector_account_service.h"
#include "plugin/services/upstream_skills_service.h"

#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::net {
class IHttpTransport;
}  // namespace dsh::net

namespace dsh::plugin {

// 官方应用连接器运行路线：本机原生 CLI 或托管 Streamable HTTP MCP (OAuth)
enum class OfficialConnectorKind : uint8_t {
  Cli = 0,
  McpOAuth = 1,
};

// 官方 MCP 连接器双语账号文案（与原版 @deepseek-ai/dsh-mcp-account 的 McpAccountCopy 逐字段对齐）
struct OfficialMcpAccountCopy {
  LocalizedText title;
  LocalizedText connect;
  LocalizedText activation_title;
  LocalizedText activation_body;
  LocalizedText detail_disconnected;
  LocalizedText detail_waiting_browser;
  LocalizedText detail_authorizing;
  LocalizedText detail_connecting;
  LocalizedText detail_connected;
  LocalizedText detail_rejected;
  LocalizedText detail_scope;
  LocalizedText sign_out_title;
  LocalizedText sign_out_body;
  LocalizedText notice_connected;
  LocalizedText notice_signed_out;
};

// 单个官方 CLI 二进制发行资产元数据（支持 SHA-256 或 npm SRI SHA-512 完整性校验）
struct OfficialCliBinaryAsset {
  std::string_view platform_arch;     // 与 Node.js `${platform}-${arch}` 对齐，如 "win32-x64"
  std::string_view archive_name;      // 发行归档名或 npm tarball 路径
  std::string_view entry_in_archive;  // 归档内目标可执行文件归一化路径
  uint64_t exact_bytes = 0;           // >0 时强制校验 Content-Length 与实收字节数（钉钉使用）
  std::string_view sha256_hex;        // 64 位小写 hex SHA-256（飞书/钉钉使用）
  std::string_view sha512_sri;        // "sha512-<base64>" 完整 SRI（企微/腾讯会议使用）
};

// 钉钉上游技能归档资产（dws-skills.zip）
struct OfficialDingtalkSkillsAsset {
  std::string_view version;
  std::string_view archive_name;
  uint64_t exact_bytes = 0;
  std::string_view sha256_hex;
};

// 官方应用连接器静态规格（按原版 CONNECTOR_BUNDLES 固定顺序排列）
struct OfficialConnectorSpec {
  std::string id;
  std::string package_name;
  std::string version;
  OfficialConnectorKind kind = OfficialConnectorKind::Cli;
  std::string title_zh;
  std::string title_en;
  std::string desc_zh;
  std::string desc_en;

  // MCP OAuth 连接器专属字段
  std::string default_mcp_url;
  std::string default_tool_loading;
  std::string oauth_credential_key;
  std::string system_prompt_guidance;
  std::optional<OfficialMcpAccountCopy> account_copy;

  // CLI 连接器专属字段
  std::string cli_product;
  std::string cli_program;
  std::string cli_version;
  bool scripts_use_path = false;
  std::vector<std::string> authorization_hosts;
  std::vector<std::string> supported_platforms;  // 为空表示全平台支持（MCP OAuth）

  // 按上游原生二进制资产支持矩阵精确判断当前宿主平台是否可用
  bool supported_on_current_platform() const noexcept;
};

// 当前编译目标对应的平台-架构标识（win32-x64 / win32-arm64 / darwin-x64 / darwin-arm64 / linux-x64 / linux-arm64 / linux-riscv64）
std::string_view currentOfficialHostPlatformArch() noexcept;

// 7 大官方应用连接器静态目录（严格按 CONNECTOR_BUNDLES 顺序：feishu, wecom, dingtalk, tencent-meeting, notion, tencent-docs, linear）
const std::vector<OfficialConnectorSpec>& officialConnectorsCatalog();

// 按连接器短 ID 或原版 npm 包名查找静态规格
const OfficialConnectorSpec* findOfficialConnectorById(std::string_view id);
const OfficialConnectorSpec* findOfficialConnectorByPackage(std::string_view pkg);

// 返回被官方 MCP 连接器占用的保留服务器名列表（{"notion", "tencent-docs", "linear"}）
std::vector<std::string> officialConnectorReservedMcpNames();

// 按连接器 ID 与平台架构查找精确的原生二进制资产（含官方 SHA-256 / SHA-512 SRI 哈希）
const OfficialCliBinaryAsset* findOfficialCliBinaryAsset(
    std::string_view connector_id,
    std::string_view platform_arch = currentOfficialHostPlatformArch()) noexcept;

// 钉钉 dws-skills.zip 固定版本资产与哈希
const OfficialDingtalkSkillsAsset& officialDingtalkSkillsAsset() noexcept;

// 企业微信与腾讯会议的固定 commit 上游技能集描述（供 UpstreamSkillsService 直接注册）
UpstreamSkillSet officialWecomUpstreamSkillSet();
UpstreamSkillSet officialTencentMeetingUpstreamSkillSet();

// 首次最快镜像源探测：并发 GET registry.npmjs.org/-/ping 与 registry.npmmirror.com/-/ping（1500ms 超时），
// 任一 2xx 胜出即确定源顺序并在进程内缓存 5 分钟；返回 true 表示优先国内镜像源，下载失败时仍自动回退另一源。
bool probePreferChinaMirror(net::IHttpTransport& http, std::stop_token stop = {});

}  // namespace dsh::plugin
