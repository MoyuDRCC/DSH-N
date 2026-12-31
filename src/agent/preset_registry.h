#pragma once

#include "agent/tool.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dsh::agent {

enum class PresetSource : uint8_t { BuiltIn = 0, UserFile = 1, PluginBundle = 2 };

// 预设在新任务选择器中的可见性：标准模式默认隐藏于「高级设置」之后，极简模式始终隐藏
enum class PresetAvailability : uint8_t { Visible = 0, Legacy = 1, Hidden = 2 };

struct AgentPresetDescriptor {
  std::string id;
  PresetSource source = PresetSource::BuiltIn;
  std::string owner_plugin_id;
  int order = 100;
  PresetAvailability availability = PresetAvailability::Visible;
  // 当前预设显式启用的 CUA 工具名（"cua" | "cua_run_code"；空表示不启用）
  std::string cua_exposed_tool;

  std::string name_zh;
  std::string name_en;
  std::string desc_zh;
  std::string desc_en;

  std::string base_preset_id;
  std::string persona_template;
  ToolExecutionMode execution_mode = ToolExecutionMode::Native;
  bool load_agents_md = true;
  bool load_skills = true;
  bool allow_plan_mode = true;
  bool requires_coding_tools = false;
  bool complete_persona = false;        // true 时仅输出独占人设，不附加默认身份/工具使用段（minimal/chat）
  bool include_runtime_context = true;  // false 时不注入 runtime-context 环境快照（chat）
  bool enable_latest_reminder = false;  // true 时在含人类输入的步骤追加 latest-reminder（chat）
  bool enable_progress_updates = false; // true 时注入 behavior:progress-updates 阶段汇报指引（standard）

  std::unordered_set<std::string> allow_tools;
  std::unordered_set<std::string> deny_tools;
  std::unordered_set<std::string> excluded_skills;

  // 预设级 toolOrder：nullopt 表示未配置或显式 null（不覆盖全局 system-prompt.toolOrder）
  std::optional<std::vector<std::string>> tool_order;

  std::string raw_declaration;
  std::string broken_reason;

  bool isBuiltIn() const noexcept { return source == PresetSource::BuiltIn; }
  bool isBroken() const noexcept { return !broken_reason.empty(); }
};

struct ResolvedSessionPreset {
  std::string id = "ptc";
  std::string system_prompt;
  ToolExecutionMode execution_mode = ToolExecutionMode::Native;
  ScopedToolFilter tool_filter;
  bool load_agents_md = true;
  bool load_skills = true;
  bool allow_plan_mode = true;
  bool complete_persona = false;
  bool include_runtime_context = true;
  bool enable_latest_reminder = false;
  bool enable_progress_updates = false;
  std::optional<std::vector<std::string>> tool_order;
  std::unordered_set<std::string> excluded_skills;
};

// Agent 预设注册表：同源管理内置预设、$DSH_HOME/presets/*.json 用户预设与外部插件包预设
class AgentPresetRegistry {
public:
  AgentPresetRegistry();

  static AgentPresetRegistry& shared();
  static std::string normalizePresetId(std::string_view raw_id);

  // 重新扫描 $DSH_HOME/presets/*.json 用户自定义预设（保留损坏文件的诊断信息）
  void reloadUserPresets(const std::filesystem::path& dsh_home);

  // 由外部插件包激活/停用时挂载或卸载包内预设
  void registerBundlePreset(std::string plugin_id, const nlohmann::json& spec);
  void unregisterBundlePresets(std::string_view plugin_id);

  // 获取完整预设列表（先内置后自定义，按 order 与 id 稳定排序；包含隐藏与旧版预设）
  std::vector<AgentPresetDescriptor> listAll(bool include_coding_only = true) const;
  // 选择器与设置页可见列表：按可用性与 Chat/传统模式开关统一裁剪
  std::vector<AgentPresetDescriptor> listOffered(bool coding_tools_enabled,
                                                 bool legacy_enabled,
                                                 bool chat_enabled,
                                                 bool chat_is_default) const;
  bool isOffered(std::string_view raw_id,
                 bool coding_tools_enabled,
                 bool legacy_enabled,
                 bool chat_enabled,
                 bool chat_is_default) const;
  std::optional<AgentPresetDescriptor> find(std::string_view id) const;
  bool isHealthySelectable(std::string_view id, bool coding_tools_enabled = true) const;
  // 当前预设允许暴露的 CUA 工具名；无预设或未知自定义预设沿用 cua_run_code
  std::string cuaExposedTool(std::string_view raw_id) const;

  // 解析有效的新任务默认预设：selectedDefault → 部署默认 → ptc，均不可见时取首个可见健康项
  std::string resolveEffectiveDefault(std::string_view configured_default,
                                      bool coding_tools_enabled = true,
                                      bool legacy_enabled = false,
                                      std::string_view deployment_default = {},
                                      bool chat_enabled = false) const;

  // 解析会话绑定预设的人设提示词（替换 {{model}}）、工具过滤器与上下文开关
  ResolvedSessionPreset resolveForSession(std::string_view preset_id, std::string_view model_name) const;

  // 解析任意会话头记录的预设显示名称与描述（兼容历史 cordis / ptc / 已删除自定义预设）
  std::string displayName(std::string_view preset_id, bool english) const;
  std::string displayDescription(std::string_view preset_id, bool english) const;

  // 内置虚拟技能（dsh-doc / office / official-plugins / personalized-pages）的正文生成
  static std::string builtinDshDocSkillMarkdown(const std::filesystem::path& dsh_home);
  static std::optional<std::string> findBuiltinVirtualSkillMarkdown(
      std::string_view skill_name,
      const std::filesystem::path& dsh_home);

private:
  static std::vector<AgentPresetDescriptor> buildBuiltInPresets();
  static AgentPresetDescriptor parseCustomSpec(const nlohmann::json& j,
                                               PresetSource src,
                                               std::string owner_plugin,
                                               std::string raw_text,
                                               const std::vector<AgentPresetDescriptor>& builtins);

  mutable std::mutex mu_;
  std::vector<AgentPresetDescriptor> builtins_;
  std::vector<AgentPresetDescriptor> user_presets_;
  std::vector<AgentPresetDescriptor> bundle_presets_;
};

}  // namespace dsh::agent
