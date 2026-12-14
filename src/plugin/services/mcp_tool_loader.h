#pragma once

#include "agent/tool.h"
#include "proto/mcp_client.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace dsh::plugin {

// 单个 MCP 服务器的工具加载器：
// - eager 模式直接向 ToolRegistry 挂载全部 mcp__<server>__<tool> 工具；
// - on-demand 模式注册独占屏障加载器 mcp__<server>__load_tools（通过 promptGuidance 暴露目录）
//   与受控 OnDemandMcpTool（按 ToolActivationContext::loaded_mcp_tools 与当前代际决定可见性）；
// - 支持代际刷新（notifications/tools/list_changed）与一键干净退役注销。
class McpToolLoader {
public:
  static constexpr size_t kDefaultCatalogDescriptionMaxLength = 160;

  McpToolLoader(std::shared_ptr<agent::ToolRegistry> registry,
                std::string server_name,
                std::string tool_loading = "eager",
                size_t catalog_desc_max_len = kDefaultCatalogDescriptionMaxLength);
  ~McpToolLoader();

  McpToolLoader(const McpToolLoader&) = delete;
  McpToolLoader& operator=(const McpToolLoader&) = delete;

  const std::string& serverName() const noexcept { return server_name_; }
  bool isOnDemand() const noexcept { return on_demand_; }
  const std::string& loaderToolName() const noexcept { return loader_tool_name_; }

  // 发布新一代远端工具集（含 list_changed 增量同步）：返回当前代有效远端工具数量
  size_t publishGeneration(std::shared_ptr<proto::McpClient> client,
                           const std::vector<proto::McpToolDef>& tools);

  // 立即失效当前代并从 ToolRegistry 注销全部已挂载工具（含 load_tools）；若已永久退休则幂等返回
  void retireAll();

  // 永久退休当前加载器：一次性置闩锁并全量注销，阻止后续任何并发或延迟 publishGeneration 覆写新实例工具
  void retirePermanently();

  size_t toolCount() const noexcept;

  // 渲染 on-demand 系统提示词目录（无工具时返回空串）
  std::string renderCatalog() const;

  // 格式化单条目录摘要：首行折叠空白并按码点上限安全截断（超出加 "..."）
  static std::string formatCatalogSummary(std::string_view description,
                                          size_t max_len = kDefaultCatalogDescriptionMaxLength);

private:
  struct OfferedEntry {
    std::string raw_name;
    std::string qualified_name;
    std::string description;
  };

  struct SharedState {
    std::string server_name;
    std::string loader_tool_name;
    size_t catalog_desc_max_len = kDefaultCatalogDescriptionMaxLength;

    std::atomic<uint64_t> active_generation{0};
    mutable std::mutex mu;
    std::unordered_map<std::string, OfferedEntry> offered_by_raw;
  };

  class LoadToolsTool;
  class OnDemandMcpTool;

  void retireLocked();

  std::shared_ptr<agent::ToolRegistry> registry_;
  std::string server_name_;
  bool on_demand_ = false;
  std::string loader_tool_name_;
  std::shared_ptr<SharedState> state_;

  mutable std::mutex reg_mu_;
  uint64_t next_generation_ = 0;
  bool loader_registered_ = false;
  bool permanently_retired_ = false;
  std::unordered_set<std::string> registered_tool_names_;
};

// 构造 3 个内置 MCP Resources 工具（list_mcp_resources / list_mcp_resource_templates / read_mcp_resource）
using ConnectedMcpClientsFn = std::function<std::vector<std::shared_ptr<proto::McpClient>>()>;
std::vector<std::shared_ptr<agent::ITool>> createMcpResourceTools(ConnectedMcpClientsFn clients_fn);

}  // namespace dsh::plugin
