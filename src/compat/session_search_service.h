#pragma once

#include "base/result.h"
#include "compat/session_search_match.h"
#include "compat/session_store.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::compat {

enum class SessionSearchField : uint8_t { Title = 0, Prompt, Response, Thinking, ToolCall, ToolResult };

const std::vector<SessionSearchField>& allSessionSearchFields();
const char* sessionSearchFieldName(SessionSearchField field);
std::optional<SessionSearchField> parseSessionSearchField(std::string_view name);

// 与上游 rc.1 保持闭集一致的错误码。
enum class SessionSearchErrorCode : uint8_t {
  Aborted, Closed, Disabled, IndexFailed, InvalidConfig, InvalidFilter, InvalidLimit, InvalidQuery,
  SessionNotFound, SourceUnavailable,
};
const char* sessionSearchErrorCodeName(SessionSearchErrorCode code);

struct SessionSearchNumberRange {
  std::optional<int64_t> from;
  std::optional<int64_t> to;
};

enum class SessionSearchScopeKind : uint8_t { Global, Workspace };

struct SessionSearchScope {
  SessionSearchScopeKind kind = SessionSearchScopeKind::Global;
  std::vector<std::string> paths;
};

struct SessionSearchQuery {
  std::string query;
  SessionSearchScope scope;
  bool require_cwd = false;
  std::optional<std::vector<SessionSearchField>> fields;
  std::optional<std::vector<std::string>> include_session_ids;
  std::optional<std::vector<std::string>> exclude_session_ids;
  // 值 nullopt 匹配无 origin 的普通根会话。
  std::optional<std::vector<std::optional<std::string>>> origins;
  // 值 nullopt 匹配无 parent_session 的根会话。
  std::optional<std::vector<std::optional<std::string>>> parent_sessions;
  std::optional<SessionSearchNumberRange> created_at;
  std::optional<SessionSearchNumberRange> event_time;
  std::optional<SessionSearchNumberRange> event_seq;
  std::optional<int64_t> limit;
};

struct SessionSearchWithinQuery {
  std::string session_id;
  std::string query;
  std::optional<std::vector<SessionSearchField>> fields;
  std::optional<SessionSearchNumberRange> seq;
  std::optional<SessionSearchNumberRange> time;
  std::optional<int64_t> limit;
};

struct SessionSearchMatch {
  SessionSearchField field = SessionSearchField::Title;
  std::optional<uint64_t> seq;
  int64_t time = 0;
  std::string snippet;
  std::vector<SessionSearchHighlightSpan> highlights;
};

struct SessionSearchSessionHit {
  std::string session_id;
  std::optional<std::string> title;
  std::optional<std::string> cwd;
  int64_t created_at = 0;
  std::optional<std::string> parent_session;
  SessionSearchMatch match;
};

struct SessionSearchProgress {
  enum class State : uint8_t { Indexing, Settled, Failed };
  State state = State::Indexing;
  bool has_counts = false;
  size_t indexed = 0;
  size_t total = 0;
};

struct SessionSearchStreamFrame {
  enum class Type : uint8_t { Matches, Done };
  Type type = Type::Done;
  std::vector<SessionSearchSessionHit> items;
  bool has_more = false;
  bool complete = true;
  std::optional<SessionSearchProgress> progress;
};

struct SessionSearchResult {
  std::vector<SessionSearchSessionHit> items;
  bool has_more = false;
  bool complete = true;
  std::optional<SessionSearchProgress> progress;
};

struct SessionSearchWithinResult {
  std::string session_id;
  std::optional<std::string> cwd;
  std::vector<SessionSearchMatch> items;
  bool has_more = false;
  bool complete = true;
};

struct SessionSearchOptions {
  std::stop_token stop;
  bool prefer_content_excerpt = false;
  bool continuation = false;
};

using SessionSearchFrameSink = std::function<bool(const SessionSearchStreamFrame&)>;

struct SessionSearchCapabilities {
  bool enabled = false;
  std::vector<SessionSearchField> indexed_fields;
  int64_t max_limit = 100;
};

struct SessionSearchExtractionConfig {
  bool index_thinking = true;
  bool index_tool_results = false;
  size_t max_tool_call_bytes = 1048576;
  size_t max_tool_result_bytes = 4096;
  size_t max_message_bytes = 1048576;
};

struct SessionSearchWeights {
  double title = 4.0;
  double prompt = 3.0;
  double response = 2.0;
  double thinking = 1.0;
  double tool_call = 1.5;
  double tool_result = 0.5;
};

struct SessionSearchServiceConfig {
  std::vector<SessionSearchField> default_fields{SessionSearchField::Title, SessionSearchField::Prompt,
                                                 SessionSearchField::Response, SessionSearchField::Thinking,
                                                 SessionSearchField::ToolCall};
  int64_t default_limit = 20;
  int64_t max_limit = 100;
  size_t snippet_chars = 160;
  size_t build_sessions = 2;
  int64_t build_slice_ms = 50;
  SessionSearchExtractionConfig extraction;
  SessionSearchWeights weights;
  // 持久化派生索引：开启时写入 DSH-N 专属缓存目录（或 persist_path 指定路径），不可用时自动回退内存索引。
  bool persist_index = true;
  std::filesystem::path persist_path;
  bool preheat_on_start = true;
  size_t preheat_batch = 4;
};

struct SessionSearchStorageInfo {
  bool persist_enabled = false;
  bool has_fts5_trigram = false;
  int sqlite_version = 0;
  std::filesystem::path db_path;
};

// 基于 SessionStore 的派生检索服务：SQLite 持久化索引 + 后台预热，未完成部分降级内存切片并上报 progress。
class SessionSearchService {
public:
  explicit SessionSearchService(std::shared_ptr<SessionStore> store, SessionSearchServiceConfig config = {});
  ~SessionSearchService();
  SessionSearchService(const SessionSearchService&) = delete;
  SessionSearchService& operator=(const SessionSearchService&) = delete;

  SessionSearchCapabilities capabilities() const;
  // 增量索引一页后产生零或多个 matches 帧，末尾必有一个 done 帧；返回 false 时停止供帧。
  Result<void> stream(const SessionSearchQuery& query, const SessionSearchFrameSink& sink,
                      const SessionSearchOptions& options = {});
  Result<SessionSearchResult> search(const SessionSearchQuery& query, const SessionSearchOptions& options = {});
  Result<SessionSearchWithinResult> searchSession(const SessionSearchWithinQuery& query,
                                                  const SessionSearchOptions& options = {});
  void close();
  SessionSearchStorageInfo storageInfo() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// 同一 SessionStore 实例共享派生索引；store 销毁后条目自动失效重建。
std::shared_ptr<SessionSearchService> sessionSearchServiceForStore(const std::shared_ptr<SessionStore>& store);

}  // namespace dsh::compat
