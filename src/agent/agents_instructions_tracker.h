#pragma once

#include "llm/types.h"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::agent {

// 动态嵌套 AGENTS.md / CLAUDE.md 指令发现与热对账器：
// - 在访问工作区任意子目录文件时，沿目录树向上扫描至工作区根（不含根本身）发现嵌套 AGENTS.md / CLAUDE.md；
// - 基于 mtime + sha256 追踪变更，仅在新增或磁盘内容变化时生成 source.kind == "agent-instructions" 的上下文注入消息。
class AgentsInstructionsTracker {
public:
  explicit AgentsInstructionsTracker(std::filesystem::path workspace_root);

  // 针对本次读写的路径（文件或目录）扫描沿途嵌套指令文件，返回需要注入的新增/更新消息列表
  std::vector<llm::Message> observeTouchedPath(std::string_view raw_path);

  void clear();

private:
  struct TrackedDoc {
    int64_t mtime_ticks = 0;
    std::string sha256;
  };

  std::filesystem::path workspace_root_;
  std::mutex mu_;
  std::unordered_map<std::string, TrackedDoc> tracked_;
};

}  // namespace dsh::agent
