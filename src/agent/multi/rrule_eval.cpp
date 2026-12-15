#include "agent/multi/rrule_eval.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <compare>
#include <cstdlib>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_set>
#include <vector>

namespace dsh::agent::detail {

namespace {

enum class RRuleFreq : uint8_t { Minutely, Hourly, Daily, Weekly, Monthly, Yearly };

struct DayRuleItem {
  int ordinal = 0;      // 0 = 无序数，>0 正向第 N 个，<0 倒数第 N 个
  int iso_weekday = 1;  // 1..7
};

struct ParsedRRule {
  std::string tz_name = "UTC";
  bool dtstart_is_utc = false;
  CivilLocalTime dtstart_local;
  int64_t dtstart_utc_ms = 0;
  RRuleFreq freq = RRuleFreq::Daily;
  int64_t interval = 1;
  int wkst = 1;  // ISO 1=MO .. 7=SU
  std::optional<int> count;
  std::optional<int64_t> until_utc_ms;
  std::vector<int> by_month;
  std::vector<int> by_monthday;
  std::vector<int> by_yearday;
  std::vector<int> by_weekno;
  std::vector<DayRuleItem> by_day;
  std::vector<int> by_hour;
  std::vector<int> by_minute;
  std::optional<int> by_second;
  std::vector<int> by_setpos;
  std::string normalized_text;
};

int parseWeekdayCodeStrict(std::string_view code) noexcept {
  if (code == "MO") return 1;
  if (code == "TU") return 2;
  if (code == "WE") return 3;
  if (code == "TH") return 4;
  if (code == "FR") return 5;
  if (code == "SA") return 6;
  if (code == "SU") return 7;
  return 0;
}

bool isLeapYear(int y) noexcept {
  return (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
}

int dayOfYear(int y, int m, int d) noexcept {
  int doy = d;
  for (int pm = 1; pm < m; ++pm) doy += daysInMonth(y, pm);
  return doy;
}

std::string trimAscii(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return std::string(sv);
}

bool parseUnsignedIntStrict(std::string_view sv, int& out) noexcept {
  if (sv.empty()) return false;
  for (char c : sv) {
    if (c < '0' || c > '9') return false;
  }
  auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
  return ec == std::errc{} && p == sv.data() + sv.size();
}

bool parseSignedIntStrict(std::string_view sv, int& out) noexcept {
  if (sv.empty()) return false;
  size_t pos = 0;
  bool neg = false;
  if (sv[0] == '+' || sv[0] == '-') {
    neg = (sv[0] == '-');
    pos = 1;
  }
  if (pos >= sv.size()) return false;
  int mag = 0;
  if (!parseUnsignedIntStrict(sv.substr(pos), mag)) return false;
  out = neg ? -mag : mag;
  return true;
}

Result<int64_t> parseIcalBasicDateTime(std::string_view dt_str,
                                       std::string_view tz_name,
                                       bool require_z,
                                       CivilLocalTime* out_local = nullptr) {
  // 严格对齐原版 rrule.ts：仅接受大写 Z 与大写 T，年份范围 0100..9999
  const bool has_z = !dt_str.empty() && dt_str.back() == 'Z';
  if (require_z && !has_z) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "UNTIL must be an absolute UTC date-time ending in uppercase Z");
  }
  const std::string_view core = has_z ? dt_str.substr(0, dt_str.size() - 1) : dt_str;
  if (core.size() != 15 || core[8] != 'T') {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Expected YYYYMMDDTHHMMSS in RRULE datetime");
  }
  int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
  if (!parseUnsignedIntStrict(core.substr(0, 4), y) ||
      !parseUnsignedIntStrict(core.substr(4, 2), m) ||
      !parseUnsignedIntStrict(core.substr(6, 2), d) ||
      !parseUnsignedIntStrict(core.substr(9, 2), hh) ||
      !parseUnsignedIntStrict(core.substr(11, 2), mm) ||
      !parseUnsignedIntStrict(core.substr(13, 2), ss) ||
      y < 100 || !isValidCivilDate(y, m, d) || hh > 23 || mm > 59 || ss > 59) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid calendar components in DTSTART/UNTIL");
  }

  const std::string_view eff_tz = has_z ? std::string_view{"UTC"} : tz_name;
  auto resolved = localCivilToUtcMs(y, m, d, hh, mm, ss, 0, eff_tz);
  if (!resolved) return resolved.error();
  if (resolved->kind != LocalResolveKind::Resolved) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "DTSTART names a nonexistent DST gap time");
  }
  if (out_local != nullptr) {
    out_local->year = y;
    out_local->month = m;
    out_local->day = d;
    out_local->hour = hh;
    out_local->minute = mm;
    out_local->second = ss;
    out_local->millisecond = 0;
    out_local->iso_weekday = isoWeekdayOfDate(y, m, d);
  }
  return resolved->utc_ms;
}

Result<ParsedRRule> parseRfc5545RRule(std::string_view raw_text) {
  std::string trimmed = trimAscii(raw_text);
  std::vector<std::string> lines;
  std::istringstream iss(trimmed);
  std::string ln;
  while (std::getline(iss, ln)) {
    std::string t = trimAscii(ln);
    if (!t.empty()) lines.push_back(std::move(t));
  }
  if (lines.size() != 2) {
    return Error::make(ErrorDomain::Tool, "invalid_rule",
                       "rrule must contain exactly one DTSTART line and one RRULE line");
  }

  const std::string& dt_line = lines[0];
  const std::string& rr_line = lines[1];
  if (!dt_line.starts_with("DTSTART") || !rr_line.starts_with("RRULE:")) {
    return Error::make(ErrorDomain::Tool, "invalid_rule",
                       "First line must start with DTSTART and second line with RRULE:");
  }

  ParsedRRule out;
  const size_t colon = dt_line.find(':');
  if (colon == std::string::npos) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Malformed DTSTART line");
  }
  const std::string_view dt_params = std::string_view(dt_line).substr(7, colon - 7);
  const std::string_view dt_val = std::string_view(dt_line).substr(colon + 1);

  if (dt_params.empty()) {
    if (dt_val.empty() || dt_val.back() != 'Z') {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "DTSTART without TZID must end with uppercase Z");
    }
    out.tz_name = "UTC";
    out.dtstart_is_utc = true;
  } else if (dt_params.starts_with(";TZID=")) {
    if (!dt_val.empty() && (dt_val.back() == 'Z' || dt_val.back() == 'z')) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "DTSTART with TZID cannot end with Z");
    }
    auto vtz = validateTimeZone(dt_params.substr(6));
    if (!vtz) return vtz.error();
    out.tz_name = std::move(vtz.value());
    out.dtstart_is_utc = false;
  } else {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Unsupported DTSTART parameter");
  }

  auto dt_ms = parseIcalBasicDateTime(dt_val, out.tz_name, false, &out.dtstart_local);
  if (!dt_ms) return dt_ms.error();
  out.dtstart_utc_ms = dt_ms.value();

  bool has_freq = false;
  std::unordered_set<std::string> seen_keys;
  std::string_view props = std::string_view(rr_line).substr(6);
  if (props.empty()) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "RRULE body must not be empty");
  }
  size_t p = 0;
  while (p <= props.size()) {
    const size_t semi = props.find(';', p);
    const std::string_view kv = (semi == std::string_view::npos) ? props.substr(p) : props.substr(p, semi - p);
    const size_t eq = kv.find('=');
    if (eq == std::string_view::npos || eq == 0 || eq + 1 >= kv.size()) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "RRULE fields must be non-empty key=value pairs");
    }
    // 严格对齐原版 rrule.ts：属性名与值均区分大小写，且禁止重复键
    const std::string key(kv.substr(0, eq));
    const std::string_view val = kv.substr(eq + 1);
    if (!seen_keys.insert(key).second) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "Duplicate RRULE field: " + key);
    }

    auto parseCsvInts = [&](int lo, int hi, bool allow_zero, std::vector<int>& dst) -> bool {
      const bool signed_range = lo < 0;
      std::unordered_set<int> seen;
      size_t idx = 0;
      while (idx <= val.size()) {
        const size_t c = val.find(',', idx);
        const std::string_view item = (c == std::string_view::npos) ? val.substr(idx) : val.substr(idx, c - idx);
        int v = 0;
        const bool ok = signed_range ? parseSignedIntStrict(item, v) : parseUnsignedIntStrict(item, v);
        if (!ok || v < lo || v > hi || (!allow_zero && v == 0) || !seen.insert(v).second) return false;
        dst.push_back(v);
        if (c == std::string_view::npos) break;
        idx = c + 1;
      }
      return !dst.empty();
    };

    if (key == "FREQ") {
      has_freq = true;
      if (val == "SECONDLY") {
        return Error::make(ErrorDomain::Tool, "frequency_too_high", "FREQ=SECONDLY is not supported");
      } else if (val == "MINUTELY") out.freq = RRuleFreq::Minutely;
      else if (val == "HOURLY") out.freq = RRuleFreq::Hourly;
      else if (val == "DAILY") out.freq = RRuleFreq::Daily;
      else if (val == "WEEKLY") out.freq = RRuleFreq::Weekly;
      else if (val == "MONTHLY") out.freq = RRuleFreq::Monthly;
      else if (val == "YEARLY") out.freq = RRuleFreq::Yearly;
      else return Error::make(ErrorDomain::Tool, "invalid_rule", "Unknown RRULE FREQ: " + std::string(val));
    } else if (key == "INTERVAL") {
      int64_t iv = 0;
      const auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), iv);
      if (val.empty() || ec != std::errc{} || ptr != val.data() + val.size() ||
          iv <= 0 || iv > 9'007'199'254'740'991LL) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid RRULE INTERVAL");
      }
      out.interval = iv;
    } else if (key == "COUNT") {
      int cnt = 0;
      if (!parseUnsignedIntStrict(val, cnt) || cnt < 1 || cnt > 1000) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "RRULE COUNT must be 1..1000");
      }
      out.count = cnt;
    } else if (key == "UNTIL") {
      auto ums = parseIcalBasicDateTime(val, "UTC", true);
      if (!ums) return ums.error();
      out.until_utc_ms = ums.value();
    } else if (key == "WKST") {
      const int wd = parseWeekdayCodeStrict(val);
      if (wd == 0) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "WKST must be MO, TU, WE, TH, FR, SA, or SU");
      }
      out.wkst = wd;
    } else if (key == "BYMONTH") {
      if (!parseCsvInts(1, 12, false, out.by_month)) return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYMONTH");
    } else if (key == "BYMONTHDAY") {
      if (!parseCsvInts(-31, 31, false, out.by_monthday)) return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYMONTHDAY");
    } else if (key == "BYYEARDAY") {
      if (!parseCsvInts(-366, 366, false, out.by_yearday)) return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYYEARDAY");
    } else if (key == "BYWEEKNO") {
      if (!parseCsvInts(-53, 53, false, out.by_weekno)) return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYWEEKNO");
    } else if (key == "BYHOUR") {
      if (!parseCsvInts(0, 23, true, out.by_hour)) return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYHOUR");
    } else if (key == "BYMINUTE") {
      if (!parseCsvInts(0, 59, true, out.by_minute)) return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYMINUTE");
    } else if (key == "BYSECOND") {
      std::vector<int> secs;
      if (!parseCsvInts(0, 59, true, secs)) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "BYSECOND accepts integers 0..59");
      }
      if (secs.size() > 1) {
        return Error::make(ErrorDomain::Tool, "frequency_too_high",
                           "BYSECOND must contain one value; occurrences must be at least 60 seconds apart.");
      }
      out.by_second = secs.front();
    } else if (key == "BYSETPOS") {
      if (!parseCsvInts(-366, 366, false, out.by_setpos) || out.by_setpos.size() > 31) {
        return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYSETPOS");
      }
    } else if (key == "BYDAY") {
      std::set<std::pair<int, int>> seen_days;
      size_t idx = 0;
      while (idx <= val.size()) {
        const size_t c = val.find(',', idx);
        const std::string_view item = (c == std::string_view::npos) ? val.substr(idx) : val.substr(idx, c - idx);
        if (item.size() < 2) return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYDAY item");
        const int wd = parseWeekdayCodeStrict(item.substr(item.size() - 2));
        if (wd == 0) return Error::make(ErrorDomain::Tool, "invalid_rule", "Unknown BYDAY weekday");

        int ord = 0;
        if (item.size() > 2) {
          const std::string_view ord_sv = item.substr(0, item.size() - 2);
          const std::string_view digits =
              (!ord_sv.empty() && (ord_sv.front() == '+' || ord_sv.front() == '-')) ? ord_sv.substr(1) : ord_sv;
          if (digits.empty() || digits.front() == '0' ||
              !parseSignedIntStrict(ord_sv, ord) || ord == 0 || ord < -53 || ord > 53) {
            return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid BYDAY ordinal");
          }
        }
        if (!seen_days.insert({ord, wd}).second) {
          return Error::make(ErrorDomain::Tool, "invalid_rule", "BYDAY values must be unique");
        }
        out.by_day.push_back({ord, wd});
        if (c == std::string_view::npos) break;
        idx = c + 1;
      }
    } else {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "Unsupported RRULE property: " + key);
    }

    if (semi == std::string_view::npos) break;
    p = semi + 1;
  }

  if (!has_freq) return Error::make(ErrorDomain::Tool, "invalid_rule", "RRULE requires FREQ");
  if (out.count.has_value() && out.until_utc_ms.has_value()) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "RRULE cannot specify both COUNT and UNTIL");
  }
  const bool has_other_by = !out.by_month.empty() || !out.by_monthday.empty() || !out.by_yearday.empty() ||
                            !out.by_weekno.empty() || !out.by_day.empty() || !out.by_hour.empty() ||
                            !out.by_minute.empty() || out.by_second.has_value();
  if ((out.freq == RRuleFreq::Minutely || out.freq == RRuleFreq::Hourly) &&
      (has_other_by || !out.by_setpos.empty())) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "MINUTELY and HOURLY accept no BY* selectors");
  }
  if ((!out.by_yearday.empty() || !out.by_weekno.empty()) && out.freq != RRuleFreq::Yearly) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "BYYEARDAY and BYWEEKNO require FREQ=YEARLY");
  }
  if (!out.by_monthday.empty() && out.freq != RRuleFreq::Monthly && out.freq != RRuleFreq::Yearly) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "BYMONTHDAY requires FREQ=MONTHLY or FREQ=YEARLY");
  }
  const bool has_ordinals = std::any_of(out.by_day.begin(), out.by_day.end(),
                                        [](const DayRuleItem& d) { return d.ordinal != 0; });
  if (has_ordinals && out.freq != RRuleFreq::Monthly && out.freq != RRuleFreq::Yearly) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "BYDAY ordinals require FREQ=MONTHLY or FREQ=YEARLY");
  }
  if (has_ordinals && !out.by_weekno.empty()) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "BYDAY ordinals cannot be combined with BYWEEKNO");
  }
  if (!out.by_setpos.empty() && !has_other_by) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "BYSETPOS requires another BY rule part");
  }

  // 对齐原版 rrule.ts periodDays() + checkCost()：静态上限检验单周期候选数与 BYSETPOS 合法性
  auto computePeriodDaysUpperBound = [&]() -> int64_t {
    constexpr int64_t kInf = 1'000'000LL;
    const bool has_day_explicit =
        !out.by_day.empty() || !out.by_monthday.empty() || !out.by_yearday.empty() || !out.by_weekno.empty();
    const int64_t md_size = !out.by_monthday.empty()
                                ? static_cast<int64_t>(out.by_monthday.size())
                                : ((!has_day_explicit &&
                                    (out.freq == RRuleFreq::Monthly || out.freq == RRuleFreq::Yearly))
                                       ? 1LL
                                       : kInf);
    const int64_t yd_size = !out.by_yearday.empty() ? static_cast<int64_t>(out.by_yearday.size()) : kInf;
    const int64_t wn_size = !out.by_weekno.empty() ? static_cast<int64_t>(out.by_weekno.size()) : kInf;
    const bool has_months = !out.by_month.empty() || (!has_day_explicit && out.freq == RRuleFreq::Yearly);
    const int64_t months = !out.by_month.empty() ? static_cast<int64_t>(out.by_month.size()) : 1LL;

    int64_t byday_entries = static_cast<int64_t>(out.by_day.size());
    int64_t byday_ordinals = 0;
    for (const auto& d : out.by_day) {
      if (d.ordinal != 0) ++byday_ordinals;
    }
    const bool has_byday = !out.by_day.empty() || (!has_day_explicit && out.freq == RRuleFreq::Weekly);
    if (out.by_day.empty() && has_byday) byday_entries = 1;
    auto byDayDays = [&](int64_t per_weekday) -> int64_t {
      return has_byday ? (byday_ordinals + per_weekday * (byday_entries - byday_ordinals)) : kInf;
    };

    switch (out.freq) {
      case RRuleFreq::Minutely:
      case RRuleFreq::Hourly:
      case RRuleFreq::Daily:
        return 1LL;
      case RRuleFreq::Weekly:
        return std::min<int64_t>(7LL, byDayDays(1LL));
      case RRuleFreq::Monthly:
        return std::min<int64_t>({31LL, md_size, byDayDays(5LL)});
      case RRuleFreq::Yearly:
        if (!has_months) {
          return std::min<int64_t>({366LL, yd_size,
                                    md_size < kInf ? 12LL * md_size : kInf,
                                    wn_size < kInf ? 9LL * wn_size : kInf,
                                    byDayDays(53LL)});
        }
        return std::min<int64_t>({31LL * months, yd_size,
                                  md_size < kInf ? months * md_size : kInf,
                                  wn_size < kInf ? 9LL * wn_size : kInf,
                                  byDayDays(5LL) < kInf ? months * byDayDays(5LL) : kInf});
    }
    return 1LL;
  };
  const int64_t times_per_day =
      std::max<int64_t>(1LL, static_cast<int64_t>(out.by_hour.size())) *
      std::max<int64_t>(1LL, static_cast<int64_t>(out.by_minute.size()));
  const int64_t max_candidates = computePeriodDaysUpperBound() * times_per_day;
  if (max_candidates > 10'080LL) {
    return Error::make(ErrorDomain::Tool, "frequency_too_high",
                       "One FREQ period of this RRULE exceeds the 10080 occurrence candidate limit.");
  }
  if (!out.by_setpos.empty()) {
    if (max_candidates == 1LL) {
      return Error::make(ErrorDomain::Tool, "invalid_rule",
                         "BYSETPOS has no effect because one FREQ period contains at most 1 occurrence.");
    }
    for (int sp : out.by_setpos) {
      if (std::abs(static_cast<int64_t>(sp)) > max_candidates) {
        return Error::make(ErrorDomain::Tool, "invalid_rule",
                           "BYSETPOS value exceeds maximum occurrences in one FREQ period.");
      }
    }
  }

  out.normalized_text = (out.dtstart_is_utc ? dt_line : ("DTSTART;TZID=" + out.tz_name + ":" + std::string(dt_val))) +
                        "\n" + rr_line;
  return out;
}

}  // namespace

Result<RRuleEvalSummary> parseAndEvaluateRRule(std::string_view raw_text, int64_t pivot_ms) {
  auto parsed = parseRfc5545RRule(raw_text);
  if (!parsed) return parsed.error();
  const ParsedRRule& rr = parsed.value();

  RRuleEvalSummary out;
  out.normalized_text = rr.normalized_text;
  out.tz_name = rr.tz_name;

  if (rr.freq == RRuleFreq::Minutely || rr.freq == RRuleFreq::Hourly) {
    constexpr int64_t kMaxFourDigitYearMs = 253402300799999LL;  // 9999-12-31T23:59:59.999Z
    const int64_t unit_min = (rr.freq == RRuleFreq::Minutely) ? 1LL : 60LL;
    // 以 dtstart_utc_ms 到 9999 年的真实剩余跨度校验最大步长，兼容 1970 年之前的合法 DTSTART
    const int64_t span_to_max = kMaxFourDigitYearMs - rr.dtstart_utc_ms;
    const int64_t max_safe_interval = (span_to_max > 0) ? (span_to_max / (unit_min * 60'000LL)) : 0LL;
    if (rr.interval > max_safe_interval) {
      // 单步步长已超过 9999 年上限，仅 k = 0（DTSTART 本身）可能落在合法时间范围内
      const bool valid0 = rr.dtstart_utc_ms <= kMaxFourDigitYearMs &&
                          (!rr.until_utc_ms.has_value() || rr.dtstart_utc_ms <= *rr.until_utc_ms);
      if (valid0) {
        if (rr.dtstart_utc_ms <= pivot_ms) out.latest_le = rr.dtstart_utc_ms;
        else out.first_gt = rr.dtstart_utc_ms;
      }
      return out;
    }
    const int64_t step_min = unit_min * rr.interval;
    const int64_t step_ms = step_min * 60'000LL;
    if (step_ms < 60'000LL) {
      return Error::make(ErrorDomain::Tool, "frequency_too_high", "RRULE interval below 60 seconds");
    }
    auto resolveStep = [&](int64_t k, bool& out_of_range) -> std::optional<int64_t> {
      out_of_range = false;
      if (k < 0) {
        out_of_range = true;
        return std::nullopt;
      }
      if (rr.dtstart_is_utc || rr.tz_name == "UTC") {
        if (k > (kMaxFourDigitYearMs - rr.dtstart_utc_ms) / step_ms) {
          out_of_range = true;
          return std::nullopt;
        }
        return rr.dtstart_utc_ms + k * step_ms;
      }
      // 非 UTC 时区按本地墙钟时间步进，区分夏令时春跳空洞与越界年份，避免长跨度 MINUTELY 误判结束
      constexpr int64_t kMaxTotalMins = 4'000'000LL * 1440LL;
      const int64_t start_mins = static_cast<int64_t>(rr.dtstart_local.hour) * 60LL + rr.dtstart_local.minute;
      if (k > (kMaxTotalMins - start_mins) / step_min) {
        out_of_range = true;
        return std::nullopt;
      }
      const int64_t total_mins = start_mins + k * step_min;
      const int64_t add_days = total_mins / 1440LL;
      const int64_t rem_min = total_mins % 1440LL;
      if (add_days > 4'000'000LL) {
        out_of_range = true;
        return std::nullopt;
      }
      int y = rr.dtstart_local.year, m = rr.dtstart_local.month, d = rr.dtstart_local.day;
      addCivilDays(y, m, d, static_cast<int>(add_days));
      if (y > 9999) {
        out_of_range = true;
        return std::nullopt;
      }
      auto res = localCivilToUtcMs(y, m, d, static_cast<int>(rem_min / 60), static_cast<int>(rem_min % 60),
                                   rr.dtstart_local.second, 0, rr.tz_name);
      if (!res || res->kind != LocalResolveKind::Resolved) return std::nullopt;
      if (res->utc_ms > kMaxFourDigitYearMs) {
        out_of_range = true;
        return std::nullopt;
      }
      return res->utc_ms;
    };
    if (rr.dtstart_is_utc || rr.tz_name == "UTC") {
      auto inBounds = [&](int64_t idx, int64_t t_ms) {
        if (idx < 0 || t_ms > kMaxFourDigitYearMs) return false;
        if (rr.count.has_value() && idx >= *rr.count) return false;
        if (rr.until_utc_ms.has_value() && t_ms > *rr.until_utc_ms) return false;
        return true;
      };
      if (pivot_ms >= rr.dtstart_utc_ms) {
        bool oor = false;
        int64_t k = (pivot_ms - rr.dtstart_utc_ms) / step_ms;
        if (rr.count.has_value() && k >= *rr.count) k = *rr.count - 1;
        auto cand = resolveStep(k, oor);
        if (cand && rr.until_utc_ms.has_value() && *cand > *rr.until_utc_ms) {
          k = (*rr.until_utc_ms - rr.dtstart_utc_ms) / step_ms;
          cand = resolveStep(k, oor);
        }
        if (cand && inBounds(k, *cand) && *cand <= pivot_ms) out.latest_le = *cand;
        const int64_t next_k = ((pivot_ms - rr.dtstart_utc_ms) / step_ms) + 1;
        if (auto nc = resolveStep(next_k, oor); nc && inBounds(next_k, *nc)) out.first_gt = *nc;
      } else if (inBounds(0, rr.dtstart_utc_ms)) {
        out.first_gt = rr.dtstart_utc_ms;
      }
      return out;
    }
    int64_t k = 0;
    int emitted = 0;
    const int64_t jump_bound = rr.until_utc_ms.has_value() ? std::min(pivot_ms, *rr.until_utc_ms) : pivot_ms;
    // 非 UTC 时区跨秋令时 DST 回拨可达 1~2 小时，快进回退至少 24 小时墙钟步数避免跳过 pivot_ms
    const int64_t dst_lookback = (86'400'000LL / step_ms) + 2;
    if (!rr.count.has_value() && jump_bound > rr.dtstart_utc_ms &&
        (jump_bound - rr.dtstart_utc_ms) / step_ms > dst_lookback) {
      k = std::max<int64_t>(0, (jump_bound - rr.dtstart_utc_ms) / step_ms - dst_lookback);
    }
    for (int guard = 0; guard < 100000; ++guard, ++k) {
      bool out_of_range = false;
      auto inst = resolveStep(k, out_of_range);
      if (!inst) {
        if (out_of_range) break;
        continue;
      }
      if (rr.until_utc_ms.has_value() && *inst > *rr.until_utc_ms) break;
      ++emitted;
      if (*inst <= pivot_ms) out.latest_le = *inst;
      else {
        out.first_gt = *inst;
        break;
      }
      if (rr.count.has_value() && emitted >= *rr.count) break;
    }
    return out;
  }

  const std::vector<int> hours = rr.by_hour.empty() ? std::vector<int>{rr.dtstart_local.hour} : rr.by_hour;
  const std::vector<int> mins = rr.by_minute.empty() ? std::vector<int>{rr.dtstart_local.minute} : rr.by_minute;
  const int sec = rr.by_second.value_or(rr.dtstart_local.second);

  auto dateMatches = [&](int y, int m, int d) -> bool {
    if (!rr.by_month.empty() && std::find(rr.by_month.begin(), rr.by_month.end(), m) == rr.by_month.end()) return false;
    if (!rr.by_monthday.empty()) {
      const int dim = daysInMonth(y, m);
      bool dom_hit = false;
      for (int md : rr.by_monthday) {
        if (((md > 0) ? md : (dim + 1 + md)) == d) {
          dom_hit = true;
          break;
        }
      }
      if (!dom_hit) return false;
    }
    if (!rr.by_yearday.empty()) {
      const int diy = isLeapYear(y) ? 366 : 365;
      const int doy = dayOfYear(y, m, d);
      bool yd_hit = false;
      for (int yd : rr.by_yearday) {
        if (((yd > 0) ? yd : (diy + 1 + yd)) == doy) {
          yd_hit = true;
          break;
        }
      }
      if (!yd_hit) return false;
    }
    if (!rr.by_day.empty()) {
      const int wd = isoWeekdayOfDate(y, m, d);
      const int dim = daysInMonth(y, m);
      const bool yearly_scope = (rr.freq == RRuleFreq::Yearly && rr.by_month.empty());
      int doy = 0;
      int diy = 365;
      if (yearly_scope) {
        doy = dayOfYear(y, m, d);
        diy = isLeapYear(y) ? 366 : 365;
      }
      bool wd_hit = false;
      for (const auto& item : rr.by_day) {
        if (item.iso_weekday != wd) continue;
        if (item.ordinal == 0) {
          wd_hit = true;
          break;
        }
        if (yearly_scope) {
          if (item.ordinal > 0 && (((doy - 1) / 7) + 1) == item.ordinal) {
            wd_hit = true;
            break;
          }
          if (item.ordinal < 0 && -(((diy - doy) / 7) + 1) == item.ordinal) {
            wd_hit = true;
            break;
          }
        } else if (rr.freq == RRuleFreq::Monthly || rr.freq == RRuleFreq::Yearly) {
          if (item.ordinal > 0 && (((d - 1) / 7) + 1) == item.ordinal) {
            wd_hit = true;
            break;
          }
          if (item.ordinal < 0 && -(((dim - d) / 7) + 1) == item.ordinal) {
            wd_hit = true;
            break;
          }
        }
      }
      if (!wd_hit) return false;
    }
    return true;
  };

  int64_t period_idx = 0;
  const int64_t jump_bound_ms = rr.until_utc_ms.has_value() ? std::min(pivot_ms, *rr.until_utc_ms) : pivot_ms;
  const int64_t jump_threshold_days =
      (rr.freq == RRuleFreq::Daily || rr.freq == RRuleFreq::Weekly) ? 14LL : 400LL;
  if (!rr.count.has_value() && jump_bound_ms > rr.dtstart_utc_ms + 86400'000LL * jump_threshold_days) {
    const int64_t total_days = (jump_bound_ms - rr.dtstart_utc_ms) / 86400'000LL;
    // 仅当存在跨月/跨闰日稀疏过滤器时才需长回退窗口；常规 WEEKLY;BYDAY 每周必命中，仅需 2 周回退
    const bool has_month_or_md = !rr.by_month.empty() || !rr.by_monthday.empty();
    const bool has_date_filter = has_month_or_md || !rr.by_day.empty();
    if (rr.freq == RRuleFreq::Daily) {
      const int64_t lb = has_month_or_md
                             ? (366LL * 29 / rr.interval + 4)
                             : (!rr.by_day.empty() ? (14LL / rr.interval + 4) : 2LL);
      period_idx = std::max<int64_t>(0, (total_days / rr.interval) - lb);
    } else if (rr.freq == RRuleFreq::Weekly) {
      const int64_t lb = has_month_or_md ? (53LL * 29 / rr.interval + 4) : 2LL;
      const int64_t est = (rr.interval <= total_days / 7) ? (total_days / (7LL * rr.interval)) : 0;
      period_idx = std::max<int64_t>(0, est - lb);
    } else if (rr.freq == RRuleFreq::Monthly) {
      const int64_t est = (rr.interval <= total_days / 31) ? (total_days / (31LL * rr.interval)) : 0;
      const int64_t lookback = std::max<int64_t>(2, (has_date_filter ? 348LL : 24LL) / rr.interval + 2);
      period_idx = std::max<int64_t>(0, est - lookback);
    } else {
      // 预留 29 年回退窗口以覆盖 2 月 29 日叠加星期过滤的 28 年周期
      const int64_t est = (rr.interval <= total_days / 366) ? (total_days / (366LL * rr.interval)) : 0;
      const int64_t lookback = std::max<int64_t>(2, 29 / rr.interval + 2);
      period_idx = std::max<int64_t>(0, est - lookback);
    }
  }

  constexpr int64_t kMaxSpanDays = 3'700'000LL;  // > 10000 年，安全覆盖至 9999-12-31 且避免 32 位 int 溢出
  int emitted_count = 0;
  std::optional<int64_t> prev_utc_ms;
  for (int guard = 0; guard < 200000; ++guard, ++period_idx) {
    std::vector<std::tuple<int, int, int>> period_dates;
    if (rr.freq == RRuleFreq::Daily) {
      if (period_idx > 0 && rr.interval > kMaxSpanDays / period_idx) break;
      const int64_t delta_days = period_idx * rr.interval;
      if (delta_days > kMaxSpanDays) break;
      int y = rr.dtstart_local.year, m = rr.dtstart_local.month, d = rr.dtstart_local.day;
      addCivilDays(y, m, d, static_cast<int>(delta_days));
      if (y > 9999) break;
      if (dateMatches(y, m, d)) period_dates.emplace_back(y, m, d);
    } else if (rr.freq == RRuleFreq::Weekly) {
      if (period_idx > 0 && rr.interval > (kMaxSpanDays / 7) / period_idx) break;
      const int64_t delta_days = period_idx * 7LL * rr.interval;
      if (delta_days > kMaxSpanDays) break;
      int y = rr.dtstart_local.year, m = rr.dtstart_local.month, d = rr.dtstart_local.day;
      const int start_wd = isoWeekdayOfDate(y, m, d);
      const int start_off = (start_wd - rr.wkst + 7) % 7;
      addCivilDays(y, m, d, static_cast<int>(delta_days) - start_off);
      if (y > 9999) break;
      for (int off = 0; off < 7; ++off) {
        int cy = y, cm = m, cd = d;
        addCivilDays(cy, cm, cd, off);
        if ((rr.by_day.empty() ? (isoWeekdayOfDate(cy, cm, cd) == start_wd) : true) && dateMatches(cy, cm, cd)) {
          period_dates.emplace_back(cy, cm, cd);
        }
      }
    } else if (rr.freq == RRuleFreq::Monthly) {
      constexpr int64_t kMaxTotalMonths = 9999LL * 12 + 11;
      const int64_t base_m = rr.dtstart_local.year * 12LL + (rr.dtstart_local.month - 1);
      if (period_idx > 0 && rr.interval > (kMaxTotalMonths - base_m) / period_idx) break;
      const int64_t total_m = base_m + period_idx * rr.interval;
      if (total_m > kMaxTotalMonths) break;
      const int y = static_cast<int>(total_m / 12);
      const int m = static_cast<int>(total_m % 12) + 1;
      if (y > 9999) break;
      const int dim = daysInMonth(y, m);
      if (rr.by_day.empty() && rr.by_monthday.empty()) {
        if (rr.dtstart_local.day <= dim && dateMatches(y, m, rr.dtstart_local.day)) {
          period_dates.emplace_back(y, m, rr.dtstart_local.day);
        }
      } else {
        for (int d = 1; d <= dim; ++d) {
          if (dateMatches(y, m, d)) period_dates.emplace_back(y, m, d);
        }
      }
    } else {
      if (period_idx > 0 && rr.interval > (9999LL - rr.dtstart_local.year) / period_idx) break;
      const int64_t y64 = rr.dtstart_local.year + period_idx * rr.interval;
      if (y64 > 9999LL) break;
      const int y = static_cast<int>(y64);
      if (!rr.by_weekno.empty()) {
        // 严格对齐原版 rrule 库 wnomask：按日历年 y 生成周号掩码（含跨年周 1 与去年末周归属），再做完整日期过滤
        const int yearlen = isLeapYear(y) ? 366 : 365;
        const int wkst0 = rr.wkst - 1;
        const int yearweekday = isoWeekdayOfDate(y, 1, 1) - 1;
        const int firstwkst = (7 - yearweekday + wkst0) % 7;
        int no1wkst = firstwkst;
        int wyearlen = 0;
        if (no1wkst >= 4) {
          no1wkst = 0;
          wyearlen = yearlen + ((yearweekday - wkst0 + 7) % 7);
        } else {
          wyearlen = yearlen - no1wkst;
        }
        const int numweeks = (wyearlen / 7) + ((wyearlen % 7) / 4);
        std::vector<uint8_t> wnomask(static_cast<size_t>(yearlen + 7), 0);
        auto wdayAt = [&](int idx) noexcept { return (yearweekday + idx) % 7; };
        for (int w : rr.by_weekno) {
          const int n = (w < 0) ? (w + numweeks + 1) : w;
          if (n <= 0 || n > numweeks) continue;
          int idx = no1wkst;
          if (n > 1) {
            idx = no1wkst + (n - 1) * 7;
            if (no1wkst != firstwkst) idx -= (7 - firstwkst);
          }
          for (int k = 0; k < 7; ++k) {
            if (idx >= 0 && idx < yearlen) wnomask[static_cast<size_t>(idx)] = 1;
            ++idx;
            if (wdayAt(idx) == wkst0) break;
          }
        }
        if (std::find(rr.by_weekno.begin(), rr.by_weekno.end(), 1) != rr.by_weekno.end()) {
          int idx = no1wkst + numweeks * 7;
          if (no1wkst != firstwkst) idx -= (7 - firstwkst);
          if (idx < yearlen) {
            for (int j = 0; j < 7; ++j) {
              if (idx >= 0 && idx < yearlen) wnomask[static_cast<size_t>(idx)] = 1;
              ++idx;
              if (wdayAt(idx) == wkst0) break;
            }
          }
        }
        if (no1wkst > 0) {
          int lnumweeks = -1;
          if (std::find(rr.by_weekno.begin(), rr.by_weekno.end(), -1) == rr.by_weekno.end()) {
            const int lyearweekday = isoWeekdayOfDate(y - 1, 1, 1) - 1;
            const int lno1wkst = (7 - lyearweekday + wkst0) % 7;
            const int lyearlen = isLeapYear(y - 1) ? 366 : 365;
            const int weekst = (lno1wkst >= 4) ? (lyearlen + ((lyearweekday - wkst0 + 7) % 7))
                                               : (lyearlen - lno1wkst);
            lnumweeks = 52 + ((weekst % 7) / 4);
          }
          if (std::find(rr.by_weekno.begin(), rr.by_weekno.end(), lnumweeks) != rr.by_weekno.end()) {
            for (int idx = 0; idx < no1wkst; ++idx) wnomask[static_cast<size_t>(idx)] = 1;
          }
        }
        for (int idx = 0; idx < yearlen; ++idx) {
          if (!wnomask[static_cast<size_t>(idx)]) continue;
          int dy = y, dm = 1, dd = 1;
          addCivilDays(dy, dm, dd, idx);
          if (!dateMatches(dy, dm, dd)) continue;
          period_dates.emplace_back(dy, dm, dd);
        }
      } else {
        const bool has_day_filter = !rr.by_day.empty() || !rr.by_monthday.empty() || !rr.by_yearday.empty();
        std::vector<int> months = rr.by_month;
        if (months.empty()) {
          if (has_day_filter) {
            months = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
          } else {
            months = {rr.dtstart_local.month};
          }
        }
        for (int m : months) {
          const int dim = daysInMonth(y, m);
          if (!has_day_filter) {
            if (rr.dtstart_local.day <= dim) period_dates.emplace_back(y, m, rr.dtstart_local.day);
          } else {
            for (int d = 1; d <= dim; ++d) {
              if (dateMatches(y, m, d)) period_dates.emplace_back(y, m, d);
            }
          }
        }
      }
    }

    // 对齐原版 rrule.ts MAX_PERIOD_CANDIDATES = 10080，防止极端密集规则膨胀内存
    if (period_dates.size() * hours.size() * mins.size() > 10'080u) {
      return Error::make(ErrorDomain::Tool, "frequency_too_high",
                         "RRULE exceeds 10080 candidate occurrences per period");
    }
    // 对齐原版 rrule.ts：先按本地墙钟时间排序去重并应用 BYSETPOS，再解析至 UTC（跳过夏令时缺口）
    struct WallTime {
      int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
      auto operator<=>(const WallTime&) const = default;
    };
    std::vector<WallTime> wall_candidates;
    wall_candidates.reserve(period_dates.size() * hours.size() * mins.size());
    for (const auto& [y, m, d] : period_dates) {
      for (int hh : hours) {
        for (int mm : mins) {
          wall_candidates.push_back(WallTime{y, m, d, hh, mm, sec});
        }
      }
    }
    std::sort(wall_candidates.begin(), wall_candidates.end());
    wall_candidates.erase(std::unique(wall_candidates.begin(), wall_candidates.end()), wall_candidates.end());

    if (!rr.by_setpos.empty() && !wall_candidates.empty()) {
      std::vector<WallTime> filtered;
      const int n = static_cast<int>(wall_candidates.size());
      for (int sp : rr.by_setpos) {
        const int idx = (sp > 0) ? (sp - 1) : (n + sp);
        if (idx >= 0 && idx < n) filtered.push_back(wall_candidates[static_cast<size_t>(idx)]);
      }
      std::sort(filtered.begin(), filtered.end());
      filtered.erase(std::unique(filtered.begin(), filtered.end()), filtered.end());
      wall_candidates = std::move(filtered);
    }

    std::vector<int64_t> period_instants;
    period_instants.reserve(wall_candidates.size());
    for (const auto& wt : wall_candidates) {
      auto res = localCivilToUtcMs(wt.y, wt.m, wt.d, wt.hh, wt.mm, wt.ss, 0, rr.tz_name);
      if (res && res->kind == LocalResolveKind::Resolved) period_instants.push_back(res->utc_ms);
    }
    std::sort(period_instants.begin(), period_instants.end());
    period_instants.erase(std::unique(period_instants.begin(), period_instants.end()), period_instants.end());

    bool reached_end = false;
    for (int64_t inst_ms : period_instants) {
      if (inst_ms < rr.dtstart_utc_ms) continue;
      if (rr.until_utc_ms.has_value() && inst_ms > *rr.until_utc_ms) {
        reached_end = true;
        break;
      }
      if (prev_utc_ms.has_value() && (inst_ms - *prev_utc_ms) < 60'000LL) {
        return Error::make(ErrorDomain::Tool, "frequency_too_high", "RRULE generates occurrences closer than 60 seconds");
      }
      prev_utc_ms = inst_ms;
      ++emitted_count;

      if (inst_ms <= pivot_ms) {
        out.latest_le = inst_ms;
      } else if (!out.first_gt.has_value()) {
        out.first_gt = inst_ms;
        reached_end = true;
        break;
      }
      if (rr.count.has_value() && emitted_count >= *rr.count) {
        reached_end = true;
        break;
      }
    }
    if (reached_end) break;
  }

  return out;
}

}  // namespace dsh::agent::detail
