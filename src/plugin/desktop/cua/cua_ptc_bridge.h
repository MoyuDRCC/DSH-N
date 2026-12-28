#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::cua {

// raw PTC 通过动态 import 获得的 CUA bridge 模块名称（宿主只读白名单模块）
inline constexpr std::string_view kCuaBridgeModuleSpecifier = "dsh:cua-bridge";

// 生成 connectCua(getTool) 的 ES 模块源码；getTool 返回当前执行的 tools.cua 绑定
std::string buildCuaPtcBridgeModuleJs();

// 生成 cua_run_code 持久环境的 globalThis.cua 自动初始化脚本；
// 由 PtcExecutorConfig::facade_bootstraps 在每个会话环境首次运行前安装一次（不拼入用户源码）
// extension_initializers 为已注册程序扩展的初始化语句，按注册顺序追加在 globalThis.cua 创建之后
std::string buildCuaProgramInitializerJs(const std::vector<std::string>& extension_initializers = {});

}  // namespace dsh::plugin::cua
