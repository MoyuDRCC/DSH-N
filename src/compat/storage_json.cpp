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

std::optional<CachedSessionListMeta> WorkspaceStore::readCachedSessionMeta(std::string_view session_id) const {
  // 对齐原版 session-projection-cache/src/spec.ts：version 7，compatibleVersions [3,4,5,6]，表名 sessions
  static const std::vector<int> kCompatVers = {3, 4, 5, 6};
  auto rec = loadPerRecordJson(storages_root_, "session_projcache", "sessions", session_id, 7, kCompatVers);
  if (!rec.has_value() || !rec->is_object()) return std::nullopt;

  CachedSessionListMeta meta;
  if (rec->contains("rows") && (*rec)["rows"].is_object()) {
    const auto& rows = (*rec)["rows"];
    // 1) 会话列表元数据：rows.sessionListMetadata.val.{blank, lastPromptAt}
    if (rows.contains("sessionListMetadata") && rows["sessionListMetadata"].is_object() &&
        rows["sessionListMetadata"].contains("val") && rows["sessionListMetadata"]["val"].is_object()) {
      const auto& slm = rows["sessionListMetadata"]["val"];
      if (slm.contains("blank") && slm["blank"].is_boolean()) {
        meta.blank = slm["blank"].get<bool>();
      }
      if (slm.contains("lastPromptAt") && slm["lastPromptAt"].is_number()) {
        meta.last_prompt_at_ms = static_cast<int64_t>(slm["lastPromptAt"].get<double>());
      }
    }
    // 2) 标准标题路径：record.rows.title.val
    if (rows.contains("title") && rows["title"].is_object()) {
      const auto& tv = rows["title"];
      if (tv.contains("val") && tv["val"].is_string() && !tv["val"].get<std::string>().empty()) {
        meta.title = tv["val"].get<std::string>();
      }
    }
    // 3) 回退：record.rows.turnOutline.val.turns[0].prompt
    if (!meta.title.has_value() && rows.contains("turnOutline") && rows["turnOutline"].is_object() &&
        rows["turnOutline"].contains("val") && rows["turnOutline"]["val"].is_object()) {
      const auto& to = rows["turnOutline"]["val"];
      if (to.contains("turns") && to["turns"].is_array() && !to["turns"].empty()) {
        const auto& t0 = to["turns"][0];
        if (t0.is_object() && t0.contains("prompt") && t0["prompt"].is_string() &&
            !t0["prompt"].get<std::string>().empty()) {
          meta.title = t0["prompt"].get<std::string>();
        }
      }
    }
    // 4) 回退：subagent 标签
    if (!meta.title.has_value() && rows.contains("subagent") && rows["subagent"].is_object() &&
        rows["subagent"].contains("val") && rows["subagent"]["val"].is_object()) {
      const auto& sa = rows["subagent"]["val"];
      if (sa.contains("identity") && sa["identity"].is_object() &&
          sa["identity"].contains("label") && sa["identity"]["label"].is_string() &&
          !sa["identity"]["label"].get<std::string>().empty()) {
        meta.title = sa["identity"]["label"].get<std::string>();
      }
    }
  }
  return meta;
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
