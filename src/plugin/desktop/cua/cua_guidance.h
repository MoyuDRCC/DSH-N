#pragma once

#include "plugin/desktop/cua/cua_types.h"

#include <string>

namespace dsh::plugin::cua {

// 生成 Windows CUA guidance（含 held-input/system-input 改写与配置后缀）
std::string buildCuaWindowsGuidance(const CuaConfig& cfg);

// raw CUA 在 persistent PTC 中的 bridge 初始化后缀
std::string buildCuaPtcInitializationGuidance();

}  // namespace dsh::plugin::cua
