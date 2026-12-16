#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::plugin {

// ---- 1. 自定义插件索引市场 (Plugin Market) 服务 ----
struct MarketVersionInfo {
  std::string version;
  std::string published_at;
  std::string engines_dsh;
  bool compatible = true;
  std::string compatibility_reason;
  std::string summary;
};

struct MarketSourceMeta {
  std::string url;
  std::string title;
  std::string error;
  size_t plugin_count = 0;
};

struct MarketCatalogEntry {
  std::string id;
  std::string name_zh;
  std::string name_en;
  std::string desc_zh;
  std::string desc_en;
  std::string author;
  std::string source_registry;
  std::string readme_url;
  std::string repository;
  std::string repository_dir;
  std::vector<std::string> labels;
  std::vector<MarketVersionInfo> versions;
  bool compatible = true;
  std::string compatibility_reason;
  nlohmann::json bundle_manifest;
  std::unordered_map<std::string, std::string> extra_files;
};

struct MarketDetailFetchState {
  enum class Status : uint8_t { Idle, Loading, Ready, Empty, Failed };
  Status status = Status::Idle;
  std::string markdown;
  std::string error;
};

struct PluginMarketSnapshot {
  bool fetching = false;
  std::string last_error;
  std::vector<std::string> registry_urls;
  std::vector<MarketSourceMeta> source_metas;
  std::vector<MarketCatalogEntry> entries;
};

class PluginMarketService {
public:
  virtual ~PluginMarketService() = default;
  virtual std::shared_ptr<const PluginMarketSnapshot> snapshot() const = 0;
  virtual void refreshCatalogAsync() = 0;
  virtual void ensureFreshAsync() = 0;
  virtual Result<std::string> installEntry(std::string_view entry_id) = 0;
  virtual MarketDetailFetchState getRemoteDetail(std::string_view entry_key) const = 0;
  virtual void fetchRemoteDetailAsync(const MarketCatalogEntry& entry) = 0;
  virtual void setUiNotify(std::function<void()> cb) = 0;
};

// ---- 2. 持久智能体终端与用户侧边栏终端只读检查服务 ----
struct ManagedTerminalInfo {
  std::string term_id;
  std::string session_id;
  std::string name;
  std::string cwd;
  std::string last_command;
  std::string recent_output;
  bool alive = true;
  bool user_controlled = false;
};

struct UserTerminalSnapshot {
  std::string id;
  std::string title;
  std::string cwd;
  std::string running;  // "yes" | "no" | "unknown"
};

struct UserTerminalScreenPage {
  std::string text;
  int total_lines = 0;
  int line_begin = 0;
  int line_end = 0;
  bool truncated = false;
};

class UserTerminalInspectorService {
public:
  virtual ~UserTerminalInspectorService() = default;
  virtual std::vector<UserTerminalSnapshot> listUserTerminals(
      std::stop_token stop = {}, std::string_view session_id = {}) const = 0;
  virtual Result<UserTerminalScreenPage> readUserTerminal(
      std::string_view term_id, int lines, std::stop_token stop = {},
      std::string_view session_id = {}) const = 0;
};

// 桌面端右侧 Dock 真实交互终端同步回调（由 UiPluginHost 注入，无头 CLI 留空）
struct TerminalDockCallbacks {
  std::function<void(const ManagedTerminalInfo& info)> on_opened;
  std::function<void(std::string_view term_id, std::string_view chunk)> on_output;
  std::function<void(std::string_view term_id, bool user_controlled, bool alive, int exit_code)> on_state_changed;
  std::function<void(std::string_view term_id)> on_released;
  std::function<void(std::string_view term_id)> on_closed;
};

class PersistentTerminalService {
public:
  virtual ~PersistentTerminalService() = default;
  virtual std::vector<ManagedTerminalInfo> listTerminals(std::string_view owner_session_id = {}) const = 0;
  virtual bool setTerminalControl(std::string_view term_id, bool user_controlled) = 0;
  virtual Result<void> sendUserInput(std::string_view term_id, std::string_view text, bool newline = true) = 0;
  virtual void closeFromUi(std::string_view term_id) = 0;
  virtual void setDockCallbacks(TerminalDockCallbacks cbs) = 0;
  virtual void setUserTerminalInspector(std::shared_ptr<UserTerminalInspectorService> inspector) = 0;
  virtual void setUiNotify(std::function<void()> cb) = 0;
};

// ---- 3. DeepSeek 官网对话导出导入服务 ----
struct ChatImportSummary {
  int imported_count = 0;
  int omitted_count = 0;
  int skipped_count = 0;
  int imported_sessions = 0;  // 与 imported_count 同步兼容
  int skipped_sessions = 0;   // 与 skipped_count 同步兼容
  bool reused_account_export = false;
  int64_t exported_at_ms = 0;
  std::string first_session_id;
  std::vector<std::string> session_ids;
  std::vector<std::string> skipped_reasons;
};

using ChatImportOutcome = ChatImportSummary;

enum class ChatImportAccountPhase : uint8_t {
  Requesting = 0,
  Waiting = 1,
  Downloading = 2,
  Importing = 3,
};

struct ChatImportCallbacks {
  std::function<void(ChatImportAccountPhase)> on_phase;
  std::function<void(uint64_t received, int64_t total_or_neg1)> on_download;
  std::function<void(int done, int total)> on_progress;
};

class ChatImportService {
public:
  using ProgressFn = std::function<void(int done, int total)>;
  virtual ~ChatImportService() = default;
  virtual Result<ChatImportSummary> importFromFile(
      const std::filesystem::path& file_path,
      std::string_view target_workspace,
      ProgressFn on_progress = {},
      std::stop_token stop = {}) = 0;
  virtual Result<ChatImportSummary> importFromAccount(
      void* account_service_ptr,
      void* http_transport_ptr,
      std::string_view target_workspace,
      std::string_view ui_locale,
      ChatImportCallbacks callbacks = {},
      std::stop_token stop = {}) = 0;
};

// ---- 4. MCP Prompts 斜杠命令条目 ----
struct McpPromptSlashEntry {
  std::string server_name;
  std::string prompt_name;
  std::string slash_command;  // "/mcp:<server>:<prompt>"
  std::string description;
  std::vector<std::string> arg_names;
};

}  // namespace dsh::plugin
