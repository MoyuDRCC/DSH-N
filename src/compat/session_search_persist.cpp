#include "compat/session_search_persist.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/session_search_text.h"

#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#if defined(_WIN32)
#  include <winsqlite/winsqlite3.h>
#  pragma comment(lib, "winsqlite3.lib")
#endif

namespace dsh::compat {

namespace {

constexpr int kMinSqliteVersion = 3008000;  // 低于 SQLite 3.8 退回纯内存 provider。

const nlohmann::json* member(const nlohmann::json& obj, const char* key) {
  if (!obj.is_object()) return nullptr;
  const auto it = obj.find(key);
  return it == obj.end() ? nullptr : &*it;
}

std::string stringMember(const nlohmann::json& obj, const char* key) {
  const nlohmann::json* v = member(obj, key);
  return v && v->is_string() ? v->get<std::string>() : std::string{};
}

std::vector<std::string> textBlocks(const nlohmann::json* content, const char* kind) {
  std::vector<std::string> out;
  if (!content || !content->is_array()) return out;
  for (const auto& block : *content) {
    if (!block.is_object()) continue;
    if (stringMember(block, "type") != kind) continue;
    std::string t = trimSessionSearchUtf8(stringMember(block, "text"));
    if (!t.empty()) out.push_back(std::move(t));
  }
  return out;
}

std::string joinLines(const std::vector<std::string>& parts) {
  std::string out;
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) out.push_back('\n');
    out += parts[i];
  }
  return out;
}

void pushStoredDoc(std::vector<SessionSearchStoredDoc>& out, SessionSearchField field,
                   uint64_t seq, int64_t time_ms, const std::string& raw, size_t max_bytes) {
  const std::string bounded = truncateSessionSearchUtf8(raw, max_bytes);
  std::u16string text = cleanSessionSearchText(bounded);
  if (text.empty()) return;
  SessionSearchStoredDoc doc;
  doc.field = field;
  doc.seq = seq;
  doc.time_ms = time_ms;
  doc.folded = foldSessionSearchText(text);
  doc.text = std::move(text);
  out.push_back(std::move(doc));
}

std::string escapeFtsPhrase(std::u16string_view gram) {
  std::string q = "\"";
  for (const char ch : sessionSearchUtf16ToUtf8(gram)) {
    q.push_back(ch);
    if (ch == '"') q.push_back('"');
  }
  q.push_back('"');
  return q;
}

}  // namespace

bool extractSessionSearchStoredDocs(const std::vector<SessionEvent>& events,
                                    const SessionSearchExtractionConfig& config,
                                    const std::stop_token& stop,
                                    std::vector<SessionSearchStoredDoc>& out_docs) {
  out_docs.clear();
  for (const auto& event : events) {
    if (stop.stop_requested()) { out_docs.clear(); return false; }
    if (!event.data.is_object()) continue;
    const nlohmann::json& data = event.data;
    if (event.type == "session/title") {
      pushStoredDoc(out_docs, SessionSearchField::Title, event.seq, event.time_ms,
                    stringMember(data, "title"), 0);
    } else if (event.type == "user/message") {
      const nlohmann::json* source = member(data, "source");
      if (!source || !source->is_object() || stringMember(*source, "kind") != "user") continue;
      pushStoredDoc(out_docs, SessionSearchField::Prompt, event.seq, event.time_ms,
                    joinLines(textBlocks(member(data, "content"), "text")), config.max_message_bytes);
    } else if (event.type == "assistant/message") {
      const nlohmann::json* message = member(data, "message");
      const nlohmann::json* content = message ? member(*message, "content") : nullptr;
      pushStoredDoc(out_docs, SessionSearchField::Response, event.seq, event.time_ms,
                    joinLines(textBlocks(content, "text")), config.max_message_bytes);
      if (config.index_thinking) {
        pushStoredDoc(out_docs, SessionSearchField::Thinking, event.seq, event.time_ms,
                      joinLines(textBlocks(content, "reasoning")), config.max_message_bytes);
      }
    } else if (event.type == "tool/call") {
      std::vector<std::string> parts;
      const std::string name = trimSessionSearchUtf8(stringMember(data, "name"));
      if (!name.empty()) parts.push_back(name);
      const nlohmann::json* args_value = member(data, "arguments");
      if (args_value && args_value->is_string()) {
        const std::string args = truncateSessionSearchUtf8(
            trimSessionSearchUtf8(args_value->get_ref<const std::string&>()), config.max_tool_call_bytes);
        if (!args.empty()) parts.push_back(args);
      }
      if (!parts.empty()) {
        pushStoredDoc(out_docs, SessionSearchField::ToolCall, event.seq, event.time_ms, joinLines(parts), 0);
      }
    } else if (event.type == "tool/result" && config.index_tool_results) {
      const nlohmann::json* message = member(data, "message");
      const nlohmann::json* content = message ? member(*message, "content") : nullptr;
      std::vector<std::string> parts = textBlocks(content, "text");
      const nlohmann::json* error = member(data, "error");
      if (error && error->is_object()) {
        for (const char* key : {"code", "reason"}) {
          const std::string v = trimSessionSearchUtf8(stringMember(*error, key));
          if (!v.empty()) parts.push_back(v);
        }
      }
      pushStoredDoc(out_docs, SessionSearchField::ToolResult, event.seq, event.time_ms,
                    joinLines(parts), config.max_tool_result_bytes);
    }
  }
  return true;
}

void fillSessionSearchStoredMeta(const std::vector<SessionEvent>& events,
                                 std::vector<SessionSearchStoredDoc>& docs,
                                 SessionSearchStoredMeta& meta) {
  meta.event_count = events.size();
  meta.last_event_seq = events.empty() ? 0 : events.back().seq;
  meta.latest_title_seq = -1;
  meta.title_text.clear();
  for (const auto& doc : docs) {
    if (doc.field == SessionSearchField::Title) {
      meta.latest_title_seq = static_cast<int64_t>(doc.seq);
      meta.title_text = sessionSearchUtf16ToUtf8(doc.text);
    }
  }
}

std::filesystem::path sessionSearchIndexPath(const std::filesystem::path& sessions_root,
                                             const std::string& persistence_id,
                                             const std::string& options_key,
                                             const std::filesystem::path& override_path) {
  if (!override_path.empty()) return override_path;
  std::error_code ec;
  auto root = std::filesystem::absolute(sessions_root, ec);
  if (ec) root = sessions_root;
  root = root.lexically_normal();
  // 与 nativeDataDir 一致放在 $DSH_HOME/dsh-native 专属目录，避免与上游 cache/session-search 冲突。
  const auto dir = root.parent_path() / "dsh-native" / "cache" / "session-search";
  return dir / (crypto::sha256Hex(persistence_id + "\n" + options_key) + ".sqlite");
}

std::string sessionSearchBuildFtsMatch(const std::vector<std::u16string>& trigram_candidates) {
  std::string out;
  for (const auto& gram : trigram_candidates) {
    if (!out.empty()) out += " AND ";
    out += escapeFtsPhrase(gram);
  }
  return out;
}

#if defined(_WIN32)
namespace {

struct SqliteStmt {
  sqlite3_stmt* s = nullptr;
  SqliteStmt() = default;
  explicit SqliteStmt(sqlite3* db, const std::string& sql) {
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) s = nullptr;
  }
  ~SqliteStmt() { if (s) sqlite3_finalize(s); }
  SqliteStmt(const SqliteStmt&) = delete;
  SqliteStmt& operator=(const SqliteStmt&) = delete;
};

bool execSql(sqlite3* db, const char* sql) {
  char* err = nullptr;
  const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
  if (err) sqlite3_free(err);
  return rc == SQLITE_OK;
}

void bindText(sqlite3_stmt* st, int idx, const std::string& value) {
  sqlite3_bind_text(st, idx, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
}

std::string columnText(sqlite3_stmt* st, int col) {
  const unsigned char* p = sqlite3_column_text(st, col);
  const int n = sqlite3_column_bytes(st, col);
  return (p && n > 0) ? std::string(reinterpret_cast<const char*>(p), static_cast<size_t>(n)) : std::string{};
}

enum class InitOutcome { Ok, SchemaMismatch, Failed };

}  // namespace
#endif

struct SessionSearchPersist::Impl {
  mutable std::mutex mu;
  std::filesystem::path db_path;
  std::string persistence_id;
  std::string options_key;

#if defined(_WIN32)
  sqlite3* db = nullptr;
  bool has_fts = false;
  int version = 0;

  ~Impl() { closeDb(); }

  void closeDb() {
    if (db) { sqlite3_close(db); db = nullptr; }
  }

  std::string sqlitePathUtf8() const {
    return utf::wideToUtf8(stripNativeLongPathPrefix(db_path).wstring());
  }

  void removeDbFiles() {
    std::error_code ec;
    const auto native = toNativeLongPath(db_path);
    std::filesystem::remove(native, ec);
    std::filesystem::remove(toNativeLongPath(std::filesystem::path(db_path.wstring() + L"-wal")), ec);
    std::filesystem::remove(toNativeLongPath(std::filesystem::path(db_path.wstring() + L"-shm")), ec);
  }

  InitOutcome initOnce() {
    const std::string path8 = sqlitePathUtf8();
    if (sqlite3_open_v2(path8.c_str(), &db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
      closeDb();
      return InitOutcome::Failed;
    }
    version = sqlite3_libversion_number();
    if (version < kMinSqliteVersion) { closeDb(); return InitOutcome::Failed; }
    if (!execSql(db, "PRAGMA busy_timeout = 5000;") || !execSql(db, "PRAGMA synchronous = NORMAL;") ||
        !execSql(db, "PRAGMA journal_mode = WAL;")) {
      closeDb();
      return InitOutcome::Failed;
    }

    // 运行时探测 FTS5 与 trigram tokenizer；不支持时不建 FTS 表，仍用关系表保证正确结果与契约。
    has_fts = false;
    if (sqlite3_exec(db, "CREATE VIRTUAL TABLE temp.dsh_ss_fts_probe USING fts5(x, tokenize='trigram');",
                     nullptr, nullptr, nullptr) == SQLITE_OK) {
      has_fts = true;
    }
    (void)execSql(db, "DROP TABLE IF EXISTS temp.dsh_ss_fts_probe;");

    std::unordered_map<std::string, std::string> meta;
    {
      SqliteStmt st(db, "SELECT key, value FROM ss_meta");
      if (st.s) {
        while (sqlite3_step(st.s) == SQLITE_ROW) meta[columnText(st.s, 0)] = columnText(st.s, 1);
      }
    }
    const std::string fts_flag = has_fts ? "1" : "0";
    if (!meta.empty()) {
      const bool match = meta["schema_version"] == "1" && meta["persistence_id"] == persistence_id &&
                         meta["options_key"] == options_key && meta["fts_enabled"] == fts_flag;
      if (!match) return InitOutcome::SchemaMismatch;
    }

    if (!execSql(db,
        "CREATE TABLE IF NOT EXISTS ss_meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);") ||
        !execSql(db,
        "CREATE TABLE IF NOT EXISTS ss_sessions ("
        " session_id TEXT PRIMARY KEY, revision TEXT NOT NULL, title_text TEXT NOT NULL,"
        " event_count INTEGER NOT NULL, last_event_seq INTEGER NOT NULL, latest_title_seq INTEGER NOT NULL);") ||
        !execSql(db,
        "CREATE TABLE IF NOT EXISTS ss_docs ("
        " session_id TEXT NOT NULL, field INTEGER NOT NULL, seq INTEGER NOT NULL, time_ms INTEGER NOT NULL,"
        " latest_title INTEGER NOT NULL, text TEXT NOT NULL, folded TEXT NOT NULL);") ||
        !execSql(db, "CREATE INDEX IF NOT EXISTS ss_docs_session_idx ON ss_docs(session_id);")) {
      closeDb();
      return InitOutcome::Failed;
    }
    if (has_fts) {
      if (!execSql(db, "CREATE VIRTUAL TABLE IF NOT EXISTS ss_docs_fts USING fts5(folded, tokenize='trigram');") ||
          !execSql(db, "CREATE TRIGGER IF NOT EXISTS ss_docs_ai AFTER INSERT ON ss_docs BEGIN "
                       "INSERT INTO ss_docs_fts(rowid, folded) VALUES (new.rowid, new.folded); END;") ||
          !execSql(db, "CREATE TRIGGER IF NOT EXISTS ss_docs_ad AFTER DELETE ON ss_docs BEGIN "
                       "DELETE FROM ss_docs_fts WHERE rowid = old.rowid; END;")) {
        closeDb();
        return InitOutcome::Failed;
      }
    }
    if (meta.empty()) {
      SqliteStmt put(db, "INSERT OR REPLACE INTO ss_meta(key, value) VALUES(?, ?)");
      if (!put.s) { closeDb(); return InitOutcome::Failed; }
      const std::pair<const char*, std::string> rows[] = {
          {"schema_version", "1"}, {"persistence_id", persistence_id},
          {"options_key", options_key}, {"fts_enabled", fts_flag}};
      for (const auto& [k, v] : rows) {
        sqlite3_reset(put.s);
        bindText(put.s, 1, k); bindText(put.s, 2, v);
        if (sqlite3_step(put.s) != SQLITE_DONE) { closeDb(); return InitOutcome::Failed; }
      }
    }
    SqliteStmt qc(db, "PRAGMA quick_check;");
    if (!qc.s || sqlite3_step(qc.s) != SQLITE_ROW || columnText(qc.s, 0) != "ok") {
      closeDb();
      return InitOutcome::Failed;
    }
    return InitOutcome::Ok;
  }
#endif
};

SessionSearchPersist::SessionSearchPersist(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SessionSearchPersist::~SessionSearchPersist() = default;

std::shared_ptr<SessionSearchPersist> SessionSearchPersist::open(
    const std::filesystem::path& raw_db_path, const std::string& persistence_id,
    const std::string& options_key) {
#if defined(_WIN32)
  auto impl = std::make_unique<Impl>();
  std::error_code ec;
  impl->db_path = std::filesystem::absolute(raw_db_path, ec);
  if (ec) impl->db_path = raw_db_path;
  impl->db_path = impl->db_path.lexically_normal();
  impl->persistence_id = persistence_id;
  impl->options_key = options_key;
  std::filesystem::create_directories(toNativeLongPath(impl->db_path.parent_path()), ec);
  if (ec) return nullptr;

  for (int attempt = 0; attempt < 2; ++attempt) {
    const InitOutcome outcome = impl->initOnce();
    if (outcome == InitOutcome::Ok) {
      return std::shared_ptr<SessionSearchPersist>(new SessionSearchPersist(std::move(impl)));
    }
    impl->closeDb();
    // schema/配置不匹配或文件损坏：仅删除本派生索引库文件后重建一次（不触碰任何会话文件）。
    impl->removeDbFiles();
  }
  return nullptr;
#else
  (void)raw_db_path; (void)persistence_id; (void)options_key;
  return nullptr;
#endif
}

bool SessionSearchPersist::hasFts5Trigram() const {
#if defined(_WIN32)
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->has_fts;
#else
  return false;
#endif
}

int SessionSearchPersist::sqliteVersion() const {
#if defined(_WIN32)
  std::lock_guard<std::mutex> lk(impl_->mu);
  return impl_->version;
#else
  return 0;
#endif
}

const std::filesystem::path& SessionSearchPersist::dbPath() const { return impl_->db_path; }

std::vector<SessionSearchStoredMeta> SessionSearchPersist::listSessionMetas() {
  std::vector<SessionSearchStoredMeta> out;
#if defined(_WIN32)
  std::lock_guard<std::mutex> lk(impl_->mu);
  SqliteStmt st(impl_->db, "SELECT session_id, revision, title_text, event_count, last_event_seq, latest_title_seq FROM ss_sessions ORDER BY rowid");
  if (!st.s) return out;
  while (sqlite3_step(st.s) == SQLITE_ROW) {
    SessionSearchStoredMeta m;
    m.session_id = columnText(st.s, 0);
    m.revision = columnText(st.s, 1);
    m.title_text = columnText(st.s, 2);
    m.event_count = static_cast<uint64_t>(sqlite3_column_int64(st.s, 3));
    m.last_event_seq = static_cast<uint64_t>(sqlite3_column_int64(st.s, 4));
    m.latest_title_seq = sqlite3_column_int64(st.s, 5);
    out.push_back(std::move(m));
  }
#endif
  return out;
}

std::optional<SessionSearchStoredMeta> SessionSearchPersist::loadSessionMeta(const std::string& session_id) {
#if defined(_WIN32)
  std::lock_guard<std::mutex> lk(impl_->mu);
  SqliteStmt st(impl_->db, "SELECT session_id, revision, title_text, event_count, last_event_seq, latest_title_seq FROM ss_sessions WHERE session_id = ?");
  if (!st.s) return std::nullopt;
  bindText(st.s, 1, session_id);
  if (sqlite3_step(st.s) != SQLITE_ROW) return std::nullopt;
  SessionSearchStoredMeta m;
  m.session_id = columnText(st.s, 0);
  m.revision = columnText(st.s, 1);
  m.title_text = columnText(st.s, 2);
  m.event_count = static_cast<uint64_t>(sqlite3_column_int64(st.s, 3));
  m.last_event_seq = static_cast<uint64_t>(sqlite3_column_int64(st.s, 4));
  m.latest_title_seq = sqlite3_column_int64(st.s, 5);
  return m;
#else
  (void)session_id;
  return std::nullopt;
#endif
}

std::vector<SessionSearchStoredDoc> SessionSearchPersist::loadSessionDocs(const std::string& session_id) {
  std::vector<SessionSearchStoredDoc> out;
#if defined(_WIN32)
  std::lock_guard<std::mutex> lk(impl_->mu);
  SqliteStmt st(impl_->db, "SELECT session_id, field, seq, time_ms, text, folded FROM ss_docs WHERE session_id = ? ORDER BY rowid");
  if (!st.s) return out;
  bindText(st.s, 1, session_id);
  while (sqlite3_step(st.s) == SQLITE_ROW) {
    SessionSearchStoredDoc d;
    d.session_id = columnText(st.s, 0);
    d.field = static_cast<SessionSearchField>(sqlite3_column_int(st.s, 1));
    d.seq = static_cast<uint64_t>(sqlite3_column_int64(st.s, 2));
    d.time_ms = sqlite3_column_int64(st.s, 3);
    d.text = sessionSearchUtf8ToUtf16(columnText(st.s, 4));
    d.folded = sessionSearchUtf8ToUtf16(columnText(st.s, 5));
    out.push_back(std::move(d));
  }
#else
  (void)session_id;
#endif
  return out;
}

bool SessionSearchPersist::upsertSession(const SessionSearchStoredMeta& meta,
                                         const std::vector<SessionSearchStoredDoc>& docs,
                                         std::optional<uint64_t> expected_db_event_count,
                                         std::optional<uint64_t> append_min_seq) {
#if defined(_WIN32)
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!execSql(impl_->db, "BEGIN IMMEDIATE;")) return false;
  auto rollback = [&]() { (void)execSql(impl_->db, "ROLLBACK;"); return false; };

  std::optional<uint64_t> cur_events;
  {
    SqliteStmt q(impl_->db, "SELECT event_count FROM ss_sessions WHERE session_id = ?");
    if (!q.s) return rollback();
    bindText(q.s, 1, meta.session_id);
    if (sqlite3_step(q.s) == SQLITE_ROW) cur_events = static_cast<uint64_t>(sqlite3_column_int64(q.s, 0));
  }
  const bool incremental = expected_db_event_count.has_value() && append_min_seq.has_value() &&
                           cur_events.has_value() && *cur_events == *expected_db_event_count;
  if (incremental) {
    SqliteStmt upd(impl_->db, "UPDATE ss_docs SET latest_title = CASE WHEN seq = ? THEN 1 ELSE 0 END WHERE session_id = ?");
    if (!upd.s) return rollback();
    sqlite3_bind_int64(upd.s, 1, static_cast<sqlite3_int64>(meta.latest_title_seq));
    bindText(upd.s, 2, meta.session_id);
    if (sqlite3_step(upd.s) != SQLITE_DONE) return rollback();
  } else {
    SqliteStmt del(impl_->db, "DELETE FROM ss_docs WHERE session_id = ?");
    if (!del.s) return rollback();
    bindText(del.s, 1, meta.session_id);
    if (sqlite3_step(del.s) != SQLITE_DONE) return rollback();
  }

  {
    SqliteStmt put_meta(impl_->db,
        "INSERT INTO ss_sessions(session_id, revision, title_text, event_count, last_event_seq, latest_title_seq)"
        " VALUES(?, ?, ?, ?, ?, ?) ON CONFLICT(session_id) DO UPDATE SET"
        " revision=excluded.revision, title_text=excluded.title_text, event_count=excluded.event_count,"
        " last_event_seq=excluded.last_event_seq, latest_title_seq=excluded.latest_title_seq");
    if (!put_meta.s) return rollback();
    bindText(put_meta.s, 1, meta.session_id);
    bindText(put_meta.s, 2, meta.revision);
    bindText(put_meta.s, 3, meta.title_text);
    sqlite3_bind_int64(put_meta.s, 4, static_cast<sqlite3_int64>(meta.event_count));
    sqlite3_bind_int64(put_meta.s, 5, static_cast<sqlite3_int64>(meta.last_event_seq));
    sqlite3_bind_int64(put_meta.s, 6, static_cast<sqlite3_int64>(meta.latest_title_seq));
    if (sqlite3_step(put_meta.s) != SQLITE_DONE) return rollback();
  }

  SqliteStmt ins(impl_->db,
      "INSERT INTO ss_docs(session_id, field, seq, time_ms, latest_title, text, folded) VALUES(?, ?, ?, ?, ?, ?, ?)");
  if (!ins.s) return rollback();
  for (const auto& doc : docs) {
    if (incremental && doc.seq < *append_min_seq) continue;
    sqlite3_reset(ins.s);
    bindText(ins.s, 1, meta.session_id);
    sqlite3_bind_int(ins.s, 2, static_cast<int>(doc.field));
    sqlite3_bind_int64(ins.s, 3, static_cast<sqlite3_int64>(doc.seq));
    sqlite3_bind_int64(ins.s, 4, static_cast<sqlite3_int64>(doc.time_ms));
    const int is_latest = (doc.field == SessionSearchField::Title &&
                           static_cast<int64_t>(doc.seq) == meta.latest_title_seq) ? 1 : 0;
    sqlite3_bind_int(ins.s, 5, is_latest);
    bindText(ins.s, 6, sessionSearchUtf16ToUtf8(doc.text));
    bindText(ins.s, 7, sessionSearchUtf16ToUtf8(doc.folded));
    if (sqlite3_step(ins.s) != SQLITE_DONE) return rollback();
  }
  return execSql(impl_->db, "COMMIT;");
#else
  (void)meta; (void)docs; (void)expected_db_event_count; (void)append_min_seq;
  return false;
#endif
}

bool SessionSearchPersist::deleteSessions(const std::vector<std::string>& session_ids) {
  if (session_ids.empty()) return true;
#if defined(_WIN32)
  std::lock_guard<std::mutex> lk(impl_->mu);
  if (!execSql(impl_->db, "BEGIN IMMEDIATE;")) return false;
  SqliteStmt d1(impl_->db, "DELETE FROM ss_sessions WHERE session_id = ?");
  SqliteStmt d2(impl_->db, "DELETE FROM ss_docs WHERE session_id = ?");
  if (!d1.s || !d2.s) { (void)execSql(impl_->db, "ROLLBACK;"); return false; }
  for (const auto& id : session_ids) {
    bindText(d1.s, 1, id);
    if (sqlite3_step(d1.s) != SQLITE_DONE) { (void)execSql(impl_->db, "ROLLBACK;"); return false; }
    sqlite3_reset(d1.s);
    bindText(d2.s, 1, id);
    if (sqlite3_step(d2.s) != SQLITE_DONE) { (void)execSql(impl_->db, "ROLLBACK;"); return false; }
    sqlite3_reset(d2.s);
  }
  if (!execSql(impl_->db, "COMMIT;")) { (void)execSql(impl_->db, "ROLLBACK;"); return false; }
  return true;
#else
  (void)session_ids;
  return false;
#endif
}

bool SessionSearchPersist::scanCandidates(
    bool search_title, const std::vector<SessionSearchField>& event_fields,
    const std::string& fts_match, const std::function<bool(const SessionSearchStoredDoc&)>& visit) {
#if defined(_WIN32)
  std::vector<int> fields;
  for (const auto f : event_fields) {
    const int code = static_cast<int>(f);
    if (f != SessionSearchField::Title && std::find(fields.begin(), fields.end(), code) == fields.end()) fields.push_back(code);
  }
  if (!search_title && fields.empty()) return true;

  std::string cond;
  if (search_title) cond = "(d.field = 0 AND d.latest_title = 1)";
  if (!fields.empty()) {
    std::string in_list = "d.field IN (";
    for (size_t i = 0; i < fields.size(); ++i) { if (i > 0) in_list += ","; in_list += "?"; }
    in_list += ")";
    if (!cond.empty()) cond += " OR ";
    cond += in_list;
  }

  const bool use_fts = !fts_match.empty() && impl_->has_fts;
  std::string sql;
  if (use_fts) {
    sql = "SELECT d.session_id, d.field, d.seq, d.time_ms, d.text, d.folded FROM ss_docs_fts JOIN ss_docs d"
          " ON d.rowid = ss_docs_fts.rowid WHERE ss_docs_fts MATCH ? AND (" + cond + ")";
  } else {
    sql = "SELECT d.session_id, d.field, d.seq, d.time_ms, d.text, d.folded FROM ss_docs d WHERE " + cond;
  }

  std::lock_guard<std::mutex> lk(impl_->mu);
  SqliteStmt st(impl_->db, sql);
  if (!st.s) return false;
  int bind_idx = 1;
  if (use_fts) bindText(st.s, bind_idx++, fts_match);
  for (const int code : fields) sqlite3_bind_int(st.s, bind_idx++, code);

  int rc = SQLITE_OK;
  while ((rc = sqlite3_step(st.s)) == SQLITE_ROW) {
    SessionSearchStoredDoc row;
    row.session_id = columnText(st.s, 0);
    row.field = static_cast<SessionSearchField>(sqlite3_column_int(st.s, 1));
    row.seq = static_cast<uint64_t>(sqlite3_column_int64(st.s, 2));
    row.time_ms = sqlite3_column_int64(st.s, 3);
    row.text = sessionSearchUtf8ToUtf16(columnText(st.s, 4));
    row.folded = sessionSearchUtf8ToUtf16(columnText(st.s, 5));
    if (visit && !visit(row)) return true;
  }
  return rc == SQLITE_DONE;
#else
  (void)search_title; (void)event_fields; (void)fts_match; (void)visit;
  return false;
#endif
}

}  // namespace dsh::compat
