#pragma once

#include <nlohmann/json.hpp>

#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::cua {

// 上游 cua 的严格请求信封：method + params（字段名与 JSON Schema 均由上游 SystemInputRequest 生成）
struct CuaRequest {
  std::string method;
  nlohmann::json params = nlohmann::json::object();
};

// 上游模型可见的 25-method 请求 JSON Schema（不含 NativeOnlyOperations）；system_input=false 时用 Request，否则用 SystemInputRequest
const nlohmann::json& cuaProtocolInputSchema(bool system_input);

// 当前平台可用的 25 个 method 名称（顺序与上游一致）
const std::vector<std::string>& cuaProtocolMethods();

// 校验 {method,params} 并取出请求；system_input 决定上游 Request 还是 SystemInputRequest 分支
std::optional<CuaRequest> parseCuaRequest(const nlohmann::json& args, bool system_input, std::string& error);

// 将合法上游请求翻译为现有 LocalCuaBackend 的扁平 action 参数（过渡适配层，后续引擎直接消费 CuaRequest）
std::optional<nlohmann::json> cuaRequestToLegacyArgs(const CuaRequest& request, std::string& error);

// 将旧 LocalCuaBackend 的成功 program_value 收窄为上游 method 结果（screenshot 需附件字节，另行处理）
std::optional<nlohmann::json> cuaResultFromLegacy(const CuaRequest& request, const nlohmann::json& legacy, std::string& error);

// 上游 protocol.ts 的 NativeOnlyOperations：仅宿主/native 控制面调用，不进入模型可见的 Request/SystemInputRequest。
// 返回六个方法的原始分支 schema（顺序与上游一致：permissionStatus → releaseHeldInputs）。
const nlohmann::json& cuaNativeOnlyOperations();
// 仅由 NativeOnlyOperations 组成的严格顶层 schema（oneOf 六分支）。
const nlohmann::json& cuaNativeOnlySchema();
const std::vector<std::string>& cuaNativeOnlyMethods();

// 仅按 NativeOnlyOperations 严格校验 {method,params}；模型方法一律不在此通道受理。
std::optional<CuaRequest> parseCuaNativeOnlyRequest(const nlohmann::json& args, std::string& error);

// 将 native-only 请求映射为 LocalCuaBackend 的动作参数，并把后端结果收窄为原版返回结构。
std::optional<nlohmann::json> cuaNativeOnlyRequestToLegacyArgs(const CuaRequest& request, std::string& error);
std::optional<nlohmann::json> cuaNativeOnlyResultFromLegacy(const CuaRequest& request, const nlohmann::json& legacy, std::string& error);

// native 控制调用的结果信封：成功携带原版结构，失败携带 native 错误码与消息（如 Windows 的 UNSUPPORTED）。
struct CuaNativeControlReply {
  bool ok = false;
  std::string error_code;
  std::string error_message;
  nlohmann::json result = nlohmann::json::object();
};

// 宿主 native 控制通道（与原版 CuaAccess / held-inputs 调用 NativeClient 同角色）。
// 只接受 NativeOnlyOperations 六方法；模型工具入口不实现、不暴露该通道。
class CuaNativeControl {
public:
  virtual ~CuaNativeControl() = default;

  // session_id 是连接归属的进程内参数（对应原版每个 Agent 独立 native 连接），不属于请求 params。
  virtual CuaNativeControlReply executeNativeControl(const nlohmann::json& request,
                                                     std::string_view session_id,
                                                     std::stop_token stop) = 0;
};

}  // namespace dsh::plugin::cua
