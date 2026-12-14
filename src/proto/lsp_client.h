#pragma once

#include "agent/tool.h"
#include "base/result.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::proto {

struct LspDiagnostic {
  std::string uri;
  int line = 0;       // 0-based
  int character = 0;
  int severity = 1;   // 1=Error, 2=Warning, 3=Info, 4=Hint
  std::string source;
  std::string message;
};

// LSP 协议增量帧编解码器（Content-Length: N\r\n\r\n<JSON>）与诊断解析器
class LspFramer {
public:
  static std::string encodeFrame(const nlohmann::json& msg);

  // 喂入字节流，返回所有解析出的完整 JSON-RPC 消息
  std::vector<nlohmann::json> feed(std::string_view bytes);

  static std::vector<LspDiagnostic> parsePublishDiagnostics(const nlohmann::json& notification);

private:
  std::string buf_;
};

struct LspServerSpec {
  std::string language_id;
  std::string command;
  std::vector<std::string> args;
};

// 按工作区与语言按需启动的轻量 Stdio LSP 会话管理器
class StdioLspSessionManager {
public:
  StdioLspSessionManager();
  ~StdioLspSessionManager();

  // 允许覆盖指定语言的 LSP 启动命令（用于自定义服务器路径或集成测试）
  void setServerOverride(std::string language_id, LspServerSpec spec);

  // 执行四类只读符号导航：goToDefinition / findReferences / goToImplementation / hover
  // line_1based / character_1based 均为 1-based 光标位置
  Result<std::string> query(std::string_view operation,
                            const std::filesystem::path& workspace_root,
                            const std::filesystem::path& file_path,
                            int line_1based,
                            int character_1based,
                            std::stop_token stop);

  void shutdownAll();

  static std::string detectLanguageId(const std::filesystem::path& file_path);
  static std::string pathToFileUri(const std::filesystem::path& abs_path);
  static std::string fileUriToDisplayPath(std::string_view uri, const std::filesystem::path& workspace_root);

private:
  struct ServerInstance;

  Result<std::shared_ptr<ServerInstance>> getOrStartServer(
      const std::filesystem::path& workspace_root,
      const std::string& language_id,
      std::stop_token stop);

  std::mutex mu_;
  std::unordered_map<std::string, LspServerSpec> overrides_;
  std::unordered_map<std::string, std::shared_ptr<ServerInstance>> instances_;
};

// 向 ToolRegistry 注册对齐原版 dsh-tool-lsp 的 `lsp` 工具
void registerLspTool(agent::ToolRegistry& registry,
                     std::shared_ptr<StdioLspSessionManager> manager = nullptr);

}  // namespace dsh::proto
