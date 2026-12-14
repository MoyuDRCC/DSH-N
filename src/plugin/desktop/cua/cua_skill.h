#pragma once

#include <string>
#include <string_view>

namespace dsh::plugin::cua {

// 返回对齐原版 packages/experimental/cua/assets/computer-use.md 的内置 computer-use 技能正文
std::string_view builtinComputerUseSkillMarkdown() noexcept;

// 返回 skill 索引条目描述（仅当 CUA 插件激活时注入会话技能目录）
std::string_view builtinComputerUseSkillDescription() noexcept;

// 生成对齐原版 packages/experimental/cua/src/guidance.ts 四级干扰分级的 CUA 系统提示词
std::string builtinCuaToolGuidance(bool allow_system_input);

}  // namespace dsh::plugin::cua
