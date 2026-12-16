#include "plugin/desktop/cua/cua_types.h"

#include "agent/interaction.h"
#include "compat/paths.h"
#include "compat/storage_json.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace dsh::plugin::cua {

std::vector<std::string> collectCuaAppAttributes(const CuaAppInfo& app) {
  std::vector<std::string> attrs;
  auto pushUnique = [&](std::string val) {
    if (val.empty()) return;
    if (std::find(attrs.begin(), attrs.end(), val) == attrs.end()) {
      attrs.push_back(std::move(val));
    }
  };
  const std::string aumid_l = toLowerAscii(trimAscii(app.aumid));
  if (!aumid_l.empty()) pushUnique("aumid:" + aumid_l);
  const std::string exe_l = toLowerAscii(trimAscii(app.exe_path));
  if (!exe_l.empty()) pushUnique("exe:" + exe_l);
  const std::string id_l = toLowerAscii(trimAscii(app.app_id));
  if (!id_l.empty()) {
    if (id_l.find('\\') != std::string::npos || id_l.ends_with(".exe")) {
      pushUnique("exe:" + id_l);
    } else {
      pushUnique("aumid:" + id_l);
    }
  }
  return attrs;
}

bool hasSharedCuaAttribute(const std::vector<std::string>& a, const std::vector<std::string>& b) {
  for (const auto& x : a) {
    if (std::find(b.begin(), b.end(), x) != b.end()) return true;
  }
  return false;
}

struct CuaConsentManager::SessionConsentState {
  bool allow_all_in_session = false;
  uint64_t revoke_gen = 0;
  std::unordered_map<std::string, CuaAppDecisionRow> decisions;  // key = app_id
  std::unordered_map<std::string, CuaAppInfo> handles;           // key = app_handle
  std::unordered_map<std::string, std::string> app_to_handle;    // key = app_id -> app_handle
};

CuaConsentManager::CuaConsentManager(std::filesystem::path storages_root)
    : storages_root_(storages_root.empty() ? compat::nativeDataDir(compat::resolveDshHome())
                                           : std::move(storages_root)) {
  std::scoped_lock lk(mu_);
  loadPersistentGrantsLocked();
}

void CuaConsentManager::loadPersistentGrantsLocked() {
  persistent_grants_.clear();
  persistent_denials_.clear();
  auto loaded = compat::loadSingleJsonUnit(storages_root_, "cua_permissions", 1);
  if (!loaded || !loaded->global.is_object()) {
    return;
  }
  auto parseList = [](const nlohmann::json& obj, const char* key, std::vector<PersistentGrant>& dst) {
    if (!obj.contains(key) || !obj[key].is_array()) return;
    for (const auto& g : obj[key]) {
      if (!g.is_object()) continue;
      PersistentGrant pg;
      pg.app_id = g.value("app_id", std::string{});
      pg.display_name = g.value("display_name", std::string{});
      pg.exe_path = g.value("exe_path", std::string{});
      if (g.contains("attributes") && g["attributes"].is_array()) {
        for (const auto& a : g["attributes"]) {
          if (a.is_string() && !a.get_ref<const std::string&>().empty()) {
            pg.attributes.push_back(a.get<std::string>());
          }
        }
      }
      if (!pg.app_id.empty() || !pg.attributes.empty()) {
        dst.push_back(std::move(pg));
      }
    }
  };
  parseList(loaded->global, "grants", persistent_grants_);
  parseList(loaded->global, "denials", persistent_denials_);
}

void CuaConsentManager::savePersistentGrantsLocked() const {
  auto encodeList = [](const std::vector<PersistentGrant>& src) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& g : src) {
      arr.push_back({
          {"app_id", g.app_id},
          {"display_name", g.display_name},
          {"exe_path", g.exe_path},
          {"attributes", g.attributes},
      });
    }
    return arr;
  };
  compat::JsonUnitDocument doc;
  doc.name = "cua_permissions";
  doc.version = 1;
  doc.global = {{"grants", encodeList(persistent_grants_)}, {"denials", encodeList(persistent_denials_)}};
  (void)compat::saveSingleJsonUnit(storages_root_, doc);
}

void CuaConsentManager::setConfig(CuaConfig cfg) {
  {
    std::scoped_lock lk(cfg_mu_);
    cfg_ = std::move(cfg);
  }
  fireUiNotify();
}

CuaConfig CuaConsentManager::config() const {
  std::scoped_lock lk(cfg_mu_);
  return cfg_;
}

void CuaConsentManager::bindRevokeCallback(std::function<void(std::string_view)> on_revoke) {
  std::scoped_lock lk(notify_mu_);
  on_revoke_ = std::move(on_revoke);
}

void CuaConsentManager::setRootSessionResolver(std::function<std::string(std::string_view)> resolver) {
  std::scoped_lock lk(notify_mu_);
  root_session_resolver_ = std::move(resolver);
}

std::string CuaConsentManager::resolveRootSessionId(std::string_view session_id) const {
  std::function<std::string(std::string_view)> fn;
  {
    std::scoped_lock lk(notify_mu_);
    fn = root_session_resolver_;
  }
  if (fn && !session_id.empty()) {
    std::string root = fn(session_id);
    if (!root.empty()) return root;
  }
  return std::string(session_id);
}

void CuaConsentManager::setUiNotify(std::function<void()> notify) {
  std::scoped_lock lk(notify_mu_);
  ui_notify_ = std::move(notify);
}

void CuaConsentManager::fireUiNotify() const {
  std::function<void()> fn;
  {
    std::scoped_lock lk(notify_mu_);
    fn = ui_notify_;
  }
  if (fn) fn();
}

Result<std::string> CuaConsentManager::ensureAppAuthorized(std::string_view session_id,
                                                           std::string_view call_id,
                                                           int delegation_depth,
                                                           const CuaAppInfo& app,
                                                           agent::IUserInteractionGate* interaction,
                                                           std::stop_token stop) {
  const std::string sid(session_id);
  const auto cfg = config();

  // 硬黑名单始终优先于所有授权（含 allow_all_apps）
  const std::string hay = app.display_name + " " + app.exe_path + " " + app.aumid + " " + app.app_id;
  if (matchesBlockedKeywords(hay, cfg.blocked_apps)) {
    return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                       "Application '" + app.display_name + "' is blocked by blocked_apps policy");
  }

  // 按 (session_id, app_id) 串行化提问，防止并发工具波次弹出重复授权卡
  std::shared_ptr<std::mutex> ask_mu;
  {
    std::scoped_lock lk(ask_locks_mu_);
    auto& ptr = ask_locks_[sid + "|" + app.app_id];
    if (!ptr) ptr = std::make_shared<std::mutex>();
    ask_mu = ptr;
  }
  std::scoped_lock ask_lk(*ask_mu);

  auto issueHandleLocked = [&](SessionConsentState& st) -> std::string {
    if (auto it = st.app_to_handle.find(app.app_id); it != st.app_to_handle.end()) {
      st.handles[it->second] = app;
      return it->second;
    }
    const std::string h = "app-" + std::to_string(next_handle_seq_++);
    st.handles[h] = app;
    st.app_to_handle[app.app_id] = h;
    return h;
  };

  const std::vector<std::string> app_attrs = collectCuaAppAttributes(app);
  const std::string root_sid = (delegation_depth > 0) ? resolveRootSessionId(sid) : sid;

  {
    std::unique_lock lk(mu_);
    auto& st = sessions_[sid];
    if (!st) st = std::make_shared<SessionConsentState>();

    // 跨会话持久化“始终拒绝”优先于非黑名单自动放行（除非用户显式清除拒绝）
    for (const auto& pd : persistent_denials_) {
      if (pd.app_id == app.app_id || hasSharedCuaAttribute(pd.attributes, app_attrs)) {
        st->decisions[app.app_id] = CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                      CuaAppDecisionState::Denied, pd.attributes, true};
        return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                           "Access to '" + app.display_name +
                               "' is persistently denied. Clear the refusal in Computer Use settings to allow it again.");
      }
    }

    // 按 app_id 精确匹配或按共享权限属性（共同 AUMID / 可执行文件路径）复用会话内决定
    for (const auto& [_, row] : st->decisions) {
      if (row.app_id == app.app_id || hasSharedCuaAttribute(row.attributes, app_attrs)) {
        if (row.state == CuaAppDecisionState::Allowed) {
          return issueHandleLocked(*st);
        }
        if (!cfg.allow_all_apps && !st->allow_all_in_session) {
          return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                             "Access to '" + app.display_name +
                                 "' was denied in this session. Ask the user or clear refusal in Computer Use settings.");
        }
      }
    }

    // 委托子智能体共享根会话的已允许应用授权（绝不越权绕过拒绝，也不在子会话弹窗）
    if (delegation_depth > 0 && root_sid != sid) {
      if (auto rit = sessions_.find(root_sid); rit != sessions_.end() && rit->second) {
        const auto& root_st = *rit->second;
        bool root_allowed = root_st.allow_all_in_session;
        for (const auto& [_, row] : root_st.decisions) {
          if (row.app_id == app.app_id || hasSharedCuaAttribute(row.attributes, app_attrs)) {
            if (row.state == CuaAppDecisionState::Denied) {
              return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                                 "Access to '" + app.display_name + "' was denied in the parent session.");
            }
            if (row.state == CuaAppDecisionState::Allowed) {
              root_allowed = true;
              break;
            }
          }
        }
        if (root_allowed) {
          st->decisions[app.app_id] = CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                        CuaAppDecisionState::Allowed, app_attrs, false};
          std::string h = issueHandleLocked(*st);
          lk.unlock();
          fireUiNotify();
          return h;
        }
      }
    }

    // 命中跨会话持久化“始终允许”授权（支持共享 AUMID / exe 属性并自动归并属性）
    for (auto& pg : persistent_grants_) {
      if (pg.app_id == app.app_id || hasSharedCuaAttribute(pg.attributes, app_attrs)) {
        bool merged = false;
        for (const auto& a : app_attrs) {
          if (std::find(pg.attributes.begin(), pg.attributes.end(), a) == pg.attributes.end()) {
            pg.attributes.push_back(a);
            merged = true;
          }
        }
        if (merged) savePersistentGrantsLocked();
        st->decisions[app.app_id] = CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                      CuaAppDecisionState::Allowed, pg.attributes, true};
        std::string h = issueHandleLocked(*st);
        lk.unlock();
        fireUiNotify();
        return h;
      }
    }
    std::string fast_handle;
    if (cfg.allow_all_apps || st->allow_all_in_session) {
      st->decisions[app.app_id] = CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                    CuaAppDecisionState::Allowed, app_attrs, false};
      fast_handle = issueHandleLocked(*st);
    }
    if (!fast_handle.empty()) {
      // 解锁后再通知 UI，避免同步回调重入 listSessionDecisions 造成死锁
      lk.unlock();
      fireUiNotify();
      return fast_handle;
    }
  }

  // 子智能体不允许直接弹应用授权卡
  if (delegation_depth > 0 || !interaction) {
    return Error::make(ErrorDomain::Sandbox, "APP_APPROVAL_UNAVAILABLE",
                       "Application access approval requires a top-level interactive session");
  }

  static constexpr std::string_view kOptAllowOne = "允许此应用（本次会话）";
  static constexpr std::string_view kOptAllowAlways = "始终允许此应用（跨会话）";
  static constexpr std::string_view kOptAllowAll = "允许所有应用（本次会话不再询问）";
  static constexpr std::string_view kOptDeny = "拒绝（本次会话）";
  static constexpr std::string_view kOptDenyAlways = "始终拒绝此应用（跨会话）";

  agent::UserQuestionItem q;
  q.header = "自动电脑操作 · 应用授权";
  q.question = "允许智能体控制应用「" + app.display_name + "」？" +
               (app.exe_path.empty() ? "" : ("\n路径：" + app.exe_path)) +
               "\n（授权后智能体可读取该应用界面结构与截屏；系统鼠键输入需在插件页额外开启。）";
  q.options = {
      {std::string(kOptAllowOne), "仅在当前会话内放行该应用，不反复弹窗确认"},
      {std::string(kOptAllowAlways), "跨会话持久放行该应用及共享同一 AUMID/路径的启动器"},
      {std::string(kOptAllowAll), "当前会话内放行所有非黑名单应用，不再逐个询问"},
      {std::string(kOptDeny), "本次会话拒绝控制此应用"},
      {std::string(kOptDenyAlways), "跨会话持久拒绝此应用（可在插件设置中清除）"},
  };
  q.multi_select = false;

  const auto resp = interaction->askQuestions(sid, call_id, {q}, stop);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Application approval cancelled");
  }

  // Fail-closed：仅严格匹配允许选项才放行，取消或任意未知文本均按拒绝处理
  std::string chosen;
  if (!resp.cancelled && !resp.answers.empty() && !resp.answers[0].empty()) {
    chosen = trimAscii(resp.answers[0][0]);
  }
  const bool allow_one = (chosen == kOptAllowOne);
  const bool allow_always = (chosen == kOptAllowAlways);
  const bool allow_all = (chosen == kOptAllowAll);
  const bool deny_always = (chosen == kOptDenyAlways);

  std::string handle;
  {
    std::unique_lock lk(mu_);
    auto& st = sessions_[sid];
    if (!st) st = std::make_shared<SessionConsentState>();
    if (allow_all) st->allow_all_in_session = true;
    auto mergeIntoList = [&](std::vector<PersistentGrant>& list) -> PersistentGrant {
      PersistentGrant merged{app.app_id, app.display_name, app.exe_path, app_attrs};
      std::vector<PersistentGrant> kept;
      for (auto& existing : list) {
        if (existing.app_id == app.app_id || hasSharedCuaAttribute(existing.attributes, app_attrs)) {
          for (const auto& a : existing.attributes) {
            if (std::find(merged.attributes.begin(), merged.attributes.end(), a) == merged.attributes.end()) {
              merged.attributes.push_back(a);
            }
          }
        } else {
          kept.push_back(std::move(existing));
        }
      }
      kept.push_back(merged);
      list = std::move(kept);
      return merged;
    };
    auto eraseFromList = [&](std::vector<PersistentGrant>& list) {
      list.erase(std::remove_if(list.begin(), list.end(),
                                [&](const PersistentGrant& pg) {
                                  return pg.app_id == app.app_id || hasSharedCuaAttribute(pg.attributes, app_attrs);
                                }),
                 list.end());
    };
    if (allow_always) {
      // 始终允许与始终拒绝严格互斥
      eraseFromList(persistent_denials_);
      const PersistentGrant merged = mergeIntoList(persistent_grants_);
      savePersistentGrantsLocked();
      st->decisions[app.app_id] = CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                    CuaAppDecisionState::Allowed, merged.attributes, true};
      handle = issueHandleLocked(*st);
    } else if (allow_one || allow_all) {
      st->decisions[app.app_id] = CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                    CuaAppDecisionState::Allowed, app_attrs, false};
      handle = issueHandleLocked(*st);
    } else if (deny_always) {
      eraseFromList(persistent_grants_);
      const PersistentGrant merged = mergeIntoList(persistent_denials_);
      savePersistentGrantsLocked();
      st->decisions[app.app_id] = CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                    CuaAppDecisionState::Denied, merged.attributes, true};
    } else {
      st->decisions[app.app_id] = CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                    CuaAppDecisionState::Denied, app_attrs, false};
    }
  }
  fireUiNotify();

  if (!handle.empty()) return handle;
  return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                     "User denied Computer Use access to '" + app.display_name +
                         "'. Do not attempt to bypass this refusal.");
}

Result<void> CuaConsentManager::ensureSystemInputAuthorized(std::string_view session_id,
                                                            std::string_view call_id,
                                                            int delegation_depth,
                                                            agent::IUserInteractionGate* interaction,
                                                            std::stop_token stop) {
  if (delegation_depth > 0) {
    return Error::make(ErrorDomain::Sandbox, "SYSTEM_INPUT_UNAVAILABLE",
                       "Delegated subagents cannot control the system keyboard or mouse. "
                       "Use window-directed UI Automation actions or report the required system input to the main session.");
  }

  const std::string sid = session_id.empty() ? std::string{} : resolveRootSessionId(session_id);
  if (sid.empty()) {
    return Error::make(ErrorDomain::Sandbox, "SYSTEM_INPUT_APPROVAL_UNAVAILABLE",
                       "System keyboard/mouse approval requires an active session");
  }

  // 按根会话串行化系统键鼠二次审批，防止并发动作弹出重复确认卡
  std::shared_ptr<std::mutex> ask_mu;
  {
    std::scoped_lock lk(ask_locks_mu_);
    auto& ptr = ask_locks_[sid + "|__system_input__"];
    if (!ptr) ptr = std::make_shared<std::mutex>();
    ask_mu = ptr;
  }
  std::scoped_lock ask_lk(*ask_mu);

  {
    std::scoped_lock lk(mu_);
    if (auto it = session_system_input_approved_.find(sid); it != session_system_input_approved_.end()) {
      if (it->second) return Result<void>::success();
      return Error::make(ErrorDomain::Sandbox, "SYSTEM_INPUT_DENIED",
                         "The user declined system keyboard and mouse input for this session. No input was sent. "
                         "Use UI Automation actions instead.");
    }
  }

  if (!interaction) {
    return Error::make(ErrorDomain::Sandbox, "SYSTEM_INPUT_APPROVAL_UNAVAILABLE",
                       "System keyboard/mouse approval requires an interactive session");
  }

  static constexpr std::string_view kOptAllowSession = "允许（本次会话）/ Allow for this session";
  static constexpr std::string_view kOptDeny = "拒绝 / Deny";

  agent::UserQuestionItem q;
  q.header = "自动电脑操作 · 系统键鼠授权 / System Input Approval";
  q.question =
      "允许智能体直接控制你的键盘和鼠标吗？\n"
      "Allow the agent to directly control your keyboard and mouse?\n\n"
      "允许后，智能体可直接输入按键、移动和点击鼠标，可能会打断你当前的操作。"
      "授权仅在当前会话内有效，关闭会话或重启 DeepSeek Harness 后自动失效。\n"
      "Once allowed, the agent can send keystrokes and move or click the mouse, which may interrupt your work. "
      "This permission applies only to this session and expires when you close the session or restart DeepSeek Harness.";
  q.options = {
      {std::string(kOptAllowSession), "仅本次会话允许本机系统键鼠输入 / Allow local system input for this session"},
      {std::string(kOptDeny), "本次会话拒绝系统键鼠输入 / Decline system input for this session"},
  };
  q.multi_select = false;

  const auto resp = interaction->askQuestions(session_id, call_id, {q}, stop);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "System input approval cancelled");
  }
  if (resp.cancelled) {
    return Error::make(ErrorDomain::Sandbox, "SYSTEM_INPUT_APPROVAL_CANCELLED",
                       "The system input request was dismissed. Continue without system input unless the user asks to reconsider.");
  }

  std::string chosen;
  if (!resp.answers.empty() && !resp.answers[0].empty()) {
    chosen = trimAscii(resp.answers[0][0]);
  }
  const bool granted = (chosen == kOptAllowSession);
  {
    std::scoped_lock lk(mu_);
    session_system_input_approved_[sid] = granted;
  }
  fireUiNotify();

  if (granted) return Result<void>::success();
  return Error::make(ErrorDomain::Sandbox, "SYSTEM_INPUT_DENIED",
                     "The user declined system keyboard and mouse input for this session. No input was sent. "
                     "Use UI Automation actions instead.");
}

Result<CuaAppInfo> CuaConsentManager::resolveAuthorizedApp(std::string_view session_id,
                                                           std::string_view app_handle) const {
  const std::string sid(session_id);
  const std::string handle = trimAscii(app_handle);
  if (handle.empty()) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "app_handle is required (call get_app first)");
  }
  const auto cfg = config();
  std::scoped_lock lk(mu_);
  auto sit = sessions_.find(sid);
  if (sit == sessions_.end() || !sit->second) {
    return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                       "No authorized applications in this session; call get_app first");
  }
  const auto& st = *sit->second;
  auto hit = st.handles.find(handle);
  if (hit == st.handles.end()) {
    return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                       "Unknown or revoked app_handle '" + handle + "'; call get_app again");
  }
  const auto& app = hit->second;
  const std::string hay = app.display_name + " " + app.exe_path + " " + app.aumid + " " + app.app_id;
  if (matchesBlockedKeywords(hay, cfg.blocked_apps)) {
    return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                       "Application '" + app.display_name + "' is blocked by blocked_apps policy");
  }
  const auto app_attrs = collectCuaAppAttributes(app);
  for (const auto& pd : persistent_denials_) {
    if (pd.app_id == app.app_id || hasSharedCuaAttribute(pd.attributes, app_attrs)) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                         "Access to '" + app.display_name + "' was persistently denied");
    }
  }
  if (!cfg.allow_all_apps && !st.allow_all_in_session) {
    bool allowed = false;
    for (const auto& [_, row] : st.decisions) {
      if ((row.app_id == app.app_id || hasSharedCuaAttribute(row.attributes, app_attrs)) &&
          row.state == CuaAppDecisionState::Allowed) {
        allowed = true;
        break;
      }
    }
    if (!allowed) {
      for (const auto& pg : persistent_grants_) {
        if (pg.app_id == app.app_id || hasSharedCuaAttribute(pg.attributes, app_attrs)) {
          allowed = true;
          break;
        }
      }
    }
    if (!allowed) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                         "Authorization for '" + app.display_name + "' was revoked");
    }
  }
  return app;
}

void CuaConsentManager::clearSession(std::string_view session_id) {
  const std::string sid(session_id);
  {
    std::scoped_lock lk(mu_);
    sessions_.erase(sid);
    session_system_input_approved_.erase(sid);
  }
  {
    std::scoped_lock lk(ask_locks_mu_);
    const std::string prefix = sid + "|";
    for (auto it = ask_locks_.begin(); it != ask_locks_.end();) {
      if (it->first.starts_with(prefix)) it = ask_locks_.erase(it);
      else ++it;
    }
  }
  fireUiNotify();
}

void CuaConsentManager::clearAllHandles() {
  {
    std::scoped_lock lk(mu_);
    for (auto& [_, st] : sessions_) {
      if (!st) continue;
      st->handles.clear();
      st->app_to_handle.clear();
      ++st->revoke_gen;
    }
  }
  fireUiNotify();
}

CuaEnvStatus CuaConsentManager::queryEnvStatus() const {
  return queryNativeEnvStatus();
}

bool CuaConsentManager::isSessionAllowAll(std::string_view session_id) const {
  if (config().allow_all_apps) return true;
  std::scoped_lock lk(mu_);
  auto it = sessions_.find(std::string(session_id));
  return it != sessions_.end() && it->second && it->second->allow_all_in_session;
}

void CuaConsentManager::setSessionAllowAll(std::string_view session_id, bool allow_all) {
  const std::string sid(session_id);
  if (sid.empty()) return;
  {
    std::unique_lock lk(mu_);
    auto& st = sessions_[sid];
    if (!st) st = std::make_shared<SessionConsentState>();
    st->allow_all_in_session = allow_all;
    if (!allow_all) {
      ++st->revoke_gen;
    }
  }
  if (!allow_all) {
    std::function<void(std::string_view)> cb;
    { std::scoped_lock lk(notify_mu_); cb = on_revoke_; }
    if (cb) cb(sid);
  }
  fireUiNotify();
}

std::vector<CuaAppDecisionRow> CuaConsentManager::listSessionDecisions(std::string_view session_id) const {
  std::vector<CuaAppDecisionRow> out;
  std::scoped_lock lk(mu_);
  auto pushDedup = [&](const CuaAppDecisionRow& row) {
    for (const auto& existing : out) {
      if (existing.app_id == row.app_id ||
          (!row.attributes.empty() && hasSharedCuaAttribute(existing.attributes, row.attributes))) {
        return;
      }
    }
    out.push_back(row);
  };
  if (session_id.empty()) {
    for (const auto& [_, st] : sessions_) {
      if (!st) continue;
      for (const auto& [__, row] : st->decisions) pushDedup(row);
    }
  } else if (auto it = sessions_.find(std::string(session_id)); it != sessions_.end() && it->second) {
    for (const auto& [_, row] : it->second->decisions) pushDedup(row);
  }
  for (const auto& pg : persistent_grants_) {
    pushDedup(CuaAppDecisionRow{std::string(session_id), pg.app_id, pg.display_name, pg.exe_path,
                                CuaAppDecisionState::Allowed, pg.attributes, true});
  }
  for (const auto& pd : persistent_denials_) {
    pushDedup(CuaAppDecisionRow{std::string(session_id), pd.app_id, pd.display_name, pd.exe_path,
                                CuaAppDecisionState::Denied, pd.attributes, true});
  }
  std::sort(out.begin(), out.end(), [](const CuaAppDecisionRow& a, const CuaAppDecisionRow& b) {
    if (a.state != b.state) return static_cast<int>(a.state) < static_cast<int>(b.state);
    return toLowerAscii(a.display_name) < toLowerAscii(b.display_name);
  });
  return out;
}

void CuaConsentManager::revokeApp(std::string_view session_id, std::string_view app_id) {
  const std::string sid(session_id);
  const std::string aid(app_id);
  {
    std::scoped_lock lk(mu_);
    // 收集与该 app_id 共享属性的所有关联键，撤销时联动解除
    std::vector<std::string> target_attrs;
    auto absorb = [&](const std::vector<std::string>& attrs) {
      for (const auto& a : attrs) {
        if (std::find(target_attrs.begin(), target_attrs.end(), a) == target_attrs.end()) {
          target_attrs.push_back(a);
        }
      }
    };
    for (const auto& pg : persistent_grants_) {
      if (pg.app_id == aid) absorb(pg.attributes);
    }
    for (const auto& pd : persistent_denials_) {
      if (pd.app_id == aid) absorb(pd.attributes);
    }
    for (const auto& [_, st] : sessions_) {
      if (!st) continue;
      if (auto dit = st->decisions.find(aid); dit != st->decisions.end()) {
        absorb(dit->second.attributes);
      }
    }
    const auto old_pd_size = persistent_denials_.size();
    persistent_denials_.erase(
        std::remove_if(persistent_denials_.begin(), persistent_denials_.end(),
                       [&](const PersistentGrant& pd) {
                         return pd.app_id == aid || hasSharedCuaAttribute(pd.attributes, target_attrs);
                       }),
        persistent_denials_.end());
    if (persistent_denials_.size() != old_pd_size) {
      savePersistentGrantsLocked();
    }
    const auto old_pg_size = persistent_grants_.size();
    persistent_grants_.erase(
        std::remove_if(persistent_grants_.begin(), persistent_grants_.end(),
                       [&](const PersistentGrant& pg) {
                         return pg.app_id == aid || hasSharedCuaAttribute(pg.attributes, target_attrs);
                       }),
        persistent_grants_.end());
    if (persistent_grants_.size() != old_pg_size) {
      savePersistentGrantsLocked();
    }
    auto revokeIn = [&](SessionConsentState& st) {
      ++st.revoke_gen;
      std::vector<std::string> matched_ids;
      for (auto& [k, row] : st.decisions) {
        if (k == aid || hasSharedCuaAttribute(row.attributes, target_attrs)) {
          row.state = CuaAppDecisionState::Denied;
          row.persistent = false;
          matched_ids.push_back(k);
        }
      }
      for (const auto& mid : matched_ids) {
        if (auto hit = st.app_to_handle.find(mid); hit != st.app_to_handle.end()) {
          st.handles.erase(hit->second);
          st.app_to_handle.erase(hit);
        }
      }
    };
    if (sid.empty()) {
      // 撤销跨会话持久化授权仅停止后续会话自动继承，不影响已运行会话的活跃句柄
      for (auto& [_, st] : sessions_) {
        if (!st) continue;
        for (auto& [k, row] : st->decisions) {
          if (k == aid || hasSharedCuaAttribute(row.attributes, target_attrs)) {
            row.persistent = false;
          }
        }
      }
    } else if (auto it = sessions_.find(sid); it != sessions_.end() && it->second) {
      revokeIn(*it->second);
    }
  }
  if (!sid.empty()) {
    std::function<void(std::string_view)> cb;
    { std::scoped_lock lk(notify_mu_); cb = on_revoke_; }
    if (cb) cb(sid);
  }
  fireUiNotify();
}

void CuaConsentManager::clearRefusal(std::string_view session_id, std::string_view app_id) {
  const std::string sid(session_id);
  const std::string aid(app_id);
  {
    std::scoped_lock lk(mu_);
    // 同步收集与该 app_id 共享 AUMID/可执行路径属性的拒绝条目，避免解除拒绝后仍被同伴记录拦截
    std::vector<std::string> target_attrs;
    auto absorb = [&](const std::vector<std::string>& attrs) {
      for (const auto& a : attrs) {
        if (std::find(target_attrs.begin(), target_attrs.end(), a) == target_attrs.end()) {
          target_attrs.push_back(a);
        }
      }
    };
    for (const auto& pd : persistent_denials_) {
      if (pd.app_id == aid) absorb(pd.attributes);
    }
    for (const auto& [_, st] : sessions_) {
      if (!st) continue;
      if (auto dit = st->decisions.find(aid); dit != st->decisions.end()) {
        absorb(dit->second.attributes);
      }
    }
    const auto old_pd_size = persistent_denials_.size();
    persistent_denials_.erase(
        std::remove_if(persistent_denials_.begin(), persistent_denials_.end(),
                       [&](const PersistentGrant& pd) {
                         return pd.app_id == aid || hasSharedCuaAttribute(pd.attributes, target_attrs);
                       }),
        persistent_denials_.end());
    if (persistent_denials_.size() != old_pd_size) {
      savePersistentGrantsLocked();
    }
    auto clearIn = [&](SessionConsentState& st) {
      for (auto it = st.decisions.begin(); it != st.decisions.end();) {
        if (it->second.state == CuaAppDecisionState::Denied &&
            (it->first == aid || hasSharedCuaAttribute(it->second.attributes, target_attrs))) {
          it = st.decisions.erase(it);
        } else {
          ++it;
        }
      }
    };
    if (sid.empty()) {
      for (auto& [_, st] : sessions_) if (st) clearIn(*st);
    } else if (auto it = sessions_.find(sid); it != sessions_.end() && it->second) {
      clearIn(*it->second);
    }
  }
  fireUiNotify();
}

std::vector<CuaAppDecisionRow> CuaConsentManager::listSavedAppDecisions() const {
  std::vector<CuaAppDecisionRow> out;
  std::scoped_lock lk(mu_);
  auto pushDedup = [&](const CuaAppDecisionRow& row) {
    for (const auto& existing : out) {
      if (existing.app_id == row.app_id ||
          (!row.attributes.empty() && hasSharedCuaAttribute(existing.attributes, row.attributes))) {
        return;
      }
    }
    out.push_back(row);
  };
  for (const auto& pg : persistent_grants_) {
    pushDedup(CuaAppDecisionRow{{}, pg.app_id, pg.display_name, pg.exe_path,
                                CuaAppDecisionState::Allowed, pg.attributes, true});
  }
  for (const auto& pd : persistent_denials_) {
    pushDedup(CuaAppDecisionRow{{}, pd.app_id, pd.display_name, pd.exe_path,
                                CuaAppDecisionState::Denied, pd.attributes, true});
  }
  std::sort(out.begin(), out.end(), [](const CuaAppDecisionRow& a, const CuaAppDecisionRow& b) {
    if (a.state != b.state) return static_cast<int>(a.state) < static_cast<int>(b.state);
    return toLowerAscii(a.display_name) < toLowerAscii(b.display_name);
  });
  return out;
}

void CuaConsentManager::resetSavedAppDecision(std::string_view app_id) {
  const std::string aid(app_id);
  if (aid.empty()) return;
  bool changed = false;
  {
    std::scoped_lock lk(mu_);
    std::vector<std::string> target_attrs;
    auto absorb = [&](const std::vector<std::string>& attrs) {
      for (const auto& a : attrs) {
        if (std::find(target_attrs.begin(), target_attrs.end(), a) == target_attrs.end()) {
          target_attrs.push_back(a);
        }
      }
    };
    for (const auto& pg : persistent_grants_) {
      if (pg.app_id == aid) absorb(pg.attributes);
    }
    for (const auto& pd : persistent_denials_) {
      if (pd.app_id == aid) absorb(pd.attributes);
    }

    const size_t old_pg = persistent_grants_.size();
    persistent_grants_.erase(
        std::remove_if(persistent_grants_.begin(), persistent_grants_.end(),
                       [&](const PersistentGrant& pg) {
                         return pg.app_id == aid || hasSharedCuaAttribute(pg.attributes, target_attrs);
                       }),
        persistent_grants_.end());
    const size_t old_pd = persistent_denials_.size();
    persistent_denials_.erase(
        std::remove_if(persistent_denials_.begin(), persistent_denials_.end(),
                       [&](const PersistentGrant& pd) {
                         return pd.app_id == aid || hasSharedCuaAttribute(pd.attributes, target_attrs);
                       }),
        persistent_denials_.end());

    if (persistent_grants_.size() != old_pg || persistent_denials_.size() != old_pd) {
      savePersistentGrantsLocked();
      changed = true;
    }

    // 同步更新活跃会话中的持久标记：放行保留当前会话句柄，拒绝条目则解除以恢复再次询问
    for (auto& [_, st] : sessions_) {
      if (!st) continue;
      for (auto it = st->decisions.begin(); it != st->decisions.end();) {
        const bool match = (it->first == aid || hasSharedCuaAttribute(it->second.attributes, target_attrs));
        if (!match) {
          ++it;
          continue;
        }
        if (it->second.state == CuaAppDecisionState::Denied && it->second.persistent) {
          it = st->decisions.erase(it);
          changed = true;
        } else {
          if (it->second.persistent) {
            it->second.persistent = false;
            changed = true;
          }
          ++it;
        }
      }
    }
  }
  if (changed) fireUiNotify();
}

}  // namespace dsh::plugin::cua
