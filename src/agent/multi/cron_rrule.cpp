#include "agent/multi/cron_rrule.h"

#include "agent/multi/rrule_eval.h"
#include "agent/multi/tz_zoneinfo.h"
#include "base/utf.h"

#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <limits>
#include <set>

namespace dsh::agent {

namespace {

constexpr int64_t kMinEverySeconds = 60;
constexpr int64_t kMaxIntervalSeconds = 10LL * 365 * 86400;  // 10 年安全上限，防 int64_t 溢出及 5 位年份
constexpr size_t kMaxTitleChars = 120;

// 对齐 ECMAScript String.prototype.trim() 空白字符集合
bool isEcmaWhitespace(wchar_t ch) noexcept {
  const uint32_t c = static_cast<uint32_t>(ch);
  return c == 0x0009 || c == 0x000A || c == 0x000B || c == 0x000C || c == 0x000D ||
         c == 0x0020 || c == 0x00A0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) ||
         c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000 || c == 0xFEFF;
}

std::string trimUnicode(std::string_view sv) {
  std::wstring w = utf::utf8ToWide(sv);
  size_t b = 0;
  while (b < w.size() && isEcmaWhitespace(w[b])) ++b;
  size_t e = w.size();
  while (e > b && isEcmaWhitespace(w[e - 1])) --e;
  return utf::wideToUtf8(std::wstring_view(w).substr(b, e - b));
}

size_t utf16Length(std::string_view sv) {
  return utf::utf8ToWide(sv).size();
}

bool isUnsignedDigits(std::string_view sv) noexcept {
  if (sv.empty()) return false;
  for (char c : sv) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

bool parseIntStrict(std::string_view sv, int& out) noexcept {
  if (!isUnsignedDigits(sv)) return false;
  auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
  return ec == std::errc{} && p == sv.data() + sv.size();
}

struct ParsedWallTime {
  int hour = 0;
  int minute = 0;
  int second = 0;
  int millisecond = 0;
  std::string normalized;
};

Result<ParsedWallTime> parseWallClockTime(std::string_view raw) {
  if (raw.size() < 5) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid wall-clock time: " + std::string(raw));
  }
  int hh = 0, mm = 0, ss = 0, ms = 0;
  if (!parseIntStrict(raw.substr(0, 2), hh) || raw[2] != ':' ||
      !parseIntStrict(raw.substr(3, 2), mm) || hh < 0 || hh > 23 || mm < 0 || mm > 59) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid HH:mm in wall-clock time");
  }
  if (raw.size() > 5) {
    if (raw.size() < 8 || raw[5] != ':' || !parseIntStrict(raw.substr(6, 2), ss) || ss < 0 || ss > 59) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid seconds in wall-clock time");
    }
    if (raw.size() > 8) {
      if (raw[8] != '.' || raw.size() == 9 || raw.size() > 12) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "Fractional seconds must be 1..3 digits");
      }
      int mult = 100;
      for (size_t i = 9; i < raw.size(); ++i) {
        if (raw[i] < '0' || raw[i] > '9') {
          return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid fractional digit");
        }
        ms += (raw[i] - '0') * mult;
        mult /= 10;
      }
    }
  }
  char buf[24]{};
  std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d", hh, mm, ss, ms);
  return ParsedWallTime{hh, mm, ss, ms, std::string(buf)};
}

// ---- 五段 Vixie Cron 解析、规范化与求值（严格对齐原版 packages/util/time/src/cron.ts） ----

struct CronFieldSpec {
  int min_v = 0;
  int max_v = 0;
  int canonical_max = 0;
};

struct ParsedCron {
  std::bitset<60> minutes;
  std::bitset<24> hours;
  std::bitset<32> doms;    // 1..31
  std::bitset<13> months;  // 1..12
  std::bitset<8> dows;     // 1..7 (ISO Mon=1 .. Sun=7)
  bool dom_star = false;
  bool dow_star = false;
  std::string canonical;
};

// 将升序匹配集合编码为最短非星号等价表达式（与原版 encodeCronField 完全一致）
std::string encodeCronField(const std::vector<int>& values) {
  if (values.empty()) return {};
  if (values.size() == 1) return std::to_string(values[0]);
  const int first = values.front();
  const int last = values.back();
  const int step = values[1] - first;
  bool uniform = true;
  for (size_t i = 2; i < values.size(); ++i) {
    if (values[i] - values[i - 1] != step) {
      uniform = false;
      break;
    }
  }
  if (uniform) {
    if (step == 1) return std::to_string(first) + "-" + std::to_string(last);
    return std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(step);
  }
  std::string out;
  int run_start = first;
  auto appendPart = [&](int a, int b) {
    if (!out.empty()) out.push_back(',');
    if (a == b) out += std::to_string(a);
    else out += std::to_string(a) + "-" + std::to_string(b);
  };
  for (size_t i = 1; i < values.size(); ++i) {
    if (values[i] == values[i - 1] + 1) continue;
    appendPart(run_start, values[i - 1]);
    run_start = values[i];
  }
  appendPart(run_start, values.back());
  return out;
}

std::vector<int> cronStarWalk(const CronFieldSpec& spec, int step) {
  std::set<int> walked;
  for (int v = spec.min_v; v <= spec.max_v; v += step) {
    walked.insert((spec.canonical_max != spec.max_v && v == spec.max_v) ? spec.min_v : v);
  }
  return {walked.begin(), walked.end()};
}

// 保留 * 前缀的规范编码（保证 Vixie DOM_STAR/DOW_STAR 在序列化往返后不变）
std::string encodeStarCronField(const std::vector<int>& values, const CronFieldSpec& spec) {
  if (static_cast<int>(values.size()) == spec.canonical_max - spec.min_v + 1) return "*";
  std::set<int> present(values.begin(), values.end());
  int best_step = 0;
  std::vector<int> best_walk;
  for (int step = 1; step <= spec.max_v - spec.min_v + 1; ++step) {
    auto walk = cronStarWalk(spec, step);
    if (walk.size() > best_walk.size() &&
        std::all_of(walk.begin(), walk.end(), [&](int v) { return present.count(v) > 0; })) {
      best_step = step;
      best_walk = std::move(walk);
    }
  }
  std::set<int> walked(best_walk.begin(), best_walk.end());
  std::vector<int> remaining;
  for (int v : values) {
    if (!walked.count(v)) remaining.push_back(v);
  }
  const std::string walk_text = "*/" + std::to_string(best_step);
  return remaining.empty() ? walk_text : (walk_text + "," + encodeCronField(remaining));
}

template <size_t N>
bool parseCronField(std::string_view field,
                    const CronFieldSpec& spec,
                    bool is_dow,
                    std::bitset<N>& bits,
                    bool& is_star,
                    std::string& canonical_out) {
  bits.reset();
  if (field.empty()) return false;
  is_star = (field.front() == '*');
  std::set<int> matched;

  size_t pos = 0;
  while (pos <= field.size()) {
    const size_t comma = field.find(',', pos);
    const std::string_view part =
        (comma == std::string_view::npos) ? field.substr(pos) : field.substr(pos, comma - pos);
    if (part.empty()) return false;

    if (part == "*") {
      for (int v = spec.min_v; v <= spec.max_v; ++v) matched.insert(v);
    } else if (part.front() == '*') {
      if (part.size() < 3 || part[1] != '/') return false;
      int step = 0;
      if (!parseIntStrict(part.substr(2), step) || step < 1) return false;
      for (int64_t v = spec.min_v; v <= spec.max_v; v += step) matched.insert(static_cast<int>(v));
    } else {
      std::string_view range_part = part;
      bool has_step = false;
      int step = 1;
      if (const size_t slash = part.find('/'); slash != std::string_view::npos) {
        has_step = true;
        if (!parseIntStrict(part.substr(slash + 1), step) || step < 1) return false;
        range_part = part.substr(0, slash);
      }
      if (const size_t dash = range_part.find('-'); dash != std::string_view::npos) {
        int lo = 0, hi = 0;
        if (!parseIntStrict(range_part.substr(0, dash), lo) ||
            !parseIntStrict(range_part.substr(dash + 1), hi)) {
          return false;
        }
        if (lo < spec.min_v || lo > spec.max_v || hi < spec.min_v || hi > spec.max_v || lo > hi) {
          return false;
        }
        for (int64_t v = lo; v <= hi; v += step) matched.insert(static_cast<int>(v));
      } else {
        // 严格对齐原版 cron.ts：不允许裸 N/step（必须带 a-b 范围）
        if (has_step) return false;
        int val = 0;
        if (!parseIntStrict(range_part, val) || val < spec.min_v || val > spec.max_v) return false;
        matched.insert(val);
      }
    }

    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }

  std::set<int> folded;
  for (int v : matched) {
    folded.insert((spec.canonical_max != spec.max_v && v == spec.max_v) ? spec.min_v : v);
  }
  if (folded.empty()) return false;
  std::vector<int> values(folded.begin(), folded.end());
  for (int v : values) {
    const int bit_idx = (is_dow && v == 0) ? 7 : v;
    bits.set(static_cast<size_t>(bit_idx));
  }
  canonical_out = is_star ? encodeStarCronField(values, spec) : encodeCronField(values);
  return true;
}

Result<ParsedCron> parseFiveFieldCron(std::string_view expr) {
  // 对齐原版 cron.ts:269：拒绝含前导/尾随空白的表达式
  if (expr.empty() || std::isspace(static_cast<unsigned char>(expr.front())) ||
      std::isspace(static_cast<unsigned char>(expr.back()))) {
    return Error::make(ErrorDomain::Tool, "invalid_rule",
                       "cron expression must not have leading or trailing whitespace");
  }
  std::vector<std::string_view> fields;
  size_t i = 0;
  while (i < expr.size()) {
    while (i < expr.size() && (expr[i] == ' ' || expr[i] == '\t' || expr[i] == '\r' || expr[i] == '\n')) ++i;
    if (i >= expr.size()) break;
    const size_t start = i;
    while (i < expr.size() && expr[i] != ' ' && expr[i] != '\t' && expr[i] != '\r' && expr[i] != '\n') ++i;
    fields.push_back(expr.substr(start, i - start));
  }
  if (fields.size() != 5) {
    return Error::make(ErrorDomain::Tool, "invalid_rule",
                       "cron expression must contain exactly 5 space-separated fields");
  }

  ParsedCron pc;
  bool dummy = false;
  std::string c0, c1, c2, c3, c4;
  if (!parseCronField(fields[0], {0, 59, 59}, false, pc.minutes, dummy, c0) ||
      !parseCronField(fields[1], {0, 23, 23}, false, pc.hours, dummy, c1) ||
      !parseCronField(fields[2], {1, 31, 31}, false, pc.doms, pc.dom_star, c2) ||
      !parseCronField(fields[3], {1, 12, 12}, false, pc.months, dummy, c3) ||
      !parseCronField(fields[4], {0, 7, 6}, true, pc.dows, pc.dow_star, c4)) {
    return Error::make(ErrorDomain::Tool, "invalid_rule",
                       "Malformed field in 5-field cron expression: " + std::string(expr));
  }
  pc.canonical = c0 + " " + c1 + " " + c2 + " " + c3 + " " + c4;
  return pc;
}

bool cronDateMatches(const ParsedCron& pc, int year, int month, int day) noexcept {
  if (!pc.months.test(static_cast<size_t>(month))) return false;
  const bool dom_ok = pc.doms.test(static_cast<size_t>(day));
  const bool dow_ok = pc.dows.test(static_cast<size_t>(isoWeekdayOfDate(year, month, day)));
  if (!pc.dom_star && !pc.dow_star) return dom_ok || dow_ok;
  return dom_ok && dow_ok;
}

std::optional<int64_t> nextCronOccurrenceAfter(const ParsedCron& pc,
                                               std::string_view tz_name,
                                               int64_t after_ms) {
  const int64_t start_probe_ms = ((after_ms / 60000LL) + 1LL) * 60000LL;
  auto init_local = utcMsToZonedLocal(start_probe_ms, tz_name);
  if (!init_local) return std::nullopt;

  int y = init_local->year, m = init_local->month, d = init_local->day;
  addCivilDays(y, m, d, -1);

  for (int day_step = 0; day_step < 366 * 400 && y <= 9999; ++day_step) {
    if (!pc.months.test(static_cast<size_t>(m))) {
      if (++m > 12) {
        m = 1;
        ++y;
      }
      d = 1;
      continue;
    }
    if (cronDateMatches(pc, y, m, d)) {
      for (int hh = 0; hh < 24; ++hh) {
        if (!pc.hours.test(static_cast<size_t>(hh))) continue;
        for (int mm = 0; mm < 60; ++mm) {
          if (!pc.minutes.test(static_cast<size_t>(mm))) continue;
          auto res = localCivilToUtcMs(y, m, d, hh, mm, 0, 0, tz_name);
          if (res && res->kind == LocalResolveKind::Resolved && res->utc_ms > after_ms) {
            return res->utc_ms;
          }
        }
      }
    }
    addCivilDays(y, m, d, 1);
  }
  return std::nullopt;
}

// 逆向查找不晚于 at_or_before_ms 的最近一次 Cron 命中点，支持任意长离线后的 Skip-to-Latest
std::optional<int64_t> latestCronOccurrenceAtOrBefore(const ParsedCron& pc,
                                                      std::string_view tz_name,
                                                      int64_t at_or_before_ms,
                                                      int64_t floor_ms) {
  auto init_local = utcMsToZonedLocal(at_or_before_ms, tz_name);
  if (!init_local) return std::nullopt;
  int y = init_local->year, m = init_local->month, d = init_local->day;
  addCivilDays(y, m, d, 1);

  for (int day_step = 0; day_step < 366 * 400 && y >= 1; ++day_step) {
    if (!pc.months.test(static_cast<size_t>(m))) {
      if (--m < 1) {
        m = 12;
        --y;
      }
      if (y < 1) break;
      d = daysInMonth(y, m);
      continue;
    }
    if (cronDateMatches(pc, y, m, d)) {
      for (int hh = 23; hh >= 0; --hh) {
        if (!pc.hours.test(static_cast<size_t>(hh))) continue;
        for (int mm = 59; mm >= 0; --mm) {
          if (!pc.minutes.test(static_cast<size_t>(mm))) continue;
          auto res = localCivilToUtcMs(y, m, d, hh, mm, 0, 0, tz_name);
          if (res && res->kind == LocalResolveKind::Resolved) {
            if (res->utc_ms < floor_ms) return std::nullopt;
            if (res->utc_ms <= at_or_before_ms) return res->utc_ms;
          }
        }
      }
    }
    addCivilDays(y, m, d, -1);
  }
  return std::nullopt;
}

std::optional<int64_t> latestDailyOrWeeklyAtOrBefore(const ScheduleTimingRecord& rec,
                                                     int64_t at_or_before_ms,
                                                     int64_t floor_ms) {
  auto wt = parseWallClockTime(rec.local_time);
  if (!wt) return std::nullopt;
  auto init_local = utcMsToZonedLocal(at_or_before_ms, rec.time_zone);
  if (!init_local) return std::nullopt;

  int y = init_local->year, m = init_local->month, d = init_local->day;
  addCivilDays(y, m, d, 1);
  for (int step = 0; step < 400 && y >= 1; ++step) {
    bool day_ok = true;
    if (rec.kind == ScheduleRuleKind::Weekly) {
      const int wd = isoWeekdayOfDate(y, m, d);
      day_ok = std::find(rec.weekdays.begin(), rec.weekdays.end(), wd) != rec.weekdays.end();
    }
    if (day_ok) {
      auto res = localCivilToUtcMs(y, m, d, wt->hour, wt->minute, wt->second, wt->millisecond, rec.time_zone);
      if (res && res->kind == LocalResolveKind::Resolved) {
        if (res->utc_ms < floor_ms) return std::nullopt;
        if (res->utc_ms <= at_or_before_ms) return res->utc_ms;
      }
    }
    addCivilDays(y, m, d, -1);
  }
  return std::nullopt;
}

std::optional<int64_t> nextDailyOrWeeklyAfter(const ScheduleTimingRecord& rec, int64_t after_ms) {
  auto wt = parseWallClockTime(rec.local_time);
  if (!wt) return std::nullopt;
  auto init_local = utcMsToZonedLocal(after_ms, rec.time_zone);
  if (!init_local) return std::nullopt;

  int y = init_local->year, m = init_local->month, d = init_local->day;
  addCivilDays(y, m, d, -1);
  for (int step = 0; step < 400 && y <= 9999; ++step) {
    bool day_ok = true;
    if (rec.kind == ScheduleRuleKind::Weekly) {
      const int wd = isoWeekdayOfDate(y, m, d);
      day_ok = std::find(rec.weekdays.begin(), rec.weekdays.end(), wd) != rec.weekdays.end();
    }
    if (day_ok) {
      auto res = localCivilToUtcMs(y, m, d, wt->hour, wt->minute, wt->second, wt->millisecond, rec.time_zone);
      if (res && res->kind == LocalResolveKind::Resolved && res->utc_ms > after_ms) {
        return res->utc_ms;
      }
    }
    addCivilDays(y, m, d, 1);
  }
  return std::nullopt;
}

}  // namespace

std::string scheduleRuleKindName(ScheduleRuleKind k) noexcept {
  switch (k) {
    case ScheduleRuleKind::After:  return "after";
    case ScheduleRuleKind::At:     return "at";
    case ScheduleRuleKind::Every:  return "every";
    case ScheduleRuleKind::Daily:  return "daily";
    case ScheduleRuleKind::Weekly: return "weekly";
    case ScheduleRuleKind::Cron:   return "cron";
    case ScheduleRuleKind::RRule:  return "rrule";
  }
  return "every";
}

nlohmann::json ScheduleTimingRecord::toStorageJson() const {
  nlohmann::json j = {
      {"id", id},
      {"kind", scheduleRuleKindName(kind)},
      {"title", title},
      {"prompt", prompt},
      {"scheduledAt", scheduled_at_iso},
  };
  switch (kind) {
    case ScheduleRuleKind::After:  j["afterSeconds"] = after_seconds; break;
    case ScheduleRuleKind::At:     break;
    case ScheduleRuleKind::Every:  j["everySeconds"] = every_seconds; break;
    case ScheduleRuleKind::Daily:
      j["time"] = local_time;
      j["timeZone"] = time_zone;
      break;
    case ScheduleRuleKind::Weekly:
      j["time"] = local_time;
      j["timeZone"] = time_zone;
      j["weekdays"] = weekdays;
      break;
    case ScheduleRuleKind::Cron:
      j["expression"] = cron_expression;
      j["timeZone"] = time_zone;
      break;
    case ScheduleRuleKind::RRule:
      j["rrule"] = rrule_text;
      break;
  }
  return j;
}

Result<ScheduleTimingRecord> ScheduleTimingRecord::fromStorageJson(const nlohmann::json& j) {
  if (!j.is_object()) {
    return Error::make(ErrorDomain::Tool, "corrupt_schedule_log", "Schedule record is not an object");
  }
  ScheduleTimingRecord r;
  r.id = j.value("id", std::string{});
  r.title = j.value("title", std::string{});
  r.prompt = j.value("prompt", std::string{});
  r.scheduled_at_iso = j.value("scheduledAt", std::string{});
  if (r.id.empty() || r.title.empty() || r.prompt.empty() || r.scheduled_at_iso.empty()) {
    return Error::make(ErrorDomain::Tool, "corrupt_schedule_log", "Schedule record missing core fields");
  }
  auto sms = parseStrictOffsetInstantMs(r.scheduled_at_iso);
  if (!sms) return sms.error();
  r.scheduled_at_ms = sms.value();
  r.scheduled_at_iso = formatCanonicalUtcIsoMs(r.scheduled_at_ms);

  const std::string k = j.value("kind", std::string{});
  if (k == "after") {
    r.kind = ScheduleRuleKind::After;
    r.after_seconds = j.value("afterSeconds", int64_t{0});
  } else if (k == "at") {
    r.kind = ScheduleRuleKind::At;
  } else if (k == "every") {
    r.kind = ScheduleRuleKind::Every;
    r.every_seconds = std::max<int64_t>(kMinEverySeconds, j.value("everySeconds", kMinEverySeconds));
  } else if (k == "daily") {
    r.kind = ScheduleRuleKind::Daily;
    r.local_time = j.value("time", std::string{"09:00:00.000"});
    r.time_zone = j.value("timeZone", std::string{"UTC"});
  } else if (k == "weekly") {
    r.kind = ScheduleRuleKind::Weekly;
    r.local_time = j.value("time", std::string{"09:00:00.000"});
    r.time_zone = j.value("timeZone", std::string{"UTC"});
    if (j.contains("weekdays") && j["weekdays"].is_array()) {
      for (const auto& w : j["weekdays"]) {
        if (w.is_number_integer()) r.weekdays.push_back(w.get<int>());
      }
    }
  } else if (k == "cron") {
    r.kind = ScheduleRuleKind::Cron;
    r.cron_expression = j.value("expression", std::string{});
    r.time_zone = j.value("timeZone", std::string{"UTC"});
  } else if (k == "rrule") {
    r.kind = ScheduleRuleKind::RRule;
    r.rrule_text = j.value("rrule", std::string{});
    if (auto pr = detail::parseAndEvaluateRRule(r.rrule_text, r.scheduled_at_ms)) {
      r.time_zone = pr->tz_name;
    }
  } else {
    return Error::make(ErrorDomain::Tool, "corrupt_schedule_log", "Unknown schedule kind: " + k);
  }
  return r;
}

Result<std::string> normalizeScheduleTitle(std::string_view raw_title) {
  std::string title = trimUnicode(raw_title);
  if (title.empty() || utf16Length(title) > kMaxTitleChars) {
    return Error::make(ErrorDomain::Tool, "invalid_prompt",
                       "title is required and must be 1..120 UTF-16 characters after trimming.");
  }
  return title;
}

Result<std::string> normalizeSchedulePrompt(std::string_view raw_prompt) {
  std::string prompt = trimUnicode(raw_prompt);
  if (prompt.empty()) {
    return Error::make(ErrorDomain::Tool, "invalid_prompt",
                       "prompt must be non-empty after trimming.");
  }
  return prompt;
}

Result<ScheduleTimingRecord> buildScheduleTimingRecord(
    std::string id,
    std::string_view raw_title,
    std::string_view raw_prompt,
    const nlohmann::json& timing_spec,
    int64_t now_ms) {
  auto title_res = normalizeScheduleTitle(raw_title);
  if (!title_res) return title_res.error();
  auto prompt_res = normalizeSchedulePrompt(raw_prompt);
  if (!prompt_res) return prompt_res.error();
  const std::string& title = title_res.value();
  const std::string& prompt = prompt_res.value();
  if (!timing_spec.is_object()) {
    return Error::make(ErrorDomain::Tool, "invalid_selector", "timing must be an object");
  }

  ScheduleTimingRecord rec;
  rec.id = std::move(id);
  rec.title = title;
  rec.prompt = prompt;

  auto getStr = [](const nlohmann::json& obj, const char* key, std::string& out) -> bool {
    if (!obj.contains(key)) return false;
    if (!obj[key].is_string()) return false;
    out = obj[key].get<std::string>();
    return true;
  };
  auto getStrictInt = [](const nlohmann::json& obj, const char* key, int64_t& out) -> bool {
    if (!obj.contains(key) || !obj[key].is_number_integer()) return false;
    out = obj[key].get<int64_t>();
    return true;
  };

  std::string kind;
  if (!getStr(timing_spec, "kind", kind)) {
    return Error::make(ErrorDomain::Tool, "invalid_selector", "timing.kind must be a string");
  }
  if (kind == "after") {
    rec.kind = ScheduleRuleKind::After;
    int64_t sec = 0;
    if (!getStrictInt(timing_spec, "after_seconds", sec) || sec <= 0 || sec > kMaxIntervalSeconds) {
      return Error::make(ErrorDomain::Tool, "invalid_rule",
                         "after_seconds must be an integer between 1 and 315360000 seconds");
    }
    rec.after_seconds = sec;
    rec.scheduled_at_ms = now_ms + sec * 1000LL;
  } else if (kind == "at") {
    rec.kind = ScheduleRuleKind::At;
    if (!timing_spec.contains("at")) {
      return Error::make(ErrorDomain::Tool, "invalid_selector", "at selector missing 'at' field");
    }
    const auto& at_v = timing_spec["at"];
    int64_t target_ms = 0;
    if (at_v.is_string()) {
      auto parsed = parseStrictOffsetInstantMs(at_v.get<std::string>());
      if (!parsed) return parsed.error();
      target_ms = parsed.value();
    } else if (at_v.is_object()) {
      std::string date_s, time_s, tz_s;
      if (!getStr(at_v, "date", date_s) || !getStr(at_v, "time", time_s) || !getStr(at_v, "time_zone", tz_s)) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "Local 'at' requires string date, time, and time_zone");
      }
      auto vtz = validateTimeZone(tz_s);
      if (!vtz) return vtz.error();
      auto wt = parseWallClockTime(time_s);
      if (!wt) return wt.error();
      int y = 0, m = 0, d = 0;
      if (date_s.size() != 10 || date_s[4] != '-' || date_s[7] != '-' ||
          !parseIntStrict(std::string_view(date_s).substr(0, 4), y) ||
          !parseIntStrict(std::string_view(date_s).substr(5, 2), m) ||
          !parseIntStrict(std::string_view(date_s).substr(8, 2), d) ||
          !isValidCivilDate(y, m, d)) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid ISO date in local 'at' selector");
      }
      auto loc = localCivilToUtcMs(y, m, d, wt->hour, wt->minute, wt->second, wt->millisecond, vtz.value());
      if (!loc) return loc.error();
      if (loc->kind != LocalResolveKind::Resolved) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "Local 'at' time falls in a DST gap");
      }
      target_ms = loc->utc_ms;
      rec.time_zone = vtz.value();
    } else {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "'at' must be an ISO string or {date,time,time_zone}");
    }
    if (target_ms <= now_ms) {
      return Error::make(ErrorDomain::Tool, "not_future", "Target 'at' instant must be strictly in the future");
    }
    rec.scheduled_at_ms = target_ms;
  } else if (kind == "every") {
    rec.kind = ScheduleRuleKind::Every;
    int64_t sec = 0;
    if (!getStrictInt(timing_spec, "every_seconds", sec)) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "every_seconds must be an integer");
    }
    if (sec < kMinEverySeconds) {
      return Error::make(ErrorDomain::Tool, "frequency_too_high", "every_seconds must be at least 60 seconds");
    }
    if (sec > kMaxIntervalSeconds) {
      return Error::make(ErrorDomain::Tool, "invalid_rule",
                         "every_seconds must not exceed 315360000 seconds");
    }
    rec.every_seconds = sec;
    rec.scheduled_at_ms = now_ms + sec * 1000LL;
  } else if (kind == "daily") {
    rec.kind = ScheduleRuleKind::Daily;
    if (!timing_spec.contains("daily") || !timing_spec["daily"].is_object()) {
      return Error::make(ErrorDomain::Tool, "invalid_selector", "Missing 'daily' object");
    }
    const auto& dl = timing_spec["daily"];
    std::string tz_s, time_s;
    if (!getStr(dl, "time_zone", tz_s) || !getStr(dl, "time", time_s)) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "daily requires string time and time_zone");
    }
    auto vtz = validateTimeZone(tz_s);
    if (!vtz) return vtz.error();
    auto wt = parseWallClockTime(time_s);
    if (!wt) return wt.error();
    rec.local_time = wt->normalized;
    rec.time_zone = std::move(vtz.value());
    auto next_ms = nextDailyOrWeeklyAfter(rec, now_ms);
    if (!next_ms.has_value()) return Error::make(ErrorDomain::Tool, "time_out_of_range", "No future daily occurrence");
    rec.scheduled_at_ms = *next_ms;
  } else if (kind == "weekly") {
    rec.kind = ScheduleRuleKind::Weekly;
    if (!timing_spec.contains("weekly") || !timing_spec["weekly"].is_object()) {
      return Error::make(ErrorDomain::Tool, "invalid_selector", "Missing 'weekly' object");
    }
    const auto& wk = timing_spec["weekly"];
    std::string tz_s, time_s;
    if (!getStr(wk, "time_zone", tz_s) || !getStr(wk, "time", time_s)) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "weekly requires string time and time_zone");
    }
    auto vtz = validateTimeZone(tz_s);
    if (!vtz) return vtz.error();
    auto wt = parseWallClockTime(time_s);
    if (!wt) return wt.error();
    if (!wk.contains("weekdays") || !wk["weekdays"].is_array() || wk["weekdays"].empty()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "weekly.weekdays must be a non-empty array of 1..7");
    }
    for (const auto& item : wk["weekdays"]) {
      if (!item.is_number_integer()) return Error::make(ErrorDomain::Tool, "invalid_rule", "weekday must be integer");
      const int wd = item.get<int>();
      if (wd < 1 || wd > 7 || std::find(rec.weekdays.begin(), rec.weekdays.end(), wd) != rec.weekdays.end()) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "weekdays must be unique integers 1..7");
      }
      rec.weekdays.push_back(wd);
    }
    std::sort(rec.weekdays.begin(), rec.weekdays.end());
    rec.local_time = wt->normalized;
    rec.time_zone = std::move(vtz.value());
    auto next_ms = nextDailyOrWeeklyAfter(rec, now_ms);
    if (!next_ms.has_value()) return Error::make(ErrorDomain::Tool, "time_out_of_range", "No future weekly occurrence");
    rec.scheduled_at_ms = *next_ms;
  } else if (kind == "cron") {
    rec.kind = ScheduleRuleKind::Cron;
    if (!timing_spec.contains("cron") || !timing_spec["cron"].is_object()) {
      return Error::make(ErrorDomain::Tool, "invalid_selector", "Missing 'cron' object");
    }
    const auto& cr = timing_spec["cron"];
    std::string tz_s, expr_s;
    if (!getStr(cr, "time_zone", tz_s) || !getStr(cr, "expression", expr_s)) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "cron requires string expression and time_zone");
    }
    auto vtz = validateTimeZone(tz_s);
    if (!vtz) return vtz.error();
    auto pc = parseFiveFieldCron(expr_s);
    if (!pc) return pc.error();
    rec.cron_expression = pc->canonical;
    rec.time_zone = std::move(vtz.value());
    auto next_ms = nextCronOccurrenceAfter(*pc, rec.time_zone, now_ms);
    if (!next_ms.has_value()) return Error::make(ErrorDomain::Tool, "time_out_of_range", "Cron has no future occurrence");
    rec.scheduled_at_ms = *next_ms;
  } else if (kind == "rrule") {
    rec.kind = ScheduleRuleKind::RRule;
    std::string rrule_s;
    if (!getStr(timing_spec, "rrule", rrule_s)) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "rrule must be a string");
    }
    auto ev = detail::parseAndEvaluateRRule(rrule_s, now_ms);
    if (!ev) return ev.error();
    if (!ev->first_gt.has_value()) {
      return Error::make(ErrorDomain::Tool, "not_future",
                         "rrule must contain an occurrence strictly in the future.");
    }
    rec.rrule_text = std::move(ev->normalized_text);
    rec.time_zone = std::move(ev->tz_name);
    rec.scheduled_at_ms = *ev->first_gt;
  } else {
    return Error::make(ErrorDomain::Tool, "invalid_selector", "Unsupported timing kind: " + kind);
  }

  rec.scheduled_at_iso = formatCanonicalUtcIsoMs(rec.scheduled_at_ms);
  return rec;
}

Result<std::optional<int64_t>> computeFirstFutureOccurrenceMs(
    const ScheduleTimingRecord& rec,
    int64_t now_ms) {
  switch (rec.kind) {
    case ScheduleRuleKind::After:
    case ScheduleRuleKind::At:
      return (rec.scheduled_at_ms > now_ms)
                 ? std::optional<int64_t>(rec.scheduled_at_ms)
                 : std::optional<int64_t>(std::nullopt);
    case ScheduleRuleKind::Every: {
      const int64_t clamped_sec =
          std::clamp<int64_t>(rec.every_seconds, kMinEverySeconds, kMaxIntervalSeconds);
      const int64_t step_ms = clamped_sec * 1000LL;
      if (rec.scheduled_at_ms > now_ms) return std::optional<int64_t>(rec.scheduled_at_ms);
      const int64_t k = ((now_ms - rec.scheduled_at_ms) / step_ms) + 1LL;
      if (k > (std::numeric_limits<int64_t>::max() - rec.scheduled_at_ms) / step_ms) {
        return std::optional<int64_t>(std::nullopt);
      }
      return std::optional<int64_t>(rec.scheduled_at_ms + k * step_ms);
    }
    case ScheduleRuleKind::Daily:
    case ScheduleRuleKind::Weekly:
      return nextDailyOrWeeklyAfter(rec, now_ms);
    case ScheduleRuleKind::Cron: {
      auto pc = parseFiveFieldCron(rec.cron_expression);
      if (!pc) return pc.error();
      return nextCronOccurrenceAfter(*pc, rec.time_zone, now_ms);
    }
    case ScheduleRuleKind::RRule: {
      auto ev = detail::parseAndEvaluateRRule(rec.rrule_text, now_ms);
      if (!ev) return ev.error();
      return ev->first_gt;
    }
  }
  return std::optional<int64_t>(std::nullopt);
}

Result<RecurringStepResolution> resolveScheduleOccurrence(
    const ScheduleTimingRecord& rec,
    int64_t decision_ms) {
  const int64_t eff_now = std::max(decision_ms, rec.scheduled_at_ms);
  RecurringStepResolution out;
  out.occurrence_ms = rec.scheduled_at_ms;

  switch (rec.kind) {
    case ScheduleRuleKind::After:
    case ScheduleRuleKind::At:
      break;
    case ScheduleRuleKind::Every: {
      const int64_t step_ms = std::max<int64_t>(kMinEverySeconds, rec.every_seconds) * 1000LL;
      const int64_t k = (eff_now - rec.scheduled_at_ms) / step_ms;
      out.occurrence_ms = rec.scheduled_at_ms + k * step_ms;
      out.next_scheduled_ms = out.occurrence_ms + step_ms;
      break;
    }
    case ScheduleRuleKind::Daily:
    case ScheduleRuleKind::Weekly: {
      auto latest = latestDailyOrWeeklyAtOrBefore(rec, eff_now, rec.scheduled_at_ms);
      out.occurrence_ms = latest.value_or(rec.scheduled_at_ms);
      out.next_scheduled_ms = nextDailyOrWeeklyAfter(rec, eff_now);
      break;
    }
    case ScheduleRuleKind::Cron: {
      auto pc = parseFiveFieldCron(rec.cron_expression);
      if (!pc) return pc.error();
      auto latest = latestCronOccurrenceAtOrBefore(*pc, rec.time_zone, eff_now, rec.scheduled_at_ms);
      out.occurrence_ms = latest.value_or(rec.scheduled_at_ms);
      out.next_scheduled_ms = nextCronOccurrenceAfter(*pc, rec.time_zone, eff_now);
      break;
    }
    case ScheduleRuleKind::RRule: {
      auto ev = detail::parseAndEvaluateRRule(rec.rrule_text, eff_now);
      if (!ev) return ev.error();
      out.occurrence_ms = std::max(ev->latest_le.value_or(rec.scheduled_at_ms), rec.scheduled_at_ms);
      out.next_scheduled_ms = ev->first_gt;
      break;
    }
  }

  out.occurrence_iso = formatCanonicalUtcIsoMs(out.occurrence_ms);
  if (out.next_scheduled_ms.has_value()) {
    out.next_scheduled_iso = formatCanonicalUtcIsoMs(*out.next_scheduled_ms);
  }
  return out;
}

}  // namespace dsh::agent
