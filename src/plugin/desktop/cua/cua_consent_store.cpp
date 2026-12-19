#include "plugin/desktop/cua/cua_types.h"

#include "base/log.h"
#include "compat/storage_json.h"

#include <algorithm>
#include <cstddef>

namespace dsh::plugin::cua {

std::vector<std::string> collectCuaAppAttributes(const CuaAppInfo& app) {
  std::vector<std::string> attrs;
  auto pushUnique = [&](std::string val) {
    if (val.empty()) return;
    if (std::find(attrs.begin(), attrs.end(), val) == attrs.end()) {
      attrs.push_back(std::move(val));
    }
  };
  auto normExe = [](std::string s) {
    std::replace(s.begin(), s.end(), '/', '\\');
    return s;
  };
  const std::string aumid_l = toLowerAscii(trimAscii(app.aumid));
  if (!aumid_l.empty()) pushUnique("aumid:" + aumid_l);
  const std::string exe_l = normExe(toLowerAscii(trimAscii(app.exe_path)));
  if (!exe_l.empty()) pushUnique("exe:" + exe_l);
  // 识别已规范前缀（aumid:/exe:/pid:），避免二次拼接 "exe:exe:..." 破坏真机 Windows ID 别名闭包
  const std::string id_l = toLowerAscii(trimAscii(app.app_id));
  if (!id_l.empty()) {
    if (id_l.starts_with("aumid:")) {
      if (id_l.size() > 6) pushUnique(id_l);
    } else if (id_l.starts_with("exe:")) {
      if (id_l.size() > 4) pushUnique("exe:" + normExe(id_l.substr(4)));
    } else if (id_l.starts_with("pid:")) {
      // 临时 PID 标识不参与跨应用共享属性匹配
    } else if (id_l.find('\\') != std::string::npos || id_l.find('/') != std::string::npos ||
               id_l.ends_with(".exe")) {
      pushUnique("exe:" + normExe(id_l));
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

// 展示列表去重且严格拒绝优先：合并同应用及共享 AUMID/exe 传递闭包内的全部已有条目，任一 Denied 均胜出
void CuaConsentManager::pushDecisionDenyFirst(std::vector<CuaAppDecisionRow>& out, const CuaAppDecisionRow& row) {
  auto mergeAttrs = [](std::vector<std::string>& dst, const std::vector<std::string>& src) {
    for (const auto& a : src) {
      if (std::find(dst.begin(), dst.end(), a) == dst.end()) dst.push_back(a);
    }
  };
  std::vector<size_t> matched;
  for (size_t i = 0; i < out.size(); ++i) {
    if (out[i].app_id == row.app_id ||
        (!row.attributes.empty() && hasSharedCuaAttribute(out[i].attributes, row.attributes))) {
      matched.push_back(i);
    }
  }
  if (matched.empty()) {
    out.push_back(row);
    return;
  }
  auto& primary = out[matched.front()];
  std::vector<std::string> merged_attrs = primary.attributes;
  mergeAttrs(merged_attrs, row.attributes);
  bool any_denied = (primary.state == CuaAppDecisionState::Denied);
  auto foldRow = [&](const CuaAppDecisionRow& candidate) {
    if (candidate.state == CuaAppDecisionState::Denied) {
      if (!any_denied) {
        primary = candidate;
        any_denied = true;
      } else {
        primary.persistent = primary.persistent || candidate.persistent;
      }
    } else if (!any_denied) {
      primary.persistent = primary.persistent || candidate.persistent;
    }
  };
  foldRow(row);
  for (size_t k = 1; k < matched.size(); ++k) {
    const auto& other = out[matched[k]];
    mergeAttrs(merged_attrs, other.attributes);
    foldRow(other);
  }
  primary.attributes = std::move(merged_attrs);
  for (size_t k = matched.size(); k > 1; --k) {
    out.erase(out.begin() + static_cast<std::ptrdiff_t>(matched[k - 1]));
  }
}

void CuaConsentManager::sortDecisionRows(std::vector<CuaAppDecisionRow>& out) {
  std::sort(out.begin(), out.end(), [](const CuaAppDecisionRow& a, const CuaAppDecisionRow& b) {
    if (a.state != b.state) return static_cast<int>(a.state) < static_cast<int>(b.state);
    return toLowerAscii(a.display_name) < toLowerAscii(b.display_name);
  });
}

void CuaConsentManager::loadPersistentGrantsLocked() {
  persistent_grants_.clear();
  persistent_denials_.clear();
  persistent_session_grants_.clear();
  auto loaded = compat::loadSingleJsonUnit(storages_root_, "cua_permissions", 1);
  if (!loaded || !loaded->global.is_object()) {
    return;
  }
  auto readStr = [](const nlohmann::json& obj, const char* k) -> std::string {
    if (auto it = obj.find(k); it != obj.end() && it->is_string()) return it->get<std::string>();
    return {};
  };
  auto parseList = [&readStr](const nlohmann::json& obj, const char* key, std::vector<PersistentGrant>& dst) {
    if (!obj.contains(key) || !obj[key].is_array()) return;
    for (const auto& g : obj[key]) {
      if (!g.is_object()) continue;
      PersistentGrant pg;
      pg.app_id = readStr(g, "app_id");
      pg.display_name = readStr(g, "display_name");
      pg.exe_path = readStr(g, "exe_path");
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
  if (auto sit = loaded->global.find("session_grants"); sit != loaded->global.end() && sit->is_array()) {
    for (const auto& sg : *sit) {
      if (!sg.is_object()) continue;
      PersistentSessionGrant psg;
      psg.session_id = readStr(sg, "session_id");
      psg.grant.app_id = readStr(sg, "app_id");
      psg.grant.display_name = readStr(sg, "display_name");
      psg.grant.exe_path = readStr(sg, "exe_path");
      if (sg.contains("attributes") && sg["attributes"].is_array()) {
        for (const auto& a : sg["attributes"]) {
          if (a.is_string() && !a.get_ref<const std::string&>().empty()) psg.grant.attributes.push_back(a.get<std::string>());
        }
      }
      if (!psg.session_id.empty() && (!psg.grant.app_id.empty() || !psg.grant.attributes.empty())) {
        persistent_session_grants_.push_back(std::move(psg));
      }
    }
  }
  bool dismissed = false;
  if (auto it = loaded->global.find("first_use_dismissed"); it != loaded->global.end() && it->is_boolean()) {
    dismissed = it->get<bool>();
  }
  first_use_dismissed_ = dismissed || !persistent_grants_.empty() || !persistent_denials_.empty();
}

compat::JsonUnitDocument CuaConsentManager::snapshotPersistentGrantsLocked() const {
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
  nlohmann::json session_arr = nlohmann::json::array();
  for (const auto& sg : persistent_session_grants_) {
    session_arr.push_back({
        {"session_id", sg.session_id},
        {"app_id", sg.grant.app_id},
        {"display_name", sg.grant.display_name},
        {"exe_path", sg.grant.exe_path},
        {"attributes", sg.grant.attributes},
    });
  }
  compat::JsonUnitDocument doc;
  doc.name = "cua_permissions";
  doc.version = 1;
  doc.global = {
      {"grants", encodeList(persistent_grants_)},
      {"denials", encodeList(persistent_denials_)},
      {"session_grants", std::move(session_arr)},
      {"first_use_dismissed", first_use_dismissed_},
  };
  return doc;
}

bool CuaConsentManager::flushPersistentGrants() const {
  // 固定锁序 persist_mu_ -> mu_：仅在锁内快照内存状态，随后在 mu_ 外完成 FileLock 与落盘 I/O，杜绝阻塞并发读与乱序覆盖
  std::scoped_lock plk(persist_mu_);
  compat::JsonUnitDocument doc;
  {
    std::scoped_lock lk(mu_);
    doc = snapshotPersistentGrantsLocked();
  }
  auto saved = compat::saveSingleJsonUnit(storages_root_, doc);
  if (!saved) {
    // 写盘失败不能静默吞掉：记录告警并返回 false，调用方可感知（内存态授权在当前进程仍生效）
    DSH_LOG_WARN("cua.consent", "Persist CUA permissions failed: " + saved.error().message);
    return false;
  }
  return true;
}

bool CuaConsentManager::erasePersistentMatchingLocked(std::vector<PersistentGrant>& list,
                                                      std::string_view app_id,
                                                      const std::vector<std::string>& attrs) {
  const size_t before = list.size();
  list.erase(std::remove_if(list.begin(), list.end(),
                            [&](const PersistentGrant& pg) {
                              return pg.app_id == app_id || hasSharedCuaAttribute(pg.attributes, attrs);
                            }),
             list.end());
  return list.size() != before;
}

std::vector<CuaAppDecisionRow> CuaConsentManager::listSavedAppDecisions() const {
  std::vector<CuaAppDecisionRow> out;
  std::scoped_lock lk(mu_);
  for (const auto& pd : persistent_denials_) {
    pushDecisionDenyFirst(out, CuaAppDecisionRow{{}, pd.app_id, pd.display_name, pd.exe_path,
                                                 CuaAppDecisionState::Denied, pd.attributes, true});
  }
  for (const auto& pg : persistent_grants_) {
    pushDecisionDenyFirst(out, CuaAppDecisionRow{{}, pg.app_id, pg.display_name, pg.exe_path,
                                                 CuaAppDecisionState::Allowed, pg.attributes, true});
  }
  sortDecisionRows(out);
  return out;
}

}  // namespace dsh::plugin::cua
