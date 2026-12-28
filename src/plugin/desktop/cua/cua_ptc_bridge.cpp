#include "plugin/desktop/cua/cua_ptc_bridge.h"

namespace dsh::plugin::cua {

// 完整对象 API（CuaApi/CuaApp/CuaWindow），由 module 与 cua_run_code 初始化共享
constexpr const char* kUpstreamCuaApiJs =
#include "plugin/desktop/cua/cua_object_api_js.inc"
    ;

// raw PTC 的 connectCua bridge：返回与会话环境共享生命周期的完整对象 API
std::string buildCuaPtcBridgeModuleJs() {
  return std::string(kUpstreamCuaApiJs) +
         "\nexport function connectCua(getTool) { return createCuaApi((operation) => getTool()(operation)); }\n";
}

// cua_run_code 的全局初始化：由 PtcProgramRequest::facade_bootstraps 在每个会话环境首次运行前安装一次，
// 不拼进用户源码，避免错误行号偏移
std::string buildCuaProgramInitializerJs(const std::vector<std::string>& extension_initializers) {
  std::string js = std::string("if (typeof globalThis.cua === 'undefined') {\n  globalThis.cua = (() => {\n") +
                    kUpstreamCuaApiJs +
                    "\n    return createCuaApi((operation) => tools.cua(operation));\n  })();\n}\n";
  // 扩展初始化在 cua 对象创建之后按注册顺序执行，可替换或扩展 globalThis.cua
  for (const auto& initializer : extension_initializers) {
    if (initializer.empty()) continue;
    js += initializer;
    if (initializer.back() != '\n') js += '\n';
  }
  return js;
}

}  // namespace dsh::plugin::cua
