#pragma once

#include "agent/ptc_runtime.h"
#include "agent/tool.h"
#include "plugin/desktop/cua/cua_runtime_hub.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin::cua {

// cua_run_code 程序扩展：向程序环境追加宿主工具绑定（tools.<tool_name>）与初始化语句
struct CuaProgramExtension {
  std::string tool_name;    // 追加到程序内 tools 白名单的宿主工具名；空表示只追加初始化语句
  std::string initializer;  // globalThis.cua 初始化后执行的同步 JS 语句；非空
};

// cua_run_code 的独立持久 QuickJS 宿主：与主 run_code 分离 runtime，只允许 cua 子调用
class CuaProgramHost {
public:
  explicit CuaProgramHost(std::shared_ptr<CuaRuntimeHub> hub);
  ~CuaProgramHost();

  agent::ToolResult run(const agent::ToolExecutionContext& ctx, const nlohmann::json& args);
  void requestRelease(std::string_view session_id);
  void requestReleaseAll();
  void shutdown();
  // 当前仍登记为待释放的会话数量（成功释放后应回落；供诊断与回归测试）
  size_t knownSessionCount() const;
  // 注册程序扩展：返回幂等一次性 disposer；同一 tool_name+initializer 的多次注册共享一次绑定，
  // 最后一个 disposer 执行后才移除并重建运行时。注册/注销都会重建运行时（丢弃现存会话环境）。
  std::function<void()> registerExtension(CuaProgramExtension extension);
  // 最近一次程序扩展错误（空初始化语句等登记错误或运行时重建失败）；重建失败时 cua_run_code 拒绝执行直到下一次扩展变更
  std::string extensionError() const;
  // 运行时因扩展变更而重建的代数（诊断与回归测试）
  uint64_t extensionGeneration() const;

private:
  std::shared_ptr<std::mutex> lockForSession(std::string_view session_id);
  // 以下两个助手都要求已持有 mu_
  bool swapRuntimeLocked();
  void collectExtensionsLocked(std::vector<std::string>& tool_names,
                               std::vector<std::string>& initializers) const;

  std::shared_ptr<CuaRuntimeHub> hub_;
  std::shared_ptr<agent::IPtcRuntime> runtime_;
  mutable std::mutex mu_;
  struct RunState {
    std::shared_ptr<std::stop_source> stop;
  };
  std::unordered_map<std::string, RunState> runs_;
  std::unordered_map<std::string, std::weak_ptr<std::mutex>> session_locks_;
  std::unordered_set<std::string> known_sessions_;
  std::condition_variable runs_cv_;
  int active_runs_ = 0;
  bool shut_down_ = false;
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  struct ExtensionEntry {
    std::string key;
    CuaProgramExtension extension;
    int count = 0;
  };
  // 按注册顺序保存：扩展初始化语句按注册先后追加到程序环境
  std::vector<ExtensionEntry> extensions_;
  std::string extension_error_;
  uint64_t extension_generation_ = 0;
  bool runtime_dirty_ = false;
  // 运行时因扩展变更重建时，记录旧环境中曾持有变量的会话，由下次执行补发环境重置提醒
  std::unordered_set<std::string> state_lost_sessions_;
};

}  // namespace dsh::plugin::cua
