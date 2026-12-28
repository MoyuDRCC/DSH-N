#include "plugin/builtins/connectors_service.h"

#include "base/crypto.h"
#include "base/log.h"
#include "compat/cordis_mcp_patch.h"
#include "compat/credential_template.h"
#include "proto/mcp_oauth.h"

#include <algorithm>
#include <array>
#include <sstream>
#include <unordered_set>
#include <utility>

namespace dsh::plugin {

namespace {

Error makeRefused(std::string msg) {
  return Error::make(ErrorDomain::Format, "REFUSED", std::move(msg));
}

Error makeConflict() {
  return Error::make(ErrorDomain::LockContention, "CONFLICT",
                     "the server rows changed; read the servers again");
}

std::unordered_set<std::string> collectForeignRefs(const std::vector<compat::McpServerConfig>& others) {
  std::unordered_set<std::string> refs;
  for (const auto& row : others) {
    for (const auto& r : compat::extractMcpServerCredentialRefs(row)) {
      refs.insert(r);
    }
  }
  return refs;
}

std::string resolveRowId(const compat::McpServerConfig& row) {
  return row.cordis_row_id.empty() ? ("mcp-server-" + row.name) : row.cordis_row_id;
}

std::string joinProblemCodes(const std::vector<compat::McpDraftProblem>& problems) {
  std::ostringstream ss;
  for (size_t i = 0; i < problems.size(); ++i) {
    if (i > 0) ss << ", ";
    ss << problems[i].code;
  }
  return ss.str();
}

// 轻量占位插件：仅控制「插件」页中「连接器」标签页开关；实际无 UI 运行时服务由 connector-runtime 托管
class ConnectorsTabBuiltinPlugin final : public IPlugin {
public:
  Result<void> activate(PluginContext&) override { return Result<void>::success(); }
};

}  // namespace

ConnectorsService::ConnectorsService(std::shared_ptr<compat::ConfigStore> config_store,
                                     std::shared_ptr<compat::CredentialStore> creds,
                                     std::shared_ptr<McpManagerService> mcp_mgr,
                                     std::vector<compat::McpServerConfig> initial_rows)
    : config_store_(std::move(config_store)),
      creds_(std::move(creds)),
      mcp_mgr_(std::move(mcp_mgr)) {
  std::array<uint8_t, 32> raw_key{};
  (void)crypto::randomBytes(raw_key);
  hmac_key_.assign(reinterpret_cast<const char*>(raw_key.data()), raw_key.size());
  crypto::secureWipeMemory(raw_key.data(), raw_key.size());

  cached_snapshot_.revision = compat::computeMcpPatchRevision(initial_rows);
  cached_snapshot_.rows = std::move(initial_rows);
}

ConnectorsService::~ConnectorsService() {
  if (!hmac_key_.empty()) {
    crypto::secureWipeMemory(hmac_key_.data(), hmac_key_.size());
    hmac_key_.clear();
  }
}

void ConnectorsService::updateCache(const ConnectorsSnapshot& snap) {
  std::scoped_lock lk(cache_mu_);
  cached_snapshot_ = snap;
}

void ConnectorsService::notifyUi() {
  std::function<void()> cb;
  {
    std::scoped_lock lk(cache_mu_);
    cb = ui_notify_;
  }
  if (cb) cb();
}

void ConnectorsService::setUiNotify(std::function<void()> cb) {
  std::scoped_lock lk(cache_mu_);
  ui_notify_ = std::move(cb);
}

ConnectorsSnapshot ConnectorsService::cachedSnapshot() const {
  std::scoped_lock lk(cache_mu_);
  return cached_snapshot_;
}

Result<ConnectorsSnapshot> ConnectorsService::loadSnapshotFromDiskLocked() {
  if (!config_store_) {
    return cachedSnapshot();
  }
  auto res = config_store_->loadMcpPatchSnapshot();
  if (!res) return res.error();
  ConnectorsSnapshot snap{std::move(res.value().rows), std::move(res.value().revision)};
  updateCache(snap);
  return snap;
}

Result<ConnectorsSnapshot> ConnectorsService::snapshot() {
  if (!config_store_) {
    return cachedSnapshot();
  }
  auto res = config_store_->loadMcpPatchSnapshot();
  if (!res) return res.error();
  ConnectorsSnapshot snap{std::move(res.value().rows), std::move(res.value().revision)};
  updateCache(snap);
  return snap;
}

Result<void> ConnectorsService::dropGrantLocked(
    const compat::McpServerConfig& target,
    const std::vector<compat::McpServerConfig>& other_rows) {
  if (target.auth_mode != "oauth") return Result<void>::success();

  // 运行中的自定义行交由 McpManagerService 先停连再删 Grant（保留动态客户端记录）
  if (!target.disabled && mcp_mgr_ && mcp_mgr_->isUserServerRunning(target.name)) {
    return mcp_mgr_->signOut(target.name);
  }

  const std::string key = proto::McpOAuthClient::grantKeyFor(target);
  if (!compat::CredentialStore::isValidRecordKey(key)) {
    return Result<void>::success();
  }

  // 关闭或启动失败的行仅当无其他自定义行共享且无官方连接器占用该 Grant 键时才删除记录
  for (const auto& other : other_rows) {
    if (other.auth_mode == "oauth" && proto::McpOAuthClient::grantKeyFor(other) == key) {
      return Result<void>::success();
    }
  }
  if (mcp_mgr_ && mcp_mgr_->isOAuthKeyOwnedByManaged(key)) {
    return Result<void>::success();
  }
  if (creds_) {
    if (auto del = creds_->deleteRecord(key); !del) return del;
  }
  if (mcp_mgr_) {
    mcp_mgr_->notifyCredentialRecordUpdated(key);
  }
  return Result<void>::success();
}

Result<ConnectorsSnapshot> ConnectorsService::saveServerLocked(
    const compat::McpServerDraft& draft,
    std::string_view expected_revision,
    const std::optional<std::string>& existing_row_id) {
  if (!config_store_ || !creds_ || !mcp_mgr_) {
    return makeRefused("custom MCP servers require ConfigStore, CredentialStore, and McpManagerService");
  }

  // 1) 一级 revision 乐观锁校验
  auto cur_res = loadSnapshotFromDiskLocked();
  if (!cur_res) return cur_res.error();
  const ConnectorsSnapshot& cur = cur_res.value();
  if (cur.revision != expected_revision) {
    return makeConflict();
  }

  // 2) 定位原行并禁止编辑已删/不可编辑行或通过编辑改名
  std::optional<compat::McpServerConfig> prev_opt;
  std::vector<compat::McpServerConfig> other_rows;
  other_rows.reserve(cur.rows.size());
  for (const auto& row : cur.rows) {
    if (existing_row_id.has_value() && resolveRowId(row) == *existing_row_id) {
      prev_opt = row;
    } else {
      other_rows.push_back(row);
    }
  }
  if (existing_row_id.has_value()) {
    if (!prev_opt.has_value() || prev_opt->uneditable || prev_opt->name != draft.name) {
      return makeRefused(
          "the server row cannot be edited: it is gone, the form cannot read it, or the draft renames it");
    }
  }

  // 防越权校验：新建行禁止自定义 oauth_credential_key，编辑行不得篡改为其他行的键名
  const std::string expected_oauth_key =
      prev_opt.has_value() ? prev_opt->oauth_credential_key : std::string{};
  if (!draft.oauth_credential_key.empty() && draft.oauth_credential_key != expected_oauth_key) {
    return makeRefused("the server names an OAuth credential key its entry does not use");
  }

  // 3) 11 条共享表单规则校验（复用 compat::validateMcpServerDraft）
  std::vector<std::string> existing_names;
  existing_names.reserve(other_rows.size());
  for (const auto& o : other_rows) existing_names.push_back(o.name);
  const std::vector<std::string> reserved_official = mcp_mgr_->managedServerNames();

  const auto problems = compat::validateMcpServerDraft(draft, existing_names, reserved_official);
  if (!problems.empty()) {
    return makeRefused("the server cannot be saved: " + joinProblemCodes(problems));
  }

  // 4) 防越权检查：草稿中携带的既有凭据引用必须属于原行自身使用过的引用集合
  std::unordered_set<std::string> prev_used_refs;
  if (prev_opt.has_value()) {
    for (const auto& r : compat::extractMcpServerCredentialRefs(*prev_opt)) {
      prev_used_refs.insert(r);
    }
  }
  auto checkNamedRef = [&](const std::optional<std::string>& ref) -> Result<void> {
    if (ref.has_value() && !ref->empty() && !prev_used_refs.contains(*ref)) {
      return makeRefused("the server names a credential reference its entry does not use");
    }
    return Result<void>::success();
  };
  for (const auto& r : draft.env) {
    if (auto ok = checkNamedRef(r.ref); !ok) return ok.error();
  }
  for (const auto& r : draft.headers) {
    if (auto ok = checkNamedRef(r.ref); !ok) return ok.error();
  }
  if (auto ok = checkNamedRef(draft.token_ref); !ok) return ok.error();

  // 5) 编译目标配置并检查新建 ownedRefs 不与其他行凭据引用碰撞
  std::vector<compat::McpDraftSecret> new_secrets;
  compat::McpServerConfig next_cfg =
      compat::buildMcpServerConfigFromDraft(draft, prev_opt, &new_secrets);

  const auto foreign_refs = collectForeignRefs(other_rows);
  const auto next_owned = compat::extractOwnedMcpCredentialRefs(next_cfg.name, next_cfg);
  for (const auto& ref : next_owned) {
    if (foreign_refs.contains(ref)) {
      return makeRefused("the server would share the credential reference " + ref +
                         " with another server");
    }
  }

  // 6) 写前经 McpManagerService 预检合并后配置（防 OAuth credentialKey 等冲突）
  std::vector<compat::McpServerConfig> candidate_rows = cur.rows;
  if (existing_row_id.has_value()) {
    for (auto& r : candidate_rows) {
      if (resolveRowId(r) == *existing_row_id) {
        r = next_cfg;
        break;
      }
    }
  } else {
    candidate_rows.push_back(next_cfg);
  }
  if (auto valid = mcp_mgr_->validateUserServers(candidate_rows); !valid) {
    return makeRefused(valid.error().message);
  }

  // 7) 若编辑移除 OAuth，必须先受保护地清理 Grant
  if (prev_opt.has_value() && prev_opt->auth_mode == "oauth" && next_cfg.auth_mode != "oauth") {
    if (auto dropped = dropGrantLocked(*prev_opt, other_rows); !dropped) {
      return makeRefused(dropped.error().message);
    }
  }

  // 8) 二级文件锁内乐观锁写盘（经 ConfigStore::mutateMcpPatch）
  auto write_res = config_store_->mutateMcpPatch(
      expected_revision, [&](std::vector<compat::McpServerConfig>& disk_rows) -> Result<void> {
        if (existing_row_id.has_value()) {
          bool replaced = false;
          for (auto& r : disk_rows) {
            if (resolveRowId(r) == *existing_row_id) {
              r = next_cfg;
              replaced = true;
              break;
            }
          }
          if (!replaced) return makeRefused("the server row is gone");
        } else {
          disk_rows.push_back(next_cfg);
        }
        return Result<void>::success();
      });
  if (!write_res) return write_res.error();

  ConnectorsSnapshot written{std::move(write_res.value().rows),
                             std::move(write_res.value().revision)};

  // 9) 驱动 McpManagerService 对账；若失败立即回滚配置文件且绝不落盘新密钥
  if (auto rec = mcp_mgr_->reconcileUserServers(written.rows); !rec) {
    (void)config_store_->mutateMcpPatch(
        written.revision, [&](std::vector<compat::McpServerConfig>& rollback_rows) -> Result<void> {
          rollback_rows = cur.rows;
          return Result<void>::success();
        });
    (void)loadSnapshotFromDiskLocked();
    return makeRefused(rec.error().message);
  }

  // 10) 配置生效后再写入新密钥并通知 McpManagerService 唤醒重连
  for (const auto& sec : new_secrets) {
    if (auto set_r = creds_->setRef(sec.ref, sec.value); !set_r) {
      updateCache(written);
      return makeRefused(set_r.error().message);
    }
    mcp_mgr_->notifyCredentialRefUpdated(sec.ref);
  }

  // 11) 清理旧行不再引用且不被任何其他行共享的 ownedRefs
  if (prev_opt.has_value()) {
    std::unordered_set<std::string> kept_owned(next_owned.begin(), next_owned.end());
    for (const auto& old_ref : compat::extractOwnedMcpCredentialRefs(prev_opt->name, *prev_opt)) {
      if (!kept_owned.contains(old_ref) && !foreign_refs.contains(old_ref)) {
        if (auto unset_r = creds_->unsetRef(old_ref); !unset_r) {
          DSH_LOG_WARN("connectors", "Failed to unset retired ref " + old_ref + ": " + unset_r.error().message);
        }
      }
    }
  }

  updateCache(written);
  return written;
}

Result<ConnectorsSnapshot> ConnectorsService::saveServer(
    const compat::McpServerDraft& draft,
    std::string_view expected_revision,
    const std::optional<std::string>& existing_row_id) {
  auto run = [&]() {
    std::scoped_lock lk(serial_mu_);
    return saveServerLocked(draft, expected_revision, existing_row_id);
  };
  auto res = run();
  notifyUi();
  return res;
}

Result<ConnectorsSnapshot> ConnectorsService::removeServerLocked(
    std::string_view row_id,
    std::string_view expected_revision) {
  if (!config_store_ || !creds_ || !mcp_mgr_) {
    return makeRefused("custom MCP servers require ConfigStore, CredentialStore, and McpManagerService");
  }
  auto cur_res = loadSnapshotFromDiskLocked();
  if (!cur_res) return cur_res.error();
  if (cur_res.value().revision != expected_revision) return makeConflict();

  std::optional<compat::McpServerConfig> target_opt;
  std::vector<compat::McpServerConfig> other_rows;
  for (const auto& row : cur_res.value().rows) {
    if (resolveRowId(row) == row_id) target_opt = row;
    else other_rows.push_back(row);
  }
  if (!target_opt.has_value()) return makeRefused("the server row is gone");
  if (target_opt->inherited) {
    return makeRefused(
        "the profile patch does not add this server row; switch it off instead of removing it");
  }

  // 不可编辑行仅删行不动任何 Grant 与凭据；可编辑 OAuth 行先删 Grant
  if (!target_opt->uneditable && target_opt->auth_mode == "oauth") {
    if (auto dropped = dropGrantLocked(*target_opt, other_rows); !dropped) {
      return makeRefused(dropped.error().message);
    }
  }

  auto mut = config_store_->mutateMcpPatch(
      expected_revision, [&](std::vector<compat::McpServerConfig>& disk_rows) -> Result<void> {
        const size_t before = disk_rows.size();
        disk_rows.erase(std::remove_if(disk_rows.begin(), disk_rows.end(),
                                       [&](const compat::McpServerConfig& r) {
                                         return resolveRowId(r) == row_id;
                                       }),
                        disk_rows.end());
        if (disk_rows.size() == before) return makeRefused("the server row is gone");
        return Result<void>::success();
      });
  if (!mut) return mut.error();

  ConnectorsSnapshot next_snap{std::move(mut.value().rows), std::move(mut.value().revision)};
  (void)mcp_mgr_->reconcileUserServers(next_snap.rows);
  if (!target_opt->uneditable) {
    const auto foreign_refs = collectForeignRefs(other_rows);
    for (const auto& ref : compat::extractOwnedMcpCredentialRefs(target_opt->name, *target_opt)) {
      if (!foreign_refs.contains(ref)) {
        (void)creds_->unsetRef(ref);
      }
    }
  }
  updateCache(next_snap);
  return next_snap;
}

Result<ConnectorsSnapshot> ConnectorsService::removeServer(std::string_view row_id,
                                                           std::string_view expected_revision) {
  auto run = [&]() {
    std::scoped_lock lk(serial_mu_);
    return removeServerLocked(row_id, expected_revision);
  };
  auto res = run();
  notifyUi();
  return res;
}

Result<ConnectorsSnapshot> ConnectorsService::setServerEnabledLocked(
    std::string_view row_id,
    bool enabled,
    std::string_view expected_revision) {
  if (!config_store_ || !mcp_mgr_) {
    return makeRefused("custom MCP servers require ConfigStore and McpManagerService");
  }
  auto cur_res = loadSnapshotFromDiskLocked();
  if (!cur_res) return cur_res.error();
  if (cur_res.value().revision != expected_revision) return makeConflict();

  auto candidate = cur_res.value().rows;
  compat::McpServerConfig* target = nullptr;
  for (auto& row : candidate) {
    if (resolveRowId(row) == row_id) {
      target = &row;
      break;
    }
  }
  if (!target) return makeRefused("the server row is gone");
  if (target->uneditable) return makeRefused("uneditable MCP server row cannot be toggled");

  target->disabled = !enabled;
  if (enabled) {
    if (auto valid = mcp_mgr_->validateUserServers(candidate); !valid) {
      return makeRefused(valid.error().message);
    }
  }

  auto mut = config_store_->mutateMcpPatch(
      expected_revision, [&](std::vector<compat::McpServerConfig>& disk_rows) -> Result<void> {
        for (auto& r : disk_rows) {
          if (resolveRowId(r) == row_id) {
            r.disabled = !enabled;
            return Result<void>::success();
          }
        }
        return makeRefused("the server row is gone");
      });
  if (!mut) return mut.error();

  ConnectorsSnapshot next_snap{std::move(mut.value().rows), std::move(mut.value().revision)};
  (void)mcp_mgr_->reconcileUserServers(next_snap.rows);
  updateCache(next_snap);
  return next_snap;
}

Result<ConnectorsSnapshot> ConnectorsService::setServerEnabled(std::string_view row_id,
                                                               bool enabled,
                                                               std::string_view expected_revision) {
  auto run = [&]() {
    std::scoped_lock lk(serial_mu_);
    return setServerEnabledLocked(row_id, enabled, expected_revision);
  };
  auto res = run();
  notifyUi();
  return res;
}

// 扫描全部 5 个外部工具配置（Codex / Claude Code / Kimi Code / ZCode / Antigravity）
Result<proto::McpImportAllScan> ConnectorsService::scanImports() {
  auto snap_res = snapshot();
  if (!snap_res) return snap_res.error();
  const std::vector<std::string> reserved_official =
      mcp_mgr_ ? mcp_mgr_->managedServerNames() : std::vector<std::string>{};
  return proto::discoverAllExternalMcpServers(snap_res.value().rows, reserved_official, hmac_key_);
}

Result<std::vector<McpImportItemOutcome>> ConnectorsService::importServers(
    const std::vector<McpImportPick>& picks) {
  std::vector<McpImportItemOutcome> outcomes;
  outcomes.reserve(picks.size());

  {
    std::scoped_lock lk(serial_mu_);
    if (!config_store_ || !creds_ || !mcp_mgr_) {
      return makeRefused("custom MCP servers require ConfigStore, CredentialStore, and McpManagerService");
    }

    // 锁内单次读取磁盘快照与 5 路外部配置，避免导入 K 个服务器时重复磁盘解析 K 遍（同时保留逐项 HMAC 与实时重名复核）
    auto init_snap = loadSnapshotFromDiskLocked();
    if (!init_snap) {
      for (const auto& pick : picks) {
        outcomes.push_back({pick.id, McpImportItemOutcomeStatus::Failed, init_snap.error().message});
      }
      return outcomes;
    }
    ConnectorsSnapshot cur_snap = std::move(init_snap.value());
    const auto rescan =
        proto::discoverAllExternalMcpServers(cur_snap.rows, mcp_mgr_->managedServerNames(), hmac_key_);

    auto findInRescan = [&](std::string_view pick_id) -> const proto::McpImportResolvedItem* {
      auto findIn = [&](const proto::McpImportSourceScan& scan) -> const proto::McpImportResolvedItem* {
        for (const auto& item : scan.resolved) {
          if (item.preview.id == pick_id) return &item;
        }
        return nullptr;
      };
      if (const auto* r = findIn(rescan.codex)) return r;
      if (const auto* r = findIn(rescan.claude_code)) return r;
      if (const auto* r = findIn(rescan.kimi_code)) return r;
      if (const auto* r = findIn(rescan.zcode)) return r;
      return findIn(rescan.antigravity);
    };

    // 锁内直接在内存中推进 cur_snap（由 saveServerLocked 返回最新快照），避免每项重复读盘与冗余重检官方名
    for (const auto& pick : picks) {
      const proto::McpImportResolvedItem* found = findInRescan(pick.id);
      if (!found || !found->draft.has_value() ||
          !crypto::constantTimeEquals(found->preview.hmac_digest, pick.hmac_digest)) {
        outcomes.push_back({pick.id, McpImportItemOutcomeStatus::Skipped, {}});
        continue;
      }

      const std::string target_norm = compat::makeMcpCredentialRef(found->draft->name, "");
      const bool taken = std::any_of(cur_snap.rows.begin(), cur_snap.rows.end(), [&](const auto& r) {
        return compat::makeMcpCredentialRef(r.name, "") == target_norm;
      });
      if (taken) {
        outcomes.push_back({pick.id, McpImportItemOutcomeStatus::Skipped, {}});
        continue;
      }

      auto saved = saveServerLocked(*found->draft, cur_snap.revision, std::nullopt);
      if (saved) {
        cur_snap = std::move(saved.value());
        outcomes.push_back({pick.id, McpImportItemOutcomeStatus::Imported, {}});
      } else {
        outcomes.push_back({pick.id, McpImportItemOutcomeStatus::Failed, saved.error().message});
      }
    }
  }

  notifyUi();
  return outcomes;
}

Result<proto::McpProbeResult> ConnectorsService::probeServer(std::string_view row_id,
                                                             std::stop_token stop) {
  if (!mcp_mgr_) {
    return makeRefused("McpManagerService is unavailable");
  }
  auto snap_res = snapshot();
  if (!snap_res) return snap_res.error();
  for (const auto& row : snap_res.value().rows) {
    if (resolveRowId(row) == row_id) {
      if (row.uneditable) return makeRefused("cannot probe uneditable MCP server row");
      return mcp_mgr_->probeServer(row, stop);
    }
  }
  return makeRefused("the server row is gone");
}

void ConnectorsService::onExternalPatchReloaded(const compat::McpPatchSnapshot& snap) {
  {
    std::scoped_lock lk(serial_mu_);
    ConnectorsSnapshot next{snap.rows, snap.revision};
    updateCache(next);
    if (mcp_mgr_) {
      if (auto r = mcp_mgr_->reconcileUserServers(snap.rows); !r) {
        DSH_LOG_WARN("connectors", "External MCP reload reconcile failed: " + r.error().message);
      }
    }
  }
  notifyUi();
}

void registerConnectorsTabPlugin(PluginManager& mgr) {
  PluginManifest m;
  m.id = "connectors";
  m.package_name = "@deepseek-ai/dsh-client-ui-connectors";
  m.name_zh = "连接器";
  m.name_en = "Connectors";
  m.desc_zh = "在“插件”页新增“连接器”标签，可查看、安装和打开官方连接器。";
  m.desc_en = "Add a Connectors tab to Plugins to view, install, and open official connectors.";
  m.detail_zh = "在“插件”页新增“连接器”标签，可查看、安装和打开官方连接器，并管理或导入自定义 MCP 服务器。";
  m.detail_en =
      "Add a Connectors tab to Plugins to view, install, and open official connectors, as well as "
      "manage or import custom MCP servers.";
  m.icon = "connectors";
  m.experimental = true;
  m.listed_by_default = true;
  m.default_enabled = false;
  m.depends_on = {"connector-runtime"};
  m.declared_components = {
      {"service", "connectors-tab", "Connectors tab and custom MCP management entry", true, false,
       "“连接器”标签页与自定义 MCP 管理入口"},
  };
  mgr.registerBuiltin(std::move(m), []() { return std::make_unique<ConnectorsTabBuiltinPlugin>(); });
}

}  // namespace dsh::plugin
