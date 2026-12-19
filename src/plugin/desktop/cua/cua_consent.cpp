#include "plugin/desktop/cua/cua_types.h"

#include "agent/interaction.h"
#include "compat/paths.h"
#include "compat/storage_json.h"

#include <algorithm>
#include <unordered_map>
#include <unordered_set>

namespace dsh::plugin::cua {

namespace {

enum class MatchedDecision : uint8_t { None = 0, Allowed = 1, Denied = 2 };

// 严格拒绝优先的会话决定扫描：与 unordered_map 遍历顺序无关
MatchedDecision matchSessionDecisions(const std::unordered_map<std::string, CuaAppDecisionRow>& decisions,
                                      std::string_view app_id,
                                      const std::vector<std::string>& app_attrs) {
  bool allowed = false;
  for (const auto& [_, row] : decisions) {
    if (row.app_id == app_id || hasSharedCuaAttribute(row.attributes, app_attrs)) {
      if (row.state == CuaAppDecisionState::Denied) return MatchedDecision::Denied;
      if (row.state == CuaAppDecisionState::Allowed) allowed = true;
    }
  }
  return allowed ? MatchedDecision::Allowed : MatchedDecision::None;
}

}  // namespace

struct CuaConsentManager::SessionConsentState {
  bool allow_all_in_session = false;
  std::unordered_map<std::string, CuaAppDecisionRow> decisions;  // key = app_id
  // 由 allow_all_apps / allow_all_in_session 快速路径自动放行的 decision 键；
  // 仅用于在关闭“全部放行”时回收自动许可，显式 allow_once / allow_always 不在此集合中
  std::unordered_set<std::string> auto_allowed;
  std::unordered_map<std::string, CuaAppInfo> handles;           // key = app_handle
  std::unordered_map<std::string, std::string> app_to_handle;    // key = app_id -> app_handle
};

CuaConsentManager::CuaConsentManager(std::filesystem::path storages_root)
    : storages_root_(storages_root.empty() ? compat::nativeDataDir(compat::resolveDshHome())
                                           : std::move(storages_root)) {
  std::scoped_lock lk(mu_);
  loadPersistentGrantsLocked();
}

bool CuaConsentManager::clearAutoAllowedLocked(SessionConsentState& st) {
  if (st.auto_allowed.empty()) return false;
  bool changed = false;
  for (const auto& aid : st.auto_allowed) {
    // 仅删除仍为 Allowed 的自动行；用户显式拒绝覆盖过的行保留 Denied 语义
    if (auto dit = st.decisions.find(aid);
        dit != st.decisions.end() && dit->second.state == CuaAppDecisionState::Allowed) {
      st.decisions.erase(dit);
      changed = true;
    }
    if (auto hit = st.app_to_handle.find(aid); hit != st.app_to_handle.end()) {
      st.handles.erase(hit->second);
      st.app_to_handle.erase(hit);
      changed = true;
    }
  }
  st.auto_allowed.clear();
  return changed;
}

uint64_t CuaConsentManager::sessionEpochLocked(std::string_view session_id) const {
  auto it = session_clear_epochs_.find(std::string(session_id));
  return it == session_clear_epochs_.end() ? 0 : it->second;
}

std::vector<std::string> CuaConsentManager::collectRelatedAttributesLocked(
    std::string_view app_id,
    bool include_grants,
    bool include_denials,
    bool include_sessions,
    const std::vector<std::string>& seed_attrs) const {
  std::vector<std::string> attrs;
  auto absorb = [&](const std::vector<std::string>& src) -> bool {
    bool added = false;
    for (const auto& a : src) {
      if (std::find(attrs.begin(), attrs.end(), a) == attrs.end()) {
        attrs.push_back(a);
        added = true;
      }
    }
    return added;
  };
  absorb(seed_attrs);
  if (!app_id.empty()) {
    CuaAppInfo seed;
    seed.app_id = std::string(app_id);
    absorb(collectCuaAppAttributes(seed));
  }
  // 迭代展开 AUMID <-> exe_path 传递闭包，确保按任意别名撤销/清除时命中全部关联记录与活跃句柄
  bool changed = true;
  while (changed) {
    changed = false;
    if (include_grants) {
      for (const auto& pg : persistent_grants_) {
        if (pg.app_id == app_id || hasSharedCuaAttribute(pg.attributes, attrs)) {
          changed |= absorb(pg.attributes);
        }
      }
    }
    if (include_denials) {
      for (const auto& pd : persistent_denials_) {
        if (pd.app_id == app_id || hasSharedCuaAttribute(pd.attributes, attrs)) {
          changed |= absorb(pd.attributes);
        }
      }
    }
    if (include_sessions) {
      for (const auto& [_, st] : sessions_) {
        if (!st) continue;
        for (const auto& [k, row] : st->decisions) {
          if (k == app_id || hasSharedCuaAttribute(row.attributes, attrs)) {
            changed |= absorb(row.attributes);
          }
        }
        for (const auto& [__, h_app] : st->handles) {
          const auto h_attrs = collectCuaAppAttributes(h_app);
          if (h_app.app_id == app_id || hasSharedCuaAttribute(h_attrs, attrs)) {
            changed |= absorb(h_attrs);
          }
        }
      }
      // 跨重启保留的“本会话允许”授权同样参与 AUMID <-> exe 属性闭包
      for (const auto& sg : persistent_session_grants_) {
        if (sg.grant.app_id == app_id || hasSharedCuaAttribute(sg.grant.attributes, attrs)) {
          changed |= absorb(sg.grant.attributes);
        }
      }
    }
  }
  return attrs;
}

bool CuaConsentManager::confirmFirstUseIfNeeded(std::string_view session_id,
                                                int delegation_depth,
                                                agent::IUserInteractionGate* interaction,
                                                std::stop_token stop) {
  if (delegation_depth > 0 || !interaction || stop.stop_requested()) return false;
  auto alreadyCompleted = [&]() -> bool {
    std::scoped_lock lk(mu_);
    if (first_use_dismissed_ || !persistent_grants_.empty() || !persistent_denials_.empty()) {
      first_use_dismissed_ = true;
      return true;
    }
    return false;
  };
  if (alreadyCompleted()) return false;

  // 可取消单飞等待：先构造 stop_callback 再持锁，保证析构按 LIFO 先解锁再注销回调，彻底杜绝自锁与 ABBA 死锁
  {
    std::stop_callback sc(stop, [this]() {
      {
        std::scoped_lock slk(first_use_mu_);
      }
      first_use_cv_.notify_all();
    });
    std::unique_lock flk(first_use_mu_);
    first_use_cv_.wait(flk, [&]() { return !first_use_in_flight_ || stop.stop_requested(); });
    if (stop.stop_requested()) return false;
    if (alreadyCompleted()) return false;
    first_use_in_flight_ = true;
  }

  struct FlightRelease {
    CuaConsentManager* self = nullptr;
    ~FlightRelease() {
      if (!self) return;
      {
        std::scoped_lock flk(self->first_use_mu_);
        self->first_use_in_flight_ = false;
      }
      self->first_use_cv_.notify_all();
    }
  } release_guard{this};

  const auto cfg = config();
  agent::UserQuestionItem q;
  q.id = std::string(agent::kCuaFirstUseQuestionId);
  q.header = "新功能：自动电脑操作";
  q.question = std::string(agent::kCuaFirstUseQuestion);
  q.detail = std::string(agent::kCuaFirstUseDetail);
  q.options = {{std::string(agent::kCuaFirstUseAck), ""}};
  q.multi_select = false;
  q.blocking_timeout_ms = cfg.approval_timeout_ms;

  const auto resp = interaction->askQuestions(session_id, "", {q}, stop);
  if (stop.stop_requested() || resp.timed_out) {
    // 超时或轮次中止时不落盘 first_use_dismissed，保留下次继续提示
    return false;
  }

  // 仅当用户显式点击「知道了」或用户在交互界面主动 Esc 关闭时才落盘；
  // 非交互门禁（CLI/SDK 拒绝）或应用退出/强制取消返回 cancelled && !dismissed_by_user，绝不误落盘
  const bool explicit_ack =
      (!resp.cancelled && !resp.answers.empty() && !resp.answers[0].empty() &&
       trimAscii(resp.answers[0][0]) == agent::kCuaFirstUseAck);
  const bool user_esc_dismiss = (resp.cancelled && resp.dismissed_by_user);
  if (!explicit_ack && !user_esc_dismiss) {
    return false;
  }

  {
    std::scoped_lock lk(mu_);
    first_use_dismissed_ = true;
  }
  flushPersistentGrants();
  fireUiNotify();
  return true;
}

void CuaConsentManager::setConfig(CuaConfig cfg) {
  offer_skill_.store(cfg.offer_skill, std::memory_order_release);
  bool allow_all_disabled = false;
  {
    std::scoped_lock lk(cfg_mu_);
    allow_all_disabled = cfg_.allow_all_apps && !cfg.allow_all_apps;
    cfg_ = std::move(cfg);
  }
  if (allow_all_disabled) {
    // allow_all_apps 关闭：回收自动放行的许可与句柄，并通过 revoke 回调失效 UIA 快照与按住输入；
    // 仍处于会话级全部放行（本会话或委托根会话）的会话保持有效。根会话映射在锁外解析，避免持 mu_ 访问会话存储。
    std::unordered_map<std::string, std::string> root_of;
    {
      std::scoped_lock lk(mu_);
      for (const auto& [sid, st] : sessions_) {
        if (st) root_of.emplace(sid, std::string{});
      }
    }
    for (auto& [sid, root] : root_of) root = resolveRootSessionId(sid);

    std::vector<std::string> revoked_sids;
    {
      std::scoped_lock lk(mu_);
      for (auto& [sid, st] : sessions_) {
        if (!st) continue;
        bool still_allow_all = st->allow_all_in_session;
        if (!still_allow_all) {
          if (auto rit = root_of.find(sid);
              rit != root_of.end() && !rit->second.empty() && rit->second != sid) {
            if (auto parent = sessions_.find(rit->second); parent != sessions_.end() && parent->second) {
              still_allow_all = parent->second->allow_all_in_session;
            }
          }
        }
        if (!still_allow_all && clearAutoAllowedLocked(*st)) revoked_sids.push_back(sid);
      }
    }
    std::function<void(std::string_view)> cb;
    {
      std::scoped_lock lk(notify_mu_);
      cb = on_revoke_;
    }
    if (cb) {
      for (const auto& rsid : revoked_sids) cb(rsid);
    }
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

  // 会话清理代际：审批弹窗阻塞期间会话若被 clearSession 销毁，代际变化后不得重建 Allowed 行或 session grant
  uint64_t session_epoch = 0;
  {
    std::scoped_lock lk(mu_);
    session_epoch = sessionEpochLocked(sid);
  }

  // 统一写入会话决定并维护来源标记：auto_allowed=true 表示该行由 allow_all 快速路径自动生成，可被整体回收
  auto setDecision = [](SessionConsentState& st, CuaAppDecisionRow row, bool auto_allowed) {
    const std::string key = row.app_id;
    if (auto_allowed) st.auto_allowed.insert(key);
    else st.auto_allowed.erase(key);
    st.decisions[key] = std::move(row);
  };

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

  // 单次持锁完成全部免弹窗快速判定（持久化拒绝 / 会话既有决定 / 父会话继承 / 持久化允许 / 会话全放行），
  // 并在首次引导确认返回后二次复核，避免等待引导卡期间已被其他调用、黑名单或设置页变更绕过
  auto tryFastAuthorize = [&]() -> std::optional<Result<std::string>> {
    const auto latest_cfg = config();
    if (matchesBlockedKeywords(hay, latest_cfg.blocked_apps)) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                         "Application '" + app.display_name + "' is blocked by blocked_apps policy");
    }
    bool need_persist = false;
    bool need_ui_notify = false;
    std::optional<Result<std::string>> fast_res;
    {
      std::unique_lock lk(mu_);
      if (sessionEpochLocked(sid) != session_epoch) {
        // 会话在等待串行化 / 引导期间已被销毁：返回取消且不重建任何会话状态
        return Result<std::string>(Error::make(ErrorDomain::Cancelled, "CANCELLED",
                                               "Application authorization cancelled because the session was closed"));
      }
      auto& st = sessions_[sid];
      if (!st) st = std::make_shared<SessionConsentState>();

      // 恢复跨重启的 “Allow for this session”：clearSession 只清内存句柄；子会话继承根会话的 grant
      for (auto& sg : persistent_session_grants_) {
        const bool same_session = sg.session_id == sid ||
            (delegation_depth > 0 && root_sid != sid && sg.session_id == root_sid);
        if (!same_session) continue;
        if (sg.grant.app_id != app.app_id && !hasSharedCuaAttribute(sg.grant.attributes, app_attrs)) continue;
        for (const auto& a : app_attrs) {
          if (std::find(sg.grant.attributes.begin(), sg.grant.attributes.end(), a) == sg.grant.attributes.end()) {
            sg.grant.attributes.push_back(a);
            need_persist = true;
          }
        }
        setDecision(*st, CuaAppDecisionRow{sid, sg.grant.app_id, sg.grant.display_name, sg.grant.exe_path,
                                            CuaAppDecisionState::Allowed, sg.grant.attributes, false}, false);
      }

      // 跨会话持久化“始终拒绝”优先于非黑名单自动放行（支持共享 AUMID / exe 属性并自动归并新别名，除非用户显式清除拒绝）
      for (auto& pd : persistent_denials_) {
        if (pd.app_id == app.app_id || hasSharedCuaAttribute(pd.attributes, app_attrs)) {
          for (const auto& a : app_attrs) {
            if (std::find(pd.attributes.begin(), pd.attributes.end(), a) == pd.attributes.end()) {
              pd.attributes.push_back(a);
              need_persist = true;
            }
          }
          // 保留会话内已有的本地临时拒绝（persistent=false），避免后续清除全局拒绝时误删本会话的局部拒绝
          const auto existing_it = st->decisions.find(app.app_id);
          const bool keep_local_refusal = (existing_it != st->decisions.end() &&
                                           existing_it->second.state == CuaAppDecisionState::Denied &&
                                           !existing_it->second.persistent);
          setDecision(*st, CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                              CuaAppDecisionState::Denied, pd.attributes, !keep_local_refusal}, false);
          fast_res = Error::make(
              ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
              "Access to '" + app.display_name +
                  "' is persistently denied. Clear the refusal in Computer Use settings to allow it again.");
          need_ui_notify = true;
          break;
        }
      }

      // 按 app_id 精确匹配或按共享权限属性（共同 AUMID / 可执行文件路径）复用会话内决定；
      // 严格遵循拒绝优先（不受哈希表遍历顺序影响），且优先于 allow_all_apps / allow_all_in_session
      if (!fast_res.has_value()) {
        const auto m = matchSessionDecisions(st->decisions, app.app_id, app_attrs);
        if (m == MatchedDecision::Denied) {
          fast_res = Error::make(
              ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
              "Access to '" + app.display_name +
                  "' was denied in this session. Ask the user or clear refusal in Computer Use settings.");
        } else if (m == MatchedDecision::Allowed) {
          fast_res = issueHandleLocked(*st);
        }
      }

      // 委托子智能体共享根会话的已允许应用授权（绝不越权绕过拒绝，也不在子会话弹窗）
      if (!fast_res.has_value() && delegation_depth > 0 && root_sid != sid) {
        if (auto rit = sessions_.find(root_sid); rit != sessions_.end() && rit->second) {
          const auto& root_st = *rit->second;
          const auto rm = matchSessionDecisions(root_st.decisions, app.app_id, app_attrs);
          if (rm == MatchedDecision::Denied) {
            fast_res = Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                                   "Access to '" + app.display_name + "' was denied in the parent session.");
          } else if (rm == MatchedDecision::Allowed || root_st.allow_all_in_session) {
            // 父会话显式允许（allow_once / allow_always / 持久化会话授权）继承为显式许可；
            // 仅由父会话 allow_all 自动放行而来的行继续标记为自动，根会话关闭放行时一并回收
            bool inherited_explicit = false;
            if (rm == MatchedDecision::Allowed) {
              for (const auto& [rk, rr] : root_st.decisions) {
                if (rr.state == CuaAppDecisionState::Allowed &&
                    (rr.app_id == app.app_id || hasSharedCuaAttribute(rr.attributes, app_attrs)) &&
                    !root_st.auto_allowed.contains(rk)) {
                  inherited_explicit = true;
                  break;
                }
              }
            }
            setDecision(*st, CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                               CuaAppDecisionState::Allowed, app_attrs, false}, !inherited_explicit);
            fast_res = issueHandleLocked(*st);
            need_ui_notify = true;
          }
        }
      }

      // 命中跨会话持久化“始终允许”授权（支持共享 AUMID / exe 属性并自动归并属性）
      if (!fast_res.has_value()) {
        for (auto& pg : persistent_grants_) {
          if (pg.app_id == app.app_id || hasSharedCuaAttribute(pg.attributes, app_attrs)) {
            for (const auto& a : app_attrs) {
              if (std::find(pg.attributes.begin(), pg.attributes.end(), a) == pg.attributes.end()) {
                pg.attributes.push_back(a);
                need_persist = true;
              }
            }
            setDecision(*st, CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                                CuaAppDecisionState::Allowed, pg.attributes, true}, false);
            fast_res = issueHandleLocked(*st);
            need_ui_notify = true;
            break;
          }
        }
      }

      // 若已显式配置 allow_all_apps 或当前会话已授权允许所有应用，直接放行且不再弹出逐应用首次引导卡
      if (!fast_res.has_value() && (latest_cfg.allow_all_apps || st->allow_all_in_session)) {
        setDecision(*st, CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                           CuaAppDecisionState::Allowed, app_attrs, false}, true);
        fast_res = issueHandleLocked(*st);
        need_ui_notify = true;
      }
    }
    if (need_persist) flushPersistentGrants();
    if (need_ui_notify) fireUiNotify();
    return fast_res;
  };

  if (auto fast = tryFastAuthorize(); fast.has_value()) {
    return std::move(*fast);
  }

  // 子智能体不允许直接弹应用授权卡或首次引导卡
  if (delegation_depth > 0 || !interaction) {
    return Error::make(ErrorDomain::Sandbox, "APP_APPROVAL_UNAVAILABLE",
                       "Application access approval requires a top-level interactive session");
  }

  // 首次在桌面交互会话中调用 get_app 前展示一次性功能引导卡（已存在历史授权或已确认过则跳过）
  const bool attended_first_use = confirmFirstUseIfNeeded(sid, delegation_depth, interaction, stop);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Application approval cancelled");
  }
  if (auto fast = tryFastAuthorize(); fast.has_value()) {
    return std::move(*fast);
  }

  static constexpr std::string_view kOptAllowOne = "允许此应用（本次会话）";
  static constexpr std::string_view kOptAllowAlways = "始终允许此应用（跨会话）";
  static constexpr std::string_view kOptDeny = "拒绝";
  static constexpr std::string_view kOptDenyAlways = "始终拒绝此应用（跨会话）";

  agent::UserQuestionItem q;
  q.intent_kind = "cua-app-approval";
  q.header = "自动电脑操作 · 应用授权";
  q.question = "允许智能体控制应用「" + app.display_name + "」？" +
               (app.exe_path.empty() ? "" : ("\n路径：" + app.exe_path)) +
               "\n（授权后智能体可读取该应用界面结构与截屏；系统鼠键输入需在插件页额外开启。）";
  // 附带结构化元数据供桌面端双语席位直接渲染，不解析中文文案
  q.detail = nlohmann::json{{"app_name", app.display_name}, {"exe_path", app.exe_path}}.dump();
  q.options = {
      {std::string(kOptAllowOne), "仅在当前会话内放行该应用，不反复弹窗确认", "allow_once"},
      {std::string(kOptAllowAlways), "跨会话持久放行该应用及共享同一 AUMID/路径的启动器", "allow_always"},
      {std::string(kOptDeny), "本次拒绝不记录；再次访问时会重新询问", "deny_once"},
      {std::string(kOptDenyAlways), "跨会话持久拒绝此应用（可在插件设置中清除）", "deny_always"},
  };
  q.multi_select = false;
  // 用户刚手动确认过首次使用提示说明其在场，同一次 get_app 的应用授权不设超时倒计时
  q.blocking_timeout_ms = attended_first_use ? 0 : cfg.approval_timeout_ms;

  const auto resp = interaction->askQuestions(sid, call_id, {q}, stop);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Application approval cancelled");
  }
  if (resp.timed_out) {
    // 阻塞审批超时自动拒绝但不写入拒绝记录，避免无人值守误封应用
    return Error::make(ErrorDomain::Sandbox, "APP_APPROVAL_TIMEOUT",
                       "Application access approval for '" + app.display_name +
                           "' timed out with no response; permission was not recorded.");
  }

  // Fail-closed：仅严格匹配允许选项（语义 ID 或精确标签）才放行，取消或任意未知文本均按拒绝处理
  std::string chosen;
  if (!resp.cancelled && !resp.answers.empty() && !resp.answers[0].empty()) {
    chosen = trimAscii(resp.answers[0][0]);
  }
  const bool allow_one = (chosen == kOptAllowOne || chosen == "allow_once");
  const bool allow_always = (chosen == kOptAllowAlways || chosen == "allow_always");
  const bool deny_always = (chosen == kOptDenyAlways || chosen == "deny_always");

  std::string handle;
  bool need_persist = false;
  std::vector<std::string> revoked_sids;
  // 弹窗阻塞期间配置可能已更新 blocked_apps：通过 config()（持 cfg_mu_）安全复核硬黑名单（Fail-closed）
  const auto post_ask_cfg = config();
  if (matchesBlockedKeywords(hay, post_ask_cfg.blocked_apps)) {
    return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                       "Application '" + app.display_name + "' is blocked by blocked_apps policy");
  }
  {
    std::unique_lock lk(mu_);
    if (sessionEpochLocked(sid) != session_epoch) {
      // 审批弹窗阻塞期间会话已被销毁：绝不重建 Allowed 行、句柄或 session grant
      return Error::make(ErrorDomain::Cancelled, "CANCELLED",
                         "Application approval cancelled because the session was closed");
    }
    auto& st = sessions_[sid];
    if (!st) st = std::make_shared<SessionConsentState>();
    // 展开含活跃会话桥接在内的传递闭包，确保反向持久化条目（始终允许 vs 始终拒绝）无别名残留冲突
    const auto closure_attrs =
        (allow_always || deny_always) ? collectRelatedAttributesLocked(app.app_id, true, true, true, app_attrs)
                                      : app_attrs;
    auto mergeIntoList = [&](std::vector<PersistentGrant>& list) -> PersistentGrant {
      PersistentGrant merged{app.app_id, app.display_name, app.exe_path, closure_attrs};
      std::vector<PersistentGrant> kept;
      for (auto& existing : list) {
        if (existing.app_id == app.app_id || hasSharedCuaAttribute(existing.attributes, closure_attrs)) {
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
    if (allow_always) {
      // 始终允许与始终拒绝严格互斥
      erasePersistentMatchingLocked(persistent_denials_, app.app_id, closure_attrs);
      const PersistentGrant merged = mergeIntoList(persistent_grants_);
      need_persist = true;
      setDecision(*st, CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                         CuaAppDecisionState::Allowed, merged.attributes, true}, false);
      handle = issueHandleLocked(*st);
    } else if (allow_one) {
      setDecision(*st, CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                         CuaAppDecisionState::Allowed, app_attrs, false}, false);
      handle = issueHandleLocked(*st);
    } else if (deny_always) {
      erasePersistentMatchingLocked(persistent_grants_, app.app_id, closure_attrs);
      const PersistentGrant merged = mergeIntoList(persistent_denials_);
      need_persist = true;
      setDecision(*st, CuaAppDecisionRow{sid, app.app_id, app.display_name, app.exe_path,
                                         CuaAppDecisionState::Denied, merged.attributes, true}, false);
      // 跨会话始终拒绝必须同步吊销其他活跃会话匹配该应用（含共享 AUMID/exe 别名）的句柄并失效其 UIA 快照
      for (auto& [other_sid, other_st] : sessions_) {
        if (!other_st) continue;
        bool revoked_in_session = false;
        for (auto& [k, row] : other_st->decisions) {
          if (k == app.app_id || hasSharedCuaAttribute(row.attributes, closure_attrs)) {
            if (row.state != CuaAppDecisionState::Denied) {
              revoked_in_session = true;
              row.state = CuaAppDecisionState::Denied;
              row.persistent = true;
            } else if (other_sid == sid) {
              row.persistent = true;
            }
            other_st->auto_allowed.erase(k);
            if (auto hit = other_st->app_to_handle.find(k); hit != other_st->app_to_handle.end()) {
              other_st->handles.erase(hit->second);
              other_st->app_to_handle.erase(hit);
              revoked_in_session = true;
            }
          }
        }
        for (auto hit = other_st->handles.begin(); hit != other_st->handles.end();) {
          if (hit->second.app_id == app.app_id ||
              hasSharedCuaAttribute(collectCuaAppAttributes(hit->second), closure_attrs)) {
            other_st->app_to_handle.erase(hit->second.app_id);
            hit = other_st->handles.erase(hit);
            revoked_in_session = true;
          } else {
            ++hit;
          }
        }
        if (revoked_in_session) {
          revoked_sids.push_back(other_sid);
        }
      }
    }
    // 普通 Deny 不写入任何状态：下次访问重新询问（对齐上游）
    if (allow_one || allow_always) {
      const auto& grant_attrs = allow_always ? closure_attrs : app_attrs;
      bool merged_session = false;
      for (auto& sg : persistent_session_grants_) {
        if (sg.session_id != sid) continue;
        if (sg.grant.app_id != app.app_id && !hasSharedCuaAttribute(sg.grant.attributes, grant_attrs)) continue;
        for (const auto& a : grant_attrs) {
          if (std::find(sg.grant.attributes.begin(), sg.grant.attributes.end(), a) == sg.grant.attributes.end()) {
            sg.grant.attributes.push_back(a);
          }
        }
        sg.grant.app_id = app.app_id;
        sg.grant.display_name = app.display_name;
        sg.grant.exe_path = app.exe_path;
        merged_session = true;
        break;
      }
      if (!merged_session) {
        persistent_session_grants_.push_back(PersistentSessionGrant{sid,
            PersistentGrant{app.app_id, app.display_name, app.exe_path, grant_attrs}});
      }
      need_persist = true;
    }
    if (deny_always) {
      persistent_session_grants_.erase(
          std::remove_if(persistent_session_grants_.begin(), persistent_session_grants_.end(),
                         [&](const PersistentSessionGrant& sg) {
                           return sg.grant.app_id == app.app_id ||
                                  hasSharedCuaAttribute(sg.grant.attributes, closure_attrs);
                         }),
          persistent_session_grants_.end());
    }
  }
  if (need_persist) flushPersistentGrants();
  if (!revoked_sids.empty()) {
    std::function<void(std::string_view)> cb;
    { std::scoped_lock lk(notify_mu_); cb = on_revoke_; }
    if (cb) {
      for (const auto& rsid : revoked_sids) cb(rsid);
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

  uint64_t session_epoch = 0;
  {
    std::scoped_lock lk(mu_);
    session_epoch = sessionEpochLocked(sid);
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

  const auto cfg = config();
  agent::UserQuestionItem q;
  q.intent_kind = "cua-system-input";
  q.header = "自动电脑操作 · 系统键鼠授权 / System Input Approval";
  q.question =
      "允许智能体直接控制你的键盘和鼠标吗？\n"
      "Allow the agent to directly control your keyboard and mouse?\n\n"
      "允许后，智能体可直接输入按键、移动和点击鼠标，可能会打断你当前的操作。"
      "授权仅在当前会话内有效，关闭会话或重启 DeepSeek Harness 后自动失效。\n"
      "Once allowed, the agent can send keystrokes and move or click the mouse, which may interrupt your work. "
      "This permission applies only to this session and expires when you close the session or restart DeepSeek Harness.";
  q.options = {
      {std::string(kOptAllowSession), "仅本次会话允许本机系统键鼠输入 / Allow local system input for this session",
       "allow_session"},
      {std::string(kOptDeny), "本次会话拒绝系统键鼠输入 / Decline system input for this session", "deny_session"},
  };
  q.multi_select = false;
  q.blocking_timeout_ms = cfg.approval_timeout_ms;

  const auto resp = interaction->askQuestions(session_id, call_id, {q}, stop);
  if (stop.stop_requested()) {
    return Error::make(ErrorDomain::Cancelled, "CANCELLED", "System input approval cancelled");
  }
  if (resp.timed_out) {
    // 阻塞审批超时不写入本会话拒绝状态，下次仍可再次申请
    return Error::make(ErrorDomain::Sandbox, "SYSTEM_INPUT_APPROVAL_TIMEOUT",
                       "System input approval timed out with no response; no input was sent and permission was not recorded.");
  }
  if (resp.cancelled) {
    return Error::make(ErrorDomain::Sandbox, "SYSTEM_INPUT_APPROVAL_CANCELLED",
                       "The system input request was dismissed. Continue without system input unless the user asks to reconsider.");
  }

  std::string chosen;
  if (!resp.answers.empty() && !resp.answers[0].empty()) {
    chosen = trimAscii(resp.answers[0][0]);
  }
  const bool granted = (chosen == kOptAllowSession || chosen == "allow_session");
  {
    std::scoped_lock lk(mu_);
    if (sessionEpochLocked(sid) != session_epoch) {
      // 审批弹窗阻塞期间会话已被销毁：不写入已失效会话的系统键鼠批准状态
      return Error::make(ErrorDomain::Cancelled, "CANCELLED",
                         "System input approval cancelled because the session was closed");
    }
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
  // 会话内显式拒绝/撤销始终优先于 allow_all_apps 与 allow_all_in_session（严格拒绝优先，不受哈希顺序影响）
  const auto sm = matchSessionDecisions(st.decisions, app.app_id, app_attrs);
  if (sm == MatchedDecision::Denied) {
    return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED",
                       "Authorization for '" + app.display_name + "' was denied in this session");
  }
  if (!cfg.allow_all_apps && !st.allow_all_in_session) {
    bool allowed = (sm == MatchedDecision::Allowed);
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
    ++session_clear_epochs_[sid];  // 递增代际，使阻塞中的审批返回后失效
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
  // 撤销放行时同步覆盖委托子会话已继承的自动许可；解析子会话关系不持 mu_
  const auto target_sids = allow_all ? std::vector<std::string>{} : collectDelegatedTargetSessions(sid);
  {
    std::unique_lock lk(mu_);
    auto& st = sessions_[sid];
    if (!st) st = std::make_shared<SessionConsentState>();
    st->allow_all_in_session = allow_all;
    if (!allow_all) {
      for (const auto& tsid : target_sids) {
        auto it = sessions_.find(tsid);
        if (it == sessions_.end() || !it->second) continue;
        // 子会话若自身仍处于“全部放行”，其自动许可保持有效
        if (tsid != sid && it->second->allow_all_in_session) continue;
        clearAutoAllowedLocked(*it->second);
      }
    }
  }
  if (!allow_all) {
    // 即使没有自动许可行，也通知清理该会话及其委托子会话的 UIA 快照与按住输入
    std::function<void(std::string_view)> cb;
    { std::scoped_lock lk(notify_mu_); cb = on_revoke_; }
    if (cb) {
      for (const auto& tsid : target_sids) cb(tsid);
    }
  }
  fireUiNotify();
}

std::vector<CuaAppDecisionRow> CuaConsentManager::listSessionDecisions(std::string_view session_id) const {
  std::vector<CuaAppDecisionRow> out;
  std::scoped_lock lk(mu_);
  // 持久化拒绝优先合并，确保跨会话 deny_always 在所有会话视图中与运行时拒绝优先语义保持一致
  for (const auto& pd : persistent_denials_) {
    pushDecisionDenyFirst(out, CuaAppDecisionRow{std::string(session_id), pd.app_id, pd.display_name, pd.exe_path,
                                                 CuaAppDecisionState::Denied, pd.attributes, true});
  }
  if (session_id.empty()) {
    for (const auto& [_, st] : sessions_) {
      if (!st) continue;
      for (const auto& [__, row] : st->decisions) pushDecisionDenyFirst(out, row);
    }
  } else if (auto it = sessions_.find(std::string(session_id)); it != sessions_.end() && it->second) {
    for (const auto& [_, row] : it->second->decisions) pushDecisionDenyFirst(out, row);
  }
  // 合并跨重启保留的“Allow for this session”授权，避免重启后列表丢失本会话已保存的许可
  for (const auto& sg : persistent_session_grants_) {
    if (!session_id.empty() && sg.session_id != session_id) continue;
    pushDecisionDenyFirst(out, CuaAppDecisionRow{sg.session_id, sg.grant.app_id, sg.grant.display_name,
                                                 sg.grant.exe_path, CuaAppDecisionState::Allowed,
                                                 sg.grant.attributes, false});
  }
  for (const auto& pg : persistent_grants_) {
    pushDecisionDenyFirst(out, CuaAppDecisionRow{std::string(session_id), pg.app_id, pg.display_name, pg.exe_path,
                                                 CuaAppDecisionState::Allowed, pg.attributes, true});
  }
  sortDecisionRows(out);
  return out;
}

std::vector<std::string> CuaConsentManager::collectDelegatedTargetSessions(const std::string& sid) const {
  std::vector<std::string> target_sids;
  if (sid.empty()) return target_sids;
  std::vector<std::string> candidate_sids;
  {
    std::scoped_lock lk(mu_);
    candidate_sids.reserve(sessions_.size());
    for (const auto& [k, _] : sessions_) candidate_sids.push_back(k);
  }
  target_sids.push_back(sid);
  for (const auto& k : candidate_sids) {
    if (k != sid && resolveRootSessionId(k) == sid) {
      target_sids.push_back(k);
    }
  }
  return target_sids;
}

void CuaConsentManager::revokeApp(std::string_view session_id, std::string_view app_id) {
  const std::string sid(session_id);
  const std::string aid(app_id);

  // 先在锁外解析归属同一根会话的委托子会话列表，确保撤销父会话权限时同步收回子会话已缓存句柄（严禁持 mu_ 调外部回调）
  const auto target_sids = collectDelegatedTargetSessions(sid);

  bool need_persist = false;
  {
    std::scoped_lock lk(mu_);
    const auto target_attrs = collectRelatedAttributesLocked(aid, true, true, true);

    // 在删除持久化条目之前捕获展示名称与路径，供 allow_all 场景下补写显式 Denied 记录
    std::string disp_name;
    std::string exe_path;
    auto captureMeta = [&](const std::string& name, const std::string& exe) {
      if (disp_name.empty() && !name.empty()) disp_name = name;
      if (exe_path.empty() && !exe.empty()) exe_path = exe;
    };
    if (!sid.empty()) {
      if (auto it = sessions_.find(sid); it != sessions_.end() && it->second) {
        for (const auto& [k, row] : it->second->decisions) {
          if (k == aid || hasSharedCuaAttribute(row.attributes, target_attrs)) {
            captureMeta(row.display_name, row.exe_path);
          }
        }
        for (const auto& [__, h_app] : it->second->handles) {
          if (h_app.app_id == aid || hasSharedCuaAttribute(collectCuaAppAttributes(h_app), target_attrs)) {
            captureMeta(h_app.display_name, h_app.exe_path);
          }
        }
      }
    }
    for (const auto& pg : persistent_grants_) {
      if (pg.app_id == aid || hasSharedCuaAttribute(pg.attributes, target_attrs)) {
        captureMeta(pg.display_name, pg.exe_path);
      }
    }
    for (const auto& pd : persistent_denials_) {
      if (pd.app_id == aid || hasSharedCuaAttribute(pd.attributes, target_attrs)) {
        captureMeta(pd.display_name, pd.exe_path);
      }
    }
    if (disp_name.empty()) disp_name = aid;

    const bool erased_denials = erasePersistentMatchingLocked(persistent_denials_, aid, target_attrs);
    const bool erased_grants = erasePersistentMatchingLocked(persistent_grants_, aid, target_attrs);
    need_persist = (erased_denials || erased_grants);

    auto revokeIn = [&](SessionConsentState& st, const std::string& row_sid, bool ensure_denied_entry) {
      bool matched_any = false;
      std::vector<std::string> matched_ids;
      for (auto& [k, row] : st.decisions) {
        if (k == aid || hasSharedCuaAttribute(row.attributes, target_attrs)) {
          row.state = CuaAppDecisionState::Denied;
          row.persistent = false;
          matched_any = true;
          matched_ids.push_back(k);
          // 显式撤销后该行不再是自动放行许可，关闭 allow_all 时不得再按自动行处理
          st.auto_allowed.erase(k);
        }
      }
      if (ensure_denied_entry && !matched_any && !aid.empty()) {
        st.decisions[aid] = CuaAppDecisionRow{row_sid, aid, disp_name, exe_path,
                                              CuaAppDecisionState::Denied, target_attrs, false};
        st.auto_allowed.erase(aid);
        matched_ids.push_back(aid);
      }
      for (const auto& mid : matched_ids) {
        if (auto hit = st.app_to_handle.find(mid); hit != st.app_to_handle.end()) {
          st.handles.erase(hit->second);
          st.app_to_handle.erase(hit);
        }
      }
      // 同步清扫 allow_all 模式下签发但尚未落盘 decisions 的活跃句柄（含共享 AUMID/exe 别名）
      for (auto it = st.handles.begin(); it != st.handles.end();) {
        if (it->second.app_id == aid ||
            hasSharedCuaAttribute(collectCuaAppAttributes(it->second), target_attrs)) {
          st.app_to_handle.erase(it->second.app_id);
          it = st.handles.erase(it);
        } else {
          ++it;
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
    } else {
      auto& root_ptr = sessions_[sid];
      if (!root_ptr) root_ptr = std::make_shared<SessionConsentState>();
      for (const auto& tsid : target_sids) {
        if (auto it = sessions_.find(tsid); it != sessions_.end() && it->second) {
          revokeIn(*it->second, tsid, true);
        }
      }
      // 显式撤销当前会话授权时，同步删除已落盘的 session grant；全局撤销（sid 空）保留现有会话授权
      for (auto it = persistent_session_grants_.begin(); it != persistent_session_grants_.end();) {
        const bool same_session = it->session_id == sid ||
            std::find(target_sids.begin(), target_sids.end(), it->session_id) != target_sids.end();
        if (same_session && (it->grant.app_id == aid || hasSharedCuaAttribute(it->grant.attributes, target_attrs))) {
          it = persistent_session_grants_.erase(it);
          need_persist = true;
        } else {
          ++it;
        }
      }
    }
  }
  if (need_persist) flushPersistentGrants();
  if (!target_sids.empty()) {
    std::function<void(std::string_view)> cb;
    { std::scoped_lock lk(notify_mu_); cb = on_revoke_; }
    if (cb) {
      for (const auto& tsid : target_sids) cb(tsid);
    }
  }
  fireUiNotify();
}

void CuaConsentManager::clearRefusal(std::string_view session_id, std::string_view app_id) {
  const std::string sid(session_id);
  const std::string aid(app_id);
  const auto target_sids = collectDelegatedTargetSessions(sid);
  bool need_persist = false;
  {
    std::scoped_lock lk(mu_);
    // 同步收集与该 app_id 共享 AUMID/可执行路径属性的拒绝条目，避免解除拒绝后仍被同伴记录拦截
    const auto target_attrs = collectRelatedAttributesLocked(aid, false, true, true);
    need_persist = erasePersistentMatchingLocked(persistent_denials_, aid, target_attrs);

    auto clearIn = [&](SessionConsentState& st, bool persistent_only) {
      for (auto it = st.decisions.begin(); it != st.decisions.end();) {
        if (it->second.state == CuaAppDecisionState::Denied &&
            (!persistent_only || it->second.persistent) &&
            (it->first == aid || hasSharedCuaAttribute(it->second.attributes, target_attrs))) {
          it = st.decisions.erase(it);
        } else {
          ++it;
        }
      }
    };
    if (sid.empty()) {
      for (auto& [_, st] : sessions_) if (st) clearIn(*st, false);
    } else {
      for (const auto& tsid : target_sids) {
        if (auto it = sessions_.find(tsid); it != sessions_.end() && it->second) {
          clearIn(*it->second, false);
        }
      }
      // 若同步清除了跨会话持久化拒绝，一并清扫其他活跃会话镜像的 persistent=true 拒绝行，保留其本地临时拒绝
      if (need_persist) {
        for (auto& [other_sid, st] : sessions_) {
          if (!st) continue;
          if (std::find(target_sids.begin(), target_sids.end(), other_sid) == target_sids.end()) {
            clearIn(*st, true);
          }
        }
      }
    }
  }
  if (need_persist) flushPersistentGrants();
  fireUiNotify();
}

void CuaConsentManager::resetSavedAppDecision(std::string_view app_id) {
  const std::string aid(app_id);
  if (aid.empty()) return;
  bool changed = false;
  bool need_persist = false;
  {
    std::scoped_lock lk(mu_);
    // 包含活跃会话中的 AUMID<->exe 桥接关系，确保从合并后的会话行调用 resetSavedAppDecision 能精确清理持久化项
    const auto target_attrs = collectRelatedAttributesLocked(aid, true, true, true);
    const bool erased_grants = erasePersistentMatchingLocked(persistent_grants_, aid, target_attrs);
    const bool erased_denials = erasePersistentMatchingLocked(persistent_denials_, aid, target_attrs);
    if (erased_grants || erased_denials) {
      need_persist = true;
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
  if (need_persist) flushPersistentGrants();
  if (changed) fireUiNotify();
}

}  // namespace dsh::plugin::cua
