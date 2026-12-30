#pragma once

#include "compat/session_search_service.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace dsh::compat {

// SQLite 持久化的单条文档：text/folded 均为 UTF-16，与内存索引表示一致，冷启动免重算折叠。
struct SessionSearchStoredDoc {
  std::string session_id;
  SessionSearchField field = SessionSearchField::Title;
  uint64_t seq = 0;
  int64_t time_ms = 0;
  std::u16string text;
  std::u16string folded;
};

// 单会话索引元信息（ss_sessions 表一行）；latest_title_seq 为 -1 表示无标题文档。
struct SessionSearchStoredMeta {
  std::string session_id;
  std::string revision;
  std::string title_text;
  uint64_t event_count = 0;
  uint64_t last_event_seq = 0;
  int64_t latest_title_seq = -1;
};

// 从会话事件提取派生索引文档（与内存索引完全同一提取规则）；取消时返回 false。
bool extractSessionSearchStoredDocs(const std::vector<SessionEvent>& events,
                                    const SessionSearchExtractionConfig& config,
                                    const std::stop_token& stop,
                                    std::vector<SessionSearchStoredDoc>& out_docs);

// 填充 meta 的事件边界与最新标题信息并标记 docs 内最新 title 行（供写入前使用）。
void fillSessionSearchStoredMeta(const std::vector<SessionEvent>& events,
                                 std::vector<SessionSearchStoredDoc>& docs,
                                 SessionSearchStoredMeta& meta);

// DSH-N 专属 sessionSearch 派生索引路径：
// <sessions_root 父目录>/dsh-native/cache/session-search/<sha256(persistenceId, optionsKey)>.sqlite。
// 不与上游 <DSH_HOME>/cache/session-search 同路径；显式 override_path 非空时直接使用。
std::filesystem::path sessionSearchIndexPath(const std::filesystem::path& sessions_root,
                                             const std::string& persistence_id,
                                             const std::string& options_key,
                                             const std::filesystem::path& override_path = {});

// 将候选三元组组装为 FTS5 trigram MATCH 表达式（双引号短语 AND）。
std::string sessionSearchBuildFtsMatch(const std::vector<std::u16string>& trigram_candidates);

// 基于 winsqlite3 的派生索引读写器：内部串行化句柄访问，事务提交并同步维护 FTS5 trigram 表（若可用）。
class SessionSearchPersist {
public:
  // 打开索引；遇到 schema/提取配置不匹配或损坏时清空自身库文件重建一次，仍失败返回 nullptr（调用方退回内存）。
  static std::shared_ptr<SessionSearchPersist> open(const std::filesystem::path& db_path,
                                                    const std::string& persistence_id,
                                                    const std::string& options_key);
  ~SessionSearchPersist();
  SessionSearchPersist(const SessionSearchPersist&) = delete;
  SessionSearchPersist& operator=(const SessionSearchPersist&) = delete;

  bool hasFts5Trigram() const;
  int sqliteVersion() const;
  const std::filesystem::path& dbPath() const;

  std::vector<SessionSearchStoredMeta> listSessionMetas();
  std::optional<SessionSearchStoredMeta> loadSessionMeta(const std::string& session_id);
  std::vector<SessionSearchStoredDoc> loadSessionDocs(const std::string& session_id);

  // 单会话事务 upsert：当 DB 当前 event_count 等于 expected_db_event_count 且给定 append_min_seq 时，
  // 仅追加 seq >= append_min_seq 的新文档（先清除旧 latest_title 标记），否则整体替换该会话文档。
  bool upsertSession(const SessionSearchStoredMeta& meta,
                     const std::vector<SessionSearchStoredDoc>& docs,
                     std::optional<uint64_t> expected_db_event_count = std::nullopt,
                     std::optional<uint64_t> append_min_seq = std::nullopt);
  bool deleteSessions(const std::vector<std::string>& session_ids);

  // 流式扫描候选行（字段过滤在 SQL 完成）；visit 返回 false 提前停止。DB 出错返回 false。
  bool scanCandidates(bool search_title, const std::vector<SessionSearchField>& event_fields,
                      const std::string& fts_match,
                      const std::function<bool(const SessionSearchStoredDoc&)>& visit);

private:
  struct Impl;
  explicit SessionSearchPersist(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace dsh::compat
