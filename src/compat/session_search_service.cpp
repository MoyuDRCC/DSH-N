#include "compat/session_search_service.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <set>
#include <unordered_set>

namespace dsh::compat {

namespace {

constexpr int64_t kMaxSafeInteger = 9007199254740991LL;

Error searchError(SessionSearchErrorCode code, std::string message) {
  return Error::make(ErrorDomain::Internal, sessionSearchErrorCodeName(code), std::move(message));
}

bool isObject(const nlohmann::json& value) { return value.is_object(); }

const nlohmann::json* member(const nlohmann::json& object, const char* key) {
  if (!object.is_object()) return nullptr;
  const auto it = object.find(key);
  return it == object.end() ? nullptr : &*it;
}

std::string stringMember(const nlohmann::json& object, const char* key) {
  const nlohmann::json* value = member(object, key);
  return value && value->is_string() ? value->get<std::string>() : std::string{};
}

std::vector<std::string> textBlocks(const nlohmann::json* content, const char* kind) {
  std::vector<std::string> out;
  if (!content || !content->is_array()) return out;
  for (const auto& block : *content) {
    if (!block.is_object()) continue;
    const nlohmann::json* type = member(block, "type");
    const nlohmann::json* text = member(block, "text");
    if (!type || !type->is_string() || type->get_ref<const std::string&>() != kind) continue;
    if (!text || !text->is_string()) continue;
    std::string trimmed = trimSessionSearchUtf8(text->get_ref<const std::string&>());
    if (!trimmed.empty()) out.push_back(std::move(trimmed));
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

void appendStoredField(std::vector<std::pair<SessionSearchField, std::u16string>>& out,
                       SessionSearchField field, const std::string& raw, size_t max_bytes) {
  const std::string bounded = truncateSessionSearchUtf8(raw, max_bytes);
  std::u16string text = cleanSessionSearchText(bounded);
  if (!text.empty()) out.emplace_back(field, std::move(text));
}

std::vector<std::pair<SessionSearchField, std::u16string>> extractEventFields(
    const SessionEvent& event, const SessionSearchExtractionConfig& config) {
  std::vector<std::pair<SessionSearchField, std::u16string>> out;
  if (!event.data.is_object()) return out;
  const nlohmann::json& data = event.data;
  if (event.type == "session/title") {
    appendStoredField(out, SessionSearchField::Title, stringMember(data, "title"), 0);
  } else if (event.type == "user/message") {
    const nlohmann::json* source = member(data, "source");
    if (!source || !source->is_object() || stringMember(*source, "kind") != "user") return out;
    appendStoredField(out, SessionSearchField::Prompt,
                      joinLines(textBlocks(member(data, "content"), "text")), config.max_message_bytes);
  } else if (event.type == "assistant/message") {
    const nlohmann::json* message = member(data, "message");
    const nlohmann::json* content = message ? member(*message, "content") : nullptr;
    appendStoredField(out, SessionSearchField::Response,
                      joinLines(textBlocks(content, "text")), config.max_message_bytes);
    if (config.index_thinking) {
      appendStoredField(out, SessionSearchField::Thinking,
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
    if (!parts.empty()) appendStoredField(out, SessionSearchField::ToolCall, joinLines(parts), 0);
  } else if (event.type == "tool/result") {
    if (!config.index_tool_results) return out;
    const nlohmann::json* message = member(data, "message");
    const nlohmann::json* content = message ? member(*message, "content") : nullptr;
    std::vector<std::string> parts = textBlocks(content, "text");
    const nlohmann::json* error = member(data, "error");
    if (error && error->is_object()) {
      for (const char* key : {"code", "reason"}) {
        const std::string value = trimSessionSearchUtf8(stringMember(*error, key));
        if (!value.empty()) parts.push_back(value);
      }
    }
    appendStoredField(out, SessionSearchField::ToolResult, joinLines(parts), config.max_tool_result_bytes);
  }
  return out;
}

std::vector<std::string> dedupeStrings(const std::vector<std::string>& input) {
  std::vector<std::string> out;
  std::unordered_set<std::string> seen;
  for (const auto& value : input) if (seen.insert(value).second) out.push_back(value);
  return out;
}

std::vector<std::optional<std::string>> dedupeNullable(const std::vector<std::optional<std::string>>& input) {
  std::vector<std::optional<std::string>> out;
  std::unordered_set<std::string> seen;
  bool seen_null = false;
  for (const auto& value : input) {
    if (!value.has_value()) {
      if (!seen_null) { seen_null = true; out.push_back(std::nullopt); }
    } else if (seen.insert(*value).second) {
      out.push_back(*value);
    }
  }
  return out;
}

std::vector<SessionSearchField> dedupeFields(const std::vector<SessionSearchField>& input) {
  std::vector<SessionSearchField> out;
  std::unordered_set<int> seen;
  for (const auto field : input) {
    const int code = static_cast<int>(field);
    if (seen.insert(code).second) out.push_back(field);
  }
  return out;
}

}  // namespace

const std::vector<SessionSearchField>& allSessionSearchFields() {
  static const std::vector<SessionSearchField> fields = {
      SessionSearchField::Title, SessionSearchField::Prompt, SessionSearchField::Response,
      SessionSearchField::Thinking, SessionSearchField::ToolCall, SessionSearchField::ToolResult};
  return fields;
}

const char* sessionSearchFieldName(SessionSearchField field) {
  switch (field) {
    case SessionSearchField::Title: return "title";
    case SessionSearchField::Prompt: return "prompt";
    case SessionSearchField::Response: return "response";
    case SessionSearchField::Thinking: return "thinking";
    case SessionSearchField::ToolCall: return "tool-call";
    case SessionSearchField::ToolResult: return "tool-result";
  }
  return "title";
}

std::optional<SessionSearchField> parseSessionSearchField(std::string_view name) {
  for (const auto field : allSessionSearchFields()) {
    if (name == sessionSearchFieldName(field)) return field;
  }
  return std::nullopt;
}

const char* sessionSearchErrorCodeName(SessionSearchErrorCode code) {
  switch (code) {
    case SessionSearchErrorCode::Aborted: return "SESSION_SEARCH_ABORTED";
    case SessionSearchErrorCode::Closed: return "SESSION_SEARCH_CLOSED";
    case SessionSearchErrorCode::Disabled: return "SESSION_SEARCH_DISABLED";
    case SessionSearchErrorCode::IndexFailed: return "SESSION_SEARCH_INDEX_FAILED";
    case SessionSearchErrorCode::InvalidConfig: return "SESSION_SEARCH_INVALID_CONFIG";
    case SessionSearchErrorCode::InvalidFilter: return "SESSION_SEARCH_INVALID_FILTER";
    case SessionSearchErrorCode::InvalidLimit: return "SESSION_SEARCH_INVALID_LIMIT";
    case SessionSearchErrorCode::InvalidQuery: return "SESSION_SEARCH_INVALID_QUERY";
    case SessionSearchErrorCode::SessionNotFound: return "SESSION_SEARCH_SESSION_NOT_FOUND";
    case SessionSearchErrorCode::SourceUnavailable: return "SESSION_SEARCH_SOURCE_UNAVAILABLE";
  }
  return "SESSION_SEARCH_INDEX_FAILED";
}

struct SessionSearchService::Impl {
  struct IndexedDoc {
    SessionSearchField field = SessionSearchField::Title;
    uint64_t seq = 0;
    int64_t time_ms = 0;
    std::u16string text;
    std::u16string folded;
  };
  struct SessionEntry {
    SessionPersistenceSnapshot snapshot;
    int64_t key = 0;
    bool indexed = false;
    bool pending = false;
    bool failed = false;
    std::string indexed_revision;
    std::string pending_revision;
    std::string failed_revision;
    std::vector<IndexedDoc> docs;
    size_t latest_title_idx = std::numeric_limits<size_t>::max();
    bool has_title = false;
    std::u16string title_text;
  };
  struct ResolvedCross {
    std::string query;
    bool workspace_scope = false;
    std::vector<std::string> workspace_paths;
    bool require_cwd = false;
    bool search_title = false;
    std::vector<SessionSearchField> event_fields;
    std::optional<std::vector<std::string>> include_ids;
    std::optional<std::vector<std::string>> exclude_ids;
    std::optional<std::vector<std::optional<std::string>>> origins;
    std::optional<std::vector<std::optional<std::string>>> parent_sessions;
    std::optional<SessionSearchNumberRange> created_at;
    std::optional<SessionSearchNumberRange> event_time;
    std::optional<SessionSearchNumberRange> event_seq;
    int64_t limit = 20;
  };
  struct ResolvedWithin {
    std::string session_id;
    std::string query;
    bool search_title = false;
    std::vector<SessionSearchField> event_fields;
    std::optional<SessionSearchNumberRange> seq;
    std::optional<SessionSearchNumberRange> time;
    int64_t limit = 20;
  };
  struct MatchRow {
    const IndexedDoc* doc = nullptr;
    int64_t time = 0;
    double score = 0.0;
    SessionSearchField field = SessionSearchField::Title;
  };
  struct SessionCandidate {
    const SessionEntry* entry = nullptr;
    MatchRow best;
    std::optional<MatchRow> content;
  };

  Impl(std::shared_ptr<SessionStore> store_in, SessionSearchServiceConfig config_in)
      : store(std::move(store_in)), config(std::move(config_in)) { normalizeConfig(); }

  std::weak_ptr<SessionStore> store;
  SessionSearchServiceConfig config;
  std::vector<SessionSearchField> indexed_fields;
  bool config_valid = true;
  std::string config_error;
  mutable std::mutex mu;
  bool closed = false;
  bool listed = false;
  int64_t next_key = 1;
  std::unordered_map<std::string, SessionEntry> sessions;

  void normalizeConfig() {
    if (config.default_limit < 1 || config.default_limit > kMaxSafeInteger || config.max_limit < 1 ||
        config.max_limit > 1000 || config.default_limit > config.max_limit) {
      config_valid = false; config_error = "session-search limit configuration is invalid"; return;
    }
    if (config.snippet_chars < 16 || config.snippet_chars > 4096 || config.build_sessions < 1 ||
        config.build_sessions > 10000 || config.build_slice_ms < 0 || config.build_slice_ms > 60000) {
      config_valid = false; config_error = "session-search service configuration is invalid"; return;
    }
    auto valid_weight = [](double value) { return std::isfinite(value) && value >= 0.0; };
    if (!valid_weight(config.weights.title) || !valid_weight(config.weights.prompt) ||
        !valid_weight(config.weights.response) || !valid_weight(config.weights.thinking) ||
        !valid_weight(config.weights.tool_call) || !valid_weight(config.weights.tool_result)) {
      config_valid = false; config_error = "session-search weights are invalid"; return;
    }
    indexed_fields.clear();
    for (const auto field : allSessionSearchFields()) {
      if (field == SessionSearchField::Thinking && !config.extraction.index_thinking) continue;
      if (field == SessionSearchField::ToolResult && !config.extraction.index_tool_results) continue;
      indexed_fields.push_back(field);
    }
    std::vector<SessionSearchField> resolved_default;
    const auto requested = dedupeFields(config.default_fields);
    for (const auto field : allSessionSearchFields()) {
      if (std::find(requested.begin(), requested.end(), field) == requested.end()) continue;
      if (std::find(indexed_fields.begin(), indexed_fields.end(), field) == indexed_fields.end()) continue;
      resolved_default.push_back(field);
    }
    if (resolved_default.empty()) {
      config_valid = false; config_error = "defaultFields selects no indexed field"; return;
    }
    config.default_fields = std::move(resolved_default);
  }

  double weightOf(SessionSearchField field) const {
    switch (field) {
      case SessionSearchField::Title: return config.weights.title;
      case SessionSearchField::Prompt: return config.weights.prompt;
      case SessionSearchField::Response: return config.weights.response;
      case SessionSearchField::Thinking: return config.weights.thinking;
      case SessionSearchField::ToolCall: return config.weights.tool_call;
      case SessionSearchField::ToolResult: return config.weights.tool_result;
    }
    return 0.0;
  }

  bool validateQueryText(const std::string& raw, std::string& trimmed, Error& err) const {
    if (raw.find('\0') != std::string::npos) {
      err = searchError(SessionSearchErrorCode::InvalidQuery, "session-search query must not contain NUL");
      return false;
    }
    trimmed = trimSessionSearchUtf8(raw);
    if (trimmed.empty()) {
      err = searchError(SessionSearchErrorCode::InvalidQuery,
                        "session-search query must contain non-whitespace text");
      return false;
    }
    return true;
  }

  bool resolveLimit(const std::optional<int64_t>& requested, int64_t& out, Error& err) const {
    const int64_t resolved = requested.value_or(config.default_limit);
    if (resolved < 1 || resolved > config.max_limit || resolved > kMaxSafeInteger) {
      err = searchError(SessionSearchErrorCode::InvalidLimit,
                        "session-search limit must be an integer between 1 and " + std::to_string(config.max_limit));
      return false;
    }
    out = resolved;
    return true;
  }

  bool resolveFields(const std::optional<std::vector<SessionSearchField>>& requested, bool& search_title,
                     std::vector<SessionSearchField>& event_fields, Error& err) const {
    if (requested.has_value() && requested->empty()) {
      err = searchError(SessionSearchErrorCode::InvalidFilter, "session-search fields must not be empty");
      return false;
    }
    const auto source = requested.has_value() ? dedupeFields(*requested) : config.default_fields;
    search_title = false;
    event_fields.clear();
    for (const auto field : source) {
      if (std::find(indexed_fields.begin(), indexed_fields.end(), field) == indexed_fields.end()) continue;
      if (field == SessionSearchField::Title) search_title = true;
      else event_fields.push_back(field);
    }
    return true;
  }

  bool resolveRange(const char* label, const std::optional<SessionSearchNumberRange>& input,
                    std::optional<SessionSearchNumberRange>& out, Error& err) const {
    if (!input.has_value()) { out.reset(); return true; }
    out = SessionSearchNumberRange{};
    if (input->from.has_value()) {
      if (*input->from < 0 || *input->from > kMaxSafeInteger) {
        err = searchError(SessionSearchErrorCode::InvalidFilter,
                          std::string(label) + ".from must be a non-negative safe integer");
        return false;
      }
      out->from = *input->from;
    }
    if (input->to.has_value()) {
      if (*input->to < 0 || *input->to > kMaxSafeInteger) {
        err = searchError(SessionSearchErrorCode::InvalidFilter,
                          std::string(label) + ".to must be a non-negative safe integer");
        return false;
      }
      out->to = *input->to;
    }
    return true;
  }

  bool resolveCross(const SessionSearchQuery& request, ResolvedCross& out, Error& err) const {
    if (!validateQueryText(request.query, out.query, err)) return false;
    if (!resolveLimit(request.limit, out.limit, err)) return false;
    if (!resolveFields(request.fields, out.search_title, out.event_fields, err)) return false;
    out.workspace_scope = request.scope.kind == SessionSearchScopeKind::Workspace;
    out.workspace_paths = out.workspace_scope ? dedupeStrings(request.scope.paths) : std::vector<std::string>{};
    out.require_cwd = request.require_cwd;
    out.include_ids = request.include_session_ids.has_value() ? std::optional<std::vector<std::string>>(dedupeStrings(*request.include_session_ids)) : std::nullopt;
    out.exclude_ids = request.exclude_session_ids.has_value() ? std::optional<std::vector<std::string>>(dedupeStrings(*request.exclude_session_ids)) : std::nullopt;
    out.origins = request.origins.has_value() ? std::optional<std::vector<std::optional<std::string>>>(dedupeNullable(*request.origins)) : std::nullopt;
    out.parent_sessions = request.parent_sessions.has_value() ? std::optional<std::vector<std::optional<std::string>>>(dedupeNullable(*request.parent_sessions)) : std::nullopt;
    return resolveRange("createdAt", request.created_at, out.created_at, err) &&
           resolveRange("eventTime", request.event_time, out.event_time, err) &&
           resolveRange("eventSeq", request.event_seq, out.event_seq, err);
  }

  bool resolveWithin(const SessionSearchWithinQuery& request, ResolvedWithin& out, Error& err) const {
    if (trimSessionSearchUtf8(request.session_id).empty()) {
      err = searchError(SessionSearchErrorCode::InvalidFilter, "session-search sessionId must be a non-empty string");
      return false;
    }
    out.session_id = request.session_id;
    if (!validateQueryText(request.query, out.query, err)) return false;
    if (!resolveLimit(request.limit, out.limit, err)) return false;
    if (!resolveFields(request.fields, out.search_title, out.event_fields, err)) return false;
    return resolveRange("seq", request.seq, out.seq, err) && resolveRange("time", request.time, out.time, err);
  }

  bool crossImpossible(const ResolvedCross& spec) const {
    if (!spec.search_title && spec.event_fields.empty()) return true;
    if (spec.workspace_scope && spec.workspace_paths.empty()) return true;
    if (spec.include_ids.has_value() && spec.include_ids->empty()) return true;
    if (spec.origins.has_value() && spec.origins->empty()) return true;
    if (spec.parent_sessions.has_value() && spec.parent_sessions->empty()) return true;
    if (spec.created_at && spec.created_at->from && spec.created_at->to && *spec.created_at->from > *spec.created_at->to) return true;
    return false;
  }

  Error refreshList(const std::shared_ptr<SessionStore>& store_ptr) {
    auto listed_res = store_ptr->listSessionSnapshots();
    if (!listed_res) {
      return searchError(SessionSearchErrorCode::SourceUnavailable,
                         "the Session store could not be read: " + listed_res.error().message);
    }
    const auto& snapshots = listed_res.value();
    std::unordered_set<std::string> present;
    present.reserve(snapshots.size());
    for (const auto& snapshot : snapshots) present.insert(snapshot.header.id);
    for (auto it = sessions.begin(); it != sessions.end();) {
      if (!present.contains(it->first)) it = sessions.erase(it);
      else ++it;
    }
    for (const auto& snapshot : snapshots) {
      const std::string& id = snapshot.header.id;
      auto it = sessions.find(id);
      if (it == sessions.end()) {
        SessionEntry entry;
        entry.snapshot = snapshot;
        entry.pending = true;
        entry.pending_revision = snapshot.revision;
        sessions.emplace(id, std::move(entry));
        continue;
      }
      SessionEntry& entry = it->second;
      entry.snapshot = snapshot;
      if (entry.indexed && entry.indexed_revision == snapshot.revision) {
        entry.pending = false; entry.failed = false; continue;
      }
      if (!entry.indexed && entry.failed && entry.failed_revision == snapshot.revision) {
        entry.pending = false; continue;
      }
      if (entry.pending && entry.pending_revision == snapshot.revision) continue;
      entry.pending = true;
      entry.pending_revision = snapshot.revision;
      entry.indexed = false;
      entry.failed = false;
    }
    listed = true;
    return Error{};
  }

  // 读取单个会话日志并整体重建其文档；失败返回 false 并写入 err。slice 路径可跳过不可读会话。
  bool buildSession(SessionEntry& entry, const std::shared_ptr<SessionStore>& store_ptr,
                    const std::stop_token& stop, bool skip_unreadable, Error& err) {
    if (stop.stop_requested()) {
      err = searchError(SessionSearchErrorCode::Aborted, "session search was cancelled");
      return false;
    }
    auto loaded = store_ptr->readSession(entry.snapshot.log_path);
    if (!loaded) {
      entry.pending = false;
      entry.indexed = false;
      entry.failed = true;
      entry.failed_revision = entry.snapshot.revision;
      if (!skip_unreadable) {
        err = searchError(SessionSearchErrorCode::IndexFailed,
                          "session search could not index stored Session: " + loaded.error().message);
        return false;
      }
      return true;
    }
    std::vector<IndexedDoc> docs;
    size_t latest_title = std::numeric_limits<size_t>::max();
    std::u16string title_text;
    bool has_title = false;
    for (const auto& event : loaded.value().events) {
      if (stop.stop_requested()) {
        err = searchError(SessionSearchErrorCode::Aborted, "session search was cancelled");
        return false;
      }
      auto fields = extractEventFields(event, config.extraction);
      for (auto& [field, text] : fields) {
        IndexedDoc doc;
        doc.field = field;
        doc.seq = event.seq;
        doc.time_ms = event.time_ms;
        doc.folded = foldSessionSearchText(text);
        doc.text = std::move(text);
        if (field == SessionSearchField::Title) {
          latest_title = docs.size();
          title_text = doc.text;
          has_title = true;
        }
        docs.push_back(std::move(doc));
      }
    }
    entry.docs = std::move(docs);
    entry.latest_title_idx = latest_title;
    entry.has_title = has_title;
    entry.title_text = std::move(title_text);
    entry.indexed = true;
    entry.pending = false;
    entry.failed = false;
    entry.indexed_revision = entry.snapshot.revision;
    if (entry.key == 0) entry.key = next_key++;
    return true;
  }

  Error advanceSlice(const std::shared_ptr<SessionStore>& store_ptr, const std::stop_token& stop) {
    std::vector<SessionEntry*> pending;
    for (auto& [id, entry] : sessions) if (entry.pending) pending.push_back(&entry);
    std::sort(pending.begin(), pending.end(), [](const SessionEntry* a, const SessionEntry* b) {
      if (a->snapshot.header.created_at_ms != b->snapshot.header.created_at_ms)
        return a->snapshot.header.created_at_ms > b->snapshot.header.created_at_ms;
      return a->snapshot.header.id > b->snapshot.header.id;
    });
    const auto started = std::chrono::steady_clock::now();
    size_t processed = 0;
    for (SessionEntry* entry : pending) {
      if (stop.stop_requested()) return searchError(SessionSearchErrorCode::Aborted, "session search was cancelled");
      if (processed >= config.build_sessions) break;
      if (processed > 0) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        if (elapsed >= config.build_slice_ms) break;
      }
      Error err;
      if (!buildSession(*entry, store_ptr, stop, true, err)) return err;
      ++processed;
    }
    return Error{};
  }

  bool sessionAllowed(const SessionEntry& entry, const ResolvedCross& spec) const {
    const SessionHeader& header = entry.snapshot.header;
    if (spec.workspace_scope) {
      if (!header.cwd.has_value()) return false;
      if (std::find(spec.workspace_paths.begin(), spec.workspace_paths.end(), *header.cwd) == spec.workspace_paths.end()) return false;
    }
    if (spec.require_cwd && !header.cwd.has_value()) return false;
    if (spec.include_ids.has_value()) {
      if (std::find(spec.include_ids->begin(), spec.include_ids->end(), header.id) == spec.include_ids->end()) return false;
    }
    if (spec.exclude_ids.has_value()) {
      if (std::find(spec.exclude_ids->begin(), spec.exclude_ids->end(), header.id) != spec.exclude_ids->end()) return false;
    }
    if (spec.origins.has_value()) {
      const bool matched = std::any_of(spec.origins->begin(), spec.origins->end(), [&](const auto& origin) {
        return origin.has_value() ? (header.origin.has_value() && *header.origin == *origin) : !header.origin.has_value();
      });
      if (!matched) return false;
    }
    if (spec.parent_sessions.has_value()) {
      const bool matched = std::any_of(spec.parent_sessions->begin(), spec.parent_sessions->end(), [&](const auto& parent) {
        return parent.has_value() ? (header.parent_session.has_value() && *header.parent_session == *parent) : !header.parent_session.has_value();
      });
      if (!matched) return false;
    }
    if (spec.created_at) {
      if (spec.created_at->from && header.created_at_ms < *spec.created_at->from) return false;
      if (spec.created_at->to && header.created_at_ms > *spec.created_at->to) return false;
    }
    return true;
  }

  bool docInRange(const IndexedDoc& doc, const std::optional<SessionSearchNumberRange>& event_time,
                  const std::optional<SessionSearchNumberRange>& event_seq) const {
    if (event_time) {
      if (event_time->from && doc.time_ms < *event_time->from) return false;
      if (event_time->to && doc.time_ms > *event_time->to) return false;
    }
    if (event_seq) {
      const int64_t seq = static_cast<int64_t>(doc.seq);
      if (event_seq->from && seq < *event_seq->from) return false;
      if (event_seq->to && seq > *event_seq->to) return false;
    }
    return true;
  }

  bool buildHit(const SessionEntry& entry, const MatchRow& chosen,
                const std::vector<SessionSearchQueryTerm>& terms, SessionSearchSessionHit& hit) const {
    const SessionHeader& header = entry.snapshot.header;
    hit.session_id = header.id;
    if (entry.has_title) hit.title = sessionSearchUtf16ToUtf8(entry.title_text);
    if (header.cwd.has_value()) hit.cwd = *header.cwd;
    hit.created_at = header.created_at_ms;
    if (header.parent_session.has_value()) hit.parent_session = *header.parent_session;
    hit.match.field = chosen.field;
    hit.match.seq = chosen.doc->seq;
    hit.match.time = chosen.time;
    const auto excerpt = buildSessionSearchExcerpt(chosen.doc->text, terms, config.snippet_chars);
    hit.match.snippet = sessionSearchUtf16ToUtf8(excerpt.snippet);
    hit.match.highlights = excerpt.highlights;
    return true;
  }

  static bool betterRow(const MatchRow& left, const MatchRow& right) {
    return left.score > right.score || (left.score == right.score && left.time > right.time);
  }

  Result<void> stream(const SessionSearchQuery& query, const SessionSearchFrameSink& sink,
                      const SessionSearchOptions& options) {
    std::lock_guard<std::mutex> lock(mu);
    if (!config_valid) return searchError(SessionSearchErrorCode::InvalidConfig, config_error);
    ResolvedCross spec;
    Error err;
    if (!resolveCross(query, spec, err)) return err;
    auto compiled = compileSessionSearchQuery(spec.query);
    if (!compiled.has_value() || crossImpossible(spec)) {
      SessionSearchStreamFrame done;
      done.type = SessionSearchStreamFrame::Type::Done;
      done.has_more = false;
      done.complete = true;
      if (sink) (void)sink(done);
      return Result<void>::success();
    }
    if (closed) return searchError(SessionSearchErrorCode::Closed, "session search is closed");
    if (options.stop.stop_requested()) return searchError(SessionSearchErrorCode::Aborted, "session search was cancelled");
    auto store_ptr = store.lock();
    if (!store_ptr) return searchError(SessionSearchErrorCode::SourceUnavailable, "the Session store is unavailable");
    if (!options.continuation || !listed) {
      err = refreshList(store_ptr);
      if (!err.code.empty()) return err;
    }
    err = advanceSlice(store_ptr, options.stop);
    if (!err.code.empty()) return err;
    std::vector<SessionCandidate> candidates;
    for (auto& [id, entry] : sessions) {
      (void)id;
      if (entry.docs.empty() || !sessionAllowed(entry, spec)) continue;
      std::optional<MatchRow> best;
      std::optional<MatchRow> content;
      if (spec.search_title && entry.has_title && entry.latest_title_idx < entry.docs.size()) {
        const IndexedDoc& title_doc = entry.docs[entry.latest_title_idx];
        if (docInRange(title_doc, spec.event_time, spec.event_seq)) {
          const auto analysis = analyzeSessionSearchText(title_doc.folded, compiled->terms);
          if (analysis.has_value()) {
            MatchRow row;
            row.doc = &title_doc;
            row.time = title_doc.time_ms;
            row.field = SessionSearchField::Title;
            row.score = sessionSearchMatchScore(analysis->match) * weightOf(SessionSearchField::Title);
            best = row;
          }
        }
      }
      if (!spec.event_fields.empty()) {
        for (const auto& doc : entry.docs) {
          if (doc.field == SessionSearchField::Title) continue;
          if (std::find(spec.event_fields.begin(), spec.event_fields.end(), doc.field) == spec.event_fields.end()) continue;
          if (!docInRange(doc, spec.event_time, spec.event_seq)) continue;
          if (!sessionSearchCandidatesMatch(doc.folded, *compiled)) continue;
          const auto analysis = analyzeSessionSearchText(doc.folded, compiled->terms);
          if (!analysis.has_value()) continue;
          MatchRow row;
          row.doc = &doc;
          row.time = doc.time_ms;
          row.field = doc.field;
          row.score = sessionSearchMatchScore(analysis->match) * weightOf(doc.field);
          if (!best.has_value() || betterRow(row, *best)) best = row;
          if (options.prefer_content_excerpt && best->field == SessionSearchField::Title &&
              (!content.has_value() || betterRow(row, *content))) content = row;
        }
      }
      if (best.has_value()) candidates.push_back({&entry, *best, content});
    }
    std::sort(candidates.begin(), candidates.end(), [](const SessionCandidate& a, const SessionCandidate& b) {
      if (a.best.score != b.best.score) return a.best.score > b.best.score;
      if (a.best.time != b.best.time) return a.best.time > b.best.time;
      return a.entry->key < b.entry->key;
    });
    const size_t limit = static_cast<size_t>(spec.limit);
    const bool has_more = candidates.size() > limit;
    const size_t take = std::min(candidates.size(), limit);
    SessionSearchStreamFrame matches_frame;
    matches_frame.type = SessionSearchStreamFrame::Type::Matches;
    matches_frame.items.reserve(take);
    for (size_t i = 0; i < take; ++i) {
      const SessionCandidate& candidate = candidates[i];
      const MatchRow& chosen = (candidate.best.field == SessionSearchField::Title && candidate.content.has_value())
                                    ? *candidate.content : candidate.best;
      SessionSearchSessionHit hit;
      buildHit(*candidate.entry, chosen, compiled->terms, hit);
      matches_frame.items.push_back(std::move(hit));
    }
    if (!matches_frame.items.empty() && sink && !sink(matches_frame)) return Result<void>::success();
    SessionSearchStreamFrame done;
    done.type = SessionSearchStreamFrame::Type::Done;
    done.has_more = has_more;
    size_t indexed_count = 0;
    size_t pending_count = 0;
    size_t failed_count = 0;
    for (const auto& [id, entry] : sessions) {
      (void)id;
      if (entry.pending) ++pending_count;
      else if (entry.failed) ++failed_count;
      else if (entry.indexed) ++indexed_count;
    }
    done.complete = pending_count == 0 && failed_count == 0;
    if (!done.complete) {
      SessionSearchProgress progress;
      progress.has_counts = true;
      progress.indexed = indexed_count;
      progress.total = sessions.size();
      progress.state = pending_count > 0 ? SessionSearchProgress::State::Indexing : SessionSearchProgress::State::Failed;
      done.progress = progress;
    }
    if (sink) (void)sink(done);
    return Result<void>::success();
  }

  Result<SessionSearchResult> search(const SessionSearchQuery& query, const SessionSearchOptions& options) {
    SessionSearchResult out;
    bool saw_done = false;
    Error stream_err;
    auto sink = [&](const SessionSearchStreamFrame& frame) {
      if (frame.type == SessionSearchStreamFrame::Type::Matches) {
        out.items.insert(out.items.end(), frame.items.begin(), frame.items.end());
      } else {
        out.has_more = frame.has_more;
        out.complete = frame.complete;
        out.progress = frame.progress;
        saw_done = true;
      }
      return true;
    };
    auto res = stream(query, sink, options);
    if (!res) return res.error();
    if (!saw_done) return searchError(SessionSearchErrorCode::IndexFailed, "session search stream ended without a terminal done frame");
    return out;
  }

  Result<SessionSearchWithinResult> searchSession(const SessionSearchWithinQuery& query,
                                                  const SessionSearchOptions& options) {
    std::lock_guard<std::mutex> lock(mu);
    if (!config_valid) return searchError(SessionSearchErrorCode::InvalidConfig, config_error);
    ResolvedWithin spec;
    Error err;
    if (!resolveWithin(query, spec, err)) return err;
    if (closed) return searchError(SessionSearchErrorCode::Closed, "session search is closed");
    if (options.stop.stop_requested()) return searchError(SessionSearchErrorCode::Aborted, "session search was cancelled");
    auto store_ptr = store.lock();
    if (!store_ptr) return searchError(SessionSearchErrorCode::SourceUnavailable, "the Session store is unavailable");
    auto stat = store_ptr->statSession(spec.session_id);
    if (!stat) {
      return searchError(SessionSearchErrorCode::SourceUnavailable,
                         "the Session store could not be read: " + stat.error().message);
    }
    if (!stat.value().has_value()) {
      sessions.erase(spec.session_id);
      return searchError(SessionSearchErrorCode::SessionNotFound,
                         "session \"" + spec.session_id + "\" is not stored");
    }
    const SessionPersistenceSnapshot snapshot = *stat.value();
    SessionEntry& entry = sessions[snapshot.header.id];
    entry.snapshot = snapshot;
    const bool needs_read = !(entry.indexed && entry.indexed_revision == snapshot.revision);
    if (needs_read) {
      entry.pending = true;
      entry.pending_revision = snapshot.revision;
      entry.indexed = false;
      entry.failed = false;
      Error build_err;
      if (!buildSession(entry, store_ptr, options.stop, false, build_err)) return build_err;
    }
    if (!entry.indexed) {
      return searchError(SessionSearchErrorCode::IndexFailed, "session search could not index stored Session");
    }
    auto compiled = compileSessionSearchQuery(spec.query);
    SessionSearchWithinResult result;
    result.session_id = spec.session_id;
    if (entry.snapshot.header.cwd.has_value()) result.cwd = *entry.snapshot.header.cwd;
    result.has_more = false; result.complete = true;
    if (!compiled.has_value() || (!spec.search_title && spec.event_fields.empty())) return result;
    struct ScoredWithin { size_t doc_index; double score; uint64_t seq; };
    std::vector<ScoredWithin> scored;
    for (size_t index = 0; index < entry.docs.size(); ++index) {
      const IndexedDoc& doc = entry.docs[index];
      if (doc.field == SessionSearchField::Title) {
        if (!spec.search_title || index != entry.latest_title_idx) continue;
      } else if (std::find(spec.event_fields.begin(), spec.event_fields.end(), doc.field) == spec.event_fields.end()) {
        continue;
      }
      if (!docInRange(doc, spec.time, spec.seq)) continue;
      const auto analysis = analyzeSessionSearchText(doc.folded, compiled->terms);
      if (!analysis.has_value()) continue;
      scored.push_back({index, sessionSearchMatchScore(analysis->match) * weightOf(doc.field), doc.seq});
    }
    std::stable_sort(scored.begin(), scored.end(), [](const ScoredWithin& a, const ScoredWithin& b) {
      if (a.score != b.score) return a.score > b.score;
      if (a.seq != b.seq) return a.seq < b.seq;
      return a.doc_index < b.doc_index;
    });
    const size_t limit = static_cast<size_t>(spec.limit);
    result.has_more = scored.size() > limit;
    const size_t take = std::min(scored.size(), limit);
    result.items.reserve(take);
    for (size_t i = 0; i < take; ++i) {
      const IndexedDoc& doc = entry.docs[scored[i].doc_index];
      SessionSearchMatch item;
      item.field = doc.field;
      item.seq = doc.seq;
      item.time = doc.time_ms;
      const auto excerpt = buildSessionSearchExcerpt(doc.text, compiled->terms, config.snippet_chars);
      item.snippet = sessionSearchUtf16ToUtf8(excerpt.snippet);
      item.highlights = excerpt.highlights;
      result.items.push_back(std::move(item));
    }
    return result;
  }

  SessionSearchCapabilities capabilities() const {
    std::lock_guard<std::mutex> lock(mu);
    SessionSearchCapabilities caps;
    caps.enabled = config_valid && !closed && !store.expired();
    caps.indexed_fields = indexed_fields;
    caps.max_limit = config.max_limit;
    return caps;
  }

  void close() {
    std::lock_guard<std::mutex> lock(mu);
    closed = true;
    sessions.clear();
  }
};

SessionSearchService::SessionSearchService(std::shared_ptr<SessionStore> store, SessionSearchServiceConfig config)
    : impl_(std::make_unique<Impl>(std::move(store), std::move(config))) {}
SessionSearchService::~SessionSearchService() = default;

SessionSearchCapabilities SessionSearchService::capabilities() const { return impl_->capabilities(); }
Result<void> SessionSearchService::stream(const SessionSearchQuery& query, const SessionSearchFrameSink& sink,
                                          const SessionSearchOptions& options) {
  return impl_->stream(query, sink, options);
}
Result<SessionSearchResult> SessionSearchService::search(const SessionSearchQuery& query,
                                                         const SessionSearchOptions& options) {
  return impl_->search(query, options);
}
Result<SessionSearchWithinResult> SessionSearchService::searchSession(const SessionSearchWithinQuery& query,
                                                                      const SessionSearchOptions& options) {
  return impl_->searchSession(query, options);
}
void SessionSearchService::close() { impl_->close(); }

namespace {
struct SharedServiceEntry {
  std::weak_ptr<SessionStore> store;
  std::shared_ptr<SessionSearchService> service;
};
std::mutex g_services_mu;
std::unordered_map<SessionStore*, SharedServiceEntry> g_services;
}  // namespace

std::shared_ptr<SessionSearchService> sessionSearchServiceForStore(const std::shared_ptr<SessionStore>& store) {
  if (!store) return nullptr;
  std::lock_guard<std::mutex> lock(g_services_mu);
  for (auto it = g_services.begin(); it != g_services.end();) {
    if (it->second.store.expired()) it = g_services.erase(it);
    else ++it;
  }
  auto it = g_services.find(store.get());
  if (it != g_services.end()) {
    if (auto existing = it->second.store.lock(); existing && existing == store && it->second.service) {
      return it->second.service;
    }
  }
  auto service = std::make_shared<SessionSearchService>(store);
  g_services[store.get()] = SharedServiceEntry{store, service};
  return service;
}

}  // namespace dsh::compat
