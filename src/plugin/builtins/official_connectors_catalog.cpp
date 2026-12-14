#include "plugin/builtins/official_connectors_catalog.h"

#include "net/http_transport.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>
#include <thread>

namespace dsh::plugin {

namespace {

#ifdef DSH_APP_VERSION
constexpr std::string_view kOfficialBundleVersion = DSH_APP_VERSION;
#else
constexpr std::string_view kOfficialBundleVersion = "0.3.0-rc.2";
#endif
constexpr int64_t kMirrorProbeTimeoutMs = 1'500;
constexpr auto kMirrorProbeCacheTtl = std::chrono::minutes(5);

// 飞书 lark-cli 1.0.100 全 7 平台发行归档（完整 SHA-256 取自 @larksuite/cli/checksums.txt）
constexpr std::array<OfficialCliBinaryAsset, 7> kFeishuAssets = {{
    {"darwin-x64", "lark-cli-1.0.100-darwin-amd64.tar.gz", "lark-cli", 0,
     "7f5d442e5da3ae62b03a5b552880b651637b16b2eed91b588afaca6d72a6643a", ""},
    {"darwin-arm64", "lark-cli-1.0.100-darwin-arm64.tar.gz", "lark-cli", 0,
     "d068a27f608335016a8a7fb1b3cd1fccfb96bda92075a027e2bf1c4c23134e30", ""},
    {"linux-x64", "lark-cli-1.0.100-linux-amd64.tar.gz", "lark-cli", 0,
     "cd7363f731c9e5dd2becd909837922cffea8aad229d581a84eb13c6aa0ce6808", ""},
    {"linux-arm64", "lark-cli-1.0.100-linux-arm64.tar.gz", "lark-cli", 0,
     "166e95ffaec34f82123f50316480250329884c09e71a6f92313047e2c5c3fa5d", ""},
    {"linux-riscv64", "lark-cli-1.0.100-linux-riscv64.tar.gz", "lark-cli", 0,
     "44ac87c24dab31c840abf0c7fe7cd7ad5b88b5b72b876c5fac866527b0d48022", ""},
    {"win32-x64", "lark-cli-1.0.100-windows-amd64.zip", "lark-cli.exe", 0,
     "93118ca1992b4e5f1a40c14301f6fbde703d5e9160a9113099e409b4bd1c1d8d", ""},
    {"win32-arm64", "lark-cli-1.0.100-windows-arm64.zip", "lark-cli.exe", 0,
     "69bdaad4925567165086109b2ee02352dc81dc6b90e994095b14638e5cb8709e", ""},
}};

// 企业微信 @wecom/cli-*@1.3.4 全 5 平台 npm tarball（完整 SHA-512 SRI 取自 pnpm-lock.yaml）
constexpr std::array<OfficialCliBinaryAsset, 5> kWecomAssets = {{
    {"darwin-arm64", "/@wecom/cli-darwin-arm64/-/cli-darwin-arm64-1.3.4.tgz", "package/bin/wecom-cli", 0, "",
     "sha512-mktTGWYWqwE5exPs/vdiYcwas77G7DPEhAmj1Hl0LqQHUp6tfwplSfJQ/TaESZvmKtoqDglrywtIQeJ0ksFsWA=="},
    {"darwin-x64", "/@wecom/cli-darwin-x64/-/cli-darwin-x64-1.3.4.tgz", "package/bin/wecom-cli", 0, "",
     "sha512-w9TuS95c06uyqbylxNjBCtC3GvR/6Vf6WK1zvsIcif7ivUq6Gu5scssagbD6rBWwhQUJ6o2MQKufpa439mL8bg=="},
    {"linux-arm64", "/@wecom/cli-linux-arm64/-/cli-linux-arm64-1.3.4.tgz", "package/bin/wecom-cli", 0, "",
     "sha512-BUvkJCMiM6aImK1MGjA6TuNslfay9eg/cOrmmvg3RLAlB9xTQUfqdq9YQxFog04wEpnlZSsgNXq6bWQaIvwX9w=="},
    {"linux-x64", "/@wecom/cli-linux-x64/-/cli-linux-x64-1.3.4.tgz", "package/bin/wecom-cli", 0, "",
     "sha512-Mguwa8AqwTM5hqKZXBs7lwMJ7AZLCJpu+usuHdQLQV9bzF3gM9e70khKHAQCS7focgMHvT/+mW++S7JvXKdL6Q=="},
    {"win32-x64", "/@wecom/cli-win32-x64/-/cli-win32-x64-1.3.4.tgz", "package/bin/wecom-cli.exe", 0, "",
     "sha512-FomGDkkDVZpKB9GZjAdMvR7491z9DMiaEzYQyDkA+3Yx6I100gJFnIJ31VZr6oMIRrZCT19GzNP+7c4DzuoPbg=="},
}};

// 钉钉 dws 1.0.71 全 5 平台发行归档（精确字节数与 SHA-256 取自 dingtalk/src/release.ts）
constexpr std::array<OfficialCliBinaryAsset, 5> kDingtalkAssets = {{
    {"darwin-arm64", "dws-darwin-arm64.tar.gz", "dws", 18'407'054ULL,
     "9f6a33341bdcdeace1110c5067c0f54ab059037e26fd8b15258ce307c4ac7897", ""},
    {"darwin-x64", "dws-darwin-amd64.tar.gz", "dws", 20'214'958ULL,
     "15bdb5c6367ee4d61081d5162a2973e954193a6671f65596d16606ae72289796", ""},
    {"linux-arm64", "dws-linux-arm64.tar.gz", "dws", 19'480'268ULL,
     "615b8d5eea72961b008b4b5cbc7c734c6ef88e5d4615e0320deba067cd48d851", ""},
    {"linux-x64", "dws-linux-amd64.tar.gz", "dws", 20'762'076ULL,
     "5fbd26ca9861cefef071b02c0bde05826abb9bc48226bc4644d8f6d3d34dce2f", ""},
    {"win32-x64", "dws-windows-amd64.zip", "dws.exe", 25'966'350ULL,
     "8d9e0f00d7f58104bbf523bde55fa3517086b1396ce3412d4a6b86ddb895bd56", ""},
}};

// 腾讯会议 @tencentcloud/tmeet@1.1.3 统一 npm tarball 内的 5 平台二进制映射（SRI 取自 pnpm-lock.yaml）
constexpr std::string_view kTmeetTarballPath = "/@tencentcloud/tmeet/-/tmeet-1.1.3.tgz";
constexpr std::string_view kTmeetTarballSri =
    "sha512-/Pv+sl1S4tJpZx5xQfck33TuJZX5XwRD+qnBXIBKTPfGBs+cG4qZBNXL91DnYPpsvveO1FGdssYSvKO26HVY3A==";

constexpr std::array<OfficialCliBinaryAsset, 5> kTencentMeetingAssets = {{
    {"darwin-arm64", kTmeetTarballPath, "package/dist/tmeet-macOS-AppleSilicon", 0, "", kTmeetTarballSri},
    {"darwin-x64", kTmeetTarballPath, "package/dist/tmeet-macOS-Intel", 0, "", kTmeetTarballSri},
    {"linux-arm64", kTmeetTarballPath, "package/dist/tmeet-Linux-ARM64", 0, "", kTmeetTarballSri},
    {"linux-x64", kTmeetTarballPath, "package/dist/tmeet-Linux-x86_64", 0, "", kTmeetTarballSri},
    {"win32-x64", kTmeetTarballPath, "package/dist/tmeet-Windows-x86_64.exe", 0, "", kTmeetTarballSri},
}};

constexpr OfficialDingtalkSkillsAsset kDingtalkSkillsAsset{
    "1.0.71",
    "dws-skills.zip",
    3'656'376ULL,
    "34957be184831f82ef6419e7ca95c1279155b358ee013e6b42c19c38263228c4",
};

template <size_t N>
const OfficialCliBinaryAsset* lookupAsset(const std::array<OfficialCliBinaryAsset, N>& table,
                                          std::string_view platform_arch) noexcept {
  for (const auto& item : table) {
    if (item.platform_arch == platform_arch) return &item;
  }
  return nullptr;
}

OfficialMcpAccountCopy makeNotionAccountCopy() {
  OfficialMcpAccountCopy c;
  c.title = {"Notion 账号", "Notion account"};
  c.connect = {"连接 Notion", "Connect Notion"};
  c.activation_title = {"连接 Notion 账号", "Connect your Notion account"};
  c.activation_body = {
      "Notion 插件已开启。连接你的 Notion 账号后，就可以在对话中使用它。",
      "The Notion plugin is on. Connect your Notion account to use it in conversations."};
  c.detail_disconnected = {
      "连接 Notion 账号后，可以在对话中搜索、读取和编辑你授权的页面与数据库。",
      "Connect your Notion account to search, read, and edit the pages and databases you authorize, right from a conversation."};
  c.detail_waiting_browser = {
      "已打开 Notion 授权页面。在 Notion 中确认后，回到这里查看结果。",
      "The Notion authorization page is open. Confirm in Notion, then come back here to see the result."};
  c.detail_authorizing = {"正在与 Notion 完成授权。", "Finishing authorization with Notion."};
  c.detail_connecting = {"正在连接 Notion。", "Connecting to Notion."};
  c.detail_connected = {
      "可以在对话中直接请 Agent 使用 Notion。",
      "Ask the agent to use Notion directly in a conversation."};
  c.detail_rejected = {
      "Notion 不再接受当前授权，请重新连接。",
      "Notion no longer accepts the current authorization. Connect again."};
  c.detail_scope = {
      "当前授权缺少所需权限。重新连接时，请在 Notion 中确认权限。",
      "The current authorization lacks required permissions. Confirm them in Notion when you connect again."};
  c.sign_out_title = {"退出 Notion 登录？", "Sign out of Notion?"};
  c.sign_out_body = {
      "将删除 DSH 保存的 Notion 授权，之后对话中无法使用 Notion。如需在 Notion 一侧撤销连接，请到 Notion 的设置中处理。",
      "This deletes the Notion authorization DSH saved, so conversations can no longer use Notion. To revoke the connection on Notion's side, use Notion's settings."};
  c.notice_connected = {"Notion 已连接", "Notion connected"};
  c.notice_signed_out = {"已退出 Notion 登录", "Signed out of Notion"};
  return c;
}

OfficialMcpAccountCopy makeTencentDocsAccountCopy() {
  OfficialMcpAccountCopy c;
  c.title = {"腾讯文档账号", "Tencent Docs account"};
  c.connect = {"连接腾讯文档", "Connect Tencent Docs"};
  c.activation_title = {"连接腾讯文档账号", "Connect your Tencent Docs account"};
  c.activation_body = {
      "腾讯文档插件已开启。连接你的腾讯文档账号后，就可以在对话中使用它。",
      "The Tencent Docs plugin is on. Connect your Tencent Docs account to use it in conversations."};
  c.detail_disconnected = {
      "连接腾讯文档账号后，可以在对话中读取和编辑你有权限的腾讯文档。",
      "Connect your Tencent Docs account to read and edit the Tencent Docs you can access, right from a conversation."};
  c.detail_waiting_browser = {
      "已打开腾讯文档授权页面。在腾讯文档中确认后，回到这里查看结果。",
      "The Tencent Docs authorization page is open. Confirm in Tencent Docs, then come back here to see the result."};
  c.detail_authorizing = {"正在与腾讯文档完成授权。", "Finishing authorization with Tencent Docs."};
  c.detail_connecting = {"正在连接腾讯文档。", "Connecting to Tencent Docs."};
  c.detail_connected = {
      "可以在对话中直接请 Agent 使用腾讯文档。",
      "Ask the agent to use Tencent Docs directly in a conversation."};
  c.detail_rejected = {
      "腾讯文档不再接受当前授权，请重新连接。",
      "Tencent Docs no longer accepts the current authorization. Connect again."};
  c.detail_scope = {
      "当前授权缺少所需权限。重新连接时，请在腾讯文档中确认权限。",
      "The current authorization lacks required permissions. Confirm them in Tencent Docs when you connect again."};
  c.sign_out_title = {"退出腾讯文档登录？", "Sign out of Tencent Docs?"};
  c.sign_out_body = {
      "将删除 DSH 保存的腾讯文档授权，之后对话中无法使用腾讯文档。",
      "This deletes the Tencent Docs authorization DSH saved, so conversations can no longer use Tencent Docs."};
  c.notice_connected = {"腾讯文档已连接", "Tencent Docs connected"};
  c.notice_signed_out = {"已退出腾讯文档登录", "Signed out of Tencent Docs"};
  return c;
}

OfficialMcpAccountCopy makeLinearAccountCopy() {
  OfficialMcpAccountCopy c;
  c.title = {"Linear 账号", "Linear account"};
  c.connect = {"连接 Linear", "Connect Linear"};
  c.activation_title = {"连接 Linear 账号", "Connect your Linear account"};
  c.activation_body = {
      "Linear 插件已开启。连接你的 Linear 账号后，就可以在对话中使用它。",
      "The Linear plugin is on. Connect your Linear account to use it in conversations."};
  c.detail_disconnected = {
      "连接 Linear 账号后，可以在对话中查找、创建和更新议题、项目与评论。",
      "Connect your Linear account to find, create, and update issues, projects, and comments right from a conversation."};
  c.detail_waiting_browser = {
      "已打开 Linear 授权页面。在 Linear 中确认后，回到这里查看结果。",
      "The Linear authorization page is open. Confirm in Linear, then come back here to see the result."};
  c.detail_authorizing = {"正在与 Linear 完成授权。", "Finishing authorization with Linear."};
  c.detail_connecting = {"正在连接 Linear。", "Connecting to Linear."};
  c.detail_connected = {
      "可以在对话中直接请 Agent 使用 Linear。",
      "Ask the agent to use Linear directly in a conversation."};
  c.detail_rejected = {
      "Linear 不再接受当前授权，请重新连接。",
      "Linear no longer accepts the current authorization. Connect again."};
  c.detail_scope = {
      "当前授权缺少所需权限。重新连接时，请在 Linear 中确认权限。",
      "The current authorization lacks required permissions. Confirm them in Linear when you connect again."};
  c.sign_out_title = {"退出 Linear 登录？", "Sign out of Linear?"};
  c.sign_out_body = {
      "将删除 DSH 保存的 Linear 授权，之后对话中无法使用 Linear。如需在 Linear 一侧撤销连接，请到 Linear 的设置中处理。",
      "This deletes the Linear authorization DSH saved, so conversations can no longer use Linear. To revoke the connection on Linear's side, use Linear's settings."};
  c.notice_connected = {"Linear 已连接", "Linear connected"};
  c.notice_signed_out = {"已退出 Linear 登录", "Signed out of Linear"};
  return c;
}

std::vector<OfficialConnectorSpec> buildOfficialConnectorsCatalog() {
  std::vector<OfficialConnectorSpec> list;
  list.reserve(7);

  // 1. 飞书
  {
    OfficialConnectorSpec s;
    s.id = "feishu";
    s.package_name = "@deepseek-ai/dsh-feishu";
    s.version = std::string(kOfficialBundleVersion);
    s.kind = OfficialConnectorKind::Cli;
    s.title_zh = "飞书";
    s.title_en = "Feishu";
    s.desc_zh = "在对话中使用飞书文档、消息及其他已授权的功能。";
    s.desc_en = "Use Feishu documents, messages, and other authorized features in conversations.";
    s.cli_product = "Feishu";
    s.cli_program = "lark-cli";
    s.cli_version = "1.0.100";
    s.scripts_use_path = false;
    s.authorization_hosts = {"feishu.cn", "larksuite.com"};
    s.supported_platforms = {
        "darwin-x64", "darwin-arm64", "linux-x64", "linux-arm64",
        "linux-riscv64", "win32-x64", "win32-arm64"};
    list.push_back(std::move(s));
  }

  // 2. 企业微信
  {
    OfficialConnectorSpec s;
    s.id = "wecom";
    s.package_name = "@deepseek-ai/dsh-wecom";
    s.version = std::string(kOfficialBundleVersion);
    s.kind = OfficialConnectorKind::Cli;
    s.title_zh = "企业微信";
    s.title_en = "WeCom";
    s.desc_zh = "在对话中使用企业微信的文档、日程、会议、待办和消息。";
    s.desc_en = "Use WeCom docs, calendar, meetings, to-dos, and messages in conversations.";
    s.cli_product = "WeCom";
    s.cli_program = "wecom-cli";
    s.cli_version = "1.3.4";
    s.scripts_use_path = true;
    s.authorization_hosts = {"work.weixin.qq.com"};
    s.supported_platforms = {"darwin-arm64", "darwin-x64", "linux-arm64", "linux-x64", "win32-x64"};
    list.push_back(std::move(s));
  }

  // 3. 钉钉
  {
    OfficialConnectorSpec s;
    s.id = "dingtalk";
    s.package_name = "@deepseek-ai/dsh-dingtalk";
    s.version = std::string(kOfficialBundleVersion);
    s.kind = OfficialConnectorKind::Cli;
    s.title_zh = "钉钉";
    s.title_en = "DingTalk";
    s.desc_zh = "在对话中使用钉钉的日程、待办、文档、AI 表格、群聊和通讯录。";
    s.desc_en = "Use DingTalk calendar, to-dos, docs, AI tables, group chats, and contacts in conversations.";
    s.cli_product = "DingTalk";
    s.cli_program = "dws";
    s.cli_version = "1.0.71";
    s.scripts_use_path = true;
    s.authorization_hosts = {"login.dingtalk.com"};
    s.supported_platforms = {"darwin-arm64", "darwin-x64", "linux-arm64", "linux-x64", "win32-x64"};
    list.push_back(std::move(s));
  }

  // 4. 腾讯会议
  {
    OfficialConnectorSpec s;
    s.id = "tencent-meeting";
    s.package_name = "@deepseek-ai/dsh-tencent-meeting";
    s.version = std::string(kOfficialBundleVersion);
    s.kind = OfficialConnectorKind::Cli;
    s.title_zh = "腾讯会议";
    s.title_en = "Tencent Meeting";
    s.desc_zh = "在对话中使用腾讯会议的会议、录制、纪要和会议报告。";
    s.desc_en = "Use Tencent Meeting meetings, recordings, minutes, and meeting reports in conversations.";
    s.cli_product = "Tencent Meeting";
    s.cli_program = "tmeet";
    s.cli_version = "1.1.3";
    s.scripts_use_path = false;
    s.authorization_hosts = {"meeting.tencent.com"};
    s.supported_platforms = {"darwin-arm64", "darwin-x64", "linux-arm64", "linux-x64", "win32-x64"};
    list.push_back(std::move(s));
  }

  // 5. Notion
  {
    OfficialConnectorSpec s;
    s.id = "notion";
    s.package_name = "@deepseek-ai/dsh-notion";
    s.version = std::string(kOfficialBundleVersion);
    s.kind = OfficialConnectorKind::McpOAuth;
    s.title_zh = "Notion";
    s.title_en = "Notion";
    s.desc_zh = "在对话中使用 Notion 页面、数据库及其他已授权的内容。";
    s.desc_en = "Use Notion pages, databases, and other authorized content in conversations.";
    s.default_mcp_url = "https://mcp.notion.com/mcp";
    s.default_tool_loading = "on-demand";
    s.oauth_credential_key = "mcp-client/notion";
    s.system_prompt_guidance =
        "Tools named `mcp__notion__*` come from the Notion plugin. In user-facing replies, call it the Notion plugin (Notion 插件 in Chinese), not MCP."
        " If no `mcp__notion__*` tool appears in your tool list, Notion is not connected yet; ask the user to connect it on the Notion plugin page in Plugins.";
    s.account_copy = makeNotionAccountCopy();
    list.push_back(std::move(s));
  }

  // 6. 腾讯文档
  {
    OfficialConnectorSpec s;
    s.id = "tencent-docs";
    s.package_name = "@deepseek-ai/dsh-tencent-docs";
    s.version = std::string(kOfficialBundleVersion);
    s.kind = OfficialConnectorKind::McpOAuth;
    s.title_zh = "腾讯文档";
    s.title_en = "Tencent Docs";
    s.desc_zh = "在对话中使用你有权限的腾讯文档内容。";
    s.desc_en = "Use the Tencent Docs content you can access in conversations.";
    s.default_mcp_url = "https://docs.qq.com/openapi/mcp";
    s.default_tool_loading = "on-demand";
    s.oauth_credential_key = "mcp-client/tencent-docs";
    s.system_prompt_guidance =
        "Tools named `mcp__tencent-docs__*` come from the Tencent Docs plugin. In user-facing replies, call it the Tencent Docs plugin (腾讯文档插件 in Chinese), not MCP."
        " If no `mcp__tencent-docs__*` tool appears in your tool list, Tencent Docs is not connected yet; ask the user to connect it on the Tencent Docs plugin page in Plugins.";
    s.account_copy = makeTencentDocsAccountCopy();
    list.push_back(std::move(s));
  }

  // 7. Linear
  {
    OfficialConnectorSpec s;
    s.id = "linear";
    s.package_name = "@deepseek-ai/dsh-linear";
    s.version = std::string(kOfficialBundleVersion);
    s.kind = OfficialConnectorKind::McpOAuth;
    s.title_zh = "Linear";
    s.title_en = "Linear";
    s.desc_zh = "在对话中使用 Linear 的议题、项目与评论。";
    s.desc_en = "Use Linear issues, projects, and comments in conversations.";
    s.default_mcp_url = "https://mcp.linear.app/mcp";
    s.default_tool_loading = "on-demand";
    s.oauth_credential_key = "mcp-client/linear";
    s.system_prompt_guidance =
        "Tools named `mcp__linear__*` come from the Linear plugin. In user-facing replies, call it the Linear plugin (Linear 插件 in Chinese), not MCP."
        " If no `mcp__linear__*` tool appears in your tool list, Linear is not connected yet; ask the user to connect it on the Linear plugin page in Plugins.";
    s.account_copy = makeLinearAccountCopy();
    list.push_back(std::move(s));
  }

  return list;
}

// 进程内最快镜像探测缓存（5 分钟有效期）
struct MirrorProbeCache {
  std::mutex mu;
  std::mutex probe_mu;
  bool valid = false;
  bool prefer_china = false;
  std::chrono::steady_clock::time_point expires_at{};
};

MirrorProbeCache& mirrorProbeCache() {
  static MirrorProbeCache cache;
  return cache;
}

}  // namespace

std::string_view currentOfficialHostPlatformArch() noexcept {
#if defined(_WIN32)
  #if defined(_M_ARM64) || defined(__aarch64__)
    return "win32-arm64";
  #elif defined(_M_X64) || defined(__x86_64__)
    return "win32-x64";
  #else
    return "win32-unsupported";
  #endif
#elif defined(__APPLE__)
  #if defined(__aarch64__) || defined(__arm64__)
    return "darwin-arm64";
  #elif defined(__x86_64__)
    return "darwin-x64";
  #else
    return "darwin-unsupported";
  #endif
#elif defined(__linux__)
  #if defined(__aarch64__)
    return "linux-arm64";
  #elif defined(__x86_64__)
    return "linux-x64";
  #elif defined(__riscv) && (__riscv_xlen == 64)
    return "linux-riscv64";
  #else
    return "linux-unsupported";
  #endif
#else
  return "unknown";
#endif
}

bool OfficialConnectorSpec::supported_on_current_platform() const noexcept {
  if (kind == OfficialConnectorKind::McpOAuth || supported_platforms.empty()) {
    return true;
  }
  const std::string_view host = currentOfficialHostPlatformArch();
  return std::any_of(supported_platforms.begin(), supported_platforms.end(),
                     [host](const std::string& p) { return p == host; });
}

const std::vector<OfficialConnectorSpec>& officialConnectorsCatalog() {
  static const std::vector<OfficialConnectorSpec> kCatalog = buildOfficialConnectorsCatalog();
  return kCatalog;
}

const OfficialConnectorSpec* findOfficialConnectorById(std::string_view id) {
  for (const auto& spec : officialConnectorsCatalog()) {
    if (spec.id == id) return &spec;
  }
  return nullptr;
}

const OfficialConnectorSpec* findOfficialConnectorByPackage(std::string_view pkg) {
  for (const auto& spec : officialConnectorsCatalog()) {
    if (spec.package_name == pkg) return &spec;
  }
  return nullptr;
}

std::vector<std::string> officialConnectorReservedMcpNames() {
  std::vector<std::string> names;
  for (const auto& spec : officialConnectorsCatalog()) {
    if (spec.kind == OfficialConnectorKind::McpOAuth) {
      names.push_back(spec.id);
    }
  }
  return names;
}

const OfficialCliBinaryAsset* findOfficialCliBinaryAsset(
    std::string_view connector_id,
    std::string_view platform_arch) noexcept {
  if (connector_id == "feishu") return lookupAsset(kFeishuAssets, platform_arch);
  if (connector_id == "wecom") return lookupAsset(kWecomAssets, platform_arch);
  if (connector_id == "dingtalk") return lookupAsset(kDingtalkAssets, platform_arch);
  if (connector_id == "tencent-meeting") return lookupAsset(kTencentMeetingAssets, platform_arch);
  return nullptr;
}

const OfficialDingtalkSkillsAsset& officialDingtalkSkillsAsset() noexcept {
  return kDingtalkSkillsAsset;
}

UpstreamSkillSet officialWecomUpstreamSkillSet() {
  UpstreamSkillSet set;
  set.repository = "WecomTeam/wecom-cli";
  set.commit = "078e7e10c2c815734892d60b915f155d39e6687b";
  set.directory = "skills";
  set.exclude = {};
  set.license = "LICENSE";
  set.bytes = 2'021'517ULL;
  set.sha256 = "213495df5c3a7285cd8f6e956bea9f9be8b325315acb189774438c371e017e67";
  return set;
}

UpstreamSkillSet officialTencentMeetingUpstreamSkillSet() {
  UpstreamSkillSet set;
  set.repository = "TencentCloud/tencentmeeting-cli";
  set.commit = "fae35f62615d2b9edf2fa3683957bbaab872e00b";
  set.directory = "skills/tmeet-skill";
  set.exclude = {"skills/tmeet-skill/scripts/agent_init.py"};
  set.license = "LICENSE";
  set.bytes = 190'307ULL;
  set.sha256 = "67226c613c4e0ac4013b2dec9b5c1d11d445d0e067f8cee787de7bff95745caf";
  return set;
}

bool probePreferChinaMirror(net::IHttpTransport& http, std::stop_token stop) {
  auto& cache = mirrorProbeCache();
  {
    std::scoped_lock lk(cache.mu);
    if (cache.valid && std::chrono::steady_clock::now() < cache.expires_at) {
      return cache.prefer_china;
    }
  }
  if (stop.stop_requested()) return false;

  // 串行化并发冷探测，避免多个连接器并发安装时重复发起 ping 竞速
  std::scoped_lock probe_lk(cache.probe_mu);
  {
    std::scoped_lock lk(cache.mu);
    if (cache.valid && std::chrono::steady_clock::now() < cache.expires_at) {
      return cache.prefer_china;
    }
  }
  if (stop.stop_requested()) return false;

  struct RaceState {
    std::mutex mu;
    std::stop_source race_stop;
    bool decided = false;
    bool prefer_china = false;

    void declareWinner(bool is_china) {
      bool won = false;
      {
        std::scoped_lock lk(mu);
        if (!decided) {
          decided = true;
          prefer_china = is_china;
          won = true;
        }
      }
      if (won) {
        race_stop.request_stop();
      }
    }
  };

  RaceState state;
  std::stop_callback caller_bridge(stop, [&state]() { state.race_stop.request_stop(); });

  auto runPing = [&http, &state](std::string url, bool is_china) {
    net::HttpRequest req;
    req.method = "GET";
    req.url = std::move(url);
    req.headers = {{"User-Agent", net::defaultUserAgent()}};
    req.connect_timeout_ms = kMirrorProbeTimeoutMs;
    req.idle_timeout_ms = kMirrorProbeTimeoutMs;
    req.total_timeout_ms = kMirrorProbeTimeoutMs;
    req.allow_redirects = false;
    req.forbid_https_downgrade = true;
    req.on_headers = [&state, is_china](const net::HttpResponseMeta& meta) {
      if (meta.status_code >= 200 && meta.status_code < 300) {
        state.declareWinner(is_china);
      }
    };

    auto res = http.sendStream(
        req,
        [&state](std::string_view) -> bool { return !state.race_stop.stop_requested(); },
        state.race_stop.get_token());
    if (res && res->status_code >= 200 && res->status_code < 300) {
      state.declareWinner(is_china);
    }
  };

  // 并发探测海外官方源与国内 npmmirror，胜出即取消败方并 join 保证零悬空引用
  std::thread t_global(runPing, "https://registry.npmjs.org/-/ping", false);
  std::thread t_china(runPing, "https://registry.npmmirror.com/-/ping", true);
  t_global.join();
  t_china.join();

  bool decided = false;
  bool prefer_china = false;
  {
    std::scoped_lock lk(state.mu);
    decided = state.decided;
    prefer_china = state.prefer_china;
  }

  if (decided) {
    std::scoped_lock lk(cache.mu);
    cache.valid = true;
    cache.prefer_china = prefer_china;
    cache.expires_at = std::chrono::steady_clock::now() + kMirrorProbeCacheTtl;
  }
  return prefer_china;
}

}  // namespace dsh::plugin
