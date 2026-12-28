#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

enum class ToolExecutionMode : uint8_t {
  Native = 0,
  Ptc = 1,
};

struct PtcSubCallSpec {
  std::string tool_name;
  nlohmann::json args = nlohmann::json::object();
};

// 图像类工具返回给 PTC 程序的 Image 句柄元数据
struct PtcImageInfo {
  std::string attachment_id;
  std::string path;
  std::string media_type = "image/png";
  int width = 0;
  int height = 0;
};

// 宿主向 PTC 环境提供的只读 ES 模块（例如 CUA 的 connectCua bridge）
struct PtcHostModule {
  std::string specifier;
  std::string source;
};

struct PtcSubCallOutcome {
  bool ok = false;
  std::string tool_name;
  std::string output;
  nlohmann::json value = nullptr;
  std::optional<PtcImageInfo> image;
};

// PTC 脚本引擎回调宿主的窄桥接契约（解耦具体解释器与 AgentLoop 管线）
class IPtcHostBridge {
public:
  virtual ~IPtcHostBridge() = default;

  virtual PtcSubCallOutcome invokeOne(const PtcSubCallSpec& spec) = 0;
  virtual std::vector<PtcSubCallOutcome> invokeParallel(const std::vector<PtcSubCallSpec>& specs) = 0;

  virtual void recordInspectText(std::string_view text) = 0;
  virtual void recordInspectImage(std::string_view hash, std::string_view media_type) = 0;
  virtual void recordPrintOutput(std::string_view text) = 0;

  // 非空表示已触发用户取消、超时或子调用配额熔断，运行时须立即硬中断执行
  virtual std::string abortReason() const = 0;
  virtual int64_t maxSubCalls() const noexcept { return 2048; }
};

struct PtcProgramRequest {
  std::string session_id;
  // 常驻环境归属 owner（Agent 身份）；空则回退 session_id。owner 忙/本次提权/嵌套时使用临时环境
  std::string state_owner;
  bool ephemeral = false;
  std::string code;
  std::string description;
  int64_t timeout_ms = 120'000;
  bool reset_session_state = false;
  // 按工具名登记的 PTC JS 门面引导脚本（每个 QuickJS 会话环境仅初始化一次）
  std::vector<std::pair<std::string, std::string>> facade_bootstraps;
  // 当前请求可由 `await import(specifier)` 加载的宿主模块；由 PTC 宿主按 exact specifier 解析
  std::vector<PtcHostModule> host_modules;
};

struct PtcProgramResult {
  bool ok = true;
  std::string error_code;
  std::string error_detail;
  bool ephemeral = false;  // 本次运行使用临时环境（外层提权/同 owner 嵌套忙），不保留变量
};

// 抽象 PTC 脚本执行后端服务定义
class IPtcRuntime {
public:
  virtual ~IPtcRuntime() = default;

  virtual std::string_view language() const noexcept = 0;
  virtual PtcProgramResult runProgram(const PtcProgramRequest& req,
                                      IPtcHostBridge& bridge,
                                      std::stop_token stop) = 0;
  virtual void disposeSession(std::string_view /*session_id*/) {}
  // 释放某个 Agent owner 的常驻 PTC 环境（Agent 销毁或 workspace-root/change 时）；
  // 若环境曾保存变量，下一次消费时通过 state-lost 通知提醒会话重建。
  virtual void releaseOwner(std::string_view /*owner*/) {}
  // 持久 PTC 状态失效通知：当已保存变量的环境被销毁/回收时回调一次，并在消费后清零
  virtual void setStateLostCallback(std::function<void(std::string_view session_id)> /*cb*/) {}
  virtual bool consumeStateLost(std::string_view /*session_id*/) { return false; }
};

}  // namespace dsh::agent
