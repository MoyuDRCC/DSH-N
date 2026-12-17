#pragma once

#include <string>

namespace dsh::plugin::cua {

// 生成 PTC run_code 模式下替代平铺 tools.computer_use 枚举的精炼 globalThis.cua TypeScript 声明
std::string buildCuaPtcFacadeDts(bool allow_system_input);

// 生成 QuickJS 内预注入的 globalThis.cua 面向对象门面脚本（底层委托 tools.computer_use）
std::string buildCuaPtcFacadeJs();

}  // namespace dsh::plugin::cua
