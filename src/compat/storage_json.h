#pragma once

#include "base/result.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dsh::compat {

// single 布局单元：<root>/<name>.json
// 外层包络：{ "unit": { "name": ..., "version": ... }, "global": ..., "tables": { ... } }
struct JsonUnitDocument {
  std::string name;
  int version = 1;
  nlohmann::json global = nullptr;
  std::unordered_map<std::string, std::unordered_map<std::string, nlohmann::json>> tables;
};

Result<JsonUnitDocument> loadSingleJsonUnit(const std::filesystem::path& storages_root,
                                            std::string_view unit_name,
                                            int expected_version,
                                            const std::vector<int>& compatible_versions = {});

Result<void> saveSingleJsonUnit(const std::filesystem::path& storages_root,
                                const JsonUnitDocument& doc);

// per-record 布局：<root>/<unit>/<table>/<key>.json
// 外层包络：{ "version": N, "record": ... }；损坏或异版本按缺失返回 nullopt
std::optional<nlohmann::json> loadPerRecordJson(const std::filesystem::path& storages_root,
                                                std::string_view unit_name,
                                                std::string_view table_name,
                                                std::string_view key,
                                                int expected_version,
                                                const std::vector<int>& compatible_versions = {});

Result<void> savePerRecordJson(const std::filesystem::path& storages_root,
                               std::string_view unit_name,
                               std::string_view table_name,
                               std::string_view key,
                               int version,
                               const nlohmann::json& record);

// ---- Workspace 域（storages/workspace.json, 当前 version: 3；兼容只到 v2） ----

struct DirectoryResource {
  std::string kind = "dir";
  std::string path;
};

struct WorkspaceEnvironment {
  std::string id;
  std::vector<DirectoryResource> resources;
  std::string created_at_iso;
  std::string updated_at_iso;
};

struct WorkspaceRecord {
  std::string id;
  std::string path;  // v3 兼容视图：default 环境主目录（首资源）；写入不持久化该字段
  std::string title;
  std::string default_environment_id;
  std::vector<std::string> session_ids;
  int64_t created_at_ms = 0;
  int64_t updated_at_ms = 0;
  std::string created_at_iso;
  std::string updated_at_iso;
  // v2 迁移原记录（含未知字段）；v3 不写回、不持久化未知字段。
  nlohmann::json raw_extra = nlohmann::json::object();
};

std::string formatIso8601Utc(int64_t epoch_ms);
int64_t parseIso8601UtcMs(std::string_view iso);

struct WorkspaceSnapshot {
  bool initialized = false;
  std::optional<std::string> default_workspace_id;
  std::vector<std::string> workspace_ids;
  std::vector<std::string> archived_session_ids;
  std::vector<std::string> pinned_session_ids;
  nlohmann::json pending_mutation = nullptr;
  std::unordered_map<std::string, WorkspaceRecord> workspaces;
  std::unordered_map<std::string, WorkspaceEnvironment> environments;
};

struct WorkspaceMigrationReport {
  bool migrated = false;
  int from_version = 0;
  size_t discarded_unknown_fields = 0;
  std::vector<std::string> discarded_unknown_keys;
  std::filesystem::path backup_path;
  std::string backup_sha256;
};

struct CachedSessionListMeta {
  std::optional<std::string> title;
  std::optional<bool> blank;
  std::optional<int64_t> last_prompt_at_ms;
};

class WorkspaceStore {
public:
  explicit WorkspaceStore(std::filesystem::path storages_root)
      : storages_root_(std::move(storages_root)) {}

  // v3 读取/严格校验；v2 自动备份后迁移；v3 pendingMutation 按上游语义恢复；v1/v4 拒读。
  Result<WorkspaceSnapshot> load(WorkspaceMigrationReport* report = nullptr) const;
  Result<void> save(const WorkspaceSnapshot& snap) const;

  // 读取单会话投影缓存（storages/session_projcache）中的标题、空白态与最后提问时间
  std::optional<CachedSessionListMeta> readCachedSessionMeta(std::string_view session_id) const;

  // 读取单会话投影缓存中的标题
  std::optional<std::string> readCachedSessionTitle(std::string_view session_id) const;

  // 无损合并更新单会话投影缓存中的标题（保留 headSeq / turnOutline / subagent 等字段）
  Result<void> updateCachedSessionTitle(std::string_view session_id, std::string_view title) const;

private:
  std::filesystem::path storages_root_;
};

}  // namespace dsh::compat
