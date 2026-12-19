#pragma once

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <vector>

namespace dsh::plugin::cua {

// 上游 cua 的严格请求信封：method + params（字段名与 JSON Schema 均由上游 SystemInputRequest 生成）
struct CuaRequest {
  std::string method;
  nlohmann::json params = nlohmann::json::object();
};

// 上游 25-method 请求 JSON Schema；system_input=false 时用 Request（不暴露 useSystemInput），否则用 SystemInputRequest
const nlohmann::json& cuaProtocolInputSchema(bool system_input);

// 当前平台可用的 25 个 method 名称（顺序与上游一致）
const std::vector<std::string>& cuaProtocolMethods();

// 校验 {method,params} 并取出请求；system_input 决定上游 Request 还是 SystemInputRequest 分支
std::optional<CuaRequest> parseCuaRequest(const nlohmann::json& args, bool system_input, std::string& error);

// 将合法上游请求翻译为现有 LocalCuaBackend 的扁平 action 参数（过渡适配层，后续引擎直接消费 CuaRequest）
std::optional<nlohmann::json> cuaRequestToLegacyArgs(const CuaRequest& request, std::string& error);

// 将旧 LocalCuaBackend 的成功 program_value 收窄为上游 method 结果（screenshot 需附件字节，另行处理）
std::optional<nlohmann::json> cuaResultFromLegacy(const CuaRequest& request, const nlohmann::json& legacy, std::string& error);

}  // namespace dsh::plugin::cua