#pragma once

#include <string>

namespace dsh::agent {

// 子智能体运行生命周期（observe-only 宿主事件，不写入会话日志）。
struct SubagentLifecycleNotice {
  bool start = false;
  uint64_t seq = 0;  // 注册表内单调递增；消费端据此丢弃乱序到达的旧事件
  std::string run_id;
  std::string provider;
  std::string parent_session_id;
  std::string id;
  bool local = true;
  std::string stop_reason;
  std::string last_assistant_message;
  int running_children = 0;  // 该直接父会话当前的运行中子代理数，供侧栏跨父行实时聚合
};

}  // namespace dsh::agent
