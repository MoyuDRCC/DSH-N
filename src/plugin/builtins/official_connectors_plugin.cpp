#include "plugin/builtins/builtin_registrars.h"
#include "plugin/builtins/cli_connector_installers.h"
#include "plugin/builtins/official_connectors_catalog.h"
#include "plugin/services/cli_account_service.h"
#include "plugin/services/mcp_manager_service.h"
#include "plugin/services/upstream_skills_service.h"

#include "agent/agent_hooks.h"
#include "agent/dynamic_skill_registry.h"
#include "agent/system_prompt.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/cordis_mcp_patch.h"
#include "compat/paths.h"

#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dsh::plugin {

// 由 EmbedBinary.cmake 嵌入 dsh_plugin 的 4 篇 CLI 官方连接器入口 SKILL.md 文本
extern const uint8_t kConnSkillFeishuMd[];
extern const size_t kConnSkillFeishuMdSize;
extern const uint8_t kConnSkillWecomMd[];
extern const size_t kConnSkillWecomMdSize;
extern const uint8_t kConnSkillDingtalkMd[];
extern const size_t kConnSkillDingtalkMdSize;
extern const uint8_t kConnSkillTencentMeetingMd[];
extern const size_t kConnSkillTencentMeetingMdSize;

namespace {

constexpr std::string_view kFeishuOpaqueResourcesDesc =
    "Embedded lark-cli guides; open them with the skills read command given in the loaded skill.";

std::string embeddedMarkdown(const uint8_t* bytes, size_t size) {
  if (bytes == nullptr || size == 0) return {};
  return std::string(reinterpret_cast<const char*>(bytes), size);
}

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

std::string unquoteYamlScalar(std::string_view raw) {
  std::string s = trimAscii(raw);
  if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
    std::string out;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
      if (s[i] == '\'' && i + 2 < s.size() && s[i + 1] == '\'') {
        out.push_back('\'');
        ++i;
      } else {
        out.push_back(s[i]);
      }
    }
    return out;
  }
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
    std::string out;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
      if (s[i] == '\\' && i + 2 < s.size()) {
        ++i;
        switch (s[i]) {
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          default: out.push_back(s[i]); break;
        }
      } else {
        out.push_back(s[i]);
      }
    }
    return out;
  }
  return s;
}

struct ParsedFrontmatterSkill {
  std::string name;
  std::string description;
  std::string body;
};

// 解析内嵌入口 SKILL.md 顶部的 YAML frontmatter，提取 name / description 与剥离头部的正文
Result<ParsedFrontmatterSkill> parseFrontmatterSkill(std::string_view raw, std::string_view connector_id) {
  if (raw.starts_with("\xEF\xBB\xBF")) raw.remove_prefix(3);
  size_t fm_start = 0;
  if (raw.starts_with("---\r\n")) fm_start = 5;
  else if (raw.starts_with("---\n")) fm_start = 4;
  else {
    return Error::make(ErrorDomain::Format, "CONNECTOR_SKILL_FRONTMATTER_MISSING",
                       std::string(connector_id) + ": embedded SKILL.md lacks YAML frontmatter");
  }

  size_t pos = fm_start;
  size_t fm_end = std::string_view::npos;
  size_t body_start = std::string_view::npos;
  while (pos <= raw.size()) {
    const size_t nl = raw.find('\n', pos);
    std::string_view line =
        (nl == std::string_view::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line == "---") {
      fm_end = pos;
      body_start = (nl == std::string_view::npos) ? raw.size() : (nl + 1);
      break;
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }
  if (fm_end == std::string_view::npos) {
    return Error::make(ErrorDomain::Format, "CONNECTOR_SKILL_FRONTMATTER_UNCLOSED",
                       std::string(connector_id) + ": unclosed YAML frontmatter");
  }

  ParsedFrontmatterSkill out;
  const std::string_view fm = raw.substr(fm_start, fm_end - fm_start);
  size_t cur = 0;
  while (cur < fm.size()) {
    const size_t nl = fm.find('\n', cur);
    std::string_view line =
        (nl == std::string_view::npos) ? fm.substr(cur) : fm.substr(cur, nl - cur);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    cur = (nl == std::string_view::npos) ? fm.size() : (nl + 1);
    if (line.empty() || line.front() == '#' || line.front() == ' ' || line.front() == '\t') continue;

    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    const std::string key = trimAscii(line.substr(0, colon));
    const std::string val = unquoteYamlScalar(line.substr(colon + 1));
    if (key == "name") out.name = val;
    else if (key == "description") out.description = val;
  }
  if (out.name.empty() || out.description.empty()) {
    return Error::make(ErrorDomain::Format, "CONNECTOR_SKILL_FRONTMATTER_INVALID",
                       std::string(connector_id) + ": SKILL.md requires name and description");
  }
  out.body = trimAscii(raw.substr(body_start));
  return out;
}

// 从双层 cordis.patch.yml 实时读取指定连接器的高级配置覆写（并叠合内存回退配置）
nlohmann::json readConnectorOverrideConfig(const std::shared_ptr<compat::ConfigStore>& cfg_store,
                                           const std::filesystem::path& dsh_home,
                                           std::string_view connector_id,
                                           const nlohmann::json& fallback_cfg = nlohmann::json::object()) {
  nlohmann::json merged = fallback_cfg.is_object() ? fallback_cfg : nlohmann::json::object();
  const std::filesystem::path home_patch =
      cfg_store ? cfg_store->homeCordisPatchPath() : (dsh_home / "cordis.patch.yml");
  const std::filesystem::path desk_patch =
      cfg_store ? cfg_store->cordisPatchPath() : (dsh_home / "profiles" / "desktop" / "cordis.patch.yml");

  compat::NativeUiConfig disk_cfg;
  compat::parseOfficialConnectorConfigsFromPatch(home_patch, disk_cfg);
  compat::parseOfficialConnectorConfigsFromPatch(desk_patch, disk_cfg);
  if (auto it = disk_cfg.plugins.find(std::string(connector_id));
      it != disk_cfg.plugins.end() && it->second.config.is_object()) {
    for (auto cit = it->second.config.begin(); cit != it->second.config.end(); ++cit) {
      merged[cit.key()] = cit.value();
    }
  }
  return merged;
}

CliConnectorOptions parseCliOptions(const nlohmann::json& cfg) {
  CliConnectorOptions opts;
  if (!cfg.is_object()) return opts;
  if (auto it = cfg.find("binDir"); it != cfg.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
    opts.bin_dir = std::filesystem::path(utf::utf8ToWide(it->get<std::string>()));
  }
  if (auto it = cfg.find("skillsDir"); it != cfg.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) {
    opts.skills_dir = std::filesystem::path(utf::utf8ToWide(it->get<std::string>()));
  }
  if (auto it = cfg.find("releaseUrls"); it != cfg.end() && it->is_array()) {
    for (const auto& item : *it) {
      if (item.is_string() && !item.get_ref<const std::string&>().empty()) {
        opts.release_urls.push_back(item.get<std::string>());
      }
    }
  }
  if (auto it = cfg.find("releaseTimeoutMs"); it != cfg.end() && it->is_number_integer()) {
    const int64_t ms = it->get<int64_t>();
    if (ms > 0) opts.release_timeout_ms = ms;
  }
  return opts;
}

McpAccountCopy toMcpAccountCopy(const OfficialConnectorSpec& spec) {
  McpAccountCopy out;
  out.package_name = spec.package_name;
  out.plugin_id = spec.id;
  if (spec.account_copy.has_value()) {
    const auto& src = *spec.account_copy;
    out.title = src.title;
    out.connect = src.connect;
    out.activation_title = src.activation_title;
    out.activation_body = src.activation_body;
    out.detail_disconnected = src.detail_disconnected;
    out.detail_waiting_browser = src.detail_waiting_browser;
    out.detail_authorizing = src.detail_authorizing;
    out.detail_connecting = src.detail_connecting;
    out.detail_connected = src.detail_connected;
    out.detail_rejected = src.detail_rejected;
    out.detail_scope = src.detail_scope;
    out.sign_out_title = src.sign_out_title;
    out.sign_out_body = src.sign_out_body;
    out.notice_connected = src.notice_connected;
    out.notice_signed_out = src.notice_signed_out;
  }
  return out;
}

// 飞书（Opaque）与钉钉（Directory）共用的动态技能提供方：
// 仅在本地宿主且资产就绪时暴露入口技能，并在资产首次落盘后自动触发一次 DynamicSkillRegistry::invalidate()
class LocalCliEntrySkillProvider final : public agent::ISkillProvider {
public:
  LocalCliEntrySkillProvider(std::string provider_id,
                             ParsedFrontmatterSkill parsed,
                             agent::SkillResourceBaseKind base_kind,
                             std::string opaque_desc,
                             std::filesystem::path resource_dir,
                             std::function<bool()> is_ready,
                             std::function<std::string(std::string_view, const std::filesystem::path&)> body_adapter,
                             std::weak_ptr<agent::DynamicSkillRegistry> registry)
      : provider_id_(std::move(provider_id)),
        parsed_(std::move(parsed)),
        base_kind_(base_kind),
        opaque_desc_(std::move(opaque_desc)),
        resource_dir_(std::move(resource_dir)),
        is_ready_(std::move(is_ready)),
        body_adapter_(std::move(body_adapter)),
        registry_(std::move(registry)) {}

  std::string providerId() const override { return provider_id_; }

  std::vector<agent::DynamicSkillEntry> listSkills(const agent::SkillQueryContext& ctx) const override {
    if (ctx.is_remote_host) return {};
    if (!is_ready_ || !is_ready_()) {
      unlisted_.store(true, std::memory_order_release);
      return {};
    }

    agent::DynamicSkillEntry item;
    item.name = parsed_.name;
    item.description = parsed_.description;
    item.model_invocable = true;
    item.user_invocable = true;
    item.resource_base_kind = base_kind_;
    item.resource_dir = resource_dir_;
    item.opaque_resource_desc = opaque_desc_;
    item.provider_id = provider_id_;
    const std::string body =
        body_adapter_ ? body_adapter_(parsed_.body, resource_dir_) : parsed_.body;
    item.load_markdown = [body]() -> std::optional<std::string> { return body; };
    return {std::move(item)};
  }

  void relistIfNowReady() {
    if (!unlisted_.load(std::memory_order_acquire)) return;
    if (!is_ready_ || !is_ready_()) return;
    if (unlisted_.exchange(false, std::memory_order_acq_rel)) {
      if (auto reg = registry_.lock()) reg->invalidate();
    }
  }

private:
  std::string provider_id_;
  ParsedFrontmatterSkill parsed_;
  agent::SkillResourceBaseKind base_kind_ = agent::SkillResourceBaseKind::Directory;
  std::string opaque_desc_;
  std::filesystem::path resource_dir_;
  std::function<bool()> is_ready_;
  std::function<std::string(std::string_view, const std::filesystem::path&)> body_adapter_;
  std::weak_ptr<agent::DynamicSkillRegistry> registry_;
  mutable std::atomic<bool> unlisted_{false};
};

// 官方托管 MCP OAuth 连接器插件（notion / tencent-docs / linear）
class OfficialMcpConnectorPlugin final : public IPlugin {
public:
  explicit OfficialMcpConnectorPlugin(OfficialConnectorSpec spec) : spec_(std::move(spec)) {}

  Result<void> activate(PluginContext& ctx) override {
    auto mcp_mgr = ctx.service<McpManagerService>();
    if (!mcp_mgr) {
      return Error::make(ErrorDomain::Internal, "MCP_MANAGER_MISSING",
                         spec_.id + ": McpManagerService is unavailable");
    }

    const nlohmann::json overrides =
        readConnectorOverrideConfig(ctx.configStore(), ctx.dshHome(), spec_.id, ctx.config());
    std::string url = spec_.default_mcp_url;
    if (auto it = overrides.find("url"); it != overrides.end() && it->is_string() &&
        !it->get_ref<const std::string&>().empty()) {
      url = it->get<std::string>();
    }
    std::string tool_loading = spec_.default_tool_loading;
    if (auto it = overrides.find("toolLoading"); it != overrides.end() && it->is_string()) {
      const auto& mode = it->get_ref<const std::string&>();
      if (mode == "eager" || mode == "on-demand") tool_loading = mode;
    }

    compat::McpServerConfig srv_cfg;
    srv_cfg.name = spec_.id;
    srv_cfg.transport = "streamable-http";
    srv_cfg.url = std::move(url);
    srv_cfg.auth_mode = "oauth";
    srv_cfg.oauth_credential_key = spec_.oauth_credential_key;
    srv_cfg.tool_loading = std::move(tool_loading);
    srv_cfg.disabled = false;
    srv_cfg.uneditable = false;

    auto reg = mcp_mgr->registerManagedServer(spec_.id, std::move(srv_cfg), toMcpAccountCopy(spec_));
    if (!reg) return reg.error();

    std::weak_ptr<McpManagerService> weak_mcp = mcp_mgr;
    const std::string owner_id = spec_.id;
    const std::string server_name = spec_.id;
    ctx.defer([weak_mcp, owner_id, server_name]() {
      if (auto m = weak_mcp.lock()) m->unregisterManagedServer(owner_id, server_name);
    });

    // 对齐原版 dsh-notion / dsh-tencent-docs / dsh-linear：插件活跃期始终在 MCP_SERVERS 槽位注入称呼与连接指引
    if (!spec_.system_prompt_guidance.empty()) {
      ctx.intercept<agent::SessionBootstrapContext>(
          [section_name = spec_.id, guidance = spec_.system_prompt_guidance](
              agent::SessionBootstrapContext& boot, const std::function<void()>& next) {
            boot.extra_items.push_back({
                "connector-guidance",
                section_name,
                guidance,
                {},
                agent::SessionBootstrapItem::Target::SystemPrompt,
                agent::SectionOrders::kMcpServers,
                false,
            });
            next();
          });
    }

    return Result<void>::success();
  }

private:
  OfficialConnectorSpec spec_;
};

// 官方本机 CLI 连接器插件（feishu / wecom / dingtalk / tencent-meeting）
class OfficialCliConnectorPlugin final : public IPlugin {
public:
  explicit OfficialCliConnectorPlugin(OfficialConnectorSpec spec) : spec_(std::move(spec)) {}

  Result<void> activate(PluginContext& ctx) override {
    if (!spec_.supported_on_current_platform()) {
      return Error::make(ErrorDomain::Internal, "UNSUPPORTED_PLATFORM",
                         spec_.id + ": unsupported platform " + std::string(currentOfficialHostPlatformArch()));
    }
    auto cli_svc = ctx.service<CliAccountService>();
    if (!cli_svc) {
      return Error::make(ErrorDomain::Internal, "CLI_ACCOUNT_SERVICE_MISSING",
                         spec_.id + ": CliAccountService is unavailable");
    }

    const std::filesystem::path dsh_home = ctx.dshHome();
    const nlohmann::json overrides =
        readConnectorOverrideConfig(ctx.configStore(), dsh_home, spec_.id, ctx.config());
    const CliConnectorOptions opts = parseCliOptions(overrides);

    if (opts.bin_dir.has_value() && !isOfficialCliBinaryInstalled(spec_.id, dsh_home, opts)) {
      return Error::make(ErrorDomain::Io, "CLI_BINDIR_MISSING_EXECUTABLE",
                         spec_.id + ": configured binDir has no executable " + spec_.cli_program);
    }

    auto executable_fn = [id = spec_.id, dsh_home, opts]() {
      return resolveOfficialCliExecutablePath(id, dsh_home, opts);
    };
    auto http = ctx.httpPtr();

    // 1. 按连接器路线装配动态技能（先注册技能后注册账号，确保 LIFO 停用时先停账号再撤技能）
    std::optional<CliAccountPreparation> prep;
    std::function<void()> on_before_perform;
    bool auto_refresh_on_activate = false;

    if (spec_.id == "feishu") {
      auto parsed = parseFrontmatterSkill(
          embeddedMarkdown(kConnSkillFeishuMd, kConnSkillFeishuMdSize), spec_.id);
      if (!parsed) return parsed.error();

      std::shared_ptr<LocalCliEntrySkillProvider> skill_provider;
      if (auto dyn = ctx.dynamicSkills()) {
        skill_provider = std::make_shared<LocalCliEntrySkillProvider>(
            "feishu", std::move(parsed.value()), agent::SkillResourceBaseKind::Opaque,
            std::string(kFeishuOpaqueResourcesDesc), std::filesystem::path{},
            [dsh_home, opts]() { return isOfficialCliBinaryInstalled("feishu", dsh_home, opts); },
            nullptr, dyn);
        auto reg_holder = std::make_shared<agent::DynamicSkillRegistry::Registration>(
            dyn->registerProviderScoped(skill_provider));
        ctx.defer([reg_holder]() { reg_holder->reset(); });
      }

      CliAccountPreparation p;
      p.phase = "downloading";
      p.unprepared_account = nlohmann::json{{"state", "not-installed"}};
      p.ready = [dsh_home, opts]() { return isOfficialCliBinaryInstalled("feishu", dsh_home, opts); };
      p.run = [dsh_home, http, opts, skill_provider](std::stop_token stop) -> Result<void> {
        struct RelistGuard {
          std::shared_ptr<LocalCliEntrySkillProvider> sp;
          ~RelistGuard() { if (sp) sp->relistIfNowReady(); }
        } guard{skill_provider};
        if (!http) return Error::make(ErrorDomain::Internal, "NO_HTTP_TRANSPORT", "HTTP transport unavailable");
        return installFeishuCli(dsh_home, *http, opts, {}, stop);
      };
      prep = std::move(p);
      on_before_perform = [skill_provider]() {
        if (skill_provider) skill_provider->relistIfNowReady();
      };
      auto_refresh_on_activate = true;
    } else if (spec_.id == "dingtalk") {
      if (opts.skills_dir.has_value() && !isDingtalkSkillsInstalled(dsh_home, opts)) {
        return Error::make(ErrorDomain::Io, "DINGTALK_SKILLS_DIR_MISSING",
                           "dingtalk: configured skillsDir is not an existing directory");
      }
      auto parsed = parseFrontmatterSkill(
          embeddedMarkdown(kConnSkillDingtalkMd, kConnSkillDingtalkMdSize), spec_.id);
      if (!parsed) return parsed.error();

      const std::filesystem::path skills_root = resolveDingtalkSkillsDir(dsh_home, opts);
      std::shared_ptr<LocalCliEntrySkillProvider> skill_provider;
      if (auto dyn = ctx.dynamicSkills()) {
        skill_provider = std::make_shared<LocalCliEntrySkillProvider>(
            "dingtalk", std::move(parsed.value()), agent::SkillResourceBaseKind::Directory,
            std::string{}, skills_root,
            [dsh_home, opts]() { return isDingtalkSkillsInstalled(dsh_home, opts); },
            [](std::string_view raw, const std::filesystem::path& root) {
              return adaptDingtalkEntrySkillMarkdown(raw, root);
            },
            dyn);
        auto reg_holder = std::make_shared<agent::DynamicSkillRegistry::Registration>(
            dyn->registerProviderScoped(skill_provider));
        ctx.defer([reg_holder]() { reg_holder->reset(); });
      }

      CliAccountPreparation p;
      p.phase = "downloading";
      p.unprepared_account = nlohmann::json{{"state", "not-installed"}};
      p.ready = [dsh_home, opts]() {
        return isOfficialCliBinaryInstalled("dingtalk", dsh_home, opts) &&
               isDingtalkSkillsInstalled(dsh_home, opts);
      };
      p.run = [dsh_home, http, opts, skill_provider](std::stop_token stop) -> Result<void> {
        struct RelistGuard {
          std::shared_ptr<LocalCliEntrySkillProvider> sp;
          ~RelistGuard() { if (sp) sp->relistIfNowReady(); }
        } guard{skill_provider};
        if (!http) return Error::make(ErrorDomain::Internal, "NO_HTTP_TRANSPORT", "HTTP transport unavailable");
        return installDingtalkRelease(dsh_home, *http, opts, {}, stop);
      };
      prep = std::move(p);
      on_before_perform = [skill_provider]() {
        if (skill_provider) skill_provider->relistIfNowReady();
      };
      auto_refresh_on_activate = true;
    } else if (spec_.id == "wecom" || spec_.id == "tencent-meeting") {
      auto upstream_svc = ctx.service<UpstreamSkillsService>();
      if (!upstream_svc) {
        return Error::make(ErrorDomain::Internal, "UPSTREAM_SKILLS_MISSING",
                           spec_.id + ": UpstreamSkillsService is unavailable");
      }
      const bool is_wecom = (spec_.id == "wecom");
      UpstreamSkillsRegistration up_reg =
          is_wecom ? makeWecomUpstreamSkillsRegistration(
                         embeddedMarkdown(kConnSkillWecomMd, kConnSkillWecomMdSize), opts)
                   : makeTencentMeetingUpstreamSkillsRegistration(
                         embeddedMarkdown(kConnSkillTencentMeetingMd, kConnSkillTencentMeetingMdSize), opts);

      auto up_res = upstream_svc->registerSkills(std::move(up_reg));
      if (!up_res) return up_res.error();
      auto guides = std::make_shared<UpstreamSkillsService::Handle>(std::move(up_res.value()));
      ctx.defer([guides]() { guides->unregister(); });

      CliAccountPreparation p;
      p.phase = "downloading";
      p.unprepared_account = nlohmann::json{{"state", "not-installed"}};
      p.ready = [id = spec_.id, dsh_home, opts, guides]() {
        return isOfficialCliBinaryInstalled(id, dsh_home, opts) && guides->installed();
      };
      p.run = [id = spec_.id, dsh_home, http, opts, guides](std::stop_token stop) -> Result<void> {
        if (!isOfficialCliBinaryInstalled(id, dsh_home, opts)) {
          if (!http) return Error::make(ErrorDomain::Internal, "NO_HTTP_TRANSPORT", "HTTP transport unavailable");
          if (auto r = installOfficialCliConnector(id, dsh_home, *http, opts, {}, stop); !r) return r;
        }
        return guides->install(stop);
      };
      prep = std::move(p);
      // 若通过原版 package.json 继承启用但 DSH-N 原生二进制尚未落盘，自动后台补齐
      auto_refresh_on_activate = !isOfficialCliBinaryInstalled(spec_.id, dsh_home, opts);
    }

    // 2. 注册 CLI 账号与 PLUGIN_CLIS(220) 上下文
    auto acc_reg = buildOfficialCliAccountRegistration(
        spec_.id, std::move(executable_fn), std::move(prep), std::move(on_before_perform));
    if (!acc_reg) return acc_reg.error();
    auto handle_res = cli_svc->registerAccount(std::move(acc_reg.value()));
    if (!handle_res) return handle_res.error();

    auto handle = std::make_shared<CliAccountService::Handle>(std::move(handle_res.value()));
    ctx.defer([handle]() { handle->unregister(); });
    if (auto_refresh_on_activate) {
      handle->refresh();
    }
    return Result<void>::success();
  }

private:
  OfficialConnectorSpec spec_;
};

// 企微 / 腾讯会议安装阶段顺带预热上游技能目录（失败仅记日志，不阻断已落盘的 CLI 安装）
void prewarmUpstreamSkillsDuringInstall(
    std::string_view connector_id,
    const std::filesystem::path& dsh_home,
    const CliConnectorOptions& opts,
    const std::shared_ptr<UpstreamSkillsService>& upstream_svc,
    const PluginManager::OfficialConnectorProgressCb& progress_cb,
    std::stop_token stop) {
  if (!upstream_svc || opts.skills_dir.has_value() || stop.stop_requested()) return;
  const bool is_wecom = (connector_id == "wecom");
  const UpstreamSkillSet set =
      is_wecom ? officialWecomUpstreamSkillSet() : officialTencentMeetingUpstreamSkillSet();
  if (set.sha256.size() < 16) return;

  const std::filesystem::path cached_dir =
      dsh_home / "cache" / utf::utf8ToWide(connector_id) / "desktop" /
      utf::utf8ToWide("skills-" + set.sha256.substr(0, 16));
  std::error_code ec;
  if (std::filesystem::is_directory(compat::toNativeLongPath(cached_dir), ec) && !ec) {
    return;
  }

  if (progress_cb) {
    progress_cb("download", is_wecom ? "Downloading WeCom skills" : "Downloading Tencent Meeting skills");
  }
  UpstreamSkillsRegistration reg =
      is_wecom ? makeWecomUpstreamSkillsRegistration(
                     embeddedMarkdown(kConnSkillWecomMd, kConnSkillWecomMdSize), opts)
               : makeTencentMeetingUpstreamSkillsRegistration(
                     embeddedMarkdown(kConnSkillTencentMeetingMd, kConnSkillTencentMeetingMdSize), opts);
  auto handle_res = upstream_svc->registerSkills(std::move(reg));
  if (!handle_res) {
    DSH_LOG_WARN("connectors", std::string(connector_id) + ": upstream skills prewarm skipped: " +
                                   handle_res.error().message);
    return;
  }
  auto handle = std::move(handle_res.value());
  if (auto r = handle.install(stop); !r && !stop.stop_requested()) {
    DSH_LOG_WARN("connectors", std::string(connector_id) + ": upstream skills prewarm deferred: " +
                                   r.error().message);
  }
  handle.unregister();
}

std::vector<PluginComponentInfo> buildDeclaredComponents(const OfficialConnectorSpec& spec) {
  if (spec.kind == OfficialConnectorKind::McpOAuth) {
    return {
        {"service", "mcp:" + spec.id, "Managed Streamable HTTP MCP server (" + spec.title_en + ")",
         true, false, "托管 Streamable HTTP MCP 服务（" + spec.title_zh + "）"},
    };
  }
  return {
      {"skill", spec.id, spec.desc_en, true, false, spec.desc_zh},
      {"service", spec.id + ":cli", "Managed " + spec.cli_program + " CLI & account integration",
       true, false, "托管 " + spec.cli_program + " CLI 与账号集成服务"},
  };
}

}  // namespace

void registerOfficialConnectorsPlugins(PluginManager& mgr) {
  // 1. 按 officialConnectorsCatalog() 固定顺序注册 7 个官方应用连接器内置插件（零 config_schema）
  for (const auto& spec : officialConnectorsCatalog()) {
    PluginManifest m;
    m.id = spec.id;
    m.package_name = spec.package_name;
    m.version = spec.version;
    m.source = PluginSource::Builtin;
    m.official_connector = true;
    m.experimental = false;
    m.on_demand_official = false;
    m.default_enabled = false;
    m.listed_by_default = false;
    m.depends_on = {"connector-runtime"};
    m.name_zh = spec.title_zh;
    m.name_en = spec.title_en;
    m.desc_zh = spec.desc_zh;
    m.desc_en = spec.desc_en;
    m.icon = spec.id;
    m.declared_components = buildDeclaredComponents(spec);

    mgr.registerBuiltin(std::move(m), [spec]() -> std::unique_ptr<IPlugin> {
      if (spec.kind == OfficialConnectorKind::McpOAuth) {
        return std::make_unique<OfficialMcpConnectorPlugin>(spec);
      }
      return std::make_unique<OfficialCliConnectorPlugin>(spec);
    });
  }

  // 2. 挂载统一原生安装/卸载委托（MCP 直装不删 Grant；CLI 流式校验下载，卸载不删厂商登录态）
  const std::filesystem::path dsh_home = mgr.hostServices().dsh_home;
  auto http = mgr.hostServices().http;
  auto cfg_store = mgr.hostServices().config_store;
  auto service_reg = mgr.hostServices().service_registry;

  mgr.setOfficialConnectorHandler(
      [dsh_home, http, cfg_store, service_reg](
          std::string_view plugin_id,
          const PluginManager::OfficialConnectorProgressCb& progress_cb,
          std::stop_token stop) -> Result<void> {
        const auto* spec = findOfficialConnectorById(plugin_id);
        if (spec == nullptr) {
          return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND",
                             "Unknown official connector: " + std::string(plugin_id));
        }
        if (!spec->supported_on_current_platform()) {
          return Error::make(ErrorDomain::Internal, "UNSUPPORTED_PLATFORM",
                             spec->id + ": unsupported platform " +
                                 std::string(currentOfficialHostPlatformArch()));
        }
        if (spec->kind == OfficialConnectorKind::McpOAuth) {
          if (progress_cb) progress_cb("done", spec->title_en + " ready");
          return Result<void>::success();
        }
        if (!http) {
          return Error::make(ErrorDomain::Internal, "NO_HTTP_TRANSPORT",
                             "HTTP transport is unavailable");
        }

        const CliConnectorOptions opts =
            parseCliOptions(readConnectorOverrideConfig(cfg_store, dsh_home, plugin_id));
        const bool has_upstream_skills = (plugin_id == "wecom" || plugin_id == "tencent-meeting");
        auto wrapped_progress = [&](std::string_view stage, std::string_view detail) {
          if (has_upstream_skills && stage == "done") return;
          if (progress_cb) progress_cb(stage, detail);
        };
        if (auto r = installOfficialCliConnector(plugin_id, dsh_home, *http, opts, wrapped_progress, stop);
            !r) {
          return r;
        }
        if (has_upstream_skills) {
          auto up_svc = service_reg ? service_reg->get<UpstreamSkillsService>() : nullptr;
          prewarmUpstreamSkillsDuringInstall(plugin_id, dsh_home, opts, up_svc, progress_cb, stop);
          if (stop.stop_requested()) {
            return Error::make(ErrorDomain::Cancelled, "INSTALL_CANCELLED",
                               "Official connector installation cancelled");
          }
          if (progress_cb) progress_cb("done", spec->title_en + " installed");
        }
        return Result<void>::success();
      },
      [dsh_home](std::string_view plugin_id) -> Result<void> {
        const auto* spec = findOfficialConnectorById(plugin_id);
        if (spec == nullptr) {
          return Error::make(ErrorDomain::Internal, "PLUGIN_NOT_FOUND",
                             "Unknown official connector: " + std::string(plugin_id));
        }
        if (spec->kind == OfficialConnectorKind::McpOAuth) {
          return Result<void>::success();
        }
        return uninstallOfficialCliConnector(plugin_id, dsh_home);
      });

  // 3. 启动期异步清理历史延迟删除标记与旧版本 CLI 缓存目录
  schedulePruneStaleConnectorCaches(dsh_home, mgr.connectorIoPool());
}

}  // namespace dsh::plugin
