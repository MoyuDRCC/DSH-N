#include "agent/multi/schedule_service.h"

#include "agent/multi/tz_zoneinfo.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/storage_json.h"

#include <algorithm>
#include <filesystem>
#include <unordered_set>

namespace dsh::agent {

namespace {

std::string defaultReservedSessionId(std::string_view task_id) {
  return "session-schedule-" + crypto::sha256Hex(task_id);
}

void appendUniqueString(std::vector<std::string>& vec, const std::string& val) {
  if (val.empty()) return;
  if (std::find(vec.begin(), vec.end(), val) == vec.end()) vec.push_back(val);
}

// 活跃任务按 scheduledAt 升序，非活跃按最近活动时间降序，等值按 id 升序
bool compareLoadedRecords(const ScheduleRecord& a, const ScheduleRecord& b) {
  const bool a_act = (a.raw_status == "active");
  const bool b_act = (b.raw_status == "active");
  if (a_act != b_act) return a_act > b_act;
  if (a_act) {
    if (a.timing.scheduled_at_ms != b.timing.scheduled_at_ms) {
      return a.timing.scheduled_at_ms < b.timing.scheduled_at_ms;
    }
    return a.id < b.id;
  }
  auto recentKey = [](const ScheduleRecord& r) -> std::string_view {
    if (!r.delivery_history.empty() && !r.delivery_history.back().delivered_at.empty()) {
      return r.delivery_history.back().delivered_at;
    }
    if (!r.updated_at_iso.empty()) return r.updated_at_iso;
    if (!r.created_at_iso.empty()) return r.created_at_iso;
    return r.timing.scheduled_at_iso;
  };
  const std::string_view ra = recentKey(a);
  const std::string_view rb = recentKey(b);
  if (ra != rb) return ra > rb;
  return a.id < b.id;
}

}  // namespace

void ScheduleService::loadFromDisk(std::string_view /*default_session_id*/, bool start_timer) {
  if (storages_dir_.empty()) return;

  std::vector<ScheduleRecord> loaded_items;
  std::error_code ec;
  const auto schedule_path = compat::toNativeLongPath(storages_dir_ / "schedule.json");
  bool corrupt = false;
  if (std::filesystem::exists(schedule_path, ec)) {
    auto doc = compat::loadSingleJsonUnit(storages_dir_, "schedule", 3, {1, 2});
    auto fail_corrupt = [&](const std::string& detail) {
      DSH_LOG_ERROR("schedule", "Failed to parse schedule.json: " + detail);
      const auto backup_path = compat::toNativeLongPath(
          storages_dir_ / ("schedule.json.corrupt-" + std::to_string(nowEpochMs())));
      std::error_code copy_ec;
      std::filesystem::copy_file(schedule_path, backup_path,
                                 std::filesystem::copy_options::overwrite_existing, copy_ec);
      corrupt = true;
    };
    if (!doc) {
      fail_corrupt(doc.error().message);
    } else {
      auto tit = doc.value().tables.find("tasks");
      if (tit != doc.value().tables.end()) {
        try {
          for (const auto& [task_key, row] : tit->second) {
            if (!row.is_object() || !row.contains("record")) {
              fail_corrupt("task " + task_key + " is missing record");
              break;
            }
            auto rec_res = ScheduleTimingRecord::fromStorageJson(row["record"]);
            if (!rec_res) {
              fail_corrupt("task " + task_key + ": " + rec_res.error().message);
              break;
            }
            if (rec_res.value().id != task_key) {
              fail_corrupt("task key \"" + task_key + "\" differs from record id \"" + rec_res.value().id + "\"");
              break;
            }
            static const std::unordered_set<std::string> kAllowedKeys = {
                "record", "sessionId", "target", "involvedSessionIds", "status",
                "createdAt", "updatedAt", "lastDelivery", "deliveryHistory", "pendingDelivery"};
            for (auto kit = row.begin(); kit != row.end(); ++kit) {
              if (!kAllowedKeys.contains(kit.key())) {
                fail_corrupt("task " + task_key + " has an unsupported field: " + kit.key());
                break;
              }
            }
            if (corrupt) break;
            ScheduleRecord sr;
            sr.timing = std::move(rec_res.value());
            bool target_has_binding = false;
            if (row.contains("target")) {
              const auto& tj = row["target"];
              auto tr = ScheduleTargetSpec::fromStoredJson(tj, sr.timing.id);
              if (!tr) {
                fail_corrupt("task " + task_key + ": " + tr.error().message);
                break;
              }
              sr.target = std::move(tr.value());
              const std::string tk = tj.value("kind", std::string{});
              target_has_binding = (tk == "session") ||
                                   (tk == "new_once" && tj.contains("sessionId"));
            } else if (row.contains("sessionId")) {
              if (!row["sessionId"].is_string() || row["sessionId"].get<std::string>().empty()) {
                fail_corrupt("task " + task_key + " has an invalid session binding");
                break;
              }
              sr.target.kind = "session";
              sr.target.session_id = row["sessionId"].get<std::string>();
              target_has_binding = true;
            } else {
              sr.target.kind = "new_once";
              sr.target.session_id = defaultReservedSessionId(sr.timing.id);
              sr.target.destination_kind = "legacy";
            }
            std::string st = "active";
            if (row.contains("status")) {
              if (!row["status"].is_string()) {
                fail_corrupt("task " + task_key + " has an invalid status");
                break;
              }
              st = row["status"].get<std::string>();
              if (st != "active" && st != "paused" && st != "ended" && st != "inactive") {
                fail_corrupt("task " + task_key + " has an invalid status");
                break;
              }
            }
            sr.raw_status = (st == "inactive" || st == "ended") ? "ended" : (st == "paused" ? "paused" : "active");
            auto read_instant = [&](const char* key, std::string& out) -> bool {
              if (!row.contains(key)) return true;
              if (!row[key].is_string()) return false;
              auto ms = parseStrictOffsetInstantMs(row[key].get<std::string>());
              if (!ms) return false;
              out = formatCanonicalUtcIsoMs(ms.value());
              return true;
            };
            if (!read_instant("createdAt", sr.created_at_iso) ||
                !read_instant("updatedAt", sr.updated_at_iso)) {
              fail_corrupt("task " + task_key + " has an invalid timestamp");
              break;
            }
            bool row_ok = true;
            if (row.contains("involvedSessionIds")) {
              if (!row["involvedSessionIds"].is_array()) {
                row_ok = false;
              } else {
                for (const auto& sid : row["involvedSessionIds"]) {
                  if (!sid.is_string() || sid.get<std::string>().empty()) {
                    row_ok = false;
                    break;
                  }
                  appendUniqueString(sr.involved_session_ids, sid.get<std::string>());
                }
              }
            } else if (sr.target.kind != "new" && !sr.target.session_id.empty()) {
              sr.involved_session_ids.push_back(sr.target.session_id);
            }
            if (!row_ok) {
              fail_corrupt("task " + task_key + " has invalid involvedSessionIds");
              break;
            }
            auto parse_receipt = [&](const nlohmann::json& obj, bool allow_prompt,
                                     ScheduleDeliveryEntry& e) -> bool {
              if (!obj.is_object() || !obj.contains("scheduledAt") || !obj["scheduledAt"].is_string() ||
                  !obj.contains("deliveredAt") || !obj["deliveredAt"].is_string() ||
                  !obj.contains("messageId") || !obj["messageId"].is_string()) {
                return false;
              }
              const std::string mid = obj["messageId"].get<std::string>();
              if (mid.empty()) return false;
              auto sms = parseStrictOffsetInstantMs(obj["scheduledAt"].get<std::string>());
              auto dms = parseStrictOffsetInstantMs(obj["deliveredAt"].get<std::string>());
              if (!sms || !dms) return false;
              e.scheduled_at = formatCanonicalUtcIsoMs(sms.value());
              e.delivered_at = formatCanonicalUtcIsoMs(dms.value());
              e.message_id = mid;
              if (obj.contains("targetSessionId")) {
                if (!obj["targetSessionId"].is_string() ||
                    obj["targetSessionId"].get<std::string>().empty()) {
                  return false;
                }
                e.target_session_id = obj["targetSessionId"].get<std::string>();
              } else if (target_has_binding && sr.target.kind != "new") {
                e.target_session_id = sr.target.session_id;
              } else {
                return false;
              }
              if (allow_prompt && obj.contains("prompt")) {
                if (!obj["prompt"].is_string()) return false;
                e.prompt = obj["prompt"].get<std::string>();
              }
              return true;
            };
            const bool has_history = row.contains("deliveryHistory");
            const bool has_last = row.contains("lastDelivery");
            if (has_history) {
              const auto& dh = row["deliveryHistory"];
              if (!dh.is_object() || !dh.contains("records") || !dh["records"].is_array() ||
                  !dh.contains("earlierRecordsUnavailable") || !dh["earlierRecordsUnavailable"].is_boolean()) {
                row_ok = false;
              } else {
                sr.earlier_records_unavailable = dh["earlierRecordsUnavailable"].get<bool>();
                if (dh.contains("earlierRecordsPruned")) {
                  if (!dh["earlierRecordsPruned"].is_boolean()) {
                    row_ok = false;
                  } else {
                    sr.earlier_records_pruned = dh["earlierRecordsPruned"].get<bool>();
                  }
                }
                if (row_ok) {
                  for (const auto& dr : dh["records"]) {
                    ScheduleDeliveryEntry e;
                    if (!parse_receipt(dr, true, e)) {
                      row_ok = false;
                      break;
                    }
                    if (std::any_of(sr.delivery_history.begin(), sr.delivery_history.end(),
                                    [&](const ScheduleDeliveryEntry& old) { return old.message_id == e.message_id; })) {
                      row_ok = false;
                      break;
                    }
                    sr.delivery_history.push_back(std::move(e));
                  }
                }
              }
            } else {
              // 上游规范化：无 deliveryHistory 的旧行标记更早记录不可用
              sr.earlier_records_unavailable = true;
              sr.earlier_records_pruned = false;
            }
            ScheduleDeliveryEntry last_entry;
            bool has_last_entry = false;
            if (row_ok && has_last) {
              if (!parse_receipt(row["lastDelivery"], false, last_entry)) {
                row_ok = false;
              } else {
                has_last_entry = true;
              }
            }
            if (row_ok && has_history) {
              if (sr.delivery_history.empty()) {
                if (has_last_entry) row_ok = false;
              } else if (!has_last_entry) {
                row_ok = false;
              } else {
                const auto& latest = sr.delivery_history.back();
                if (last_entry.scheduled_at != latest.scheduled_at ||
                    last_entry.delivered_at != latest.delivered_at ||
                    last_entry.message_id != latest.message_id ||
                    last_entry.target_session_id != latest.target_session_id) {
                  row_ok = false;
                }
              }
            } else if (row_ok && !has_history && has_last_entry) {
              sr.delivery_history.push_back(last_entry);
            }
            if (!row_ok) {
              fail_corrupt("task " + task_key + " has invalid delivery history or receipts");
              break;
            }
            if (row.contains("pendingDelivery")) {
              const auto& pd = row["pendingDelivery"];
              if (!pd.is_object() || !pd.contains("targetSessionId") ||
                  !pd["targetSessionId"].is_string() || pd["targetSessionId"].get<std::string>().empty()) {
                fail_corrupt("task " + task_key + " has an invalid pendingDelivery");
                break;
              }
              sr.pending_delivery = nlohmann::json{{"targetSessionId", pd["targetSessionId"].get<std::string>()}};
            }
            syncProjectionFields(sr);
            loaded_items.push_back(std::move(sr));
          }
        } catch (const std::exception& e) {
          fail_corrupt(e.what());
        }
      }
    }
  }
  if (corrupt) {
    std::scoped_lock lk(mu_);
    corrupt_storage_on_load_ = true;
    targets_adopted_ = false;
    return;
  }

  std::sort(loaded_items.begin(), loaded_items.end(), compareLoadedRecords);
  {
    std::scoped_lock lk(mu_);
    items_ = std::move(loaded_items);
    targets_adopted_ = false;
  }
  tryAdoptWorkspaceTargets();
  if (start_timer) {
    std::scoped_lock lk(mu_);
    for (const auto& it : items_) {
      if (it.raw_status == "active") {
        ensureWorkerStartedLocked();
        break;
      }
    }
  }
  cv_.notify_all();
}

Result<void> ScheduleService::persistRecordsLocked(const std::vector<ScheduleRecord>& records) const {
  if (storages_dir_.empty()) return Result<void>::success();
  if (corrupt_storage_on_load_) {
    return Error::make(ErrorDomain::Io, "SCHEDULE_STORAGE_CORRUPT",
                       "schedule.json failed to load; schedule writes are disabled until it is repaired.");
  }
  compat::JsonUnitDocument doc;
  doc.name = "schedule";
  doc.version = 3;
  auto& tasks_tbl = doc.tables["tasks"];

  for (const auto& s : records) {
    nlohmann::json row = {
        {"record", s.timing.toStorageJson()},
        {"target", s.target.toStoredJson()},
        {"involvedSessionIds", s.involved_session_ids},
        {"status", s.raw_status},
    };
    if (!s.created_at_iso.empty()) row["createdAt"] = s.created_at_iso;
    if (!s.updated_at_iso.empty()) row["updatedAt"] = s.updated_at_iso;
    if (s.pending_delivery.has_value() && s.pending_delivery->is_object()) {
      const std::string sid = s.pending_delivery->value("targetSessionId", std::string{});
      if (!sid.empty()) row["pendingDelivery"] = nlohmann::json{{"targetSessionId", sid}};
    }

    nlohmann::json hist_records = nlohmann::json::array();
    for (const auto& dr : s.delivery_history) {
      nlohmann::json rec_j = {
          {"scheduledAt", dr.scheduled_at},
          {"deliveredAt", dr.delivered_at},
          {"messageId", dr.message_id},
          {"targetSessionId", dr.target_session_id},
      };
      if (!dr.prompt.empty()) rec_j["prompt"] = dr.prompt;
      hist_records.push_back(std::move(rec_j));
    }
    row["deliveryHistory"] = {
        {"records", std::move(hist_records)},
        {"earlierRecordsUnavailable", s.earlier_records_unavailable},
        {"earlierRecordsPruned", s.earlier_records_pruned},
    };
    if (!s.delivery_history.empty()) {
      const auto& last = s.delivery_history.back();
      row["lastDelivery"] = {
          {"scheduledAt", last.scheduled_at},
          {"deliveredAt", last.delivered_at},
          {"messageId", last.message_id},
          {"targetSessionId", last.target_session_id},
      };
    }
    tasks_tbl[s.id] = std::move(row);
  }
  return compat::saveSingleJsonUnit(storages_dir_, doc);
}


}  // namespace dsh::agent
