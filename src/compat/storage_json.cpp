#include "compat/storage_json.h"

#include "compat/locks.h"
#include "compat/paths.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

namespace dsh::compat {

std::string formatIso8601Utc(int64_t epoch_ms) {
  if (epoch_ms <= 0) {
    epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
                   .count();
  }
  const time_t secs = static_cast<time_t>(epoch_ms / 1000);
  const int millis = static_cast<int>(epoch_ms % 1000);
  std::tm utc_tm{};
#if defined(_WIN32)
  gmtime_s(&utc_tm, &secs);
#else
  gmtime_r(&secs, &utc_tm);
#endif
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                utc_tm.tm_year + 1900, utc_tm.tm_mon + 1, utc_tm.tm_mday,
                utc_tm.tm_hour, utc_tm.tm_min, utc_tm.tm_sec,
                millis < 0 ? 0 : millis);
  return std::string(buf);
}

int64_t parseIso8601UtcMs(std::string_view iso) {
  if (iso.size() < 19) return 0;
  int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0, ms = 0;
  if (std::sscanf(std::string(iso).c_str(), "%d-%d-%dT%d:%d:%d.%d",
                  &y, &m, &d, &hh, &mm, &ss, &ms) < 6) {
    return 0;
  }
  std::tm tm_val{};
  tm_val.tm_year = y - 1900;
  tm_val.tm_mon = m - 1;
  tm_val.tm_mday = d;
  tm_val.tm_hour = hh;
  tm_val.tm_min = mm;
  tm_val.tm_sec = ss;
#if defined(_WIN32)
  const time_t t = _mkgmtime(&tm_val);
#else
  const time_t t = timegm(&tm_val);
#endif
  if (t < 0) return 0;
  while (ms >= 1000) ms /= 10;
  return static_cast<int64_t>(t) * 1000 + ms;
}

namespace {

bool isVersionAccepted(int stored, int expected, const std::vector<int>& compat) {
  if (stored == expected) return true;
  return std::find(compat.begin(), compat.end(), stored) != compat.end();
}

std::string jsonStrOr(const nlohmann::json& j, const char* key, std::string fallback = {}) {
  auto it = j.find(key);
  if (it != j.end() && it->is_string()) return it->get<std::string>();
  return fallback;
}

bool jsonBoolOr(const nlohmann::json& j, const char* key, bool fallback = false) {
  auto it = j.find(key);
  if (it != j.end() && it->is_boolean()) return it->get<bool>();
  return fallback;
}

int64_t jsonInt64Or(const nlohmann::json& j, const char* key, int64_t fallback = 0) {
  auto it = j.find(key);
  if (it != j.end() && it->is_number()) return static_cast<int64_t>(it->get<double>());
  return fallback;
}

}  // namespace

Result<JsonUnitDocument> loadSingleJsonUnit(const std::filesystem::path& storages_root,
                                            std::string_view unit_name,
                                            int expected_version,
                                            const std::vector<int>& compatible_versions) {
  const auto file_path = toNativeLongPath(storages_root / (std::string(unit_name) + ".json"));
  std::error_code ec;
  if (!std::filesystem::exists(file_path, ec)) {
    JsonUnitDocument empty;
    empty.name = std::string(unit_name);
    empty.version = expected_version;
    return empty;
  }

  std::ifstream in(file_path, std::ios::binary);
  if (!in.is_open()) {
    return Error::make(ErrorDomain::Io, "STORAGE_OPEN_FAILED", "Failed to open storage unit");
  }
  std::ostringstream ss;
  ss << in.rdbuf();

  nlohmann::json root;
  try {
    root = nlohmann::json::parse(ss.str());
  } catch (const std::exception& e) {
    return Error::make(ErrorDomain::Format, "MALFORMED_MEDIUM",
                       std::string("Storage unit is not valid JSON: ") + e.what());
  }
  if (!root.is_object() || !root.contains("unit") || !root["unit"].is_object()) {
    return Error::make(ErrorDomain::Format, "MALFORMED_MEDIUM", "Missing unit header");
  }
  const auto& uh = root["unit"];
  if (uh.value("name", std::string{}) != unit_name || !uh.contains("version") || !uh["version"].is_number_integer()) {
    return Error::make(ErrorDomain::Format, "MALFORMED_MEDIUM", "Foreign or invalid unit header");
  }
  const int ver = uh["version"].get<int>();
  if (!isVersionAccepted(ver, expected_version, compatible_versions)) {
    return Error::make(ErrorDomain::Format, "VERSION_MISMATCH",
                       "Unsupported storage unit version " + std::to_string(ver));
  }
  if (!root.contains("tables") || !root["tables"].is_object()) {
    return Error::make(ErrorDomain::Format, "MALFORMED_MEDIUM", "Storage unit tables is not an object");
  }

  JsonUnitDocument doc;
  doc.name = std::string(unit_name);
  doc.version = ver;
  doc.global = root.contains("global") ? root["global"] : nlohmann::json(nullptr);
  for (auto tit = root["tables"].begin(); tit != root["tables"].end(); ++tit) {
    if (!tit.value().is_object()) {
      return Error::make(ErrorDomain::Format, "MALFORMED_MEDIUM",
                         "Storage table '" + tit.key() + "' is not an object");
    }
    auto& tbl = doc.tables[tit.key()];
    for (auto rit = tit.value().begin(); rit != tit.value().end(); ++rit) {
      tbl[rit.key()] = rit.value();
    }
  }
  return doc;
}

Result<void> saveSingleJsonUnit(const std::filesystem::path& storages_root,
                                const JsonUnitDocument& doc) {
  const auto file_path = storages_root / (doc.name + ".json");
  auto lock = FileLock::acquire(file_path, 5'000);
  if (!lock) return lock.error();

  nlohmann::json tables_obj = nlohmann::json::object();
  for (const auto& [tname, records] : doc.tables) {
    nlohmann::json rec_obj = nlohmann::json::object();
    for (const auto& [k, v] : records) {
      rec_obj[k] = v;
    }
    tables_obj[tname] = std::move(rec_obj);
  }

  nlohmann::json root = {
      {"unit", {{"name", doc.name}, {"version", doc.version}}},
      {"global", doc.global},
      {"tables", std::move(tables_obj)},
  };
  const std::string text = root.dump(2) + "\n";
  return writeFileAtomic(file_path, text, false);
}

namespace {

// 对齐原版 storage-json/per-record-unit.ts 的 SAFE_KEY_RE：仅允许 [a-zA-Z0-9_-]+
bool isSafePerRecordKey(std::string_view key) noexcept {
  if (key.empty()) return false;
  for (char c : key) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

}  // namespace

std::optional<nlohmann::json> loadPerRecordJson(const std::filesystem::path& storages_root,
                                                std::string_view unit_name,
                                                std::string_view table_name,
                                                std::string_view key,
                                                int expected_version,
                                                const std::vector<int>& compatible_versions) {
  if (!isSafePerRecordKey(key)) return std::nullopt;
  const auto file_path = toNativeLongPath(
      storages_root / std::string(unit_name) / std::string(table_name) /
      (std::string(key) + ".json"));
  std::ifstream in(file_path, std::ios::binary);
  if (!in.is_open()) return std::nullopt;
  std::ostringstream ss;
  ss << in.rdbuf();

  nlohmann::json root;
  try {
    root = nlohmann::json::parse(ss.str());
  } catch (...) {
    return std::nullopt;  // per-record 契约：单条坏文件按缺失处理，不拖垮整库
  }
  if (!root.is_object() || !root.contains("version") || !root["version"].is_number_integer() ||
      !root.contains("record")) {
    return std::nullopt;
  }
  const int ver = root["version"].get<int>();
  if (!isVersionAccepted(ver, expected_version, compatible_versions)) {
    return std::nullopt;
  }
  return root["record"];
}

Result<void> savePerRecordJson(const std::filesystem::path& storages_root,
                               std::string_view unit_name,
                               std::string_view table_name,
                               std::string_view key,
                               int version,
                               const nlohmann::json& record) {
  if (!isSafePerRecordKey(key)) {
    return Error::make(ErrorDomain::Format, "INVALID_STORAGE_KEY",
                       "Per-record storage key must match /^[a-zA-Z0-9_-]+$/: " + std::string(key));
  }
  const auto file_path = storages_root / std::string(unit_name) / std::string(table_name) /
                         (std::string(key) + ".json");
  nlohmann::json root = {
      {"version", version},
      {"record", record},
  };
  return writeFileAtomic(file_path, root.dump(2) + "\n", false);
}

// ---- WorkspaceStore ----

Result<WorkspaceSnapshot> WorkspaceStore::load() const {
  auto doc = loadSingleJsonUnit(storages_root_, "workspace", 2, {1});
  if (!doc) return doc.error();

  WorkspaceSnapshot snap;
  if (doc.value().global.is_object()) {
    const auto& g = doc.value().global;
    snap.initialized = jsonBoolOr(g, "initialized", false);
    if (g.contains("defaultWorkspaceId") && g["defaultWorkspaceId"].is_string()) {
      snap.default_workspace_id = g["defaultWorkspaceId"].get<std::string>();
    }
    if (g.contains("workspaceIds") && g["workspaceIds"].is_array()) {
      for (const auto& id : g["workspaceIds"]) {
        if (id.is_string()) snap.workspace_ids.push_back(id.get<std::string>());
      }
    }
    if (g.contains("archivedSessionIds") && g["archivedSessionIds"].is_array()) {
      for (const auto& id : g["archivedSessionIds"]) {
        if (id.is_string()) snap.archived_session_ids.push_back(id.get<std::string>());
      }
    }
    if (g.contains("pinnedSessionIds") && g["pinnedSessionIds"].is_array()) {
      for (const auto& id : g["pinnedSessionIds"]) {
        if (id.is_string()) snap.pinned_session_ids.push_back(id.get<std::string>());
      }
    }
    if (g.contains("pendingMutation")) {
      snap.pending_mutation = g["pendingMutation"];
    }
  }

  auto it = doc.value().tables.find("workspaces");
  if (it != doc.value().tables.end()) {
    for (const auto& [ws_id, rec] : it->second) {
      if (!rec.is_object()) continue;
      WorkspaceRecord w;
      w.id = ws_id;
      w.path = jsonStrOr(rec, "path");
      w.title = jsonStrOr(rec, "title");
      if (rec.contains("createdAt")) {
        if (rec["createdAt"].is_string()) {
          w.created_at_iso = rec["createdAt"].get<std::string>();
          w.created_at_ms = parseIso8601UtcMs(w.created_at_iso);
        } else if (rec["createdAt"].is_number()) {
          w.created_at_ms = jsonInt64Or(rec, "createdAt", 0);
          if (w.created_at_ms > 0) w.created_at_iso = formatIso8601Utc(w.created_at_ms);
        }
      }
      if (rec.contains("updatedAt")) {
        if (rec["updatedAt"].is_string()) {
          w.updated_at_iso = rec["updatedAt"].get<std::string>();
          w.updated_at_ms = parseIso8601UtcMs(w.updated_at_iso);
        } else if (rec["updatedAt"].is_number()) {
          w.updated_at_ms = jsonInt64Or(rec, "updatedAt", 0);
          if (w.updated_at_ms > 0) w.updated_at_iso = formatIso8601Utc(w.updated_at_ms);
        }
      }
      if (rec.contains("sessionIds") && rec["sessionIds"].is_array()) {
        for (const auto& sid : rec["sessionIds"]) {
          if (sid.is_string()) w.session_ids.push_back(sid.get<std::string>());
        }
      }
      w.raw_extra = rec;
      snap.workspaces[ws_id] = std::move(w);
    }
  }
  return snap;
}

Result<void> WorkspaceStore::save(const WorkspaceSnapshot& snap) const {
  JsonUnitDocument doc;
  doc.name = "workspace";
  doc.version = 2;

  nlohmann::json g = {
      {"initialized", snap.initialized},
      {"workspaceIds", snap.workspace_ids},
      {"archivedSessionIds", snap.archived_session_ids},
      {"pinnedSessionIds", snap.pinned_session_ids},
  };
  // 对齐原版 workspaceDomainState: defaultWorkspaceId 为 z.string().optional()，空值必须省略而非写 null
  if (snap.default_workspace_id.has_value() && !snap.default_workspace_id->empty()) {
    g["defaultWorkspaceId"] = *snap.default_workspace_id;
  }
  if (!snap.pending_mutation.is_null()) {
    g["pendingMutation"] = snap.pending_mutation;
  }
  doc.global = std::move(g);

  auto& ws_table = doc.tables["workspaces"];
  for (const auto& [ws_id, w] : snap.workspaces) {
    nlohmann::json rec = w.raw_extra.is_object() ? w.raw_extra : nlohmann::json::object();
    rec["path"] = w.path;
    rec["title"] = w.title;
    rec["sessionIds"] = w.session_ids;
    rec["createdAt"] = !w.created_at_iso.empty() ? w.created_at_iso : formatIso8601Utc(w.created_at_ms);
    rec["updatedAt"] = !w.updated_at_iso.empty() ? w.updated_at_iso : formatIso8601Utc(w.updated_at_ms);
    ws_table[ws_id] = std::move(rec);
  }

  return saveSingleJsonUnit(storages_root_, doc);
}

namespace {

// 零 DOM 流式提取 session_projcache 元数据：跳过 messageFeedback / systemSections / timeline 等大子树
struct ProjCacheMetaSax : nlohmann::json_sax<nlohmann::json> {
  enum class Section { None, SessionListMeta, Title, TurnOutline, Subagent };

  int depth = 0;
  bool is_root_obj = false;
  bool has_version = false;
  int version = -1;
  bool has_record = false;
  bool in_record = false;
  bool in_rows = false;
  Section section = Section::None;
  bool in_val = false;
  bool in_turns = false;
  int turns_idx = -1;
  bool in_turn0 = false;
  bool in_identity = false;
  std::string cur_key;

  CachedSessionListMeta meta;
  std::optional<std::string> primary_title;
  std::optional<std::string> outline_title;
  std::optional<std::string> subagent_title;

  void onScalarInTurns() noexcept {
    if (depth == 6 && in_turns) ++turns_idx;
  }

  bool null() override {
    onScalarInTurns();
    cur_key.clear();
    return true;
  }

  bool boolean(bool v) override {
    onScalarInTurns();
    if (depth == 5 && in_val && section == Section::SessionListMeta && cur_key == "blank") {
      meta.blank = v;
    }
    cur_key.clear();
    return true;
  }

  bool number_integer(number_integer_t v) override {
    onScalarInTurns();
    if (depth == 1 && cur_key == "version") {
      has_version = true;
      version = static_cast<int>(v);
    } else if (depth == 5 && in_val && section == Section::SessionListMeta && cur_key == "lastPromptAt") {
      meta.last_prompt_at_ms = static_cast<int64_t>(v);
    }
    cur_key.clear();
    return true;
  }

  bool number_unsigned(number_unsigned_t v) override {
    onScalarInTurns();
    if (depth == 1 && cur_key == "version") {
      has_version = true;
      version = static_cast<int>(v);
    } else if (depth == 5 && in_val && section == Section::SessionListMeta && cur_key == "lastPromptAt") {
      meta.last_prompt_at_ms = static_cast<int64_t>(v);
    }
    cur_key.clear();
    return true;
  }

  bool number_float(number_float_t v, const string_t&) override {
    onScalarInTurns();
    if (depth == 5 && in_val && section == Section::SessionListMeta && cur_key == "lastPromptAt") {
      meta.last_prompt_at_ms = static_cast<int64_t>(v);
    }
    cur_key.clear();
    return true;
  }

  bool string(string_t& v) override {
    onScalarInTurns();
    if (!v.empty()) {
      if (depth == 4 && section == Section::Title && cur_key == "val") {
        primary_title = std::move(v);
      } else if (depth == 7 && in_turn0 && cur_key == "prompt") {
        outline_title = std::move(v);
      } else if (depth == 6 && in_identity && cur_key == "label") {
        subagent_title = std::move(v);
      }
    }
    cur_key.clear();
    return true;
  }

  bool binary(binary_t&) override {
    onScalarInTurns();
    cur_key.clear();
    return true;
  }

  bool start_object(std::size_t) override {
    if (depth == 0) {
      is_root_obj = true;
    } else if (depth == 1 && cur_key == "record") {
      has_record = true;
      in_record = true;
    } else if (depth == 2 && in_record && cur_key == "rows") {
      in_rows = true;
    } else if (depth == 3 && in_rows) {
      if (cur_key == "sessionListMetadata") section = Section::SessionListMeta;
      else if (cur_key == "title") section = Section::Title;
      else if (cur_key == "turnOutline") section = Section::TurnOutline;
      else if (cur_key == "subagent") section = Section::Subagent;
    } else if (depth == 4 && section != Section::None && section != Section::Title && cur_key == "val") {
      in_val = true;
    } else if (depth == 5 && in_val && section == Section::Subagent && cur_key == "identity") {
      in_identity = true;
    } else if (depth == 6 && in_turns) {
      ++turns_idx;
      if (turns_idx == 0) in_turn0 = true;
    }
    ++depth;
    cur_key.clear();
    return true;
  }

  bool end_object() override {
    --depth;
    if (depth == 6) in_turn0 = false;
    else if (depth == 5) in_identity = false;
    else if (depth == 4) in_val = false;
    else if (depth == 3) section = Section::None;
    else if (depth == 2) in_rows = false;
    else if (depth == 1) in_record = false;
    cur_key.clear();
    return true;
  }

  bool start_array(std::size_t) override {
    if (depth == 5 && in_val && section == Section::TurnOutline && cur_key == "turns") {
      in_turns = true;
      turns_idx = -1;
    } else if (depth == 6 && in_turns) {
      ++turns_idx;
    }
    ++depth;
    cur_key.clear();
    return true;
  }

  bool end_array() override {
    --depth;
    if (depth == 5) in_turns = false;
    cur_key.clear();
    return true;
  }

  bool key(string_t& v) override {
    const bool track =
        (depth == 1) ||
        (depth == 2 && in_record) ||
        (depth == 3 && in_rows) ||
        (depth == 4 && section != Section::None) ||
        (depth == 5 && in_val &&
         (section == Section::SessionListMeta || section == Section::TurnOutline || section == Section::Subagent)) ||
        (depth == 6 && in_identity) ||
        (depth == 7 && in_turn0);
    if (track) cur_key = std::move(v);
    else cur_key.clear();
    return true;
  }

  bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) override {
    return false;
  }
};

}  // namespace

std::optional<CachedSessionListMeta> WorkspaceStore::readCachedSessionMeta(std::string_view session_id) const {
  if (!isSafePerRecordKey(session_id)) return std::nullopt;
  const auto file_path = toNativeLongPath(
      storages_root_ / "session_projcache" / "sessions" / (std::string(session_id) + ".json"));
  std::ifstream in(file_path, std::ios::binary | std::ios::ate);
  if (!in.is_open()) return std::nullopt;
  const auto sz = in.tellg();
  if (sz <= 0) return std::nullopt;

  std::string buf(static_cast<size_t>(sz), '\0');
  in.seekg(0, std::ios::beg);
  if (!in.read(buf.data(), static_cast<std::streamsize>(buf.size()))) return std::nullopt;

  ProjCacheMetaSax sax;
  if (!nlohmann::json::sax_parse(buf, &sax)) return std::nullopt;
  static const std::vector<int> kCompatVers = {3, 4, 5, 6};
  if (!sax.is_root_obj || !sax.has_version || !sax.has_record ||
      !isVersionAccepted(sax.version, 7, kCompatVers)) {
    return std::nullopt;
  }
  if (sax.primary_title.has_value()) sax.meta.title = std::move(sax.primary_title);
  else if (sax.outline_title.has_value()) sax.meta.title = std::move(sax.outline_title);
  else if (sax.subagent_title.has_value()) sax.meta.title = std::move(sax.subagent_title);
  return std::move(sax.meta);
}

std::optional<std::string> WorkspaceStore::readCachedSessionTitle(std::string_view session_id) const {
  auto meta = readCachedSessionMeta(session_id);
  if (!meta.has_value()) return std::nullopt;
  return meta->title;
}

Result<void> WorkspaceStore::updateCachedSessionTitle(std::string_view session_id, std::string_view title) const {
  if (title.empty()) return Result<void>::success();
  // 仅更新已存在的合法 v3..v7 投影缓存，绝不伪造缺少 identity.createdAt/formatVersion 或 rows.title.seq 的坏记录
  static const std::vector<int> kCompatVers = {3, 4, 5, 6};
  auto existing = loadPerRecordJson(storages_root_, "session_projcache", "sessions", session_id, 7, kCompatVers);
  if (!existing.has_value() || !existing->is_object()) {
    return Result<void>::success();
  }
  nlohmann::json rec = std::move(*existing);
  if (!rec.contains("identity") || !rec["identity"].is_object() ||
      !rec["identity"].contains("createdAt") || !rec["identity"]["createdAt"].is_number_integer() ||
      rec["identity"]["createdAt"].get<int64_t>() < 0) {
    return Result<void>::success();
  }
  if (!rec.contains("rows") || !rec["rows"].is_object()) {
    rec["rows"] = nlohmann::json::object();
  }
  auto& rows = rec["rows"];
  if (rows.contains("title") && rows["title"].is_object() &&
      rows["title"].contains("seq") && rows["title"]["seq"].is_number_integer() &&
      rows["title"]["seq"].get<int64_t>() >= -1) {
    rows["title"]["val"] = std::string(title);
  } else {
    int64_t max_seq = -1;
    for (const auto& [k, row] : rows.items()) {
      if (row.is_object() && row.contains("seq") && row["seq"].is_number_integer()) {
        max_seq = std::max<int64_t>(max_seq, row["seq"].get<int64_t>());
      }
    }
    rows["title"] = {{"ver", 1}, {"seq", max_seq}, {"val", std::string(title)}};
  }
  return savePerRecordJson(storages_root_, "session_projcache", "sessions", session_id, 7, rec);
}

}  // namespace dsh::compat
