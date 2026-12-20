#include "plugin/bundle_plugin.h"

#include "agent/preset_registry.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/zip_archive.h"
#include "plugin/agent_hook_bridge.h"
#include "plugin/native_plugin_host.h"
#include "plugin/plugin_compatibility.h"
#include "plugin/script_plugin_runtime.h"
#include "plugin/services/external_plugin_service.h"
#include "plugin/services/ui_contribution_store.h"
#include "proto/mcp_client.h"

#include <cctype>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace dsh::plugin {

namespace {

ConfigFieldKind parseFieldKind(std::string_view k) {
  if (k == "bool" || k == "boolean") return ConfigFieldKind::Bool;
  if (k == "int" || k == "integer" || k == "number") return ConfigFieldKind::Int;
  if (k == "select" || k == "enum") return ConfigFieldKind::Select;
  if (k == "secret" || k == "secret_ref") return ConfigFieldKind::SecretRef;
  if (k == "list" || k == "string_list") return ConfigFieldKind::StringList;
  return ConfigFieldKind::String;
}

std::string readTextFileUtf8(const std::filesystem::path& p) {
  std::ifstream in(compat::toNativeLongPath(p), std::ios::binary);
  if (!in.is_open()) return {};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

bool isValidPluginId(std::string_view pid) noexcept {
  if (pid.empty() || pid.size() > 128 || pid == "." || pid.find("..") != std::string_view::npos) {
    return false;
  }
  if (!std::isalnum(static_cast<unsigned char>(pid.front()))) return false;
  for (unsigned char c : pid) {
    if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) return false;
  }
  return true;
}

// 校验目录包内相对路径，禁止绝对路径、盘符冒号及越界跳出包目录
std::optional<std::filesystem::path> resolveSafeBundlePath(
    const std::filesystem::path& base_dir, std::string_view rel_utf8) {
  if (rel_utf8.empty() || rel_utf8.find(':') != std::string_view::npos ||
      rel_utf8.find('\\') != std::string_view::npos) {
    return std::nullopt;
  }
  const std::filesystem::path rel = std::filesystem::path(utf::utf8ToWide(rel_utf8)).lexically_normal();
  if (rel.empty() || rel.is_absolute() || rel.has_root_name() || rel.has_root_directory()) {
    return std::nullopt;
  }
  for (const auto& seg : rel) {
    if (seg == L"..") return std::nullopt;
  }
  std::error_code ec;
  const auto base_canon = std::filesystem::weakly_canonical(base_dir, ec);
  if (ec) return std::nullopt;
  const auto target_canon = std::filesystem::weakly_canonical(base_dir / rel, ec);
  if (ec) return std::nullopt;
  auto bit = base_canon.begin();
  auto tit = target_canon.begin();
  for (; bit != base_canon.end(); ++bit, ++tit) {
    if (tit == target_canon.end() || *bit != *tit) return std::nullopt;
  }
  return target_canon;
}

// 原生二进制相对路径必须严格位于 bin/ 目录内
bool isSafeBinaryRelPath(std::string_view rel) noexcept {
  if (!rel.starts_with("bin/") || rel.find("..") != std::string_view::npos ||
      rel.find(':') != std::string_view::npos || rel.find('\\') != std::string_view::npos) {
    return false;
  }
  return rel.size() > 4;
}

std::string strOr(const nlohmann::json& o, const char* k, std::string_view fallback = {}) {
  auto it = o.find(k);
  return (it != o.end() && it->is_string()) ? it->get<std::string>() : std::string(fallback);
}

// 统一解析 plugin.json 元数据与文件资源（供本地目录加载与 .dshn 免解压预检复用）
Result<PluginManifest> parseManifestJson(
    const nlohmann::json& j,
    std::string_view fallback_id,
    const std::function<std::string(std::string_view rel_path)>& read_asset) {
  if (!j.is_object()) {
    return Error::make(ErrorDomain::Format, "INVALID_PLUGIN_JSON", "plugin.json root must be an object");
  }

  PluginManifest m;
  m.id = strOr(j, "id", fallback_id);
  if (!isValidPluginId(m.id)) {
    return Error::make(ErrorDomain::Format, "INVALID_PLUGIN_ID", "plugin.json has missing or unsafe id");
  }
  m.name_zh = strOr(j, "name_zh", strOr(j, "name", m.id));
  m.name_en = strOr(j, "name_en", strOr(j, "name", m.name_zh));
  m.version = strOr(j, "version", "1.0.0");
  m.author = strOr(j, "author");
  m.desc_zh = strOr(j, "desc_zh", strOr(j, "description"));
  m.desc_en = strOr(j, "desc_en", strOr(j, "description", m.desc_zh));
  m.icon = strOr(j, "icon", "puzzle");
  m.source = PluginSource::Bundle;
  m.experimental = j.value("experimental", false);
  m.listed_by_default = j.value("listed_by_default", true);
  m.default_enabled = j.value("default_enabled", false);

  // 加载包内自定义 SVG 图标（显式 icon_file 或默认 icon.svg）
  const std::string icon_file = strOr(j, "icon_file", "icon.svg");
  if (read_asset && !icon_file.empty()) {
    if (std::string svg = read_asset(icon_file); !svg.empty()) {
      m.icon = std::move(svg);
    }
  }

  // 加载详情页 Markdown（支持内联字段、readme_zh/en 与默认 README.md）
  m.detail_zh = strOr(j, "detail_zh");
  m.detail_en = strOr(j, "detail_en");
  if (m.detail_zh.empty() && read_asset) {
    m.detail_zh = read_asset(strOr(j, "readme_zh", "README.md"));
  }
  if (m.detail_en.empty() && read_asset) {
    m.detail_en = read_asset(strOr(j, "readme_en", "README.en.md"));
  }

  if (j.contains("depends_on") && j["depends_on"].is_array()) {
    for (const auto& dep : j["depends_on"]) {
      if (dep.is_string()) m.depends_on.push_back(dep.get<std::string>());
    }
  }

  if (j.contains("config_schema") && j["config_schema"].is_array()) {
    for (const auto& cf : j["config_schema"]) {
      if (!cf.is_object()) continue;
      ConfigFieldSpec f;
      f.key = cf.value("key", std::string{});
      if (f.key.empty()) continue;
      f.title_zh = cf.value("title_zh", cf.value("title", f.key));
      f.title_en = cf.value("title_en", cf.value("title", f.title_zh));
      f.desc_zh = cf.value("desc_zh", cf.value("description", std::string{}));
      f.desc_en = cf.value("desc_en", cf.value("description", f.desc_zh));
      f.kind = parseFieldKind(cf.value("kind", std::string{"string"}));
      if (cf.contains("default_value")) f.default_value = cf["default_value"];
      else if (cf.contains("default")) f.default_value = cf["default"];
      f.min_int = cf.value("min_int", int64_t{0});
      f.max_int = cf.value("max_int", int64_t{0});
      if (cf.contains("options") && cf["options"].is_array()) {
        for (const auto& op : cf["options"]) {
          if (op.is_object()) {
            f.options.emplace_back(op.value("value", std::string{}), op.value("label", std::string{}));
          } else if (op.is_string()) {
            f.options.emplace_back(op.get<std::string>(), op.get<std::string>());
          }
        }
      }
      m.config_schema.push_back(std::move(f));
    }
  }

  // 解析统一 runtime 节点（支持 native 原生多平台二进制与 command 外部命令）
  if (j.contains("runtime") && j["runtime"].is_object()) {
    const auto& rt = j["runtime"];
    m.runtime.type = strOr(rt, "type", "native");
    m.runtime.activation = strOr(rt, "activation", "eager");
    if (m.runtime.activation != "on_demand") m.runtime.activation = "eager";
    m.runtime.entry = strOr(rt, "entry");
    m.runtime.command = strOr(rt, "command");
    if (rt.contains("binaries") && rt["binaries"].is_object()) {
      for (auto it = rt["binaries"].begin(); it != rt["binaries"].end(); ++it) {
        if (it.value().is_string()) {
          const std::string rel = it.value().get<std::string>();
          if (!isSafeBinaryRelPath(rel)) {
            return Error::make(ErrorDomain::Sandbox, "UNSAFE_BINARY_PATH",
                               "runtime.binaries path must be inside bin/: " + rel);
          }
          m.runtime.binaries[it.key()] = rel;
        }
      }
    }
    if (rt.contains("args") && rt["args"].is_array()) {
      for (const auto& a : rt["args"]) {
        if (a.is_string()) m.runtime.args.push_back(a.get<std::string>());
      }
    }
    if (rt.contains("env") && rt["env"].is_object()) {
      for (auto it = rt["env"].begin(); it != rt["env"].end(); ++it) {
        if (it.value().is_string()) m.runtime.env.emplace_back(it.key(), it.value().get<std::string>());
      }
    }
    if (rt.contains("capabilities") && rt["capabilities"].is_array()) {
      for (const auto& c : rt["capabilities"]) {
        if (c.is_string()) m.runtime.capabilities.push_back(c.get<std::string>());
      }
    }
    if (rt.contains("subscribe_events") && rt["subscribe_events"].is_array()) {
      for (const auto& ev : rt["subscribe_events"]) {
        if (ev.is_string()) m.runtime.subscribe_events.push_back(ev.get<std::string>());
      }
    }
    if (rt.contains("hooks") && rt["hooks"].is_array()) {
      for (const auto& hk : rt["hooks"]) {
        if (hk.is_string()) m.runtime.hooks.push_back(hk.get<std::string>());
      }
    }
  } else if (j.contains("mcp_server") && j["mcp_server"].is_object()) {
    const auto& ms = j["mcp_server"];
    m.runtime.type = "command";
    m.runtime.command = strOr(ms, "command");
    if (ms.contains("args") && ms["args"].is_array()) {
      for (const auto& a : ms["args"]) {
        if (a.is_string()) m.runtime.args.push_back(a.get<std::string>());
      }
    }
    if (ms.contains("env") && ms["env"].is_object()) {
      for (auto it = ms["env"].begin(); it != ms["env"].end(); ++it) {
        if (it.value().is_string()) m.runtime.env.emplace_back(it.key(), it.value().get<std::string>());
      }
    }
  }

  // 解析外部 UI 槽位声明（左侧栏独立页与右侧 Dock 标签页）
  if (j.contains("ui") && j["ui"].is_object()) {
    const auto& ui = j["ui"];
    m.ui_web_root = strOr(ui, "web_root", "web");
    if (ui.contains("nav_pages") && ui["nav_pages"].is_array()) {
      for (const auto& np : ui["nav_pages"]) {
        if (!np.is_object()) continue;
        PluginNavPageDecl d;
        d.page_id = strOr(np, "page_id");
        if (d.page_id.empty()) continue;
        d.title_zh = strOr(np, "title_zh", strOr(np, "title", d.page_id));
        d.title_en = strOr(np, "title_en", strOr(np, "title", d.title_zh));
        d.entry = strOr(np, "entry", "index.html");
        d.default_pinned = np.value("default_pinned", true);
        const std::string np_icon = strOr(np, "icon_file");
        if (!np_icon.empty() && read_asset) {
          d.icon_svg = read_asset(np_icon);
        } else if (m.icon.starts_with("<svg") || m.icon.starts_with("<?xml")) {
          d.icon_svg = m.icon;
        }
        m.nav_pages.push_back(std::move(d));
      }
    }
    if (ui.contains("dock_tabs") && ui["dock_tabs"].is_array()) {
      for (const auto& dt : ui["dock_tabs"]) {
        if (!dt.is_object()) continue;
        PluginDockTabDecl d;
        d.kind = strOr(dt, "kind");
        if (d.kind.empty()) continue;
        d.title_zh = strOr(dt, "title_zh", strOr(dt, "title", d.kind));
        d.title_en = strOr(dt, "title_en", strOr(dt, "title", d.title_zh));
        d.entry = strOr(dt, "entry", "index.html");
        m.dock_tabs.push_back(std::move(d));
      }
    }
    if (ui.contains("overlays") && ui["overlays"].is_array()) {
      for (const auto& ov : ui["overlays"]) {
        if (!ov.is_object()) continue;
        PluginOverlayDecl d;
        d.overlay_id = strOr(ov, "overlay_id", strOr(ov, "id"));
        if (d.overlay_id.empty()) continue;
        d.title_zh = strOr(ov, "title_zh", strOr(ov, "title", d.overlay_id));
        d.title_en = strOr(ov, "title_en", strOr(ov, "title", d.title_zh));
        d.entry = strOr(ov, "entry", "index.html");
        d.width = std::clamp(ov.value("width", 760), 320, 1440);
        d.height = std::clamp(ov.value("height", 560), 240, 1080);
        m.overlays.push_back(std::move(d));
      }
    }
    if (ui.contains("menus") && ui["menus"].is_array()) {
      for (const auto& mi : ui["menus"]) {
        if (!mi.is_object()) continue;
        PluginMenuDecl d;
        d.menu_id = strOr(mi, "menu_id", strOr(mi, "id"));
        d.slot = strOr(mi, "slot");
        if (d.menu_id.empty() || d.slot.empty()) continue;
        d.label_zh = strOr(mi, "label_zh", strOr(mi, "label", d.menu_id));
        d.label_en = strOr(mi, "label_en", strOr(mi, "label", d.label_zh));
        d.icon = strOr(mi, "icon");
        d.when = strOr(mi, "when");
        d.action_id = strOr(mi, "action_id", d.menu_id);
        d.order = mi.value("order", 100);
        d.divided = mi.value("divided", false);
        d.danger = mi.value("danger", false);
        m.menus.push_back(std::move(d));
      }
    }
    auto parseActionSlots = [&](const char* key, std::vector<PluginActionSlotDecl>& dst) {
      if (!ui.contains(key) || !ui[key].is_array()) return;
      for (const auto& act : ui[key]) {
        if (!act.is_object()) continue;
        PluginActionSlotDecl d;
        d.id = strOr(act, "id");
        if (d.id.empty()) continue;
        d.label_zh = strOr(act, "label_zh", strOr(act, "label", d.id));
        d.label_en = strOr(act, "label_en", strOr(act, "label", d.label_zh));
        d.icon = strOr(act, "icon");
        d.prompt_template = strOr(act, "prompt_template");
        d.dock_tab_kind = strOr(act, "dock_tab_kind");
        d.action_id = strOr(act, "action_id");
        dst.push_back(std::move(d));
      }
    };
    parseActionSlots("composer_actions", m.composer_actions);
    parseActionSlots("message_actions", m.message_actions);
  }

  return m;
}

class BundleMcpTool final : public agent::ITool {
public:
  BundleMcpTool(std::shared_ptr<proto::McpClient> client,
                std::string qualified_name,
                proto::McpToolDef def)
      : client_(std::move(client)),
        remote_name_(def.name),
        read_only_(def.read_only_hint),
        schema_{std::move(qualified_name), std::move(def.description), std::move(def.input_schema)} {}

  llm::ToolSchema schema() const override { return schema_; }
  bool isMutating() const noexcept override { return !read_only_; }
  int64_t defaultTimeoutMs() const noexcept override {
    return client_ ? (client_->toolCallTimeoutMs() + 15'000) : 75'000;
  }

  agent::ToolResult execute(const nlohmann::json& args, const agent::ToolExecutionContext& ctx) override {
    auto r = client_->callTool(remote_name_, args, ctx.stop);
    if (!r) return {r.error().message, true, std::nullopt};
    return {r.value(), false, std::nullopt};
  }

private:
  std::shared_ptr<proto::McpClient> client_;
  std::string remote_name_;
  bool read_only_ = false;
  llm::ToolSchema schema_;
};

class DirectoryBundlePlugin final : public IPlugin {
public:
  DirectoryBundlePlugin(std::filesystem::path dir, PluginManifest manifest, nlohmann::json raw_spec)
      : dir_(std::move(dir)), manifest_(std::move(manifest)), spec_(std::move(raw_spec)) {}

  Result<void> activate(PluginContext& ctx) override {
    // 动态槽位/声明式 UI 的贡献家族无条件随 PluginScope 回收：激活中途失败（脚本顶层抛错等）也不能留幽灵 UI
    if (auto contrib = ctx.service<UiContributionStore>()) {
      const std::string pid = ctx.pluginId();
      ctx.defer([contrib, pid]() { contrib->removePlugin(pid); });
    }
    // 1) 挂载目录包内置提示词或上下文文件
    std::string sys_text = spec_.value("system_prompt", std::string{});
    if (spec_.contains("context_file") && spec_["context_file"].is_string()) {
      if (auto cf = resolveSafeBundlePath(dir_, spec_["context_file"].get<std::string>()); cf.has_value()) {
        const std::string loaded = readTextFileUtf8(*cf);
        if (!loaded.empty()) {
          if (!sys_text.empty()) sys_text += "\n\n";
          sys_text += loaded;
        }
      }
    }
    if (!sys_text.empty()) {
      const std::string pid = ctx.pluginId();
      ctx.registerBootstrapContributor([pid, sys_text](const agent::SessionRef&) {
        return agent::SessionBootstrapItem{
            "system-prompt",
            "plugin:" + pid,
            sys_text,
            {},
            agent::SessionBootstrapItem::Target::SystemPrompt,
            700,
            false};
      });
    }

    // 2) 扫描并挂载随包附带的 SKILL.md
    const std::string skills_rel = spec_.value("skills_dir", std::string{"skills"});
    std::error_code ec;
    if (auto skills_root = resolveSafeBundlePath(dir_, skills_rel);
        skills_root.has_value() && std::filesystem::exists(*skills_root, ec) &&
        std::filesystem::is_directory(*skills_root, ec)) {
      for (const auto& entry : std::filesystem::directory_iterator(*skills_root, ec)) {
        if (!entry.is_directory(ec)) continue;
        const auto md = entry.path() / "SKILL.md";
        if (!std::filesystem::is_regular_file(md, ec)) continue;
        compat::SkillDescriptor sk;
        sk.name = utf::wideToUtf8(entry.path().filename().wstring());
        sk.description = "Bundled skill from plugin " + ctx.pluginId();
        sk.skill_md_path = md;
        const std::string body = readTextFileUtf8(md);
        const size_t desc_pos = body.find("description:");
        if (desc_pos != std::string::npos) {
          const size_t eol = body.find('\n', desc_pos);
          std::string line =
              body.substr(desc_pos + 12, eol == std::string::npos ? std::string::npos : eol - desc_pos - 12);
          while (!line.empty() && (line.front() == ' ' || line.front() == '"' || line.front() == '\'')) line.erase(line.begin());
          while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '"' || line.back() == '\'')) line.pop_back();
          if (!line.empty()) sk.description = std::move(line);
        }
        ctx.registerBundledSkill(std::move(sk));
      }
    }

    // 3) 注册声明式提示词斜杠指令模板
    if (spec_.contains("commands") && spec_["commands"].is_array()) {
      for (const auto& cmd : spec_["commands"]) {
        if (!cmd.is_object()) continue;
        const std::string cname = cmd.value("name", std::string{});
        const std::string tpl = cmd.value("prompt_template", std::string{});
        if (cname.empty() || tpl.empty()) continue;
        agent::SlashCommandSpec cs;
        cs.name = cname;
        cs.summary_zh = cmd.value("summary_zh", cmd.value("description", cname));
        cs.summary_en = cmd.value("summary_en", cs.summary_zh);
        cs.usage_hint = "/" + cname + " [args]";
        ctx.registerSlashCommand(std::move(cs), [tpl](const agent::SlashCommandInvocation& inv) -> Result<agent::SlashCommandOutcome> {
          std::string expanded = tpl;
          const std::string placeholder = "{{args}}";
          size_t pos = 0;
          while ((pos = expanded.find(placeholder, pos)) != std::string::npos) {
            expanded.replace(pos, placeholder.size(), inv.raw_args);
            pos += inv.raw_args.size();
          }
          if (expanded == tpl && !inv.raw_args.empty()) {
            expanded += "\n\n" + inv.raw_args;
          }
          return agent::SlashCommandOutcome{agent::SlashCommandOutcome::Kind::SubmitPrompt, std::move(expanded)};
        });
      }
    }

    // 4) 挂载目录包声明的自定义 Agent 预设
    if (spec_.contains("presets") && spec_["presets"].is_array()) {
      const std::string pid = ctx.pluginId();
      for (const auto& ps : spec_["presets"]) {
        if (ps.is_object()) agent::AgentPresetRegistry::shared().registerBundlePreset(pid, ps);
      }
      ctx.defer([pid]() { agent::AgentPresetRegistry::shared().unregisterBundlePresets(pid); });
    }

    // 注册清单中静态声明的原生菜单贡献项（零启动延时，停用时由 PluginScope 清理）
    if (!manifest_.menus.empty()) {
      if (auto contrib = ctx.service<UiContributionStore>()) {
        std::vector<ContributedMenuItem> items;
        items.reserve(manifest_.menus.size());
        for (const auto& dm : manifest_.menus) {
          ContributedMenuItem ci;
          ci.plugin_id = ctx.pluginId();
          ci.menu_id = dm.menu_id;
          ci.slot = dm.slot;
          ci.label_zh = dm.label_zh;
          ci.label_en = dm.label_en;
          ci.icon = UiContributionStore::sanitizeIconField(dm.icon);
          ci.when = dm.when;
          ci.action_id = dm.action_id;
          ci.order = dm.order;
          ci.divided = dm.divided;
          ci.danger = dm.danger;
          ci.from_manifest = true;
          items.push_back(std::move(ci));
        }
        contrib->setManifestMenus(ctx.pluginId(), items);
      }
    }

    // 5) 启动原生 C++ 插件进程、内置 QuickJS 脚本运行时或外部命令 MCP 服务
    if (manifest_.runtime.type == "native") {
      auto r = activateNativeRuntime(ctx);
      if (!r) return r;
    } else if (manifest_.runtime.type == "script") {
      auto r = activateScriptRuntime(ctx);
      if (!r) return r;
    } else if (!manifest_.runtime.type.empty()) {
      // 与安装/激活预检一致：command 只是 MCP server 声明，其他未知类型也不是等价插件运行时；
      // 不再静默降级成“只注册页面”的假成功
      const std::string diag = unsupportedRuntimeDiagnostic(manifest_.runtime.type);
      return Error::make(ErrorDomain::Format, "UNSUPPORTED_RUNTIME",
                         diag.empty() ? ("Unsupported plugin runtime.type: " + manifest_.runtime.type) : diag);
    } else {
      // 无 runtime 节点的声明式目录包（skills / commands / menus / ui 页面）：只注册声明式贡献
      if (!manifest_.nav_pages.empty() || !manifest_.dock_tabs.empty() || !manifest_.overlays.empty() ||
          !manifest_.composer_actions.empty() || !manifest_.message_actions.empty()) {
        registerUiPagesOnly(ctx, nullptr);
      }
    }

    return Result<void>::success();
  }

  bool onConfigChanged(const nlohmann::json& new_config) override {
    if (ext_runtime_) {
      return ext_runtime_->notifyConfigChanged(new_config);
    }
    return false;
  }

private:
  bool hasCapability(std::string_view cap) const {
    return std::find(manifest_.runtime.capabilities.begin(), manifest_.runtime.capabilities.end(), cap) !=
           manifest_.runtime.capabilities.end();
  }

  // 统一挂载外部运行时（C++ Native 与 QuickJS Script 共用：UI 端点、事件订阅、Agent 钩子、动态命令）
  void attachExternalRuntime(PluginContext& ctx, std::shared_ptr<IExternalPluginRuntime> runtime) {
    ext_runtime_ = runtime;
    ctx.defer([this, runtime]() {
      runtime->shutdown();
      ext_runtime_.reset();
    });

    // 始终登记到 ExternalPluginUiRegistry，保证槽位动作派发与创造模式日志查看都能定位运行时端点
    registerUiPagesOnly(ctx, runtime);

    if (!manifest_.runtime.subscribe_events.empty()) {
      std::unordered_set<std::string> ev_filter(manifest_.runtime.subscribe_events.begin(),
                                                manifest_.runtime.subscribe_events.end());
      const bool allow_all = ev_filter.contains("*");
      ctx.on<agent::SessionEventNotice>([runtime, ev_filter, allow_all](const agent::SessionEventNotice& notice) {
        if (allow_all || ev_filter.contains(notice.event.type)) {
          runtime->notifySessionEvent(notice.session.session_id, notice.session.workspace_uri, notice.event);
        }
      });
      ctx.on<PluginHostEventNotice>([runtime, ev_filter = std::move(ev_filter), allow_all](
                                        const PluginHostEventNotice& notice) {
        if (allow_all || ev_filter.contains(notice.topic)) {
          runtime->notifyHostEvent(notice.topic, notice.payload);
        }
      });
    }

    ctx.on<PluginUiContextChangedEvent>([runtime](const PluginUiContextChangedEvent& ev) {
      runtime->notifyUiContext(ev.dark_theme, ev.english);
    });

    // 挂载受 3s 超时与 3 次连续失败熔断保护的 Agent Hook
    if (hasCapability("agent_hooks") && !manifest_.runtime.hooks.empty()) {
      AgentHookBridge::install(ctx, runtime, manifest_.runtime.hooks);
    }

    // 注册动态斜杠命令（commands 中声明 dynamic=true 或未提供 prompt_template 时路由至运行时）
    if (hasCapability("commands_dynamic") && spec_.contains("commands") && spec_["commands"].is_array()) {
      auto stop_tok = ctx.stopToken();
      for (const auto& cmd : spec_["commands"]) {
        if (!cmd.is_object()) continue;
        const std::string cname = cmd.value("name", std::string{});
        const bool is_dyn = cmd.value("dynamic", false) || cmd.value("prompt_template", std::string{}).empty();
        if (cname.empty() || !is_dyn) continue;
        agent::SlashCommandSpec cs;
        cs.name = cname;
        cs.summary_zh = cmd.value("summary_zh", cmd.value("description", cname));
        cs.summary_en = cmd.value("summary_en", cs.summary_zh);
        cs.usage_hint = cmd.value("usage_hint", "/" + cname + " [args]");
        ctx.registerSlashCommand(
            std::move(cs),
            [runtime, cname, stop_tok](const agent::SlashCommandInvocation& inv) -> Result<agent::SlashCommandOutcome> {
              nlohmann::json payload = {
                  {"args", inv.raw_args},
                  {"session",
                   {{"sessionId", inv.session.session_id},
                    {"workspaceUri", inv.session.workspace_uri},
                    {"delegationDepth", inv.session.delegation_depth},
                    {"planMode", inv.session.plan_mode}}},
              };
              auto r = runtime->invokeCommand(cname, payload, stop_tok);
              if (!r) return r.error();
              const auto& j = r.value();
              const std::string kind = j.value("kind", std::string{"handled"});
              if (kind == "submit_prompt" || kind == "SubmitPrompt") {
                return agent::SlashCommandOutcome{
                    agent::SlashCommandOutcome::Kind::SubmitPrompt,
                    j.value("prompt", j.value("message", std::string{}))};
              }
              return agent::SlashCommandOutcome{
                  agent::SlashCommandOutcome::Kind::HandledLocally,
                  j.value("message", std::string{})};
            });
      }
    }
  }
  void registerUiPagesOnly(PluginContext& ctx, std::shared_ptr<IExternalPluginRuntime> endpoint) {
    auto ui_reg = ctx.service<ExternalPluginUiRegistry>();
    if (!ui_reg) return;
    ExternalPluginUiEntry entry;
    entry.plugin_id = ctx.pluginId();
    entry.bundle_dir = dir_;
    entry.web_root = manifest_.ui_web_root;
    entry.nav_pages = manifest_.nav_pages;
    entry.dock_tabs = manifest_.dock_tabs;
    entry.overlays = manifest_.overlays;
    entry.composer_actions = manifest_.composer_actions;
    entry.message_actions = manifest_.message_actions;
    entry.endpoint = std::move(endpoint);
    ui_reg->put(std::move(entry));
    const std::string pid = ctx.pluginId();
    ctx.defer([ui_reg, pid]() { ui_reg->remove(pid); });
  }

  Result<void> activateNativeRuntime(PluginContext& ctx) {
    const std::string plat = currentPlatformKey();
    auto bit = manifest_.runtime.binaries.find(plat);
    if (bit == manifest_.runtime.binaries.end()) {
      return Error::make(ErrorDomain::Internal, "UNSUPPORTED_PLATFORM",
                         "Plugin does not include native binary for " + plat);
    }
    auto bin_path = resolveSafeBundlePath(dir_, bit->second);
    std::error_code ec;
    if (!bin_path.has_value() || !std::filesystem::is_regular_file(*bin_path, ec)) {
      return Error::make(ErrorDomain::Io, "MISSING_NATIVE_BINARY",
                         "Native binary not found: " + bit->second);
    }

    NativePluginClient::LaunchSpec spec;
    spec.plugin_id = ctx.pluginId();
    spec.bundle_dir = dir_;
    spec.data_dir = ctx.dataDir();
    spec.dsh_home = ctx.dshHome();
    spec.binary_path = *bin_path;
    spec.args = manifest_.runtime.args;
    spec.env = manifest_.runtime.env;
    spec.initial_config = ctx.config();
    for (const auto& cap : manifest_.runtime.capabilities) spec.capabilities.insert(cap);
    for (const auto& ev : manifest_.runtime.subscribe_events) spec.subscribe_events.insert(ev);
    if (ctx.config().is_object() && ctx.config().contains("__disabled_components") &&
        ctx.config()["__disabled_components"].is_array()) {
      for (const auto& item : ctx.config()["__disabled_components"]) {
        if (item.is_string()) {
          const std::string& k = item.get_ref<const std::string&>();
          if (k.starts_with("tool:")) spec.disabled_tools.insert(k.substr(5));
        }
      }
    }

    auto alive = std::make_shared<std::atomic<bool>>(true);
    ctx.defer([alive]() { alive->store(false, std::memory_order_release); });

    NativePluginClient::HostDeps deps;
    deps.bus = ctx.eventBusPtr();
    deps.tools = ctx.toolsPtr();
    deps.services = ctx.serviceRegistryPtr();
    deps.session_mgr = ctx.sessionManagerPtr();
    deps.pool = ctx.threadPool();
    auto comp_rec = ctx.dynamicComponentRecorder();
    auto err_rep = ctx.runtimeErrorReporter();
    deps.record_component = [alive, comp_rec = std::move(comp_rec)](PluginComponentInfo comp) {
      if (alive->load(std::memory_order_acquire) && comp_rec) comp_rec(std::move(comp));
    };
    deps.on_runtime_error = [alive, err_rep](std::string err) {
      if (alive->load(std::memory_order_acquire) && err_rep) err_rep(std::move(err));
    };

    auto client = std::make_shared<NativePluginClient>(std::move(spec), std::move(deps));
    attachExternalRuntime(ctx, client);

    if (manifest_.runtime.activation == "eager") {
      auto stop_tok = ctx.stopToken();
      auto start_job = [alive, client, err_rep, stop_tok]() {
        auto r = client->ensureStarted(stop_tok);
        if (!r && alive->load(std::memory_order_acquire) && err_rep) {
          err_rep(r.error().message);
        }
      };
      if (auto* pool = ctx.threadPool()) {
        pool->post(std::move(start_job));
      } else {
        auto r = client->ensureStarted(stop_tok);
        if (!r) return r;
      }
    }
    return Result<void>::success();
  }

  // 启动内置 quickjs-ng 沙箱脚本运行时（免编译、毫秒级热重载、32MB/1s 沙箱保护）
  Result<void> activateScriptRuntime(PluginContext& ctx) {
    const std::string entry_rel = manifest_.runtime.entry.empty() ? "index.js" : manifest_.runtime.entry;
    auto entry_path = resolveSafeBundlePath(dir_, entry_rel);
    std::error_code ec;
    if (!entry_path.has_value() || !std::filesystem::is_regular_file(*entry_path, ec)) {
      return Error::make(ErrorDomain::Io, "MISSING_SCRIPT_ENTRY",
                         "Script entry not found or unsafe path: " + entry_rel);
    }

    ScriptPluginRuntime::LaunchSpec spec;
    spec.plugin_id = ctx.pluginId();
    spec.bundle_dir = dir_;
    spec.data_dir = ctx.dataDir();
    spec.dsh_home = ctx.dshHome();
    spec.entry_path = *entry_path;
    spec.initial_config = ctx.config();
    for (const auto& cap : manifest_.runtime.capabilities) spec.capabilities.insert(cap);
    for (const auto& ev : manifest_.runtime.subscribe_events) spec.subscribe_events.insert(ev);
    if (ctx.config().is_object() && ctx.config().contains("__disabled_components") &&
        ctx.config()["__disabled_components"].is_array()) {
      for (const auto& item : ctx.config()["__disabled_components"]) {
        if (item.is_string()) {
          const std::string& k = item.get_ref<const std::string&>();
          if (k.starts_with("tool:")) spec.disabled_tools.insert(k.substr(5));
        }
      }
    }

    auto alive = std::make_shared<std::atomic<bool>>(true);
    ctx.defer([alive]() { alive->store(false, std::memory_order_release); });

    ScriptPluginRuntime::HostDeps deps;
    deps.bus = ctx.eventBusPtr();
    deps.tools = ctx.toolsPtr();
    deps.services = ctx.serviceRegistryPtr();
    deps.session_mgr = ctx.sessionManagerPtr();
    deps.pool = ctx.threadPool();
    auto comp_rec = ctx.dynamicComponentRecorder();
    auto err_rep = ctx.runtimeErrorReporter();
    deps.record_component = [alive, comp_rec = std::move(comp_rec)](PluginComponentInfo comp) {
      if (alive->load(std::memory_order_acquire) && comp_rec) comp_rec(std::move(comp));
    };
    deps.on_runtime_error = [alive, err_rep](std::string err) {
      if (alive->load(std::memory_order_acquire) && err_rep) err_rep(std::move(err));
    };

    auto rt = std::make_shared<ScriptPluginRuntime>(std::move(spec), std::move(deps));
    attachExternalRuntime(ctx, rt);
    auto r = rt->start(ctx.stopToken());
    if (!r) return r;
    return Result<void>::success();
  }

  void activateCommandMcpRuntime(PluginContext& ctx) {
    compat::McpServerConfig mcfg;
    mcfg.name = ctx.pluginId();
    if (spec_.contains("mcp_server") && spec_["mcp_server"].is_object()) {
      const auto& ms = spec_["mcp_server"];
      mcfg.transport = ms.value("transport", std::string{"stdio"});
      mcfg.command = ms.value("command", std::string{});
      mcfg.url = ms.value("url", std::string{});
    } else {
      mcfg.transport = "stdio";
      mcfg.command = manifest_.runtime.command;
    }

    std::error_code ec;
    for (std::string arg_str : manifest_.runtime.args) {
      if (!arg_str.empty() && arg_str.front() != '-' && arg_str.find("://") == std::string::npos) {
        const auto cand = dir_ / utf::utf8ToWide(arg_str);
        if (std::filesystem::exists(cand, ec)) arg_str = utf::wideToUtf8(cand.wstring());
      }
      mcfg.args.push_back(std::move(arg_str));
    }
    mcfg.env = manifest_.runtime.env;
    if (ctx.config().is_object()) {
      for (auto it = ctx.config().begin(); it != ctx.config().end(); ++it) {
        if (it.key().starts_with("__")) continue;
        std::string key = "DSH_PLUGIN_CFG_" + it.key();
        for (char& ch : key) {
          ch = (ch == '-' || ch == '.') ? '_' : static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        }
        mcfg.env.emplace_back(std::move(key),
                              it.value().is_string() ? it.value().get<std::string>() : it.value().dump());
      }
    }

    const bool can_connect = (mcfg.transport == "http" && !mcfg.url.empty() && ctx.httpPtr()) ||
                             (mcfg.transport == "stdio" && !mcfg.command.empty());
    if (!can_connect) return;

    struct BundleMcpHolder {
      std::mutex mu;
      bool closed = false;
      std::shared_ptr<proto::McpClient> client;
      std::vector<std::string> tool_names;
    };
    auto holder = std::make_shared<BundleMcpHolder>();
    auto tools_reg = ctx.toolsPtr();
    auto bus_ptr = ctx.eventBusPtr();
    auto alive = std::make_shared<std::atomic<bool>>(true);
    ctx.defer([holder, tools_reg, alive]() {
      alive->store(false, std::memory_order_release);
      std::shared_ptr<proto::McpClient> cli_to_close;
      std::vector<std::string> names_to_unreg;
      {
        std::scoped_lock lk(holder->mu);
        holder->closed = true;
        cli_to_close.swap(holder->client);
        names_to_unreg.swap(holder->tool_names);
      }
      if (tools_reg) {
        for (const auto& n : names_to_unreg) tools_reg->unregisterTool(n);
      }
      if (cli_to_close) cli_to_close->close();
    });

    const std::string plugin_id = ctx.pluginId();
    auto http_ptr = ctx.httpPtr();
    auto stop_tok = ctx.stopToken();
    auto comp_rec = ctx.dynamicComponentRecorder();
    std::unordered_set<std::string> disabled_tools;
    if (ctx.config().is_object() && ctx.config().contains("__disabled_components") &&
        ctx.config()["__disabled_components"].is_array()) {
      for (const auto& item : ctx.config()["__disabled_components"]) {
        if (item.is_string()) {
          const std::string& k = item.get_ref<const std::string&>();
          if (k.starts_with("tool:")) disabled_tools.insert(k.substr(5));
        }
      }
    }

    auto connect_job = [holder, tools_reg, bus_ptr, alive, comp_rec = std::move(comp_rec),
                        disabled_tools = std::move(disabled_tools), mcfg = std::move(mcfg),
                        http_ptr, plugin_id, stop_tok]() {
      auto cli = std::make_shared<proto::McpClient>(mcfg, http_ptr);
      if (!cli->initialize(stop_tok)) {
        cli->close();
        return;
      }
      auto listed = cli->listTools(stop_tok);
      std::vector<std::shared_ptr<agent::ITool>> built_tools;
      std::vector<std::string> built_names;
      std::vector<PluginComponentInfo> comps;
      if (listed) {
        for (const auto& rtool : listed.value()) {
          std::string qname = proto::McpClient::formatQualifiedToolName(plugin_id, rtool.name);
          const bool disabled = disabled_tools.contains(qname);
          comps.push_back({"tool", qname, rtool.description, !disabled, true});
          if (!disabled) {
            built_names.push_back(qname);
            built_tools.push_back(std::make_shared<BundleMcpTool>(cli, std::move(qname), rtool));
          }
        }
      }

      bool accepted = false;
      {
        std::scoped_lock lk(holder->mu);
        if (!holder->closed) {
          accepted = true;
          holder->client = cli;
          holder->tool_names = std::move(built_names);
          if (tools_reg) {
            for (auto& t : built_tools) tools_reg->registerTool(std::move(t));
          }
        }
      }
      if (!accepted) {
        cli->close();
        return;
      }
      if (alive->load(std::memory_order_acquire) && comp_rec) {
        for (auto& c : comps) comp_rec(std::move(c));
        if (bus_ptr) bus_ptr->publish(PluginStateChangedEvent{plugin_id, PluginState::Active});
      }
    };

    if (auto* pool = ctx.threadPool()) {
      pool->post(std::move(connect_job));
    } else {
      connect_job();
    }
  }

  std::filesystem::path dir_;
  PluginManifest manifest_;
  nlohmann::json spec_;
  std::shared_ptr<IExternalPluginRuntime> ext_runtime_;
};

}  // namespace

Result<DiscoveredBundle> loadBundleFromDirectory(const std::filesystem::path& bundle_dir) {
  const auto manifest_path = bundle_dir / "plugin.json";
  std::error_code ec;
  if (!std::filesystem::is_regular_file(manifest_path, ec)) {
    return Error::make(ErrorDomain::Io, "MISSING_PLUGIN_JSON", "plugin.json not found");
  }

  nlohmann::json j;
  try {
    j = nlohmann::json::parse(readTextFileUtf8(manifest_path));
  } catch (const std::exception& e) {
    return Error::make(ErrorDomain::Format, "INVALID_PLUGIN_JSON", e.what());
  }

  auto readAsset = [&](std::string_view rel) -> std::string {
    if (auto p = resolveSafeBundlePath(bundle_dir, rel); p.has_value()) {
      return readTextFileUtf8(*p);
    }
    return {};
  };
  auto parsed = parseManifestJson(j, utf::wideToUtf8(bundle_dir.filename().wstring()), readAsset);
  if (!parsed) return parsed.error();

  DiscoveredBundle out;
  out.manifest = parsed.value();
  out.bundle_dir = bundle_dir;
  PluginManifest manifest_copy = parsed.value();
  out.factory = [bundle_dir, manifest_copy, j]() -> std::unique_ptr<IPlugin> {
    return std::make_unique<DirectoryBundlePlugin>(bundle_dir, manifest_copy, j);
  };
  return out;
}

Result<PackagePreviewInfo> inspectDshnPackage(const std::filesystem::path& pkg_path) {
  auto base_entries = compat::readZipEntries(pkg_path, {"plugin.json"});
  if (!base_entries) return base_entries.error();
  auto mit = base_entries.value().find("plugin.json");
  if (mit == base_entries.value().end()) {
    return Error::make(ErrorDomain::Format, "MISSING_PLUGIN_JSON", "Archive does not contain plugin.json");
  }

  nlohmann::json j;
  try {
    j = nlohmann::json::parse(mit->second);
  } catch (const std::exception& e) {
    return Error::make(ErrorDomain::Format, "INVALID_PLUGIN_JSON", e.what());
  }

  std::vector<std::string> wanted = {
      strOr(j, "icon_file", "icon.svg"),
      strOr(j, "readme_zh", "README.md"),
      strOr(j, "readme_en", "README.en.md"),
  };
  if (j.contains("ui") && j["ui"].is_object() && j["ui"].contains("nav_pages") && j["ui"]["nav_pages"].is_array()) {
    for (const auto& np : j["ui"]["nav_pages"]) {
      if (np.is_object()) {
        if (std::string ic = strOr(np, "icon_file"); !ic.empty()) wanted.push_back(std::move(ic));
      }
    }
  }
  auto extra = compat::readZipEntries(pkg_path, wanted);
  const auto& extra_map = extra ? extra.value() : std::unordered_map<std::string, std::string>{};

  auto parsed = parseManifestJson(j, {}, [&](std::string_view rel) -> std::string {
    auto it = extra_map.find(std::string(rel));
    return it != extra_map.end() ? it->second : std::string{};
  });
  if (!parsed) return parsed.error();

  PackagePreviewInfo info;
  info.manifest = std::move(parsed.value());
  info.current_platform = currentPlatformKey();
  if (info.manifest.runtime.type == "native") {
    info.platform_supported = info.manifest.runtime.binaries.contains(info.current_platform);
  } else {
    info.platform_supported = true;
  }
  return info;
}

Result<void> packBundleDirectoryToDshn(const std::filesystem::path& src_dir,
                                       const std::filesystem::path& out_dshn_path) {
  auto loaded = loadBundleFromDirectory(src_dir);
  if (!loaded) return loaded.error();
  if (loaded.value().manifest.runtime.type == "native") {
    bool any_bin = false;
    std::error_code ec;
    for (const auto& [_, rel] : loaded.value().manifest.runtime.binaries) {
      if (auto p = resolveSafeBundlePath(src_dir, rel); p.has_value() && std::filesystem::is_regular_file(*p, ec)) {
        any_bin = true;
      }
    }
    if (!any_bin) {
      return Error::make(ErrorDomain::Io, "MISSING_NATIVE_BINARY",
                         "No declared native binary exists under bin/ in source directory");
    }
  } else if (loaded.value().manifest.runtime.type == "script") {
    const std::string entry_rel =
        loaded.value().manifest.runtime.entry.empty() ? "index.js" : loaded.value().manifest.runtime.entry;
    std::error_code ec;
    auto p = resolveSafeBundlePath(src_dir, entry_rel);
    if (!p.has_value() || !std::filesystem::is_regular_file(*p, ec)) {
      return Error::make(ErrorDomain::Io, "MISSING_SCRIPT_ENTRY",
                         "Declared script entry does not exist in source directory: " + entry_rel);
    }
  }
  return compat::packDirectoryToZip(src_dir, out_dshn_path);
}

}  // namespace dsh::plugin
