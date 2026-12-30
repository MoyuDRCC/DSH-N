#pragma once

#include "agent/ptc_runtime.h"

#include <cstdint>
#include <memory>
#include <string>

namespace dsh::exec {

struct SessionJsEnv;

// 单次 PTC 程序执行的状态结算信息（供宿主跨进程汇报状态保留与丢失情况）
struct WorkerRunStateInfo {
  bool has_state = false;            // 执行后常驻环境是否仍持有变量绑定
  bool state_lost = false;           // 本次失效销毁了先前已保存的变量（宿主应发 stateLost 提醒）
  uint64_t vm_heap_bytes = 0;        // 当前 VM 堆占用（字节）
};

// worker 进程内的单会话 QuickJS 引擎：一个 worker 进程最多承载一个常驻 JSRuntime，状态不出本进程
class PtcWorkerSessionEngine {
public:
  PtcWorkerSessionEngine() = default;
  ~PtcWorkerSessionEngine();

  PtcWorkerSessionEngine(const PtcWorkerSessionEngine&) = delete;
  PtcWorkerSessionEngine& operator=(const PtcWorkerSessionEngine&) = delete;

  agent::PtcProgramResult run(const agent::PtcProgramRequest& req,
                              agent::IPtcHostBridge& bridge,
                              std::stop_token stop,
                              WorkerRunStateInfo& state_info);

private:
  std::shared_ptr<SessionJsEnv> env_;
};

}  // namespace dsh::exec