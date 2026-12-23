#include "plugin/builtins/timeline_reports.h"
#include "plugin/builtins/timeline_internal.h"
#include "plugin/builtins/timeline_store.h"

#include "base/crypto.h"
#include "base/time_utils.h"
#include "base/utf.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <unordered_set>

namespace dsh::plugin {

namespace {

constexpr const char* kReportStylePrompt =
    "Write a report only. Use plain words, active voice, and self-contained sentences in the requested language. "
    "Name the affected capability or problem, the verified result, and its impact on the goal. "
    "Distinguish verified outcomes, inspection findings, and plans. Use only supported facts.\n"
    "Return ONLY valid JSON with no extra prose or markdown fences: "
    "{\"progress\":[\"<result and impact>\",\"<evidence>\",\"<remaining gap or next step>\"],"
    "\"uncertainties\":[],\"userActions\":[]}.\n"
    "Use 1-4 concise single-line plain-text items in progress (first item is a standalone preview, <= 160 chars for CJK or <= 320 chars for Latin). "
    "List up to 2 evidenced unresolved decisions in uncertainties and up to 2 useful parallel user actions in userActions. "
    "Use empty arrays when none apply.";

constexpr const char* kDefaultSummaryFocus =
    "Summarize verified milestones, key findings, concrete changes, remaining gaps, and blockers for this period.";

using timeline_detail::trimAscii;

std::string formatIsoUtc(int64_t ms) {
  std::time_t tt = static_cast<std::time_t>(std::max<int64_t>(0, ms) / 1000);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &tt);
#else
  gmtime_r(&tt, &utc);
#endif
  char buf[32]{};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                utc.tm_hour, utc.tm_min, utc.tm_sec);
  return buf;
}

std::string stripJsonFences(std::string_view raw) {
  std::string s = trimAscii(raw);
  if (s.starts_with("```")) {
    const size_t nl = s.find('\n');
    if (nl != std::string::npos) s = s.substr(nl + 1);
    if (const size_t end = s.rfind("```"); end != std::string::npos) s = s.substr(0, end);
    s = trimAscii(s);
  }
  const size_t lb = s.find('{');
  const size_t rb = s.rfind('}');
  if (lb != std::string::npos && rb != std::string::npos && rb > lb) {
    return s.substr(lb, rb - lb + 1);
  }
  return s;
}

std::string sanitizeLine(std::string s) {
  for (char& c : s) {
    if (c == '\r' || c == '\n' || c == '`') c = ' ';
  }
  return utf::truncateUtf8Safe(trimAscii(s), 320, "…");
}

Result<nlohmann::json> parseReportSummaryJson(std::string_view raw) {
  auto parsed = nlohmann::json::parse(stripJsonFences(raw), nullptr, false);
  if (!parsed.is_object() || !parsed.contains("progress") || !parsed["progress"].is_array()) {
    return Error::make(ErrorDomain::Format, "BAD_REPORT_JSON", "Timeline report JSON missing progress array");
  }
  auto extractLines = [&](const char* key, size_t max_cnt) {
    nlohmann::json arr = nlohmann::json::array();
    if (!parsed.contains(key) || !parsed[key].is_array()) return arr;
    for (const auto& el : parsed[key]) {
      if (!el.is_string() || arr.size() >= max_cnt) continue;
      std::string line = sanitizeLine(el.get<std::string>());
      if (!line.empty()) arr.push_back(std::move(line));
    }
    return arr;
  };
  nlohmann::json progress = extractLines("progress", 4);
  if (progress.empty()) {
    return Error::make(ErrorDomain::Format, "EMPTY_REPORT_PROGRESS", "Timeline report progress array is empty");
  }
  return nlohmann::json{
      {"progress", std::move(progress)},
      {"uncertainties", extractLines("uncertainties", 2)},
      {"userActions", extractLines("userActions", 2)},
  };
}

int64_t computeActiveWorkMs(const std::vector<std::pair<int64_t, int64_t>>& raw_ranges,
                            int64_t start_ms,
                            int64_t end_ms) {
  std::vector<std::pair<int64_t, int64_t>> clipped;
  for (const auto& [a, b] : raw_ranges) {
    const int64_t ca = std::max(a, start_ms);
    const int64_t cb = std::min(b, end_ms);
    if (cb > ca) clipped.emplace_back(ca, cb);
  }
  if (clipped.empty()) return 0;
  std::sort(clipped.begin(), clipped.end());
  int64_t total = 0;
  int64_t cur_a = clipped[0].first, cur_b = clipped[0].second;
  for (size_t i = 1; i < clipped.size(); ++i) {
    if (clipped[i].first <= cur_b) {
      cur_b = std::max(cur_b, clipped[i].second);
    } else {
      total += (cur_b - cur_a);
      cur_a = clipped[i].first;
      cur_b = clipped[i].second;
    }
  }
  total += (cur_b - cur_a);
  return total;
}

// 将周期数组序列化为 JSON.stringify([intervalMs, ...rollupFactors])（最多 5 层，基础周期上限 24h）
std::string encodeReportPolicyJson(const std::vector<int64_t>& periods_ms) {
  nlohmann::json arr = nlohmann::json::array();
  const int64_t base = periods_ms.empty() ? 900000 : std::clamp<int64_t>(periods_ms[0], 10000, 86400000);
  arr.push_back(base);
  int64_t prev = base;
  const size_t limit = std::min<size_t>(periods_ms.size(), 5);
  for (size_t i = 1; i < limit; ++i) {
    const int64_t cur = std::max<int64_t>(prev, periods_ms[i]);
    if (cur % prev == 0) {
      arr.push_back(std::max<int64_t>(1, cur / prev));
    } else {
      arr.push_back(static_cast<double>(cur) / static_cast<double>(prev));
    }
    prev = cur;
  }
  return arr.dump();
}

}  // namespace

TimelineReportScheduler::TimelineReportScheduler(std::shared_ptr<llm::ProviderRegistry> providers,
                                                 std::shared_ptr<llm::AuxiliaryModelService> auxiliary_model,
                                                 std::weak_ptr<agent::SessionManager> session_mgr,
                                                 std::shared_ptr<compat::ConfigStore> config_store,
                                                 ThreadPool* pool,
                                                 std::stop_token ext_stop,
                                                 SnapshotFn snapshot_fn,
                                                 EmitReportFn emit_fn,
                                                 EmitFailureFn fail_fn)
    : providers_(std::move(providers)),
      auxiliary_model_(std::move(auxiliary_model)),
      session_mgr_(std::move(session_mgr)),
      config_store_(std::move(config_store)),
      pool_(pool),
      snapshot_fn_(std::move(snapshot_fn)),
      emit_fn_(std::move(emit_fn)),
      fail_fn_(std::move(fail_fn)),
      ext_stop_cb_(std::move(ext_stop), [this]() {
        stop_src_.request_stop();
        cv_.notify_all();
      }) {}

TimelineReportScheduler::~TimelineReportScheduler() {
  shutdownAndDrain();
}

void TimelineReportScheduler::start() {
  std::scoped_lock lk(mu_);
  if (started_ || shutting_down_) return;
  started_ = true;
  timer_thread_ = std::thread([this]() { timerLoop(); });
}

void TimelineReportScheduler::shutdownAndDrain() {
  stop_src_.request_stop();
  {
    std::scoped_lock lk(mu_);
    shutting_down_ = true;
  }
  cv_.notify_all();
  if (timer_thread_.joinable()) timer_thread_.join();
  std::unique_lock lk(mu_);
  cv_.wait(lk, [this]() { return active_jobs_ == 0; });
}

void TimelineReportScheduler::updateConfig(bool enabled,
                                           std::string language,
                                           std::string summary_prompt,
                                           std::vector<int64_t> periods_ms,
                                           std::vector<std::string> level_prompts) {
  {
    std::scoped_lock lk(mu_);
    enabled_ = enabled;
    language_ = std::move(language);
    summary_prompt_ = std::move(summary_prompt);
    if (!periods_ms.empty()) periods_ms_ = std::move(periods_ms);
    level_prompts_ = std::move(level_prompts);
  }
  cv_.notify_all();
}

void TimelineReportScheduler::recordModelSelection(std::string_view session_id, const llm::ModelSelection& sel) {
  if (session_id.empty() || sel.provider.empty() || sel.model.empty()) return;
  std::scoped_lock lk(mu_);
  sessions_[std::string(session_id)].selection = sel;
}

void TimelineReportScheduler::onSessionDisposed(std::string_view session_id) {
  std::scoped_lock lk(mu_);
  sessions_.erase(std::string(session_id));
}

void TimelineReportScheduler::onSessionEvent(std::string_view session_id,
                                             int delegation_depth,
                                             const compat::SessionEvent& ev) {
  if (session_id.empty() || delegation_depth > 0) return;
  const int64_t ts = (ev.time_ms > 0) ? ev.time_ms : nowEpochMs();
  std::vector<PendingJob> jobs;
  {
    std::scoped_lock lk(mu_);
    if (shutting_down_) return;
    auto& act = sessions_[std::string(session_id)];
    if (act.window_start_ms == 0 && (ev.type == "turn/start" || ev.type == "step/start" || ev.type == "tool/call")) {
      act.window_start_ms = ts;
    }
    auto pushNote = [&](std::string note) {
      if (note.empty()) return;
      if (act.recent_notes.size() >= 24) act.recent_notes.erase(act.recent_notes.begin());
      act.recent_notes.push_back(utf::truncateUtf8Safe(std::move(note), 180, "…"));
    };

    if (ev.type == "turn/start") {
      act.open_turn_ms = ts;
      act.last_activity_ms = ts;
    } else if (ev.type == "turn/end") {
      if (act.open_turn_ms > 0 && ts > act.open_turn_ms) {
        act.ranges.push_back({act.open_turn_ms, ts});
        if (act.ranges.size() > 64) act.ranges.erase(act.ranges.begin());
      }
      act.open_turn_ms = 0;
      act.last_activity_ms = ts;
      pumpLocked(jobs);
    } else if (ev.type == "step/start") {
      act.last_activity_ms = ts;
      pumpLocked(jobs);
    } else if (ev.type == "tool/call" || ev.type == "tool/ptc-dispatch") {
      ++act.tool_count;
      ++act.total_tool_count;
      act.last_activity_ms = ts;
      if (ev.data.is_object()) {
        const std::string tname = llm::jsonStrOr(ev.data, "name");
        if (!tname.empty()) {
          std::string note = "tool:" + tname;
          const nlohmann::json* aobj = nullptr;
          nlohmann::json parsed_a;
          if (ev.data.contains("arguments")) {
            if (ev.data["arguments"].is_object()) aobj = &ev.data["arguments"];
            else if (ev.data["arguments"].is_string()) {
              parsed_a = nlohmann::json::parse(ev.data["arguments"].get_ref<const std::string&>(), nullptr, false);
              if (parsed_a.is_object()) aobj = &parsed_a;
            }
          }
          if (aobj) {
            for (const char* k : {"file_path", "path", "command", "title", "description", "pattern", "url"}) {
              if (aobj->contains(k) && (*aobj)[k].is_string()) {
                const std::string v = trimAscii((*aobj)[k].get_ref<const std::string&>());
                if (!v.empty()) { note += " " + v; break; }
              }
            }
          }
          pushNote(std::move(note));
        }
      }
    } else if (ev.type == "assistant/message" && ev.data.is_object()) {
      act.last_activity_ms = ts;
      // 优先读取嵌套 message.content，兼容直出 data.content 的字符串或 text 内容块数组
      const nlohmann::json* content = nullptr;
      if (ev.data.contains("message") && ev.data["message"].is_object() &&
          ev.data["message"].contains("content")) {
        content = &ev.data["message"]["content"];
      } else if (ev.data.contains("content")) {
        content = &ev.data["content"];
      }
      if (content != nullptr) {
        if (content->is_string()) {
          const std::string txt = trimAscii(content->get_ref<const std::string&>());
          if (!txt.empty()) pushNote("assistant:" + txt);
        } else if (content->is_array()) {
          for (const auto& blk : *content) {
            if (blk.is_object() && llm::jsonStrOr(blk, "type") == "text") {
              const std::string txt = trimAscii(llm::jsonStrOr(blk, "text"));
              if (!txt.empty()) {
                pushNote("assistant:" + txt);
                break;
              }
            }
          }
        }
      }
    }
  }
  dispatchJobs(jobs);
}

void TimelineReportScheduler::timerLoop() {
  while (!stop_src_.stop_requested()) {
    std::vector<PendingJob> jobs;
    {
      std::unique_lock lk(mu_);
      const int64_t base_ms = periods_ms_.empty() ? 900000 : periods_ms_.front();
      const int64_t wait_ms = std::clamp<int64_t>(base_ms / 2, 2000, 15000);
      cv_.wait_for(lk, std::chrono::milliseconds(wait_ms),
                   [this]() { return shutting_down_ || stop_src_.stop_requested(); });
      if (shutting_down_ || stop_src_.stop_requested()) break;
      pumpLocked(jobs);
    }
    dispatchJobs(jobs);
  }
}

// 统一投递阶段报告任务，通过 RAII 守卫确保线程池停机丢弃任务时仍归还 active_jobs_ 与 inflight 状态
void TimelineReportScheduler::dispatchJobs(std::vector<PendingJob>& jobs) {
  if (jobs.empty()) return;
  struct JobCompletion {
    std::string sid;
    int level = 0;
    int64_t end_ms = 0;
    int tool_count = 0;
    bool ran = false;
    bool ok = false;
  };
  auto self = shared_from_this();
  for (auto& j : jobs) {
    auto state = std::make_shared<JobCompletion>(
        JobCompletion{j.session_id, j.level, j.end_ms, j.tool_count, false, false});
    std::shared_ptr<void> guard(nullptr, [self, state](void*) noexcept {
      {
        std::scoped_lock lk(self->mu_);
        if (auto it = self->sessions_.find(state->sid); it != self->sessions_.end()) {
          it->second.inflight = false;
          if (state->ok && state->level == 0) {
            it->second.window_start_ms = state->end_ms;
            it->second.tool_count = std::max(0, it->second.tool_count - state->tool_count);
            it->second.recent_notes.clear();
          } else if (state->ran && !state->ok) {
            it->second.retry_after_ms = nowEpochMs() + 30000;
          }
        }
        if (self->active_jobs_ > 0) --self->active_jobs_;
      }
      self->cv_.notify_all();
    });
    auto task = [self, g = std::move(guard), state = std::move(state), job = std::move(j)]() mutable {
      state->ran = true;
      state->ok = self->executeJob(std::move(job));
    };
    if (pool_) {
      pool_->post(std::move(task));
    } else {
      task();
    }
  }
}

void TimelineReportScheduler::pumpLocked(std::vector<PendingJob>& out_jobs) {
  if (!enabled_ || shutting_down_ || periods_ms_.empty() || !providers_ || !snapshot_fn_) return;
  const int64_t now_ms = nowEpochMs();
  const auto snap = snapshot_fn_();

  for (auto& [sid, act] : sessions_) {
    if (act.inflight || now_ms < act.retry_after_ms) continue;
    if (act.selection.provider.empty() || act.selection.model.empty()) continue;

    const SessionTimelineView* view = nullptr;
    if (snap) {
      if (auto vit = snap->by_session.find(sid); vit != snap->by_session.end()) view = &vit->second;
    }

    // 1) 优先检查基础周期（Level 0）是否到点且存在有效工作活动；冷重载后仅首次从历史最大 covered 水合基准值，避免覆盖新增计数
    const std::string cur_policy = encodeReportPolicyJson(periods_ms_);
    const int64_t base_period = std::clamp<int64_t>(periods_ms_[0], 10000, 86400000);
    int64_t last_l0_end = act.window_start_ms;
    std::string prev_summary;
    if (view) {
      if (!act.covered_hydrated) {
        for (const auto& r : view->reports) {
          if (r.covered > act.base_covered) act.base_covered = r.covered;
        }
        act.covered_hydrated = true;
      }
      for (const auto& r : view->reports) {
        if (r.level == 0 && r.end_ms > last_l0_end) {
          last_l0_end = r.end_ms;
          prev_summary = r.summary;
        }
      }
    }
    if (last_l0_end > 0 && (now_ms - last_l0_end) >= base_period &&
        (act.tool_count > 0 || act.open_turn_ms > 0 || act.last_activity_ms > last_l0_end)) {
      std::vector<std::pair<int64_t, int64_t>> rvec;
      for (const auto& rg : act.ranges) rvec.emplace_back(rg.start_ms, rg.end_ms);
      if (act.open_turn_ms > 0) rvec.emplace_back(act.open_turn_ms, now_ms);
      const int64_t work_ms = std::max<int64_t>(1000, computeActiveWorkMs(rvec, last_l0_end, now_ms));

      nlohmann::json ev_j = {
          {"start", formatIsoUtc(last_l0_end)},
          {"end", formatIsoUtc(now_ms)},
          {"toolCount", act.tool_count},
          {"recentActivity", act.recent_notes},
      };
      if (!prev_summary.empty()) ev_j["previousSummary"] = prev_summary;
      if (view && !view->trees.empty()) {
        nlohmann::json trees_j = nlohmann::json::array();
        for (const auto& tr : view->trees) {
          nlohmann::json tasks_j = nlohmann::json::array();
          for (const auto& t : tr.tasks) {
            if (t.status == "retired") continue;
            tasks_j.push_back({{"title", t.title}, {"status", t.status},
                               {"progressPercent", t.progress_percent}, {"note", t.note}});
            if (tasks_j.size() >= 16) break;
          }
          trees_j.push_back({{"title", tr.title}, {"status", tr.overall_status},
                             {"progressPercent", tr.overall_percent}, {"tasks", std::move(tasks_j)}});
        }
        ev_j["taskTrees"] = std::move(trees_j);
      }

      PendingJob job;
      job.session_id = sid;
      job.level = 0;
      job.start_ms = last_l0_end;
      job.end_ms = now_ms;
      job.period_ms = base_period;
      job.work_ms = work_ms;
      job.tool_count = act.tool_count;
      job.covered = act.base_covered + act.total_tool_count;
      job.policy_json = cur_policy;
      job.selection = act.selection;
      job.language = language_;
      job.summary_prompt = summary_prompt_;
      if (!level_prompts_.empty()) job.level_prompt = level_prompts_[0];
      job.evidence_json = ev_j.dump();

      act.inflight = true;
      ++active_jobs_;
      out_jobs.push_back(std::move(job));
      continue;
    }

    // 2) 检查更高层级周期（Level 1+，如 1h / 1d）是否满足向上归并条件（同策略归并且 covered 继承末位子报告）
    if (!view || periods_ms_.size() <= 1) continue;
    const size_t max_levels = std::min<size_t>(periods_ms_.size(), 5);
    for (size_t lvl = 1; lvl < max_levels; ++lvl) {
      std::unordered_set<std::string> consumed;
      int64_t last_parent_end = 0;
      for (const auto& r : view->reports) {
        if (r.level == static_cast<int>(lvl) && (r.policy.empty() || r.policy == cur_policy)) {
          last_parent_end = std::max(last_parent_end, r.end_ms);
          for (const auto& cid : r.children) consumed.insert(cid);
        }
      }
      std::vector<const TimelineReportEntry*> children;
      for (const auto& r : view->reports) {
        if (r.level == static_cast<int>(lvl - 1) && !consumed.contains(r.id) &&
            (r.policy.empty() || r.policy == cur_policy)) {
          children.push_back(&r);
        }
      }
      if (children.empty()) continue;
      std::sort(children.begin(), children.end(),
                [](const TimelineReportEntry* a, const TimelineReportEntry* b) { return a->end_ms < b->end_ms; });
      const int64_t span_start = (last_parent_end > 0) ? last_parent_end : children.front()->start_ms;
      const int64_t lvl_period = periods_ms_[lvl];
      if ((now_ms - span_start) < lvl_period) continue;

      nlohmann::json kids_j = nlohmann::json::array();
      std::vector<std::string> kid_ids;
      int64_t total_work = 0;
      int total_tools = 0;
      for (const auto* ch : children) {
        kid_ids.push_back(ch->id);
        total_work += ch->work_ms;
        total_tools += ch->tool_count;
        kids_j.push_back({
            {"start", formatIsoUtc(ch->start_ms)},
            {"end", formatIsoUtc(ch->end_ms)},
            {"progress", ch->highlights},
            {"uncertainties", ch->uncertainties},
            {"userActions", ch->user_actions},
        });
      }

      PendingJob job;
      job.session_id = sid;
      job.level = static_cast<int>(lvl);
      job.start_ms = children.front()->start_ms;
      job.end_ms = children.back()->end_ms;
      job.period_ms = lvl_period;
      job.work_ms = total_work;
      job.tool_count = total_tools;
      job.covered = children.back()->covered;
      job.policy_json = cur_policy;
      job.selection = act.selection;
      job.language = language_;
      job.summary_prompt = summary_prompt_;
      if (lvl < level_prompts_.size()) job.level_prompt = level_prompts_[lvl];
      job.evidence_json = kids_j.dump();
      job.child_ids = std::move(kid_ids);

      act.inflight = true;
      ++active_jobs_;
      out_jobs.push_back(std::move(job));
      break;
    }
  }
}

Result<nlohmann::json> TimelineReportScheduler::runLlmSummary(const PendingJob& job) {
  // 定时报告默认走共享 auxiliary；首候选不可用时回退会话主模型，grade 策略由统一选择器给出。
  auto selection = auxiliary_model_->resolve(
      "timeline-report", compat::AuxiliaryModelRoute{job.selection.provider, job.selection.model});
  if (!selection) return selection.error();
  const auto& chosen = selection.value();
  auto prov = providers_ ? providers_->find(chosen.provider) : nullptr;
  if (!prov) {
    return Error::make(ErrorDomain::Credential, "REPORT_NO_PROVIDER", "Provider unavailable for Timeline report");
  }

  std::string sys = kReportStylePrompt;
  // 按宿主 ConfigStore 动态解析输出语言，支持非默认 --dsh-home 配置目录
  if (const std::string out_lang =
          timeline_detail::resolveTimelineOutputLanguage(job.language, config_store_.get());
      !out_lang.empty()) {
    sys += "\nWrite all report items in " + out_lang + ".";
  }
  std::string focus = job.summary_prompt.empty() ? std::string(kDefaultSummaryFocus) : job.summary_prompt;
  if (!job.level_prompt.empty()) {
    focus += "\nAdditional level instructions: " + job.level_prompt;
  }
  std::string user_text =
      "Write a Timeline report for " + formatIsoUtc(job.start_ms) + " to " + formatIsoUtc(job.end_ms) + ".\n" +
      (job.child_ids.empty()
           ? "Summarize verified progress and findings from the following period record:\n"
           : "Combine these completed child reports into a higher-level summary preserving distinct findings:\n") +
      "Reporting focus: " + focus + "\n\nEvidence JSON:\n" + job.evidence_json;

  llm::GenerateRequest req;
  req.selection = {chosen.provider, chosen.model, chosen.reasoning_effort.value_or("off"), 1024, std::nullopt};
  req.system_prompt = std::move(sys);
  llm::Message u;
  u.role = llm::Message::Role::User;
  u.content.push_back({llm::ContentBlock::Type::Text, std::move(user_text)});
  req.messages.push_back(std::move(u));

  std::string out;
  auto res = prov->generateStream(req, [&](const llm::StreamChunk& ch) {
    if (ch.kind == llm::StreamChunk::Kind::TextDelta) out += ch.text;
  }, stop_src_.get_token());
  if (!res) return res.error();
  return parseReportSummaryJson(out);
}

bool TimelineReportScheduler::executeJob(PendingJob job) {
  const std::string rep_id =
      "report-" +
      crypto::sha256Hex(job.session_id + ":" + std::to_string(job.level) + ":" +
                        std::to_string(job.start_ms) + ":" + std::to_string(job.end_ms))
          .substr(0, 16);

  if (stop_src_.stop_requested()) return false;
  auto sum_res = runLlmSummary(job);
  if (stop_src_.stop_requested()) return false;
  if (!sum_res) {
    if (fail_fn_) {
      const auto& err = sum_res.error();
      fail_fn_(job.session_id, rep_id, err.code.empty() ? err.message : err.code + ": " + err.message);
    }
    return false;
  }

  // 按 reportRecordSchema 严格字段集合序列化报告记录，保证跨端存储兼容读取
  const int64_t created_ms = nowEpochMs();
  const int64_t safe_start = std::max<int64_t>(0, job.start_ms);
  const int64_t safe_end = std::max<int64_t>(safe_start, job.end_ms);
  nlohmann::json report_obj = {
      {"id", rep_id},
      {"level", std::clamp(job.level, 0, 4)},
      {"start", safe_start},
      {"end", safe_end},
      {"createdAt", created_ms},
      {"policy", job.policy_json.empty() ? std::string{"[900000,4,4]"} : job.policy_json},
      {"children", job.child_ids},
      {"source", "model"},
      {"toolCount", std::max(0, job.tool_count)},
      {"covered", std::max(0, job.covered)},
      {"contextSeq", 0},
      {"workMs", std::max<int64_t>(0, job.work_ms)},
      {"summary", sum_res.value()},
  };
  nlohmann::json payload = {
      {"version", 1},
      {"sessionId", job.session_id},
      {"report", std::move(report_obj)},
  };
  if (emit_fn_) emit_fn_(job.session_id, payload);
  return true;
}

}  // namespace dsh::plugin
