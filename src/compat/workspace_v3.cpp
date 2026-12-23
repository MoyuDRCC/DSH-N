#include "compat/storage_json.h"

#include "base/crypto.h"
#include "base/log.h"
#include "base/utf.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <set>
#include <sstream>
#include <unordered_set>

namespace dsh::compat {
namespace {
using Json = nlohmann::json;
using JsonTable = std::unordered_map<std::string, Json>;

std::string pathText(const std::filesystem::path& p) {
#if defined(_WIN32)
  return utf::wideToUtf8(p.wstring());
#else
  return p.string();
#endif
}

Error formatError(const std::filesystem::path& file, const std::string& msg,
                  std::string code = "WORKSPACE_STORAGE_INVALID") {
  return Error::make(ErrorDomain::Format, std::move(code),
                     "workspace storage error: " + msg + " (file: " + pathText(file) + ")");
}

std::string nowIso() {
 const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(
     std::chrono::system_clock::now().time_since_epoch()).count();
 return formatIso8601Utc(ms);
}

std::string isoOr(const std::string& iso, int64_t ms) {
  if (!iso.empty()) return iso;
  if (ms > 0) return formatIso8601Utc(ms);
  return nowIso();
}

bool readRaw(const std::filesystem::path& file, std::string& out) {
  std::ifstream in(toNativeLongPath(file), std::ios::binary);
  if (!in.is_open()) return false;
  std::ostringstream ss; ss << in.rdbuf(); out = ss.str(); return true;
}

bool stringArray(const Json& value, std::vector<std::string>& out) {
  if (!value.is_array()) return false;
  out.clear();
  for (const auto& item : value) {
    if (!item.is_string()) return false;
    out.push_back(item.get<std::string>());
  }
  return true;
}

Result<void> parseGlobal(const Json& g, WorkspaceSnapshot& snap,
                         const std::filesystem::path& file) {
  if (!g.is_object()) return formatError(file, "global must be an object");
  if (!g.contains("initialized") || !g["initialized"].is_boolean())
    return formatError(file, "global.initialized must be a boolean");
  snap.initialized = g["initialized"].get<bool>();
  if (!g.contains("workspaceIds") || !stringArray(g["workspaceIds"], snap.workspace_ids))
    return formatError(file, "global.workspaceIds must be an array of strings");
  if (g.contains("defaultWorkspaceId")) {
    if (!g["defaultWorkspaceId"].is_string())
      return formatError(file, "global.defaultWorkspaceId must be a string when present");
    snap.default_workspace_id = g["defaultWorkspaceId"].get<std::string>();
  }
  if (g.contains("archivedSessionIds")) {
    if (!stringArray(g["archivedSessionIds"], snap.archived_session_ids))
      return formatError(file, "global.archivedSessionIds must be an array of strings");
  }
  if (g.contains("pinnedSessionIds")) {
    if (!stringArray(g["pinnedSessionIds"], snap.pinned_session_ids))
      return formatError(file, "global.pinnedSessionIds must be an array of strings");
  }
  if (g.contains("pendingMutation")) {
    if (!g["pendingMutation"].is_object())
      return formatError(file, "global.pendingMutation must be an object when present");
    snap.pending_mutation = g["pendingMutation"];
  }
  return Result<void>::success();
}

Result<WorkspaceEnvironment> parseEnvironment(const std::string& id, const Json& rec,
                                              const std::filesystem::path& file) {
  if (!rec.is_object()) return formatError(file, "environment '" + id + "' must be an object");
  WorkspaceEnvironment env; env.id = id;
  if (!rec.contains("resources") || !rec["resources"].is_array() || rec["resources"].empty())
    return formatError(file, "environment '" + id + "' must have at least one dir resource");
  std::unordered_set<std::string> paths;
  for (const auto& item : rec["resources"]) {
    if (!item.is_object() || !item.contains("kind") || item["kind"] != "dir" ||
        !item.contains("path") || !item["path"].is_string())
      return formatError(file, "environment '" + id + "' has an invalid resource (kind must be dir/path string)");
    DirectoryResource res; res.kind = "dir"; res.path = item["path"].get<std::string>();
    if (res.path.empty()) return formatError(file, "environment '" + id + "' has an empty resource path");
    if (!paths.insert(res.path).second)
      return formatError(file, "environment '" + id + "' repeats resource path '" + res.path + "'");
    env.resources.push_back(std::move(res));
  }
  if (!rec.contains("createdAt") || !rec["createdAt"].is_string() ||
      !rec.contains("updatedAt") || !rec["updatedAt"].is_string())
    return formatError(file, "environment '" + id + "' missing string createdAt/updatedAt");
  env.created_at_iso = rec["createdAt"].get<std::string>();
  env.updated_at_iso = rec["updatedAt"].get<std::string>();
  return env;
}

Result<void> validateSnapshot(const WorkspaceSnapshot& snap, const std::filesystem::path& file) {
  std::unordered_set<std::string> ordered;
  for (const auto& id : snap.workspace_ids) {
    if (!ordered.insert(id).second)
      return formatError(file, "workspace registry order repeats workspace '" + id + "'");
    if (!snap.workspaces.contains(id))
      return formatError(file, "workspace registry order references missing workspace '" + id + "'");
  }
  if (snap.initialized && ordered.size() != snap.workspaces.size()) {
    std::string orphan;
    for (const auto& [id, _] : snap.workspaces) if (!ordered.contains(id)) { orphan = id; break; }
    return formatError(file, "workspace '" + orphan + "' is absent from registry order");
  }
  std::unordered_map<std::string, std::string> envOwners;
  std::unordered_map<std::string, std::string> sessionOwners;
  for (const auto& [id, w] : snap.workspaces) {
    auto envIt = snap.environments.find(w.default_environment_id);
    if (envIt == snap.environments.end())
      return formatError(file, "workspace '" + id + "' names missing environment '" + w.default_environment_id + "'");
    auto [ownerIt, inserted] = envOwners.emplace(w.default_environment_id, id);
    if (!inserted)
      return formatError(file, "environment '" + w.default_environment_id + "' is named by both workspace '" + ownerIt->second + "' and workspace '" + id + "'");
    for (const auto& sid : w.session_ids) {
      auto [sit, sins] = sessionOwners.emplace(sid, id);
      if (!sins)
        return formatError(file, "session '" + sid + "' is accounted by both workspace '" + sit->second + "' and workspace '" + id + "'");
    }
  }
  return Result<void>::success();
}

Result<WorkspaceSnapshot> parseV3(const Json& g, const JsonTable* wsTable, const JsonTable* envTable,
                                  const std::filesystem::path& file) {
  WorkspaceSnapshot snap;
  if (auto r = parseGlobal(g, snap, file); !r) return r.error();
  if (!snap.pending_mutation.is_null())
    return formatError(file, "v3 storage has an unrecovered pendingMutation");
  if (envTable != nullptr) {
    for (const auto& [id, rec] : *envTable) {
      auto e = parseEnvironment(id, rec, file);
      if (!e) return e.error();
      snap.environments.emplace(id, std::move(e.value()));
    }
  }
  if (wsTable != nullptr) {
    for (const auto& [id, rec] : *wsTable) {
      if (!rec.is_object()) return formatError(file, "workspace '" + id + "' record must be an object");
      WorkspaceRecord w; w.id = id;
      if (!rec.contains("title") || !rec["title"].is_string() ||
          !rec.contains("defaultEnvironmentId") || !rec["defaultEnvironmentId"].is_string() ||
          !rec.contains("sessionIds") || !stringArray(rec["sessionIds"], w.session_ids) ||
          !rec.contains("createdAt") || !rec["createdAt"].is_string() ||
          !rec.contains("updatedAt") || !rec["updatedAt"].is_string())
        return formatError(file, "workspace '" + id + "' does not have the v3 schema (title/defaultEnvironmentId/sessionIds/createdAt/updatedAt)");
      w.title = rec["title"].get<std::string>();
      w.default_environment_id = rec["defaultEnvironmentId"].get<std::string>();
      w.created_at_iso = rec["createdAt"].get<std::string>();
      w.updated_at_iso = rec["updatedAt"].get<std::string>();
      w.created_at_ms = parseIso8601UtcMs(w.created_at_iso);
      w.updated_at_ms = parseIso8601UtcMs(w.updated_at_iso);
      auto envIt = snap.environments.find(w.default_environment_id);
      if (envIt == snap.environments.end())
        return formatError(file, "workspace '" + id + "' names missing environment '" + w.default_environment_id + "'");
      if (!envIt->second.resources.empty()) w.path = envIt->second.resources.front().path;
      snap.workspaces.emplace(id, std::move(w));
    }
  }
  if (auto r = validateSnapshot(snap, file); !r) return r.error();
  return snap;
}

JsonUnitDocument cleanV3Document(const WorkspaceSnapshot& snap) {
  WorkspaceSnapshot s = snap;  // 兼容保存：补全旧 UI 新记录的环境/时间戳，丢弃孤儿环境。
  for (auto& [id, w] : s.workspaces) {
    w.id = id;
    if (w.default_environment_id.empty()) {
      WorkspaceEnvironment env;
      env.id = "env-" + crypto::randomUuidV4();
      env.resources.push_back(DirectoryResource{"dir", w.path});
      env.created_at_iso = isoOr(w.created_at_iso, w.created_at_ms);
      env.updated_at_iso = isoOr(w.updated_at_iso, w.updated_at_ms);
      w.default_environment_id = env.id;
      s.environments[env.id] = std::move(env);
    }
    auto envIt = s.environments.find(w.default_environment_id);
    if (envIt != s.environments.end() && !envIt->second.resources.empty())
      w.path = envIt->second.resources.front().path;
    w.created_at_iso = isoOr(w.created_at_iso, w.created_at_ms);
    w.updated_at_iso = isoOr(w.updated_at_iso, w.updated_at_ms);
  }
  std::unordered_set<std::string> owned;
  for (const auto& [_, w] : s.workspaces) owned.insert(w.default_environment_id);
  for (auto it = s.environments.begin(); it != s.environments.end();) {
    if (!owned.contains(it->first)) it = s.environments.erase(it); else ++it;
  }
  JsonUnitDocument doc; doc.name = "workspace"; doc.version = 3;
  Json g = {{"initialized", s.initialized}, {"workspaceIds", s.workspace_ids},
            {"archivedSessionIds", s.archived_session_ids}, {"pinnedSessionIds", s.pinned_session_ids}};
  if (s.default_workspace_id.has_value()) g["defaultWorkspaceId"] = *s.default_workspace_id;
  if (!s.pending_mutation.is_null()) g["pendingMutation"] = s.pending_mutation;
  doc.global = std::move(g);
  for (const auto& [id, w] : s.workspaces) {
    Json rec = {{"title", w.title}, {"defaultEnvironmentId", w.default_environment_id},
                {"sessionIds", w.session_ids},
                {"createdAt", isoOr(w.created_at_iso, w.created_at_ms)},
                {"updatedAt", isoOr(w.updated_at_iso, w.updated_at_ms)}};
    doc.tables["workspaces"][id] = std::move(rec);
  }
  for (const auto& [id, env] : s.environments) {
    Json resources = Json::array();
    for (const auto& res : env.resources) resources.push_back({{"kind", "dir"}, {"path", res.path}});
    doc.tables["environments"][id] = {{"resources", std::move(resources)},
        {"createdAt", env.created_at_iso}, {"updatedAt", env.updated_at_iso}};
  }
  doc.tables["workspaces"];  // 空注册表也必须有这两张表，save 校验不把缺表当空。
  doc.tables["environments"];
  return doc;
}

Result<void> writeBackup(const std::filesystem::path& backupsRoot, const std::string& raw,
                         const std::filesystem::path& source, std::filesystem::path& outPath,
                         std::string& outSha) {
  const std::string sha = crypto::sha256Hex(raw);
  int64_t ts = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  std::filesystem::path target;
  for (int i = 0; i < 1000; ++i) {
    target = backupsRoot / std::to_string(ts) / "workspace.unit-v2.json";
    if (!std::filesystem::exists(toNativeLongPath(target))) break;
    ++ts;
  }
  if (auto wr = writeFileAtomic(target, raw, false); !wr) {
    Error e = wr.error(); e.message = "workspace migration backup failed for '" + pathText(source) + "': " + e.message;
    return e;
  }
  std::string verify;
  if (!readRaw(target, verify) || verify != raw || crypto::sha256Hex(verify) != sha) {
    return Error::make(ErrorDomain::Io, "WORKSPACE_BACKUP_VERIFY_FAILED",
                       "workspace migration backup verification (sha256) failed for '" + pathText(source) + "'");
  }
  outPath = target; outSha = sha;
  return Result<void>::success();
}

Result<WorkspaceSnapshot> migrateV2(const Json& g, const JsonTable* wsTable,
                                    const std::filesystem::path& file,
                                    const std::filesystem::path& storagesRoot,
                                    WorkspaceMigrationReport* report) {
  WorkspaceSnapshot snap;
  if (auto r = parseGlobal(g, snap, file); !r) return r.error();
  if (!snap.pending_mutation.is_null()) {
    snap.pending_mutation = nullptr;  // v2 没有 environments；迁移过程不写 pendingMutation。
  }
  size_t discarded = 0; std::set<std::string> allKeys;
  JsonTable empty;
  const JsonTable& ws = wsTable != nullptr ? *wsTable : empty;
  for (const auto& [id, rec] : ws) {
    if (!rec.is_object()) return formatError(file, "workspace '" + id + "' record must be an object", "WORKSPACE_V2_INVALID");
    if (!rec.contains("path") || !rec["path"].is_string() || rec["path"].get<std::string>().empty() ||
        !rec.contains("title") || !rec["title"].is_string() ||
        !rec.contains("sessionIds") || !stringArray(rec["sessionIds"], snap.workspaces[id].session_ids) ||
        !rec.contains("createdAt") || !rec["createdAt"].is_string() ||
        !rec.contains("updatedAt") || !rec["updatedAt"].is_string())
      return formatError(file, "workspace '" + id + "' does not have the v2 schema (path/title/sessionIds/createdAt/updatedAt)", "WORKSPACE_V2_INVALID");
    WorkspaceRecord w; w.id = id;
    w.path = rec["path"].get<std::string>(); w.title = rec["title"].get<std::string>();
    w.session_ids = snap.workspaces[id].session_ids;
    w.created_at_iso = rec["createdAt"].get<std::string>(); w.updated_at_iso = rec["updatedAt"].get<std::string>();
    w.created_at_ms = parseIso8601UtcMs(w.created_at_iso); w.updated_at_ms = parseIso8601UtcMs(w.updated_at_iso);
    std::vector<std::string> keys;
    for (const auto& [k, _] : rec.items()) {
      static const std::unordered_set<std::string> known = {"path","title","sessionIds","createdAt","updatedAt"};
      if (!known.contains(k)) keys.push_back(k);
    }
    std::sort(keys.begin(), keys.end());
    discarded += keys.size();
    for (const auto& k : keys) allKeys.insert(k);
    if (!keys.empty()) {
      Json keyList = keys;
      DSH_LOG_INFO("workspace", "v2->v3 migration workspace=" + id +
          " discardedUnknownFields=" + std::to_string(keys.size()) + " keys=" + keyList.dump());
    }
    WorkspaceEnvironment env; env.id = "env-" + crypto::randomUuidV4();
    env.resources.push_back(DirectoryResource{"dir", w.path});
    // 上游 rewriteDirectoryRecords：环境 createdAt/updatedAt 都取 v2 workspace 的 createdAt。
    env.created_at_iso = w.created_at_iso; env.updated_at_iso = w.created_at_iso;
    w.default_environment_id = env.id;
    snap.environments[env.id] = std::move(env);
    snap.workspaces[id] = std::move(w);
  }
  if (auto r = validateSnapshot(snap, file); !r) return r.error();
  std::vector<std::string> allKeyVec(allKeys.begin(), allKeys.end());
  Json keyList = allKeyVec;
  DSH_LOG_INFO("workspace", "v2->v3 migration discarded unknown fields total=" + std::to_string(discarded) +
               " uniqueKeys=" + keyList.dump() + " backupPending=true");
  // validateSnapshot 已保证所有 workspaceIds 记录存在，迁移输出仅含上游 v3 schema 字段。
  std::string raw;
  if (!readRaw(file, raw)) return Error::make(ErrorDomain::Io, "STORAGE_OPEN_FAILED", "Failed to read workspace storage for backup: '"+pathText(file)+"'");
  const std::string rawSha = crypto::sha256Hex(raw);
  const auto backupsRoot = storagesRoot.parent_path() / "backups" / "wp25";
  std::filesystem::path backupPath; std::string backupSha;
  if (auto r = writeBackup(backupsRoot, raw, file, backupPath, backupSha); !r) return r.error();
  DSH_LOG_INFO("workspace", "v2->v3 backup path=" + pathText(backupPath) + " sha256=" + rawSha);
  JsonUnitDocument out = cleanV3Document(snap);
  if (auto r = saveSingleJsonUnit(storagesRoot, out); !r) {
    Error e = r.error(); e.message = "workspace v2->v3 save failed (v2 original retained; retry next startup): " + e.message;
    return e;
  }
  DSH_LOG_INFO("workspace", "v2->v3 migration committed unit.version=3 workspaces=" + std::to_string(snap.workspaces.size()) +
               " environments=" + std::to_string(snap.environments.size()) + " backupSha256=" + rawSha);
  if (report != nullptr) {
    report->migrated = true; report->from_version = 2;
    report->discarded_unknown_fields = discarded;
    report->discarded_unknown_keys.assign(allKeys.begin(), allKeys.end());
    report->backup_path = backupPath; report->backup_sha256 = rawSha;
  }
  return snap;
}

Result<WorkspaceSnapshot> recoverPendingV3(JsonUnitDocument doc, const std::filesystem::path& file,
                                           const std::filesystem::path& storagesRoot) {
  if (!doc.global.is_object() || !doc.global.contains("pendingMutation"))
    return formatError(file, "pendingMutation recovery requested without marker");
  const Json& pending = doc.global["pendingMutation"];
  if (!pending.is_object() || !pending.contains("operation") || !pending["operation"].is_string() ||
      !pending.contains("workspaceId") || !pending["workspaceId"].is_string())
    return formatError(file, "pendingMutation must be {operation: create|delete, workspaceId: string}; file preserved");
  const std::string op = pending["operation"].get<std::string>();
  const std::string wid = pending["workspaceId"].get<std::string>();
  if (op != "create" && op != "delete")
    return formatError(file, "pendingMutation has unknown operation '" + op + "'; file preserved");
  if (!doc.global.contains("workspaceIds") || !doc.global["workspaceIds"].is_array())
    return formatError(file, "pendingMutation recovery requires global.workspaceIds array; file preserved");
  for (const auto& id : doc.global["workspaceIds"])
    if (id.is_string() && id.get<std::string>() == wid)
      return formatError(file, "pendingMutation " + op + " names workspace '" + wid + "' still present in workspaceIds; file preserved");
  auto wsIt = doc.tables.find("workspaces");
  if (wsIt != doc.tables.end()) wsIt->second.erase(wid);
  std::unordered_set<std::string> owned;
  if (wsIt != doc.tables.end()) {
    for (const auto& [id, rec] : wsIt->second) {
      if (rec.is_object() && rec.contains("defaultEnvironmentId") && rec["defaultEnvironmentId"].is_string())
        owned.insert(rec["defaultEnvironmentId"].get<std::string>());
      else
        return formatError(file, "workspace '" + id + "' cannot be retained during pendingMutation recovery (missing defaultEnvironmentId); file preserved");
    }
  }
  auto envIt = doc.tables.find("environments");
  if (envIt != doc.tables.end()) {
    for (auto it = envIt->second.begin(); it != envIt->second.end();) {
      if (!owned.contains(it->first)) it = envIt->second.erase(it); else ++it;
    }
  }
  doc.global.erase("pendingMutation");
  const JsonTable* wsPtr = wsIt != doc.tables.end() ? &wsIt->second : nullptr;
  const JsonTable* envPtr = envIt != doc.tables.end() ? &envIt->second : nullptr;
  auto parsed = parseV3(doc.global, wsPtr, envPtr, file);
  if (!parsed) return parsed.error();
  JsonUnitDocument clean = cleanV3Document(parsed.value());
  if (auto wr = saveSingleJsonUnit(storagesRoot, clean); !wr) {
    Error e = wr.error(); e.message = "pendingMutation recovery save failed (original retained): " + e.message;
    return e;
  }
  return parsed.value();
}

}  // namespace

Result<WorkspaceSnapshot> WorkspaceStore::load(WorkspaceMigrationReport* report) const {
  if (report != nullptr) *report = {};
  const auto file = storages_root_ / "workspace.json";
  auto native = toNativeLongPath(file);
  const bool present = std::filesystem::exists(native);
  auto docRes = loadSingleJsonUnit(storages_root_, "workspace", 3, {2});
  if (!docRes) {
    if (present && docRes.error().code == "VERSION_MISMATCH") {
      std::string raw; int rawVersion = -1;
      if (readRaw(file, raw)) {
        try { auto root = Json::parse(raw); if (root.is_object() && root.contains("unit") && root["unit"].is_object() && root["unit"].contains("version") && root["unit"]["version"].is_number_integer()) rawVersion = root["unit"]["version"].get<int>(); } catch (...) {}
      }
      if (rawVersion == 1) {
        return formatError(file, "workspace storage v1 不再支持，请先用旧版升级到 v2 后再启动新版 (v1 is no longer supported; upgrade to v2 with an older version first); file left untouched", "VERSION_MISMATCH");
      }
      if (rawVersion >= 0) {
        Error e = docRes.error(); e.message = "Unsupported storage unit version " + std::to_string(rawVersion) + " for workspace (file: " + pathText(file) + ")"; return e;
      }
    }
    return docRes.error();
  }
  const JsonUnitDocument& doc = docRes.value();
  if (!present) return WorkspaceSnapshot{};  // 首次启动：空 v3 语义，由第一次写以 v3 创建。
  if (doc.version == 2) {
    const auto wsIt = doc.tables.find("workspaces");
    const JsonTable* ws = wsIt != doc.tables.end() ? &wsIt->second : nullptr;
    return migrateV2(doc.global, ws, file, storages_root_, report);
  }
  if (doc.version != 3) return formatError(file, "unsupported workspace unit version " + std::to_string(doc.version), "VERSION_MISMATCH");
  const JsonTable* ws = nullptr; const JsonTable* env = nullptr;
  auto wsIt = doc.tables.find("workspaces");
  if (wsIt != doc.tables.end()) ws = &wsIt->second;
  auto envIt = doc.tables.find("environments");
  if (envIt != doc.tables.end()) env = &envIt->second;
  if (doc.global.is_object() && doc.global.contains("pendingMutation") && !doc.global["pendingMutation"].is_null()) {
    return recoverPendingV3(doc, file, storages_root_);
  }
  return parseV3(doc.global, ws, env, file);
}

Result<void> WorkspaceStore::save(const WorkspaceSnapshot& snap) const {
  const auto file = storages_root_ / "workspace.json";
  JsonUnitDocument doc = cleanV3Document(snap);
  // 保存前按读校验同一套规则检查，避免半套/坏引用落盘。
  const JsonTable* ws = &doc.tables.at("workspaces");
  const JsonTable* env = &doc.tables.at("environments");
  auto check = parseV3(doc.global, ws, env, file);
  if (!check) return check.error();
  return saveSingleJsonUnit(storages_root_, doc);
}

}  // namespace dsh::compat