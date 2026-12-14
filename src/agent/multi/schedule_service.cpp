#include "agent/multi/schedule_service.h"

#include "agent/multi/tz_zoneinfo.h"
#include "base/crypto.h"
#include "base/log.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "compat/paths.h"
#include "compat/storage_json.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <unordered_map>

namespace dsh::agent {

namespace {

constexpr size_t kMaxRetainedDeliveries = 100;
constexpr int64_t kRetainedDeliveryDaysMs = 30LL * 86400'000LL;
constexpr int64_t kBatchCoalesceWindowMs = 500;

int64_t computeRetryBackoffMs(int failure_count) noexcept {
  // 投递失败指数退避：5s -> 15s -> 60s -> 300s，防止 timerLoop 忙等占满 CPU
  static constexpr int64_t kSteps[] = {5'000, 15'000, 60'000, 300'000};
  const int idx = std::clamp(failure_count - 1, 0, 3);
  return kSteps[idx];
}

std::string defaultReservedSessionId(std::string_view task_id) {
  return "session-schedule-" + crypto::sha256Hex(task_id);
}

void appendUniqueString(std::vector<std::string>& vec, const std::string& val) {
  if (val.empty()) return;
  if (std::find(vec.begin(), vec.end(), val) == vec.end()) {
    vec.push_back(val);
  }
}

void appendReceiptAndPrune(ScheduleRecord& r, ScheduleDeliveryEntry entry) {
  const auto cutoff_res = parseStrictOffsetInstantMs(entry.delivered_at);
  const int64_t cutoff_ms = cutoff_res ? (cutoff_res.value() - kRetainedDeliveryDaysMs) : 0;

  r.delivery_history.push_back(std::move(entry));
  if (cutoff_ms > 0 && r.delivery_history.size() > 1) {
    const size_t before = r.delivery_history.size();
    std::erase_if(r.delivery_history, [&](const ScheduleDeliveryEntry& e) {
      if (&e == &r.delivery_history.back()) return false;
      auto dms = parseStrictOffsetInstantMs(e.delivered_at);
      return dms && dms.value() < cutoff_ms;
    });
    if (r.delivery_history.size() < before) {
      r.earlier_records_unavailable = true;
      r.earlier_records_pruned = true;
    }
  }
  if (r.delivery_history.size() > kMaxRetainedDeliveries) {
    const size_t drop = r.delivery_history.size() - kMaxRetainedDeliveries;
    r.delivery_history.erase(r.delivery_history.begin(),
                             r.delivery_history.begin() + static_cast<ptrdiff_t>(drop));
    r.earlier_records_unavailable = true;
    r.earlier_records_pruned = true;
  }
}

}  // namespace

nlohmann::json ScheduleTargetSpec::toJson() const {
  if (kind == "session") {
    return {{"kind", "session"}, {"sessionId", session_id}};
  }
  nlohmann::json create_obj = nlohmann::json::object();
  if (create_cwd.has_value() && !create_cwd->empty()) create_obj["cwd"] = *create_cwd;
  if (create_preset.has_value() && !create_preset->empty()) create_obj["agentPreset"] = *create_preset;
  if (kind == "new") {
    return {{"kind", "new"}, {"create", std::move(create_obj)}};
  }
  return {
      {"kind", "new_once"},
      {"sessionId", session_id},
      {"create", std::move(create_obj)},
  };
}

ScheduleTargetSpec ScheduleTargetSpec::fromJson(const nlohmann::json& j, std::string_view task_id) {
  ScheduleTargetSpec spec;
  if (!j.is_object()) {
    spec.kind = "new_once";
    spec.session_id = defaultReservedSessionId(task_id);
    return spec;
  }
  spec.kind = j.value("kind", std::string{"session"});
  spec.session_id = j.value("sessionId", std::string{});
  if (j.contains("create") && j["create"].is_object()) {
    const auto& c = j["create"];
    if (c.contains("cwd") && c["cwd"].is_string() && !c["cwd"].get<std::string>().empty()) {
      spec.create_cwd = c["cwd"].get<std::string>();
    }
    if (c.contains("agentPreset") && c["agentPreset"].is_string() &&
        !c["agentPreset"].get<std::string>().empty()) {
      spec.create_preset = c["agentPreset"].get<std::string>();
    }
  }
  if (spec.kind == "new_once" && spec.session_id.empty()) {
    spec.session_id = defaultReservedSessionId(task_id);
  }
  return spec;
}

nlohmann::json ScheduleRecord::toModelViewJson() const {
  nlohmann::json out = timing.toStorageJson();
  const std::string tz =
      (timing.kind == ScheduleRuleKind::After || timing.kind == ScheduleRuleKind::At ||
       timing.kind == ScheduleRuleKind::Every)
          ? "UTC"
          : (timing.time_zone.empty() ? "UTC" : timing.time_zone);
  out["scheduledAtLocal"] = formatZonedLocalIsoSeconds(timing.scheduled_at_ms, tz);
  out["target"] = target.toJson();
  out["status"] = raw_status;
  if (!updated_at_iso.empty()) out["updatedAt"] = updated_at_iso;
  if (!delivery_history.empty()) {
    const auto& last = delivery_history.back();
    out["lastDelivery"] = {
        {"scheduledAt", last.scheduled_at},
        {"deliveredAt", last.delivered_at},
        {"targetSessionId", last.target_session_id},
    };
  }
  return out;
}

std::string ScheduleService::renderSingleReminderFraming(std::string_view id,
                                                         std::string_view prompt,
                                                         std::string_view scheduled_at_iso) {
  std::string out = "[SCHEDULE REMINDER]\nThis is a scheduled message from the user\n";
  out += "schedule_id_json: " + nlohmann::json(std::string(id)).dump() + "\n";
  out += "occurrence_at: " + std::string(scheduled_at_iso) + "\n";
  out += "reminder_prompt_json: " + nlohmann::json(std::string(prompt)).dump();
  return out;
}

std::string ScheduleService::renderBatchReminderFraming(
    const std::vector<std::tuple<std::string, std::string, std::string>>& items) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& [id, occ_iso, prompt] : items) {
    arr.push_back({
        {"schedule_id", id},
        {"occurrence_at", occ_iso},
        {"reminder_prompt", prompt},
    });
  }
  return "[SCHEDULE REMINDER BATCH]\nThis is a scheduled message from the user\nreminders_json: " +
         arr.dump();
}

void ScheduleService::syncProjectionFields(ScheduleRecord& r) {
  r.id = r.timing.id;
  r.title = r.timing.title;
  r.prompt = r.timing.prompt;
  r.session_id = (r.target.kind == "new") ? std::string{} : r.target.session_id;
  r.recurring = r.timing.isRecurring();
  if (r.timing.kind == ScheduleRuleKind::After) {
    r.interval_sec = static_cast<int>(std::clamp<int64_t>(r.timing.after_seconds, 1, 86400 * 365));
  } else if (r.timing.kind == ScheduleRuleKind::Every) {
    r.interval_sec = static_cast<int>(std::clamp<int64_t>(r.timing.every_seconds, 60, 86400 * 365));
  } else {
    r.interval_sec = 60;
  }
  r.runs_done = static_cast<int>(r.delivery_history.size());
  r.paused = (r.raw_status == "paused");
  r.finished = (r.raw_status == "ended");

  // After/At/Every 使用本机时区而非 UTC，避免界面与日志出现 8 小时时差
  const std::string tz =
      (r.timing.kind == ScheduleRuleKind::After || r.timing.kind == ScheduleRuleKind::At ||
       r.timing.kind == ScheduleRuleKind::Every)
          ? detectSystemIanaTimeZone()
          : (r.timing.time_zone.empty() ? detectSystemIanaTimeZone() : r.timing.time_zone);
  const std::string next_local = formatZonedLocalIsoSeconds(r.timing.scheduled_at_ms, tz).substr(0, 19);

  if (r.finished) {
    r.status = "已结束";
  } else if (r.paused) {
    r.status = "已暂停 · " + scheduleRuleKindName(r.timing.kind);
  } else {
    switch (r.timing.kind) {
      case ScheduleRuleKind::After:
        r.status = "单次延迟 · " + next_local;
        break;
      case ScheduleRuleKind::At:
        r.status = "定点单次 · " + next_local;
        break;
      case ScheduleRuleKind::Every:
        r.status = "每 " + std::to_string(r.timing.every_seconds) + " 秒 · 下次 " + next_local;
        break;
      case ScheduleRuleKind::Daily:
        r.status = "每日 " + r.timing.local_time.substr(0, 8) + " · 下次 " + next_local;
        break;
      case ScheduleRuleKind::Weekly:
        r.status = "每周 " + r.timing.local_time.substr(0, 8) + " · 下次 " + next_local;
        break;
      case ScheduleRuleKind::Cron:
        r.status = "Cron [" + r.timing.cron_expression + "] · 下次 " + next_local;
        break;
      case ScheduleRuleKind::RRule:
        r.status = "RRULE · 下次 " + next_local;
        break;
    }
  }
}

ScheduleService::ScheduleService(std::filesystem::path storages_dir, std::shared_ptr<EventBus> bus)
    : storages_dir_(std::move(storages_dir)), bus_(std::move(bus)) {}

ScheduleService::~ScheduleService() {
  stop();
}

void ScheduleService::bindWakeupDriver(std::weak_ptr<ISessionWakeupDriver> driver) {
  {
    std::scoped_lock lk(mu_);
    wakeup_driver_ = std::move(driver);
    retry_after_ms_.clear();
    failure_counts_.clear();
  }
  cv_.notify_all();
}

void ScheduleService::setTriggerHandler(LocalScheduler::TriggerCallback cb) {
  {
    std::scoped_lock lk(mu_);
    legacy_trigger_cb_ = std::move(cb);
    retry_after_ms_.clear();
    failure_counts_.clear();
  }
  cv_.notify_all();
}

void ScheduleService::stop() {
  {
    std::scoped_lock lk(mu_);
    stopping_ = true;
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
}

void ScheduleService::ensureWorkerStartedLocked() {
  if (started_ || stopping_) return;
  started_ = true;
  worker_ = std::thread([this]() { timerLoop(); });
}

void ScheduleService::loadFromDisk(std::string_view default_session_id) {
  if (storages_dir_.empty()) return;

  std::vector<ScheduleRecord> loaded_items;
  std::error_code ec;
  const auto schedule_path = compat::toNativeLongPath(storages_dir_ / "schedule.json");
  if (std::filesystem::exists(schedule_path, ec)) {
    auto doc = compat::loadSingleJsonUnit(storages_dir_, "schedule", 2, {1});
    if (!doc) {
      // 标准 schedule.json 存在但解析失败：备份损坏文件并置标记，避免后续持久化静默覆盖
      DSH_LOG_ERROR("schedule", "Failed to parse schedule.json: " + doc.error().message);
      const auto backup_path = compat::toNativeLongPath(
          storages_dir_ / ("schedule.json.corrupt-" + std::to_string(nowEpochMs())));
      std::error_code copy_ec;
      std::filesystem::copy_file(schedule_path, backup_path,
                                 std::filesystem::copy_options::overwrite_existing, copy_ec);
      if (copy_ec) {
        DSH_LOG_ERROR("schedule", "Failed to back up corrupt schedule.json: " + copy_ec.message());
      }
      std::scoped_lock lk(mu_);
      corrupt_storage_on_load_ = true;
      return;
    }
    auto tit = doc.value().tables.find("tasks");
    if (tit != doc.value().tables.end()) {
      for (const auto& [task_key, row] : tit->second) {
        if (!row.is_object() || !row.contains("record")) continue;
        auto rec_res = ScheduleTimingRecord::fromStorageJson(row["record"]);
        if (!rec_res) continue;

        ScheduleRecord sr;
        sr.timing = std::move(rec_res.value());
        if (row.contains("target") && row["target"].is_object()) {
          sr.target = ScheduleTargetSpec::fromJson(row["target"], sr.timing.id);
        } else if (row.contains("sessionId") && row["sessionId"].is_string() &&
                   !row["sessionId"].get<std::string>().empty()) {
          sr.target.kind = "session";
          sr.target.session_id = row["sessionId"].get<std::string>();
        } else {
          sr.target.kind = "new_once";
          sr.target.session_id = defaultReservedSessionId(sr.timing.id);
        }

        const std::string st = row.value("status", std::string{"active"});
        sr.raw_status = (st == "inactive" || st == "ended") ? "ended" : (st == "paused" ? "paused" : "active");
        sr.created_at_iso = row.value("createdAt", std::string{});
        sr.updated_at_iso = row.value("updatedAt", std::string{});

        if (row.contains("involvedSessionIds") && row["involvedSessionIds"].is_array()) {
          for (const auto& sid : row["involvedSessionIds"]) {
            if (sid.is_string()) appendUniqueString(sr.involved_session_ids, sid.get<std::string>());
          }
        }
        if (sr.involved_session_ids.empty() && sr.target.kind != "new" && !sr.target.session_id.empty()) {
          sr.involved_session_ids.push_back(sr.target.session_id);
        }

        if (row.contains("deliveryHistory") && row["deliveryHistory"].is_object()) {
          const auto& dh = row["deliveryHistory"];
          sr.earlier_records_unavailable = dh.value("earlierRecordsUnavailable", false);
          sr.earlier_records_pruned = dh.value("earlierRecordsPruned", false);
          if (dh.contains("records") && dh["records"].is_array()) {
            for (const auto& dr : dh["records"]) {
              if (!dr.is_object()) continue;
              ScheduleDeliveryEntry e;
              e.scheduled_at = dr.value("scheduledAt", std::string{});
              e.delivered_at = dr.value("deliveredAt", std::string{});
              e.message_id = dr.value("messageId", std::string{});
              e.target_session_id = dr.value("targetSessionId", sr.target.session_id);
              e.prompt = dr.value("prompt", std::string{});
              if (!e.scheduled_at.empty() && !e.delivered_at.empty() && !e.message_id.empty()) {
                sr.delivery_history.push_back(std::move(e));
              }
            }
          }
        } else if (row.contains("lastDelivery") && row["lastDelivery"].is_object()) {
          const auto& ld = row["lastDelivery"];
          ScheduleDeliveryEntry e;
          e.scheduled_at = ld.value("scheduledAt", std::string{});
          e.delivered_at = ld.value("deliveredAt", std::string{});
          e.message_id = ld.value("messageId", std::string{});
          e.target_session_id = ld.value("targetSessionId", sr.target.session_id);
          sr.earlier_records_unavailable = true;
          if (!e.scheduled_at.empty() && !e.delivered_at.empty() && !e.message_id.empty()) {
            sr.delivery_history.push_back(std::move(e));
          }
        }

        if (row.contains("pendingDelivery") && row["pendingDelivery"].is_object()) {
          sr.pending_delivery = row["pendingDelivery"];
        }
        syncProjectionFields(sr);
        loaded_items.push_back(std::move(sr));
      }
    }
  } else {
    // 兼容导入早期 schedules_native.json 数据（仅在标准 schedule.json 尚不存在时读取一次）
    const auto legacy_path = compat::toNativeLongPath(storages_dir_ / "schedules_native.json");
    if (std::filesystem::exists(legacy_path, ec)) {
      std::ifstream ifs(legacy_path, std::ios::binary);
      if (ifs) {
        try {
          auto arr = nlohmann::json::parse(ifs);
          if (arr.is_array()) {
            const int64_t now_ms = nowEpochMs();
            const std::string now_iso = formatCanonicalUtcIsoMs(now_ms);
            for (const auto& item : arr) {
              if (!item.is_object()) continue;
              const std::string prompt = item.value("prompt", std::string{});
              if (prompt.empty()) continue;
              const std::string id = item.value("id", "sched-" + crypto::randomUuidV4().substr(0, 8));
              const std::string title = item.value("title", utf::truncateUtf8Safe(prompt, 42, "…"));
              const bool recur = item.value("recurring", true);
              const int64_t sec = std::max<int64_t>(recur ? 60 : 1, item.value("intervalSec", 60));
              nlohmann::json tspec = recur
                                         ? nlohmann::json{{"kind", "every"}, {"every_seconds", sec}}
                                         : nlohmann::json{{"kind", "after"}, {"after_seconds", sec}};
              auto trec = buildScheduleTimingRecord(id, title, prompt, tspec, now_ms);
              if (!trec) continue;
              ScheduleRecord sr;
              sr.timing = std::move(trec.value());
              const std::string sid = item.value("sessionId", std::string(default_session_id));
              if (!sid.empty() && sid != "default") {
                sr.target.kind = "session";
                sr.target.session_id = sid;
                sr.involved_session_ids.push_back(sid);
              } else {
                sr.target.kind = "new_once";
                sr.target.session_id = defaultReservedSessionId(id);
                sr.involved_session_ids.push_back(sr.target.session_id);
              }
              sr.raw_status = item.value("finished", false)
                                  ? "ended"
                                  : (item.value("paused", false) ? "paused" : "active");
              sr.created_at_iso = now_iso;
              sr.updated_at_iso = now_iso;
              syncProjectionFields(sr);
              loaded_items.push_back(std::move(sr));
            }
          }
        } catch (...) {
        }
      }
    }
  }

  std::sort(loaded_items.begin(), loaded_items.end(), [](const ScheduleRecord& a, const ScheduleRecord& b) {
    const bool a_act = (a.raw_status == "active");
    const bool b_act = (b.raw_status == "active");
    if (a_act != b_act) return a_act > b_act;
    return a.timing.scheduled_at_ms < b.timing.scheduled_at_ms;
  });

  {
    std::scoped_lock lk(mu_);
    items_ = std::move(loaded_items);
    for (const auto& it : items_) {
      if (it.raw_status == "active") {
        ensureWorkerStartedLocked();
        break;
      }
    }
  }
  cv_.notify_all();
}

void ScheduleService::persistLocked() const {
  if (storages_dir_.empty() || corrupt_storage_on_load_) return;

  compat::JsonUnitDocument doc;
  doc.name = "schedule";
  doc.version = 2;
  auto& tasks_tbl = doc.tables["tasks"];

  for (const auto& s : items_) {
    nlohmann::json row = {
        {"record", s.timing.toStorageJson()},
        {"target", s.target.toJson()},
        {"involvedSessionIds", s.involved_session_ids},
        {"status", s.raw_status},
    };
    if (!s.created_at_iso.empty()) row["createdAt"] = s.created_at_iso;
    if (!s.updated_at_iso.empty()) row["updatedAt"] = s.updated_at_iso;
    if (s.pending_delivery.has_value() && s.pending_delivery->is_object()) {
      row["pendingDelivery"] = *s.pending_delivery;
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

  (void)compat::saveSingleJsonUnit(storages_dir_, doc);
}

void ScheduleService::notifyChanged() const {
  if (bus_) {
    bus_->publish(SchedulesChangedNotice{});
  }
}

Result<ScheduleRecord> ScheduleService::createTyped(std::string title,
                                                    std::string prompt,
                                                    const nlohmann::json& timing_spec,
                                                    const ScheduleTargetSpec& target_in,
                                                    std::string_view creator_session_id) {
  const int64_t now_ms = nowEpochMs();
  const std::string id = "sched-" + crypto::randomUuidV4().substr(0, 12);
  auto trec = buildScheduleTimingRecord(id, title, prompt, timing_spec, now_ms);
  if (!trec) return trec.error();

  ScheduleRecord r;
  r.timing = std::move(trec.value());
  r.target = target_in;
  if (r.target.kind == "new_once" && r.target.session_id.empty()) {
    r.target.session_id = defaultReservedSessionId(id);
  } else if (r.target.kind == "session" && r.target.session_id.empty()) {
    if (!creator_session_id.empty()) {
      r.target.session_id = std::string(creator_session_id);
    } else {
      r.target.kind = "new_once";
      r.target.session_id = defaultReservedSessionId(id);
    }
  }

  appendUniqueString(r.involved_session_ids, std::string(creator_session_id));
  if (r.target.kind != "new") {
    appendUniqueString(r.involved_session_ids, r.target.session_id);
  }
  r.raw_status = "active";
  r.created_at_iso = formatCanonicalUtcIsoMs(now_ms);
  r.updated_at_iso = r.created_at_iso;
  syncProjectionFields(r);

  {
    std::scoped_lock lk(mu_);
    items_.insert(items_.begin(), r);
    persistLocked();
    ensureWorkerStartedLocked();
  }
  cv_.notify_all();
  notifyChanged();
  return r;
}

Result<ScheduleRecord> ScheduleService::create(std::string session_id,
                                               std::string prompt,
                                               int delay_or_interval_sec,
                                               bool recurring,
                                               std::string title,
                                               int /*max_runs*/) {
  if (prompt.empty()) {
    return Error::make(ErrorDomain::Tool, "invalid_prompt", "Schedule prompt cannot be empty");
  }
  if (delay_or_interval_sec <= 0) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "delay_or_interval_sec must be positive");
  }
  const std::string eff_title =
      title.empty() ? utf::truncateUtf8Safe(prompt, 42, "…") : std::move(title);
  nlohmann::json tspec;
  if (recurring) {
    const int64_t every_sec = std::max<int64_t>(60, delay_or_interval_sec);
    tspec = {{"kind", "every"}, {"every_seconds", every_sec}};
  } else {
    tspec = {{"kind", "after"}, {"after_seconds", delay_or_interval_sec}};
  }
  ScheduleTargetSpec tgt;
  if (!session_id.empty() && session_id != "default") {
    tgt.kind = "session";
    tgt.session_id = session_id;
  } else {
    tgt.kind = "new_once";
  }
  return createTyped(eff_title, std::move(prompt), tspec, tgt, session_id);
}

std::vector<ScheduleRecord> ScheduleService::list(std::optional<bool> active_filter) const {
  std::scoped_lock lk(mu_);
  std::vector<ScheduleRecord> out;
  out.reserve(items_.size());
  for (const auto& s : items_) {
    const bool is_act = (s.raw_status == "active");
    if (active_filter.has_value() && *active_filter != is_act) continue;
    out.push_back(s);
  }
  std::sort(out.begin(), out.end(), [](const ScheduleRecord& a, const ScheduleRecord& b) {
    const bool a_act = (a.raw_status == "active");
    const bool b_act = (b.raw_status == "active");
    if (a_act != b_act) return a_act > b_act;
    return a.timing.scheduled_at_ms < b.timing.scheduled_at_ms;
  });
  return out;
}

std::optional<ScheduleRecord> ScheduleService::view(std::string_view task_id) const {
  std::scoped_lock lk(mu_);
  for (const auto& it : items_) {
    if (it.id == task_id) return it;
  }
  return std::nullopt;
}

Result<std::optional<ScheduleRecord>> ScheduleService::edit(std::string_view task_id,
                                                            const EditPatch& patch,
                                                            std::string_view editor_session_id) {
  std::optional<ScheduleRecord> updated;
  {
    std::scoped_lock lk(mu_);
    auto it = std::find_if(items_.begin(), items_.end(),
                           [&](const ScheduleRecord& r) { return r.id == task_id; });
    if (it == items_.end()) {
      return Error::make(ErrorDomain::Tool, "schedule_not_found",
                         "Schedule not found: " + std::string(task_id));
    }
    if (patch.expected_updated_at.has_value() && !patch.expected_updated_at->empty() &&
        it->updated_at_iso != *patch.expected_updated_at) {
      return Error::make(ErrorDomain::Tool, "schedule_conflict",
                         "Schedule was modified concurrently: " + std::string(task_id));
    }

    if (patch.remove) {
      retry_after_ms_.erase(it->id);
      failure_counts_.erase(it->id);
      items_.erase(it);
      persistLocked();
      updated = std::nullopt;
    } else {
      const int64_t now_ms = nowEpochMs();
      std::string next_title = patch.title.value_or(it->title);
      std::string next_prompt = patch.prompt.value_or(it->prompt);

      if (patch.timing_spec.has_value()) {
        auto rebuilt = buildScheduleTimingRecord(it->id, next_title, next_prompt, *patch.timing_spec, now_ms);
        if (!rebuilt) return rebuilt.error();
        it->timing = std::move(rebuilt.value());
        if (it->raw_status == "ended") it->raw_status = "active";
      } else if (patch.interval_sec.has_value() || patch.recurring.has_value()) {
        const bool recur = patch.recurring.value_or(it->recurring);
        const int64_t sec = std::max<int64_t>(recur ? 60 : 1, patch.interval_sec.value_or(it->interval_sec));
        nlohmann::json tspec = recur
                                   ? nlohmann::json{{"kind", "every"}, {"every_seconds", sec}}
                                   : nlohmann::json{{"kind", "after"}, {"after_seconds", sec}};
        auto rebuilt = buildScheduleTimingRecord(it->id, next_title, next_prompt, tspec, now_ms);
        if (!rebuilt) return rebuilt.error();
        it->timing = std::move(rebuilt.value());
        if (it->raw_status == "ended") it->raw_status = "active";
      } else {
        if (patch.title.has_value()) {
          auto norm_t = normalizeScheduleTitle(*patch.title);
          if (!norm_t) return norm_t.error();
          it->timing.title = std::move(norm_t.value());
        }
        if (patch.prompt.has_value()) {
          auto norm_p = normalizeSchedulePrompt(*patch.prompt);
          if (!norm_p) return norm_p.error();
          it->timing.prompt = std::move(norm_p.value());
        }
      }

      if (patch.target.has_value()) {
        it->target = *patch.target;
        if (it->target.kind == "new_once" && it->target.session_id.empty()) {
          it->target.session_id = defaultReservedSessionId(it->id);
        }
        if (it->target.kind != "new") {
          appendUniqueString(it->involved_session_ids, it->target.session_id);
        }
      }
      appendUniqueString(it->involved_session_ids, std::string(editor_session_id));

      if (patch.paused.has_value()) {
        if (*patch.paused) {
          it->raw_status = "paused";
        } else {
          auto fut = computeFirstFutureOccurrenceMs(it->timing, now_ms);
          if (!fut) return fut.error();
          if (!fut.value().has_value()) {
            return Error::make(ErrorDomain::Tool, "not_future",
                               "Cannot resume a schedule with no future occurrence; provide a new rule");
          }
          it->timing.scheduled_at_ms = *fut.value();
          it->timing.scheduled_at_iso = formatCanonicalUtcIsoMs(it->timing.scheduled_at_ms);
          it->raw_status = "active";
        }
      }

      int64_t upd_ms = now_ms;
      if (auto prev_u = parseStrictOffsetInstantMs(it->updated_at_iso); prev_u && upd_ms <= prev_u.value()) {
        upd_ms = prev_u.value() + 1;
      }
      it->updated_at_iso = formatCanonicalUtcIsoMs(upd_ms);
      retry_after_ms_.erase(it->id);
      failure_counts_.erase(it->id);
      syncProjectionFields(*it);
      if (it->raw_status == "active") {
        ensureWorkerStartedLocked();
      }
      updated = *it;
      persistLocked();
    }
  }
  cv_.notify_all();
  notifyChanged();
  return updated;
}

Result<ScheduleRecord> ScheduleService::runNow(std::string_view task_id) {
  ScheduleRecord snap;
  std::shared_ptr<ISessionWakeupDriver> driver;
  LocalScheduler::TriggerCallback legacy_cb;
  {
    std::scoped_lock lk(mu_);
    auto it = std::find_if(items_.begin(), items_.end(),
                           [&](const ScheduleRecord& r) { return r.id == task_id; });
    if (it == items_.end()) {
      return Error::make(ErrorDomain::Tool, "schedule_not_found",
                         "Schedule not found: " + std::string(task_id));
    }
    snap = *it;
    driver = wakeup_driver_.lock();
    legacy_cb = legacy_trigger_cb_;
  }

  const int64_t now_ms = nowEpochMs();
  const std::string occ_iso = formatCanonicalUtcIsoMs(now_ms);
  const std::string framed = renderSingleReminderFraming(snap.id, snap.prompt, occ_iso);

  std::string msg_id = "msg-" + crypto::randomUuidV4();
  std::string target_sid = snap.target.session_id;

  if (driver) {
    Result<WakeupDeliveryOutcome> wres = Error::make(ErrorDomain::Internal, "UNINIT", "");
    if (snap.target.kind == "session") {
      wres = driver->wakeSession(snap.target.session_id, framed, nlohmann::json{{"kind", "schedule"}});
    } else {
      const std::string req_sid = (snap.target.kind == "new") ? std::string{} : snap.target.session_id;
      wres = driver->wakeOrCreateSession(
          req_sid, snap.target.create_cwd, snap.target.create_preset,
          snap.title, framed, nlohmann::json{{"kind", "schedule"}});
    }
    if (!wres) return wres.error();
    target_sid = wres.value().session_id;
    msg_id = wres.value().message_id;
  } else if (legacy_cb) {
    ScheduledTask lt{snap.id, snap.session_id, framed, 0, 1, 0, std::chrono::steady_clock::now()};
    legacy_cb(lt);
  }
  if (target_sid.empty()) target_sid = defaultReservedSessionId(snap.id);

  ScheduleRecord out;
  {
    std::scoped_lock lk(mu_);
    auto it = std::find_if(items_.begin(), items_.end(),
                           [&](const ScheduleRecord& r) { return r.id == task_id; });
    if (it == items_.end()) {
      return Error::make(ErrorDomain::Tool, "schedule_not_found", "Schedule removed during execution");
    }
    const std::string deliv_iso = formatCanonicalUtcIsoMs(nowEpochMs());
    if (it->target.kind == "new_once") {
      it->target.kind = "session";
      it->target.session_id = target_sid;
    }
    if (it->target.kind != "new") {
      appendUniqueString(it->involved_session_ids, target_sid);
    }
    appendReceiptAndPrune(*it, ScheduleDeliveryEntry{occ_iso, deliv_iso, msg_id, target_sid, snap.prompt});
    it->updated_at_iso = deliv_iso;
    syncProjectionFields(*it);
    persistLocked();
    out = *it;
  }
  notifyChanged();
  return out;
}

bool ScheduleService::onTaskTriggered(std::string_view task_id) {
  std::scoped_lock lk(mu_);
  for (const auto& s : items_) {
    if (s.id == task_id) return !s.paused;
  }
  return false;
}

void ScheduleService::timerLoop() {
  auto effectiveDueMsLocked = [this](const ScheduleRecord& s) -> int64_t {
    int64_t due = s.timing.scheduled_at_ms;
    if (auto rit = retry_after_ms_.find(s.id); rit != retry_after_ms_.end() && rit->second > due) {
      due = rit->second;
    }
    return due;
  };

  while (true) {
    std::vector<ScheduleRecord> due_candidates;
    std::shared_ptr<ISessionWakeupDriver> driver;
    LocalScheduler::TriggerCallback legacy_cb;

    {
      std::unique_lock lk(mu_);
      while (!stopping_) {
        const int64_t now_ms = nowEpochMs();
        std::optional<int64_t> earliest_ms;
        for (const auto& s : items_) {
          if (s.raw_status != "active") continue;
          const int64_t eff_due = effectiveDueMsLocked(s);
          if (!earliest_ms.has_value() || eff_due < *earliest_ms) {
            earliest_ms = eff_due;
          }
        }
        if (!earliest_ms.has_value()) {
          cv_.wait(lk, [this]() {
            if (stopping_) return true;
            return std::any_of(items_.begin(), items_.end(),
                               [](const ScheduleRecord& r) { return r.raw_status == "active"; });
          });
          continue;
        }
        if (*earliest_ms > now_ms) {
          const int64_t wait_ms = std::min<int64_t>(*earliest_ms - now_ms, 60'000LL);
          cv_.wait_for(lk, std::chrono::milliseconds(wait_ms));
          continue;
        }
        break;
      }
      if (stopping_) return;

      // 500ms 合并窗口：仅当存在已到期的同会话周期任务（target=="session" && isRecurring）时，
      // 短暂等待相近到期的其他周期任务收敛为单批提醒；单次延迟任务到期立即投递且支持 cv_ 即时中断。
      bool has_due_recurring_session = false;
      {
        const int64_t check_ms = nowEpochMs();
        for (const auto& s : items_) {
          if (s.raw_status == "active" && effectiveDueMsLocked(s) <= check_ms &&
              s.target.kind == "session" && s.timing.isRecurring() && !s.target.session_id.empty()) {
            has_due_recurring_session = true;
            break;
          }
        }
      }
      if (has_due_recurring_session) {
        cv_.wait_for(lk, std::chrono::milliseconds(kBatchCoalesceWindowMs),
                     [this]() { return stopping_; });
        if (stopping_) return;
      }

      const int64_t scan_ms = nowEpochMs();
      for (const auto& s : items_) {
        if (s.raw_status == "active" && effectiveDueMsLocked(s) <= scan_ms) {
          due_candidates.push_back(s);
        }
      }
      driver = wakeup_driver_.lock();
      legacy_cb = legacy_trigger_cb_;
    }

    if (due_candidates.empty()) continue;

    // 按目标会话聚合周期任务（target.kind == "session" 且 isRecurring），其余任务逐条独立投递
    const int64_t decision_ms = nowEpochMs();
    struct ResolvedDue {
      ScheduleRecord rec;
      RecurringStepResolution step;
    };
    struct UnparseableTask {
      std::string task_id;
      std::string captured_updated_at;
      std::string error_message;
    };
    std::unordered_map<std::string, std::vector<ResolvedDue>> recurring_session_batches;
    std::vector<ResolvedDue> standalone_deliveries;
    std::vector<UnparseableTask> unparseable_tasks;

    for (auto& cand : due_candidates) {
      auto step = resolveScheduleOccurrence(cand.timing, decision_ms);
      if (!step) {
        unparseable_tasks.push_back({cand.id, cand.updated_at_iso, step.error().message});
        continue;
      }
      if (cand.target.kind == "session" && cand.timing.isRecurring() && !cand.target.session_id.empty()) {
        recurring_session_batches[cand.target.session_id].push_back({std::move(cand), std::move(step.value())});
      } else {
        standalone_deliveries.push_back({std::move(cand), std::move(step.value())});
      }
    }

    struct CommittedOutcome {
      std::string task_id;
      std::string captured_updated_at;
      RecurringStepResolution step;
      std::string message_id;
      std::string delivered_iso;
      std::string target_session_id;
      std::string prompt;
    };
    std::vector<CommittedOutcome> committed;
    std::vector<std::pair<std::string, std::string>> failed_ids;

    for (auto& [sid, group] : recurring_session_batches) {
      std::string framed;
      if (group.size() == 1) {
        framed = renderSingleReminderFraming(group[0].rec.id, group[0].rec.prompt, group[0].step.occurrence_iso);
      } else {
        std::vector<std::tuple<std::string, std::string, std::string>> batch_items;
        batch_items.reserve(group.size());
        for (const auto& g : group) {
          batch_items.emplace_back(g.rec.id, g.step.occurrence_iso, g.rec.prompt);
        }
        framed = renderBatchReminderFraming(batch_items);
      }

      std::string msg_id = "msg-" + crypto::randomUuidV4();
      bool delivered_ok = false;
      if (driver) {
        if (auto wr = driver->wakeSession(sid, framed, nlohmann::json{{"kind", "schedule"}})) {
          msg_id = wr.value().message_id;
          delivered_ok = true;
        }
      } else if (legacy_cb) {
        ScheduledTask lt{group[0].rec.id, sid, framed, 0, 1, 0, std::chrono::steady_clock::now()};
        legacy_cb(lt);
        delivered_ok = true;
      }
      if (!delivered_ok) {
        for (const auto& g : group) failed_ids.emplace_back(g.rec.id, g.rec.updated_at_iso);
        continue;
      }

      const std::string deliv_iso = formatCanonicalUtcIsoMs(nowEpochMs());
      for (auto& g : group) {
        committed.push_back(
            {g.rec.id, g.rec.updated_at_iso, std::move(g.step), msg_id, deliv_iso, sid, g.rec.prompt});
      }
    }

    for (auto& single : standalone_deliveries) {
      const std::string framed = renderSingleReminderFraming(
          single.rec.id, single.rec.prompt, single.step.occurrence_iso);
      std::string msg_id = "msg-" + crypto::randomUuidV4();
      std::string target_sid = single.rec.target.session_id;
      bool delivered_ok = false;

      if (driver) {
        if (single.rec.target.kind == "session") {
          if (auto wr = driver->wakeSession(target_sid, framed, nlohmann::json{{"kind", "schedule"}})) {
            target_sid = wr.value().session_id;
            msg_id = wr.value().message_id;
            delivered_ok = true;
          }
        } else {
          const std::string req_sid =
              (single.rec.target.kind == "new") ? std::string{} : single.rec.target.session_id;
          if (auto wr = driver->wakeOrCreateSession(
                  req_sid, single.rec.target.create_cwd, single.rec.target.create_preset,
                  single.rec.title, framed, nlohmann::json{{"kind", "schedule"}})) {
            target_sid = wr.value().session_id;
            msg_id = wr.value().message_id;
            delivered_ok = true;
          }
        }
      } else if (legacy_cb) {
        ScheduledTask lt{single.rec.id, target_sid, framed, 0, 1, 0, std::chrono::steady_clock::now()};
        legacy_cb(lt);
        if (target_sid.empty()) target_sid = defaultReservedSessionId(single.rec.id);
        delivered_ok = true;
      }
      if (!delivered_ok) {
        failed_ids.emplace_back(single.rec.id, single.rec.updated_at_iso);
        continue;
      }

      const std::string deliv_iso = formatCanonicalUtcIsoMs(nowEpochMs());
      committed.push_back({single.rec.id, single.rec.updated_at_iso, std::move(single.step), msg_id,
                           deliv_iso, target_sid, single.rec.prompt});
    }

    if (!committed.empty() || !failed_ids.empty() || !unparseable_tasks.empty()) {
      bool changed = false;
      {
        std::scoped_lock lk(mu_);
        const int64_t fail_now_ms = nowEpochMs();
        // 仅对仍存在、处于 active 且未被并发修改的任务应用失败退避
        for (const auto& [fid, captured_updated_at] : failed_ids) {
          auto it = std::find_if(items_.begin(), items_.end(),
                                 [&](const ScheduleRecord& r) { return r.id == fid; });
          if (it == items_.end() || it->raw_status != "active" ||
              it->updated_at_iso != captured_updated_at) {
            continue;
          }
          const int cnt = ++failure_counts_[fid];
          retry_after_ms_[fid] = fail_now_ms + computeRetryBackoffMs(cnt);
        }
        // 规则永久不可解析时自动移出 active，防止无限重试空转
        for (const auto& u : unparseable_tasks) {
          auto it = std::find_if(items_.begin(), items_.end(),
                                 [&](const ScheduleRecord& r) { return r.id == u.task_id; });
          if (it == items_.end()) continue;
          if (it->raw_status == "active" && it->updated_at_iso == u.captured_updated_at) {
            it->raw_status = "paused";
            retry_after_ms_.erase(it->id);
            failure_counts_.erase(it->id);
            syncProjectionFields(*it);
            DSH_LOG_ERROR("schedule", "Paused schedule '" + it->id + "' due to unparseable rule: " + u.error_message);
            changed = true;
          }
        }
        for (const auto& c : committed) {
          retry_after_ms_.erase(c.task_id);
          failure_counts_.erase(c.task_id);
          auto it = std::find_if(items_.begin(), items_.end(),
                                 [&](const ScheduleRecord& r) { return r.id == c.task_id; });
          if (it == items_.end()) continue;
          const bool concurrently_modified = (it->updated_at_iso != c.captured_updated_at);
          if (it->target.kind == "new_once") {
            it->target.kind = "session";
            it->target.session_id = c.target_session_id;
          }
          if (it->target.kind != "new") {
            appendUniqueString(it->involved_session_ids, c.target_session_id);
          }
          // 投递期间若任务已被并发暂停或编辑，仅追加回执，不覆盖新的状态与计划时间
          if (!concurrently_modified) {
            if (c.step.next_scheduled_ms.has_value()) {
              it->timing.scheduled_at_ms = *c.step.next_scheduled_ms;
              it->timing.scheduled_at_iso = *c.step.next_scheduled_iso;
              it->raw_status = "active";
            } else {
              it->timing.scheduled_at_ms = c.step.occurrence_ms;
              it->timing.scheduled_at_iso = c.step.occurrence_iso;
              it->raw_status = "ended";
            }
            it->updated_at_iso = c.delivered_iso;
          }
          it->pending_delivery.reset();  // 投递完成后清除原版遗留的在途 pendingDelivery 标记
          appendReceiptAndPrune(
              *it,
              ScheduleDeliveryEntry{c.step.occurrence_iso, c.delivered_iso, c.message_id, c.target_session_id, c.prompt});
          syncProjectionFields(*it);
          changed = true;
        }
        if (changed) {
          persistLocked();
        }
      }
      if (changed) {
        notifyChanged();
      }
    }
  }
}

}  // namespace dsh::agent
