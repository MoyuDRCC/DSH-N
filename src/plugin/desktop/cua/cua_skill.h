#pragma once

#include "plugin/desktop/cua/cua_types.h"

#include <string>
#include <string_view>

namespace dsh::plugin::cua {

// 返回内置 computer-use 技能正文
std::string_view builtinComputerUseSkillMarkdown() noexcept;

// 返回 skill 索引条目描述（仅当 CUA 插件激活时注入会话技能目录）
std::string_view builtinComputerUseSkillDescription() noexcept;

// 渐进披露且关闭 offer_skill 时：技能只提供 API 参考、初始化与平台规则
std::string_view builtinComputerUseApiOnlySkillDescription() noexcept;

// 渐进披露且开启 offer_skill 时：技能同时提供 API 参考、平台规则与操作规范
std::string_view builtinComputerUseDisclosureSkillDescription() noexcept;

// 渐进披露的技能正文：开启 offer_skill 时输出标题 + API 参考/平台规则 + 操作规范；否则只输出 API 参考/平台规则
std::string buildCuaDisclosureSkillMarkdown(const CuaConfig& cfg, bool include_rules);

// 生成四级干扰分级的 CUA 系统提示词
std::string builtinCuaToolGuidance(bool allow_system_input);

}  // namespace dsh::plugin::cua
