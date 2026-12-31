#include "agent/preset_registry.h"
#include "agent/system_prompt.h"

#include "base/utf.h"
#include "compat/paths.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace dsh::agent {

namespace {

std::string replaceAllPlaceholder(std::string tpl, std::string_view token, std::string_view value) {
  if (token.empty()) return tpl;
  size_t pos = 0;
  while ((pos = tpl.find(token, pos)) != std::string::npos) {
    tpl.replace(pos, token.size(), value);
    pos += value.size();
  }
  return tpl;
}

bool isValidPresetId(std::string_view s) {
  if (s.empty() || s.size() > 64) return false;
  for (unsigned char c : s) {
    if (!(std::isalnum(c) || c == '-' || c == '_')) return false;
  }
  return true;
}

std::string safeJsonStr(const nlohmann::json& j, std::string_view key, std::string fallback = {}) {
  auto it = j.find(key);
  if (it != j.end() && it->is_string()) return it->get<std::string>();
  return fallback;
}

bool safeJsonBool(const nlohmann::json& j, std::string_view key, bool fallback) {
  auto it = j.find(key);
  if (it != j.end() && it->is_boolean()) return it->get<bool>();
  return fallback;
}

int safeJsonInt(const nlohmann::json& j, std::string_view key, int fallback) {
  auto it = j.find(key);
  if (it != j.end() && it->is_number_integer()) return it->get<int>();
  return fallback;
}

void readLocalizedField(const nlohmann::json& j,
                        std::string_view key_zh,
                        std::string_view key_en,
                        std::string_view key_generic,
                        std::string& out_zh,
                        std::string& out_en,
                        std::string default_val = {}) {
  std::string gen_zh = default_val;
  std::string gen_en = default_val;
  if (auto git = j.find(key_generic); git != j.end()) {
    if (git->is_string()) {
      gen_zh = git->get<std::string>();
      gen_en = gen_zh;
    } else if (git->is_object()) {
      gen_zh = safeJsonStr(*git, "zh", default_val);
      gen_en = safeJsonStr(*git, "en", gen_zh);
    }
  }
  out_zh = safeJsonStr(j, key_zh, gen_zh);
  out_en = safeJsonStr(j, key_en, gen_en.empty() ? out_zh : gen_en);
}

std::string formatPresetDeclarationJson(const AgentPresetDescriptor& d) {
  nlohmann::json j = nlohmann::json::object();
  j["id"] = d.id;
  j["source"] = d.isBuiltIn() ? "built-in" : (d.source == PresetSource::PluginBundle ? ("plugin:" + d.owner_plugin_id) : "user-file");
  j["name"] = {{"zh", d.name_zh}, {"en", d.name_en}};
  j["description"] = {{"zh", d.desc_zh}, {"en", d.desc_en}};
  j["executionMode"] = (d.execution_mode == ToolExecutionMode::Ptc) ? "ptc" : "native";
  j["availability"] = d.availability == PresetAvailability::Legacy ? "legacy"
                      : d.availability == PresetAvailability::Hidden ? "hidden" : "visible";
  j["cuaExposedTool"] = d.cua_exposed_tool;
  j["persona"] = d.persona_template;
  j["contextPolicy"] = {
      {"loadAgentsMd", d.load_agents_md},
      {"loadSkills", d.load_skills},
      {"allowPlanMode", d.allow_plan_mode},
      {"autoCompaction", true},
      {"requiresCodingTools", d.requires_coding_tools},
      {"completePersona", d.complete_persona},
      {"includeRuntimeContext", d.include_runtime_context},
      {"enableLatestReminder", d.enable_latest_reminder},
      {"enableProgressUpdates", d.enable_progress_updates},
  };
  if (d.allow_tools.empty()) {
    j["tools"] = "all-active-tools";
  } else {
    std::vector<std::string> sorted(d.allow_tools.begin(), d.allow_tools.end());
    std::sort(sorted.begin(), sorted.end());
    j["allowTools"] = std::move(sorted);
  }
  if (!d.deny_tools.empty()) {
    std::vector<std::string> sorted(d.deny_tools.begin(), d.deny_tools.end());
    std::sort(sorted.begin(), sorted.end());
    j["denyTools"] = std::move(sorted);
  }
  if (!d.excluded_skills.empty()) {
    std::vector<std::string> sorted(d.excluded_skills.begin(), d.excluded_skills.end());
    std::sort(sorted.begin(), sorted.end());
    j["excludedSkills"] = std::move(sorted);
  }
  return j.dump(2);
}

// 基于当前可执行文件路径探测同级/源码树内的 dsh_cli、C++ 插件 SDK 与第三方依赖路径
struct DetectedDevPaths {
  std::string cli_path;
  std::string sdk_include;
  std::string third_party_include;
  std::string zstd_lib;
};

DetectedDevPaths detectLocalPluginDevPaths() {
  DetectedDevPaths out;
  std::filesystem::path exe_dir;
#if defined(_WIN32)
  wchar_t buf[MAX_PATH]{};
  const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (len > 0 && len < MAX_PATH) exe_dir = std::filesystem::path(buf).parent_path();
#else
  char buf[4096]{};
  const ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (len > 0) {
    buf[len] = '\0';
    exe_dir = std::filesystem::path(buf).parent_path();
  }
#endif
  if (exe_dir.empty()) return out;

  std::error_code ec;
#if defined(_WIN32)
  const std::string cli_name = "dsh_cli.exe";
#else
  const std::string cli_name = "dsh_cli";
#endif
  auto tryPath = [&](const std::filesystem::path& p) {
    return std::filesystem::exists(p, ec) ? utf::wideToUtf8(p.generic_wstring()) : std::string{};
  };

  // 查找同目录或相邻 app_cli 构建目录中的 dsh_cli
  out.cli_path = tryPath(exe_dir / cli_name);
  if (out.cli_path.empty()) out.cli_path = tryPath(exe_dir.parent_path() / "app_cli" / cli_name);

  // 向上最多回溯 6 层定位源码仓库根目录与构建产物中的 zstd 静态库
  std::filesystem::path cur = exe_dir;
  for (int depth = 0; depth < 6 && !cur.empty(); ++depth) {
    if (out.sdk_include.empty()) {
      const auto sdk_inc = cur / "sdk" / "dsh_plugin_sdk" / "include";
      if (std::filesystem::exists(sdk_inc / "dsh_sdk" / "plugin_app.hpp", ec)) {
        out.sdk_include = utf::wideToUtf8(sdk_inc.generic_wstring());
      }
    }
    if (out.third_party_include.empty()) {
      const auto tp = cur / "third_party";
      if (std::filesystem::exists(tp / "nlohmann" / "json.hpp", ec)) {
        out.third_party_include = utf::wideToUtf8(tp.generic_wstring());
      }
    }
    if (out.zstd_lib.empty()) {
      for (const auto& cand : {
               cur / "_deps" / "zstd" / "dsh_zstd.lib",
               cur / "_deps" / "zstd" / "libdsh_zstd.a",
               cur / "build" / "win-x64" / "release" / "_deps" / "zstd" / "dsh_zstd.lib",
           }) {
        if (std::filesystem::exists(cand, ec)) {
          out.zstd_lib = utf::wideToUtf8(cand.generic_wstring());
          break;
        }
      }
    }
    const auto parent = cur.parent_path();
    if (parent == cur) break;
    cur = parent;
  }
  return out;
}

}  // namespace

AgentPresetRegistry::AgentPresetRegistry() : builtins_(buildBuiltInPresets()) {}

AgentPresetRegistry& AgentPresetRegistry::shared() {
  static AgentPresetRegistry inst;
  return inst;
}

std::string AgentPresetRegistry::normalizePresetId(std::string_view raw_id) {
  if (raw_id.empty()) return "ptc";
  if (raw_id == "creator") return "cordis";
  return std::string(raw_id);
}

std::vector<AgentPresetDescriptor> AgentPresetRegistry::buildBuiltInPresets() {
  std::vector<AgentPresetDescriptor> list;

  // 1) 智能体模式 (ptc)：默认任务模式，通过 run_code 批量编排工具；显式暴露原始 cua 工具
  {
    AgentPresetDescriptor p;
    p.id = "ptc";
    p.source = PresetSource::BuiltIn;
    p.order = 1;
    p.cua_exposed_tool = "cua";
    p.name_zh = "智能体模式";
    p.name_en = "Agent mode";
    p.desc_zh = "编写代码、撰写文档、分析数据。开启「自动电脑操作」后，智能体还可以操作你授权的应用。";
    p.desc_en = "Write code, draft documents, and analyze data. With Computer Use enabled, the agent can work in apps you authorize.";
    p.persona_template = "You are a coding agent powered by the {{model}} model.";
    p.execution_mode = ToolExecutionMode::Ptc;
    p.load_agents_md = true;
    p.load_skills = true;
    p.allow_plan_mode = true;
    p.requires_coding_tools = true;
    p.raw_declaration = formatPresetDeclarationJson(p);
    list.push_back(std::move(p));
  }

  // 2) 聊天模式 (chat)：独占 DeepSeek 人设 + latest-reminder + 仅联网搜索/读链接
  {
    AgentPresetDescriptor p;
    p.id = "chat";
    p.source = PresetSource::BuiltIn;
    p.order = 2;
    p.name_zh = "聊天模式";
    p.name_en = "Chat mode";
    p.desc_zh = "接近 DeepSeek 网页端的对话体验：按需联网搜索、阅读链接后作答。不读写文件，也不运行命令。";
    p.desc_en = "A conversation close to DeepSeek Chat on the web. It searches the web and reads links as needed, and does not read or change files or run commands.";
    p.persona_template = "该助手为DeepSeek，由深度求索公司创造。";
    p.load_agents_md = false;
    p.load_skills = false;
    p.allow_plan_mode = false;
    p.requires_coding_tools = false;
    p.complete_persona = true;
    p.include_runtime_context = false;
    p.enable_latest_reminder = true;
    p.allow_tools = {"web_search", "web_fetch"};
    p.raw_declaration = formatPresetDeclarationJson(p);
    list.push_back(std::move(p));
  }

  // 3) 传统模式 (standard)：原标准模式，默认收在「高级设置」之后
  {
    AgentPresetDescriptor p;
    p.id = "standard";
    p.source = PresetSource::BuiltIn;
    p.order = 3;
    p.availability = PresetAvailability::Legacy;
    p.cua_exposed_tool = "cua_run_code";
    p.name_zh = "传统模式";
    p.name_en = "Legacy mode";
    p.desc_zh = "Agent 直接调用工具来检索资料、编辑文件和运行命令，适用于依赖直接调用工具的工作流。";
    p.desc_en = "The agent calls tools directly to search, edit files, and run commands. Use this mode for workflows that depend on direct tool calls.";
    p.persona_template = "You are a coding agent powered by the {{model}} model.";
    p.load_agents_md = true;
    p.load_skills = true;
    p.allow_plan_mode = true;
    p.requires_coding_tools = false;
    p.enable_progress_updates = true;
    p.raw_declaration = formatPresetDeclarationJson(p);
    list.push_back(std::move(p));
  }

  // 4) 极简模式 (minimal)：仅终端 pwsh/bash + read_image，始终隐藏
  {
    AgentPresetDescriptor p;
    p.id = "minimal";
    p.source = PresetSource::BuiltIn;
    p.order = 4;
    p.availability = PresetAvailability::Hidden;
    p.name_zh = "极简模式";
    p.name_en = "Minimal mode";
    p.desc_zh = "Agent 使用终端和图片读取工具，并支持上下文压缩，适合测试和对比其基础表现。";
    p.desc_en = "The agent uses a terminal and image reading, with context compaction. Useful for testing and comparing its basic performance.";
    p.persona_template = "You are a helpful software engineer assistant.";
    p.load_agents_md = false;
    p.load_skills = false;
    p.allow_plan_mode = false;
    p.requires_coding_tools = true;
    p.complete_persona = true;
    p.allow_tools = {"pwsh", "bash", "read_image"};
    p.raw_declaration = formatPresetDeclarationJson(p);
    list.push_back(std::move(p));
  }

  return list;
}

AgentPresetDescriptor AgentPresetRegistry::parseCustomSpec(
    const nlohmann::json& j,
    PresetSource src,
    std::string owner_plugin,
    std::string raw_text,
    const std::vector<AgentPresetDescriptor>& builtins) {
  AgentPresetDescriptor out;
  out.source = src;
  out.owner_plugin_id = std::move(owner_plugin);
  out.raw_declaration = std::move(raw_text);

  if (!j.is_object()) {
    out.id = "invalid-preset";
    out.name_zh = out.id;
    out.name_en = out.id;
    out.broken_reason = "Preset root must be a JSON object.";
    return out;
  }

  const std::string raw_id = safeJsonStr(j, "id");
  out.id = normalizePresetId(raw_id);
  if (raw_id.empty() || !isValidPresetId(out.id)) {
    if (out.id.empty()) out.id = "unnamed-preset";
    readLocalizedField(j, "name_zh", "name_en", "name", out.name_zh, out.name_en, out.id);
    out.broken_reason = "Invalid or missing preset 'id' (use letters, digits, '-' or '_').";
    return out;
  }

  // 解析基类继承（默认继承 standard；无同名声明时 cordis 作为 standard 别名）
  std::string base_id = normalizePresetId(safeJsonStr(j, "base", "standard"));
  if (base_id == "cordis") {
    const bool declared = std::any_of(builtins.begin(), builtins.end(),
                                      [](const AgentPresetDescriptor& b) { return b.id == "cordis"; });
    if (!declared) base_id = "standard";
  }
  auto bit = std::find_if(builtins.begin(), builtins.end(),
                          [&](const AgentPresetDescriptor& b) { return b.id == base_id; });
  if (bit == builtins.end()) {
    readLocalizedField(j, "name_zh", "name_en", "name", out.name_zh, out.name_en, out.id);
    readLocalizedField(j, "desc_zh", "desc_en", "description", out.desc_zh, out.desc_en);
    out.broken_reason = "Unknown base preset '" + base_id + "' (expected 'standard', 'ptc', 'chat', or 'minimal').";
    return out;
  }

  // 先拷贝基类默认属性，再应用自定义覆写
  out.persona_template = bit->persona_template;
  out.execution_mode = bit->execution_mode;
  out.load_agents_md = bit->load_agents_md;
  out.load_skills = bit->load_skills;
  out.allow_plan_mode = bit->allow_plan_mode;
  out.requires_coding_tools = false;
  out.complete_persona = bit->complete_persona;
  out.include_runtime_context = bit->include_runtime_context;
  out.enable_latest_reminder = bit->enable_latest_reminder;
  out.enable_progress_updates = bit->enable_progress_updates;
  out.allow_tools = bit->allow_tools;
  out.deny_tools = bit->deny_tools;
  out.excluded_skills = bit->excluded_skills;
  out.tool_order = bit->tool_order;
  // 自定义预设默认显式启用 cua_run_code；声明可用 cuaExposedTool 覆盖或关闭
  out.availability = PresetAvailability::Visible;
  out.cua_exposed_tool = "cua_run_code";

  out.order = safeJsonInt(j, "order", 100);
  readLocalizedField(j, "name_zh", "name_en", "name", out.name_zh, out.name_en, out.id);
  readLocalizedField(j, "desc_zh", "desc_en", "description", out.desc_zh, out.desc_en);
  out.base_preset_id = base_id;

  const std::string availability = safeJsonStr(j, "availability");
  if (!availability.empty()) {
    if (availability == "visible") out.availability = PresetAvailability::Visible;
    else if (availability == "legacy") out.availability = PresetAvailability::Legacy;
    else if (availability == "hidden") out.availability = PresetAvailability::Hidden;
    else {
      out.broken_reason = "Invalid 'availability' '" + availability + "' (expected 'visible', 'legacy', or 'hidden').";
      return out;
    }
  }
  if (auto cit = j.find("cuaExposedTool"); cit != j.end()) {
    if (cit->is_boolean() && !cit->get<bool>()) {
      out.cua_exposed_tool.clear();
    } else if (cit->is_string()) {
      const std::string tool = cit->get<std::string>();
      if (tool == "cua" || tool == "cua_run_code") out.cua_exposed_tool = tool;
      else if (tool.empty() || tool == "none" || tool == "off") out.cua_exposed_tool.clear();
      else {
        out.broken_reason = "Invalid 'cuaExposedTool' '" + tool + "' (expected 'cua', 'cua_run_code', or 'none').";
        return out;
      }
    }
  }

  if (auto sit = j.find("system_prompt"); sit != j.end() && sit->is_string()) {
    out.persona_template = sit->get<std::string>();
  } else if (auto pit = j.find("persona"); pit != j.end() && pit->is_string()) {
    out.persona_template = pit->get<std::string>();
  }
  if (auto cit = j.find("contextPolicy"); cit != j.end() && cit->is_object()) {
    out.load_agents_md = safeJsonBool(*cit, "loadAgentsMd", out.load_agents_md);
    out.load_skills = safeJsonBool(*cit, "loadSkills", out.load_skills);
    out.allow_plan_mode = safeJsonBool(*cit, "allowPlanMode", out.allow_plan_mode);
    out.requires_coding_tools = safeJsonBool(*cit, "requiresCodingTools", out.requires_coding_tools);
    out.complete_persona = safeJsonBool(*cit, "completePersona", out.complete_persona);
    out.include_runtime_context = safeJsonBool(*cit, "includeRuntimeContext", out.include_runtime_context);
    out.enable_latest_reminder = safeJsonBool(*cit, "enableLatestReminder", out.enable_latest_reminder);
    out.enable_progress_updates = safeJsonBool(*cit, "enableProgressUpdates", out.enable_progress_updates);
  }
  const std::string exec_mode = safeJsonStr(j, "execution_mode", safeJsonStr(j, "executionMode"));
  if (!exec_mode.empty()) {
    if (exec_mode == "ptc") out.execution_mode = ToolExecutionMode::Ptc;
    else if (exec_mode == "native") out.execution_mode = ToolExecutionMode::Native;
    else {
      out.broken_reason = "Invalid 'execution_mode' '" + exec_mode + "' (expected 'native' or 'ptc').";
      return out;
    }
  }
  out.load_agents_md = safeJsonBool(j, "load_agents_md", out.load_agents_md);
  out.load_skills = safeJsonBool(j, "load_skills", out.load_skills);
  out.allow_plan_mode = safeJsonBool(j, "allow_plan_mode", out.allow_plan_mode);
  out.requires_coding_tools = safeJsonBool(j, "requires_coding_tools", out.requires_coding_tools);
  out.enable_progress_updates = safeJsonBool(j, "enable_progress_updates", out.enable_progress_updates);

  const char* allow_key = j.contains("allow_tools") ? "allow_tools" : (j.contains("allowTools") ? "allowTools" : nullptr);
  if (allow_key != nullptr) {
    if (!j[allow_key].is_array()) {
      out.broken_reason = std::string("'") + allow_key + "' must be an array of tool names.";
      return out;
    }
    out.allow_tools.clear();
    for (const auto& t : j[allow_key]) {
      if (t.is_string() && !t.get_ref<const std::string&>().empty()) {
        out.allow_tools.insert(t.get<std::string>());
      }
    }
  }
  const char* deny_key = j.contains("deny_tools") ? "deny_tools" : (j.contains("denyTools") ? "denyTools" : nullptr);
  if (deny_key != nullptr && j[deny_key].is_array()) {
    for (const auto& t : j[deny_key]) {
      if (t.is_string()) out.deny_tools.insert(t.get<std::string>());
    }
  }
  if (j.contains("toolOrder")) {
    const auto& to = j["toolOrder"];
    if (to.is_null()) {
      out.tool_order.reset();
    } else if (to.is_array()) {
      std::vector<std::string> order;
      bool all_strings = true;
      for (const auto& item : to) {
        if (!item.is_string()) {
          all_strings = false;
          break;
        }
        order.push_back(item.get<std::string>());
      }
      if (!all_strings) {
        out.broken_reason = "'toolOrder' must be null or an array of tool name strings.";
        return out;
      }
      out.tool_order = std::move(order);
      if (auto valid = validateToolOrder(out.tool_order); !valid) {
        out.broken_reason = valid.error().message;
        return out;
      }
    } else {
      out.broken_reason = "'toolOrder' must be null or an array of tool name strings.";
      return out;
    }
  }
  if (j.contains("excluded_skills") && j["excluded_skills"].is_array()) {
    for (const auto& s : j["excluded_skills"]) {
      if (s.is_string()) out.excluded_skills.insert(s.get<std::string>());
    }
  }
  if (out.raw_declaration.empty()) {
    out.raw_declaration = j.dump(2);
  }
  return out;
}

void AgentPresetRegistry::reloadUserPresets(const std::filesystem::path& dsh_home) {
  std::vector<AgentPresetDescriptor> loaded;
  const auto presets_dir = dsh_home / "presets";
  std::error_code ec;
  if (std::filesystem::exists(presets_dir, ec) && std::filesystem::is_directory(presets_dir, ec)) {
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(presets_dir, ec)) {
      if (!entry.is_regular_file(ec)) continue;
      std::string ext = utf::wideToUtf8(entry.path().extension().wstring());
      for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if (ext == ".json") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());

    for (const auto& fp : files) {
      std::ifstream in(compat::toNativeLongPath(fp), std::ios::binary);
      if (!in.is_open()) continue;
      std::ostringstream ss;
      ss << in.rdbuf();
      std::string raw = utf::normalizePipeBytesToUtf8(ss.str());
      const std::string stem = utf::wideToUtf8(fp.stem().wstring());

      nlohmann::json j;
      try {
        j = nlohmann::json::parse(raw);
        if (j.is_object() && !j.contains("id") && isValidPresetId(stem)) {
          j["id"] = stem;
        }
      } catch (const std::exception& ex) {
        AgentPresetDescriptor broken;
        broken.id = isValidPresetId(stem) ? stem : "broken-preset";
        broken.source = PresetSource::UserFile;
        broken.name_zh = stem;
        broken.name_en = stem;
        broken.raw_declaration = std::move(raw);
        broken.broken_reason = std::string("JSON parse error in ") + utf::wideToUtf8(fp.filename().wstring()) + ": " + ex.what();
        loaded.push_back(std::move(broken));
        continue;
      }

      loaded.push_back(parseCustomSpec(j, PresetSource::UserFile, {}, std::move(raw), builtins_));
    }
  }

  std::scoped_lock lk(mu_);
  user_presets_ = std::move(loaded);
}

void AgentPresetRegistry::registerBundlePreset(std::string plugin_id, const nlohmann::json& spec) {
  std::scoped_lock lk(mu_);
  auto parsed = parseCustomSpec(spec, PresetSource::PluginBundle, std::move(plugin_id), spec.dump(2), builtins_);
  bundle_presets_.erase(
      std::remove_if(bundle_presets_.begin(), bundle_presets_.end(),
                     [&](const AgentPresetDescriptor& d) { return d.id == parsed.id; }),
      bundle_presets_.end());
  bundle_presets_.push_back(std::move(parsed));
}

void AgentPresetRegistry::unregisterBundlePresets(std::string_view plugin_id) {
  std::scoped_lock lk(mu_);
  bundle_presets_.erase(
      std::remove_if(bundle_presets_.begin(), bundle_presets_.end(),
                     [&](const AgentPresetDescriptor& d) { return d.owner_plugin_id == plugin_id; }),
      bundle_presets_.end());
}

std::vector<AgentPresetDescriptor> AgentPresetRegistry::listAll(bool include_coding_only) const {
  std::scoped_lock lk(mu_);
  // 仅健康的自定义预设允许按覆盖语义替换同名内置预设；损坏文件独立展示在「自定义」分组而不破坏内置预设可用性
  std::unordered_set<std::string> overridden_ids;
  for (const auto& u : user_presets_) {
    if (!u.isBroken()) overridden_ids.insert(u.id);
  }
  for (const auto& b : bundle_presets_) {
    if (!b.isBroken()) overridden_ids.insert(b.id);
  }

  std::vector<AgentPresetDescriptor> builtins_out;
  for (const auto& b : builtins_) {
    if (overridden_ids.contains(b.id)) continue;
    if (!include_coding_only && b.requires_coding_tools) continue;
    builtins_out.push_back(b);
  }
  std::sort(builtins_out.begin(), builtins_out.end(),
            [](const AgentPresetDescriptor& a, const AgentPresetDescriptor& b) {
              return a.order != b.order ? (a.order < b.order) : (a.id < b.id);
            });

  std::vector<AgentPresetDescriptor> customs_out;
  for (const auto& p : bundle_presets_) {
    if (!include_coding_only && p.requires_coding_tools) continue;
    customs_out.push_back(p);
  }
  for (const auto& u : user_presets_) {
    customs_out.erase(
        std::remove_if(customs_out.begin(), customs_out.end(),
                       [&](const AgentPresetDescriptor& x) { return x.id == u.id; }),
        customs_out.end());
    if (!include_coding_only && u.requires_coding_tools) continue;
    customs_out.push_back(u);
  }
  std::sort(customs_out.begin(), customs_out.end(),
            [](const AgentPresetDescriptor& a, const AgentPresetDescriptor& b) {
              return a.order != b.order ? (a.order < b.order) : (a.id < b.id);
            });

  builtins_out.insert(builtins_out.end(),
                      std::make_move_iterator(customs_out.begin()),
                      std::make_move_iterator(customs_out.end()));
  return builtins_out;
}

std::optional<AgentPresetDescriptor> AgentPresetRegistry::find(std::string_view raw_id) const {
  const std::string id = normalizePresetId(raw_id);
  const auto all = listAll(true);
  auto it = std::find_if(all.begin(), all.end(), [&](const AgentPresetDescriptor& d) { return d.id == id; });
  if (it != all.end()) return *it;
  // 无自定义 cordis 声明时，cordis 作为 standard 别名解析
  if (id == "cordis") {
    auto standard = std::find_if(all.begin(), all.end(), [&](const AgentPresetDescriptor& d) { return d.id == "standard"; });
    if (standard != all.end()) return *standard;
  }
  return std::nullopt;
}

bool AgentPresetRegistry::isHealthySelectable(std::string_view raw_id, bool coding_tools_enabled) const {
  auto d = find(raw_id);
  if (!d.has_value() || d->isBroken()) return false;
  if (!coding_tools_enabled && d->requires_coding_tools) return false;
  return true;
}

bool AgentPresetRegistry::isOffered(std::string_view raw_id,
                                    bool coding_tools_enabled,
                                    bool legacy_enabled,
                                    bool chat_enabled,
                                    bool chat_is_default) const {
  // 别名不是可选项：只有显式声明的 cordis 才参与可见性；无声明时保留给解析与恢复
  const std::string id = normalizePresetId(raw_id);
  const auto all = listAll(true);
  auto it = std::find_if(all.begin(), all.end(), [&](const AgentPresetDescriptor& d) { return d.id == id; });
  if (it == all.end()) return false;
  if (!coding_tools_enabled && it->requires_coding_tools) return false;
  if (it->availability == PresetAvailability::Hidden) return false;
  if (it->availability == PresetAvailability::Legacy && !legacy_enabled) return false;
  // 内置聊天模式默认隐藏，进入默认或首次使用/显式开启后显示
  if (it->isBuiltIn() && it->id == "chat" && !chat_enabled && !chat_is_default) return false;
  return true;
}

std::vector<AgentPresetDescriptor> AgentPresetRegistry::listOffered(bool coding_tools_enabled,
                                                                    bool legacy_enabled,
                                                                    bool chat_enabled,
                                                                    bool chat_is_default) const {
  std::vector<AgentPresetDescriptor> out;
  for (auto& d : listAll(coding_tools_enabled)) {
    if (d.availability == PresetAvailability::Hidden) continue;
    if (d.availability == PresetAvailability::Legacy && !legacy_enabled) continue;
    if (d.isBuiltIn() && d.id == "chat" && !chat_enabled && !chat_is_default) continue;
    out.push_back(std::move(d));
  }
  return out;
}

std::string AgentPresetRegistry::cuaExposedTool(std::string_view raw_id) const {
  // 无预设的 Agent 保持原有 cua_run_code 入口
  if (raw_id.empty()) return "cua_run_code";
  if (auto d = find(raw_id); d.has_value()) {
    if (!d->isBroken()) return d->cua_exposed_tool;
    return {};
  }
  // 未知自定义预设（含历史 cua-mcp）沿用自定义预设默认
  return "cua_run_code";
}

std::string AgentPresetRegistry::resolveEffectiveDefault(std::string_view configured_default,
                                                         bool coding_tools_enabled,
                                                         bool legacy_enabled,
                                                         std::string_view deployment_default,
                                                         bool chat_enabled) const {
  // 依次尝试已保存默认、部署默认与智能体模式；聊天模式作为候选自身视为默认而可见
  for (const std::string_view candidate : {configured_default, deployment_default, std::string_view{"ptc"}}) {
    if (candidate.empty()) continue;
    auto d = find(candidate);
    if (!d.has_value() || d->isBroken()) continue;
    if (isOffered(d->id, coding_tools_enabled, legacy_enabled, /*chat_enabled=*/false, d->id == "chat")) return d->id;
  }
  const auto avail = listAll(coding_tools_enabled);
  for (const auto& d : avail) {
    if (!d.isBroken() && d.availability == PresetAvailability::Visible && !(d.isBuiltIn() && d.id == "chat")) {
      return d.id;
    }
  }
  // Chat 是唯一可见模式时必须回退到 Chat，而不是隐藏的传统模式
  if (isOffered("chat", coding_tools_enabled, legacy_enabled, chat_enabled, /*chat_is_default=*/false)) return "chat";
  // 关闭代码工具且传统模式未开启时，可见候选为空：回退仍健康可选的传统模式，再回退智能体模式
  if (isHealthySelectable("standard", coding_tools_enabled)) return "standard";
  if (isHealthySelectable("ptc", coding_tools_enabled)) return "ptc";
  return "ptc";
}

ResolvedSessionPreset AgentPresetRegistry::resolveForSession(std::string_view preset_id,
                                                             std::string_view model_name) const {
  const std::string norm = normalizePresetId(preset_id);
  auto desc = find(norm);
  if (!desc.has_value() || desc->isBroken()) {
    std::scoped_lock lk(mu_);
    if (!builtins_.empty()) desc = builtins_.front();
  }

  ResolvedSessionPreset res;
  if (!desc.has_value()) {
    res.system_prompt = "You are a coding agent.";
    return res;
  }
  res.id = desc->id;
  const std::string effective_model = model_name.empty() ? "DeepSeek" : std::string(model_name);
  res.system_prompt = replaceAllPlaceholder(desc->persona_template, "{{model}}", effective_model);
  res.execution_mode = desc->execution_mode;
  res.tool_filter.allow_only = desc->allow_tools;
  res.tool_filter.deny = desc->deny_tools;
  res.load_agents_md = desc->load_agents_md;
  res.load_skills = desc->load_skills;
  res.allow_plan_mode = desc->allow_plan_mode;
  res.complete_persona = desc->complete_persona;
  res.include_runtime_context = desc->include_runtime_context;
  res.enable_latest_reminder = desc->enable_latest_reminder;
  res.enable_progress_updates = desc->enable_progress_updates;
  res.tool_order = desc->tool_order;
  res.excluded_skills = desc->excluded_skills;
  return res;
}

std::string AgentPresetRegistry::displayName(std::string_view preset_id, bool english) const {
  const std::string norm = normalizePresetId(preset_id);
  if (auto d = find(norm)) {
    return english ? d->name_en : d->name_zh;
  }
  return std::string(preset_id.empty() ? (english ? "Agent mode" : "智能体模式") : preset_id);
}

std::string AgentPresetRegistry::displayDescription(std::string_view preset_id, bool english) const {
  const std::string norm = normalizePresetId(preset_id);
  if (auto d = find(norm)) {
    return english ? d->desc_en : d->desc_zh;
  }
  return {};
}

std::string AgentPresetRegistry::builtinDshDocSkillMarkdown(const std::filesystem::path& dsh_home) {
  const std::string home_u8 = utf::wideToUtf8(dsh_home.generic_wstring());
  const DetectedDevPaths dev = detectLocalPluginDevPaths();
  std::ostringstream doc;
  doc << "---\n"
      << "name: dsh-doc\n"
      << "description: Official guide for authoring custom Agent Presets, Skills, QuickJS Script Plugins, and Native C++20 `.dshn` Plugins in DSH-N.\n"
      << "---\n\n"
      << "# DSH-N Customization Guide — Script & Native Plugins, UI Slots, Hooks & Presets (`dsh-doc`)\n\n"
      << "## Environment Paths (Strict Original-DSH Isolation)\n"
      << "- Active `$DSH_HOME`: `" << home_u8 << "`\n"
      << "- Installed external plugins directory: `" << home_u8 << "/plugins/<plugin-id>/`\n"
      << "- Isolated DSH-N plugin data directory (env `DSH_PLUGIN_DATA_DIR`): `" << home_u8 << "/dsh-native/plugin-data/<plugin-id>/`\n"
      << "- **Zero-pollution rule**: Never modify `$DSH_HOME/storages/workspace.json`, `$DSH_HOME/profiles/desktop/cordis.patch.yml`, or `$DSH_HOME/plugin-data/`.\n"
      << "- Session logs directory: `" << home_u8 << "/sessions/<projectKey>/session-<uuid>/session.v4.jsonl.zstd` (multi-frame Zstd JSONL)\n";
  if (!dev.cli_path.empty()) doc << "- Local `dsh_cli` binary: `" << dev.cli_path << "`\n";
  if (!dev.sdk_include.empty()) doc << "- Header-only C++ Plugin SDK include: `" << dev.sdk_include << "` (`<dsh_sdk/plugin_app.hpp>`, `<dsh_sdk/session_reader.hpp>`)\n";
  if (!dev.third_party_include.empty()) doc << "- Third-party headers (`nlohmann/json.hpp`, `zstd/zstd.h`): `" << dev.third_party_include << "`\n";
  if (!dev.zstd_lib.empty()) doc << "- Static `libzstd` library: `" << dev.zstd_lib << "`\n";

  doc << "\n## 1. Dual-Track Plugin Runtimes (Zero Node.js)\n"
      << "DSH-N supports two primary code runtimes sharing the same capability contract, native UI slots, WebView gateway, and Agent hooks:\n"
      << "1. **`runtime.type = \"script\"` (Recommended for Creator Mode)**: Built-in `quickjs-ng` sandbox (`runtime.entry`, e.g. `index.js`). Cross-platform, zero compile step, instant hot-reload via `dshn_plugin_dev`, 32MB memory cap + 1s infinite-loop interrupt.\n"
      << "2. **`runtime.type = \"native\"`**: Pure C++20 native binary (`runtime.binaries.win-x64` under `bin/`), full-duplex Stdio NDJSON JSON-RPC 2.0. Best for heavy compute, large `.jsonl.zstd` indexing, or OS APIs.\n"
      << "3. Pure declarative bundles (omit `runtime`): Skills, prompt slash commands, custom presets, static WebView pages.\n\n"
      << "### Choosing the Right UI Surface\n"
      << "- **Simple native UI contributions** (menus, header bars, badges, workspace marks, actions, corner overlays, workspace/session groups): **script runtime + declarative native slots** via `dsh.slots.register` (dynamic, priority/order/scope) or `dsh.slots.contribute` (legacy snapshot fields). Lowest overhead and hot-reloadable.\n"
      << "- **Plugin-owned full page / dashboard / complex custom web UI**: **PluginUiGateway** `web/*.html` via `ui.nav_pages` / overlays, using `window.dsh.invoke` and `window.dsh.onEvent` (theme.css + bridge.js auto-injected).\n"
      << "- **Heavy compute / native OS APIs / large log indexing**: choose `runtime.type = \"native\"` (C++20 SDK); UI can still use native slots or the WebView gateway.\n"
      << "- **React component slots**: **React Slot Surface** (React 19.3.1 over WebView2). Call `dsh.slots.register({ name: 'surface.plugin.page', id, order?, locale?, props? }, 'panel.js')` — second argument is an ESM module path relative to `ui.web_root` (default `web`), and the module can import the shared `react`, `react-dom/client`, `react/jsx-runtime`. Components receive `props`, `slot`, `entry`, `locale`, `t`, and `intent(action, payload)`; intent calls arrive in `dsh.slots.onAction(slot, action, payload)`. Open DSH-N Desktop → Plugin page → Add plugin → Slots (插件页 → 添加插件 → 插槽) for `surface.plugin.page`, or Settings → Plugin settings (设置 → 插件设置) for `settings.section` list entries; both use the shared SlotBroker/SlotSurface and single-file ESM modules.\n\n"
      << "### Creator Mode Closed-Loop Tools\n"
      << "- **`dshn_plugin_inspect`** (read-only): Query live runtime capabilities, Host API methods, native UI slots, Agent hooks, `--dsh-*` theme variables, and installed plugin states.\n"
      << "- **`dshn_plugin_dev`** (approval-gated): `validate` (`dir`), `install_or_reload` (`dir`, hot-reloads cleanly on Windows), `logs` (`plugin_id`), `enable`, `disable`, `uninstall`.\n\n"
      << "## 2. QuickJS Script Plugin API (`runtime.type = \"script\"`)\n"
      << "All `dsh.host.*` calls are **async Promises** (never block the Actor thread). Example `plugin.json` + `index.js`:\n"
      << "```json\n"
      << "{\n"
      << "  \"id\": \"my-script-plugin\",\n"
      << "  \"name\": \"示例脚本插件\",\n"
      << "  \"name_en\": \"Demo Script Plugin\",\n"
      << "  \"version\": \"1.0.0\",\n"
      << "  \"runtime\": {\n"
      << "    \"type\": \"script\",\n"
      << "    \"entry\": \"index.js\",\n"
      << "    \"capabilities\": [\"ui_contributions\", \"ui_rpc\", \"host_ui\", \"host_sessions\", \"storage_kv\", \"mcp_tools\", \"commands_dynamic\"],\n"
      << "    \"subscribe_events\": [\"active_session_changed\", \"workspaces_changed\"],\n"
      << "    \"hooks\": [\"before_step\"]\n"
      << "  },\n"
      << "  \"ui\": {\n"
      << "    \"web_root\": \"web\",\n"
      << "    \"nav_pages\": [{ \"page_id\": \"demo-page\", \"title_zh\": \"示例页\", \"title_en\": \"Demo\", \"entry\": \"index.html\", \"default_pinned\": false }],\n"
      << "    \"overlays\": [{ \"overlay_id\": \"quick-panel\", \"title_zh\": \"快捷浮窗\", \"entry\": \"overlay.html\", \"width\": 720, \"height\": 520 }],\n"
      << "    \"menus\": [{ \"menu_id\": \"pin-note\", \"slot\": \"session.context\", \"label_zh\": \"标记会话\", \"label_en\": \"Mark Session\", \"when\": \"!session.archived\", \"order\": 20 }]\n"
      << "  },\n"
      << "  \"commands\": [{ \"name\": \"hello\", \"summary_zh\": \"动态示例命令\", \"dynamic\": true }]\n"
      << "}\n"
      << "```\n"
      << "```js\n"
      << "// Global API inside QuickJS sandbox:\n"
      << "// dsh.pluginId, dsh.config, dsh.theme ('light'|'dark'), dsh.lang ('zh'|'en'), console.log/warn/error\n"
      << "dsh.slots.contribute({\n"
      << "  headerBar: { priority: 10, items: [{ id: 't1', title: 'Main', active: true, closable: false }] },\n"
      << "  cornerOverlays: [{ id: 'todo', title: 'Tasks', badge: '1/2', items: [{ id: '1', text: 'Build UI', status: 'done' }] }],\n"
      << "  sessionBadges: { 'sess-1': [{ icon: 'star', color: '#f59e0b', tooltip: 'Priority' }] },\n"
      << "  actions: [{ id: 'quick', slot: 'composer', labelZh: '快捷', labelEn: 'Quick', icon: 'sparkle', actionId: 'quick_click' }]\n"
      << "});\n"
      << "dsh.slots.onAction(async (slot, action, payload) => {\n"
      << "  const pick = await dsh.host.showQuickPick({ title: 'Choose', items: [{ id: 'a', label: 'Option A' }] });\n"
      << "  if (!pick.cancelled) dsh.host.toast('Picked ' + pick.selectedId, 'info');\n"
      << "});\n"
      << "dsh.ui.handle('getState', async () => await dsh.host.kvGet('state'));\n"
      << "dsh.tools.add({ name: 'ping', description: 'Ping script plugin', readOnly: true }, (args) => ({ pong: true, args }));\n"
      << "dsh.commands.add('hello', (inv) => ({ kind: 'handled', message: 'Hello ' + inv.args }));\n"
      << "dsh.hooks.add('before_step', (ctx) => ({ tailReminders: ['Keep answers concise.'] }));\n"
      << "dsh.on('host_event', (topic, payload) => { /* workspaces_changed / active_session_changed / active_page_changed */ });\n"
      << "```\n"
      << "- **Host Promise helpers on `dsh.host` & return shapes**:\n"
      << "  - Storage (`storage_kv`): `kvGet(key)` -> `{ found, value }`, `kvSet(key, val)` -> `{ ok }`, `kvDelete(key)` -> `{ ok, removed }`, `kvKeys()` -> `{ keys }`.\n"
      << "  - Sessions (`host_sessions`): `listSessions(filter)` -> `{ sessions, activeSessionId }`, `getActiveSession()` -> `{ sessionId, title, cwd, workspaceKey, preset, running }`, `openSession(sessionId)` -> `{ ok }`, `createSession(workspacePath)`, `archiveSession(id, bool)`, `pinSession(id, bool)`, `renameSession(id, title)`, `emitPluginEvent(id, name, data)`.\n"
      << "  - Workspaces (`host_workspaces`): `listWorkspaces()` -> `{ workspaces, workspaceSnapshotReady, activeWorkspacePath, activeWorkspaceKey }`, `addWorkspace(kind, opts)`, `renameWorkspace(key, name)`, `removeWorkspace(key)`, `reorderWorkspace(src, dst, after)`, `revealWorkspace(path)`, `openWorkspaceInApp(appId, path)`.\n"
      << "  - UI (`host_ui`): `showQuickPick(spec)` -> `{ cancelled, selectedId?, actionId? }`, `showFormModal(spec)` -> `{ cancelled, values? }`, `showConfirm(spec)` -> `{ cancelled, confirmed }`, `toast(msg, tone, { actionLabel, actionId, actionPayload })`, `emitUiEvent(topic, payload)`, `navigatePage`, `openDockTab`, `openOverlay`, `openExternal`, `openFile`, `saveFile`.\n\n"
      << "## 3. Native UI Slots, Host Event Schemas, Modals & Agent Hooks Contract\n"
      << "- **9 registered native slots** (`dsh.slots.register({ name, id, ...item })` — a single options object; no second argument; returns a disposer. Authoritative list via `dshn_plugin_inspect` / `dsh.host.listDeclaredSlots()`): `composer.actions`, `message.actions`, `conversation.session.panel.activity.item.actions` (keyed), `sidebar.workspaces.header.action`, `chat.corner_overlay`, `chat.header_bar`, `sidebar.session.badges`, `workspace.mark`, `sidebar.workspace_groups`. Registration returns a disposer; `dsh.slots.inject(name, fn)` runs immediately for declared slots and throws a normal Error for unknown names (LIFO disposers supported).\n"
      << "- **Legacy snapshot fields** (pushed via `dsh.slots.contribute(payload)` or `notifications/dsh/contribution_changed`):\n"
      << "  1. `sidebarGroups`: named mode `plugin:<pluginId>:<modeId>` with tree/drill view, cold-cache hydration, `actionSeq`/`ackedActionSeq` optimistic drag.\n"
      << "  2. `menus`: slots `workspace.context`, `session.context`, `sidebar.header_add`, `sidebar.view_options` with 0ms local `when` expressions (`workspace.isLocal`, `workspace.isRemote`, `workspace.grouped`, `session.archived`, `session.pinned`, `!`, `&&`, `||`).\n"
      << "  3. `headerBar`: `{ priority, items: [{ id, title, icon, status ('running'|'idle'|''), running, dotColor, badge, tooltip, active, closable }], trailingActions: [{ id, label, icon, tooltip }] }`. Emits `slot_action(slot='chat.header_bar', action='tab_click'|'tab_close'|'trailing_action', payload={ id })`.\n"
      << "  4. `cornerOverlays`: `[{ id, title, summary, badge, icon, collapsed, items: [{ id, text, status ('pending'|'in_progress'|'done'|'failed'), detail }], actions: [{ id, label, icon, tooltip }] }]`. Emits `slot_action(slot='chat.corner_overlay', action='item_click'|'action_click', payload={ overlayId, itemId|actionId })`.\n"
      << "  5. `sessionBadges`: `{ [sessionId]: [{ icon, color, tooltip }] }` (up to 2 per row).\n"
      << "  6. `actions`: dynamic `composer` / `message` toolbar buttons (`actionId` -> `slot_action`, `active`, `disabled`).\n"
      << "- **React Slot Surface**: all 153 declared React slots accept a component module as the 2nd argument of `dsh.slots.register` (`ui_contributions` required; toast/host UI actions need `host_ui`). `surface.plugin.page` renders in Plugin page → Add plugin → Slots (插件页 → 添加插件 → 插槽), `settings.section` as its own navigation row in Settings (titled by the entry's title/label), and the other 151 slots render in main-UI seats named after their slot (e.g. `conversation.input.right` in the composer, `conversation.chat.turnTail` in the chat area, `settings.general.item` in Settings → General, `plugins.item` in the plugin manager). The module is plain ESM `.js` — no JSX syntax, use `React.createElement` or `jsx` from `react/jsx-runtime`; list authoritative names via `dshn_plugin_inspect` (`reactSlots`) or `dsh.host.listDeclaredSlots()`. `dsh.host.toast` works in `dsh.slots.onAction`.\n"
      << "- **Additional Host APIs (use `dshn_plugin_inspect` for exact methods/return shapes)**: `dsh.host.getSessionEvents(sessionId, { afterSeq?, limit? })`, `getHostEventSnapshot(topic)`, `listDeclaredSlots()`, `searchSessions(query)`, `getTheme()`, `getLocale()`, `openSettings(section?)` (no arg opens General; built-in ids `account`/`models`/`presets`/`ssh`/`general` or a registered `settings.section` id; an unknown id rejects with a structured `settings/section-not-found` error without changing the page), `clipboard.readText()/writeText(text)`. `workspaceFiles` requires `host_workspaces`; theme/locale/openSettings/clipboard require `host_ui`.\n"
      << "  - `workspaceFiles.scopeOf(sessionId, signal?)` returns `{ sessionId, roots }` where `roots` are the Session authorized `{ host, rootDir }` bindings (`host` is `{ kind: \"local\" }` or `{ kind: \"exec-host\", id }`).\n"
      << "  - `workspaceFiles.list(sessionId, location, signal?)`, `stat(sessionId, location, signal?)`, `read(sessionId, location, range, signal?)`, `readBytes(sessionId, location, options, signal?)`, `search(sessionId, location, request, signal?)`: `location` is `{ path, hostId? }` (absolute path on the Session host or named exec host); `range` is `{ offset?, limit? }`; `options` is `{ range?, baseFile? }`; `request` carries `{ query, ... }` search filters.\n"
      << "- **Host Events (`dsh.on('host_event', (topic, payload) => ...)`, auto-replayed on boot/reload for subscribed topics)**:\n"
      << "  - `workspaces_changed`: `{ workspaces: [{ id, path, pathKey, name, isRemote, sessionCount, activeCount, runningCount, ... }], workspaceSnapshotReady, activeWorkspacePath, activeWorkspaceKey }`\n"
      << "  - `active_session_changed`: `{ sessionId, title, cwd, workspaceKey, preset, running }`\n"
      << "  - `session_lifecycle`: `{ sessions: [{ id, title, cwd, workspaceKey, running, pinned, archived, unread, failed, preset }], activeSessionId }`\n"
      << "  - `active_page_changed`: `{ page, pluginPageId }`\n"
      << "- **Custom Tool Cards**: Return structured `meta` from a tool or `after_tool` hook with `{ cardType: \"plugin_card\", title, subtitle, badge, fields: [{ label, value }], actions: [{ label, actionId, payload }] }` or `{ cardType: \"plugin_webview\", pluginId, entry, height }`.\n"
      << "- **Agent Hooks (`agent_hooks`)**: `session.bootstrap`, `step.prepare` (`before_step`, KV-cache safe: only `tailReminders` & `injectedUserMessages`), `tool.pre_execute` (`before_tool`, monotonic `deny`/`ask_user` only), `tool.post_execute` (`after_tool`), `turn.stopping` (`turn_stopping`). Enforced 3s timeout & 3-consecutive-failure circuit breaker.\n\n"
      << "## 4. Pure Native C++20 SDK (`runtime.type = \"native\"`)\n"
      << "Plugins communicate with DSH-N over full-duplex Stdio NDJSON JSON-RPC 2.0 (NEVER bind an HTTP port inside the plugin!).\n"
      << "```cpp\n"
      << "#include <dsh_sdk/plugin_app.hpp>\n"
      << "#include <dsh_sdk/session_reader.hpp> // optional: discoverSessions(), readSessionLogLines()\n"
      << "dsh::sdk::PluginApp app(\"my-plugin\", \"1.0.0\");\n"
      << "app.onInitialize([&](const dsh::sdk::InitInfo& info) { /* fast (<100ms); heavy work on background thread */ });\n"
      << "app.onSlotAction([&](const std::string& slot, const std::string& action, const nlohmann::json& p) { /* runs on worker pool */ });\n"
      << "app.onHostEvent([&](const std::string& topic, const nlohmann::json& p) { /* subscribed host snapshots */ });\n"
      << "app.addTool({\"my_tool\", \"Description\", schema_json, true}, [&](const nlohmann::json& args) { return \"ok\"; });\n"
      << "app.addUiMethod(\"dashboard\", [&](const nlohmann::json& params) -> nlohmann::json { return {{\"ok\", true}}; });\n"
      << "app.emitContribution({{\"headerBar\", ...}}); // push native slot snapshots\n"
      << "return app.run(4);\n"
      << "```\n"
      << "- `runtime.binaries` paths MUST stay inside `bin/` (no `..`). Supported platform keys: `win-x64`, `linux-x64`.\n\n"
      << "## 5. Unified Desktop UI Gateway & Frontend Bridge (`web/*.html`)\n"
      << "DSH-N Desktop serves `web/` over a loopback gateway and auto-injects `/__dsh/theme.css` + `/__dsh/bridge.js`:\n"
      << "- Backend RPC: `const data = await window.dsh.invoke('method', params);`\n"
      << "- Live SSE events: `window.dsh.onEvent('topic', (payload) => ...);` and `window.dsh.onEvent('dsh/ui_context', ({ theme, lang }) => ...);`\n"
      << "- Context: `window.dsh.context` (`{ pluginId, theme, lang }`).\n"
      << "- Theme CSS variables: `var(--dsh-bg-canvas)`, `var(--dsh-bg-surface)`, `var(--dsh-bg-sidebar)`, `var(--dsh-bg-subtle)`, `var(--dsh-bg-hover)`, `var(--dsh-bg-elevated)`, `var(--dsh-text-primary)`, `var(--dsh-text-secondary)`, `var(--dsh-text-muted)`, `var(--dsh-border-card)`, `var(--dsh-border-hairline)`, `var(--dsh-accent)`, `var(--dsh-accent-soft)`, `var(--dsh-success)`, `var(--dsh-warning)`, `var(--dsh-danger)`.\n\n"
      << "## 6. Packaging & Distribution CLI\n"
      << "1. Validate & hot-reload live with `dshn_plugin_dev` (`validate` -> `install_or_reload` -> `logs`).\n"
      << "2. Pack shareable archive: `<dsh_cli> --plugins pack <package_dir> -o <output.dshn>`\n"
      << "3. Inspect archive: `<dsh_cli> --plugins inspect <output.dshn>`\n"
      << "4. Install via CLI: `<dsh_cli> --plugins install <output.dshn>`\n\n"
      << "## 7. Creating or Overriding an Agent Preset\n"
      << "Write a UTF-8 JSON file at `" << home_u8 << "/presets/<id>.json` with `id`, `name_zh`, `name_en`, `desc_zh`, `desc_en`, `base` (`standard` | `ptc` | `chat` | `minimal`), `system_prompt`, optional `allow_tools` / `deny_tools`, `load_agents_md`, `load_skills`, `allow_plan_mode`, `availability`, `cuaExposedTool`.\n";
  return doc.str();
}

std::optional<std::string> AgentPresetRegistry::findBuiltinVirtualSkillMarkdown(
    std::string_view skill_name,
    const std::filesystem::path& dsh_home) {
  if (skill_name == "dsh-doc") {
    return builtinDshDocSkillMarkdown(dsh_home);
  }
  if (skill_name == "office") {
    return "---\n"
           "name: office\n"
           "description: Inspect, render, convert, and recalculate Office documents and PDFs.\n"
           "---\n\n"
           "# Office Document Suite (`office`)\n\n"
           "Loading this skill unlocks three specialized document tools starting on the next step:\n"
           "1. `document_render({ input, pages?, sheet?, range?, dpi? })`: Render selected 1-based pages/slides of `.pdf/.docx/.doc/.odt/.pptx/.ppt/.odp/.xlsx/.xls/.ods` into visual images for layout inspection (requires an image-capable model).\n"
           "2. `document_convert({ input, format, sheet? })`: Convert Word (`pdf|docx|odt|txt`), Excel (`pdf|xlsx|ods|csv`), or PowerPoint (`pdf|pptx|odp`) into an isolated temporary file under `$DSH_HOME/office-kit/outputs/`. Copy the returned `file` path into the workspace if the user requested a workspace file.\n"
           "3. `document_recalculate({ input, format })`: Recalculate all spreadsheet formulas (`xlsx|xls|ods`) and write a refreshed workbook to `$DSH_HOME/office-kit/outputs/`.\n\n"
           "## Workflow Best Practices\n"
           "- Never overwrite the user's input file unless explicitly requested.\n"
           "- After producing final deliverables (`.pdf`, `.xlsx`, `.docx`, `.pptx`, `.csv`), call `present({ files: [{ path, description }] })` once at the end of your turn so the user can open and preview them directly in the Workbench.\n";
  }
  return std::nullopt;
}

}  // namespace dsh::agent
