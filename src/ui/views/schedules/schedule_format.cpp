#include "ui/views/schedules/schedule_format.h"

#include "agent/multi/cron_rrule.h"
#include "agent/multi/rrule_eval.h"
#include "agent/multi/tz_zoneinfo.h"
#include "base/time_utils.h"
#include "base/utf.h"
#include "ui/state/app_controller.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <unordered_map>

namespace dsh::ui {

namespace {

constexpr std::array<const char*, 7> kRRuleWeekdays = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
constexpr std::array<const wchar_t*, 7> kZhWeekdays = {L"周一", L"周二", L"周三", L"周四", L"周五", L"周六", L"周日"};
constexpr std::array<const wchar_t*, 7> kEnWeekdays = {L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat", L"Sun"};
constexpr std::array<const wchar_t*, 12> kEnMonthsShort = {
    L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};

std::wstring trimWide(std::wstring_view s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && (s[b] == L' ' || s[b] == L'\t' || s[b] == L'\r' || s[b] == L'\n')) ++b;
  while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t' || s[e - 1] == L'\r' || s[e - 1] == L'\n')) --e;
  return std::wstring(s.substr(b, e - b));
}

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return std::string(s.substr(b, e - b));
}

std::wstring twoDigitsW(int v) {
  wchar_t buf[8]{};
  std::swprintf(buf, 8, L"%02d", v);
  return buf;
}

std::string twoDigitsA(int v) {
  char buf[8]{};
  std::snprintf(buf, sizeof(buf), "%02d", v);
  return buf;
}

std::wstring trimClockZeroSeconds(std::string_view hhmmss) {
  std::string s(hhmmss);
  if (auto dot = s.find('.'); dot != std::string::npos) s.resize(dot);
  if (s.size() == 8 && s.substr(5, 3) == ":00") s.resize(5);
  return utf::utf8ToWide(s);
}

std::wstring joinWeekdaysW(const std::vector<int>& days, bool en) {
  if (days.size() == 5 &&
      days[0] == 1 && days[1] == 2 && days[2] == 3 && days[3] == 4 && days[4] == 5) {
    return en ? L"Mon–Fri" : L"周一至周五";
  }
  std::wstring out;
  for (size_t i = 0; i < days.size(); ++i) {
    const int d = std::clamp(days[i], 1, 7);
    if (i > 0) out += en ? L", " : L"、";
    out += en ? kEnWeekdays[static_cast<size_t>(d - 1)] : kZhWeekdays[static_cast<size_t>(d - 1)];
  }
  return out;
}

std::unordered_map<std::string, std::string> parseRRuleLineFields(std::string_view rrule_text) {
  std::unordered_map<std::string, std::string> out;
  const size_t pos = rrule_text.find("RRULE:");
  if (pos == std::string_view::npos) return out;
  std::string_view line = rrule_text.substr(pos + 6);
  if (auto nl = line.find_first_of("\r\n"); nl != std::string_view::npos) line = line.substr(0, nl);
  size_t i = 0;
  while (i < line.size()) {
    size_t semi = line.find(';', i);
    std::string_view part = (semi == std::string_view::npos) ? line.substr(i) : line.substr(i, semi - i);
    if (auto eq = part.find('='); eq != std::string_view::npos) {
      out[std::string(part.substr(0, eq))] = std::string(part.substr(eq + 1));
    }
    if (semi == std::string_view::npos) break;
    i = semi + 1;
  }
  return out;
}

bool parseDtStartLine(std::string_view rrule_text,
                      std::string& out_tz,
                      std::string& out_date,
                      std::string& out_time) {
  size_t pos = rrule_text.find("DTSTART");
  if (pos == std::string_view::npos) return false;
  std::string_view line = rrule_text.substr(pos);
  if (auto nl = line.find_first_of("\r\n"); nl != std::string_view::npos) line = line.substr(0, nl);
  size_t colon = line.find(':');
  if (colon == std::string_view::npos) return false;
  std::string_view head = line.substr(0, colon);
  std::string_view stamp = line.substr(colon + 1);
  if (stamp.size() < 15 || stamp[8] != 'T') return false;
  out_tz = "UTC";
  if (auto tzpos = head.find("TZID="); tzpos != std::string_view::npos) {
    out_tz = std::string(head.substr(tzpos + 5));
  }
  out_date = std::string(stamp.substr(0, 4)) + "-" + std::string(stamp.substr(4, 2)) + "-" +
             std::string(stamp.substr(6, 2));
  out_time = std::string(stamp.substr(9, 2)) + ":" + std::string(stamp.substr(11, 2)) + ":" +
             std::string(stamp.substr(13, 2));
  return true;
}

ScheduleFrequencyPreset detectRRulePreset(std::string_view rrule_text) {
  std::string tz, date, time;
  if (!parseDtStartLine(rrule_text, tz, date, time)) return ScheduleFrequencyPreset::Advanced;
  auto fields = parseRRuleLineFields(rrule_text);
  auto fit = fields.find("FREQ");
  if (fit == fields.end()) return ScheduleFrequencyPreset::Advanced;
  const std::string& freq = fit->second;
  if (freq == "DAILY" && fields.size() == 2 && fields.contains("COUNT") && fields["COUNT"] == "1") {
    return ScheduleFrequencyPreset::Once;
  }
  if (fields.contains("COUNT") || fields.contains("UNTIL") || fields.contains("BYSECOND")) {
    return ScheduleFrequencyPreset::Advanced;
  }
  auto onlyAllowed = [&](std::initializer_list<const char*> allowed) {
    for (const auto& [k, _] : fields) {
      bool ok = false;
      for (const char* a : allowed) {
        if (k == a) { ok = true; break; }
      }
      if (!ok) return false;
    }
    return true;
  };
  auto parseSingleIntInRange = [](std::string_view sv, int lo, int hi) -> bool {
    if (sv.empty() || sv.find(',') != std::string_view::npos) return false;
    int v = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), v);
    return ec == std::errc() && ptr == sv.data() + sv.size() && v >= lo && v <= hi;
  };
  if (freq == "MINUTELY" && onlyAllowed({"FREQ", "INTERVAL"})) return ScheduleFrequencyPreset::Minutely;
  if (freq == "HOURLY" && onlyAllowed({"FREQ", "INTERVAL"})) return ScheduleFrequencyPreset::Hourly;
  if (freq == "DAILY" && time.size() >= 8 && time.substr(6, 2) == "00" &&
      onlyAllowed({"FREQ", "INTERVAL", "BYHOUR", "BYMINUTE"})) {
    const bool h_ok = !fields.contains("BYHOUR") || parseSingleIntInRange(fields["BYHOUR"], 0, 23);
    const bool m_ok = !fields.contains("BYMINUTE") || parseSingleIntInRange(fields["BYMINUTE"], 0, 59);
    if (h_ok && m_ok) return ScheduleFrequencyPreset::Daily;
  }
  if (freq == "WEEKLY" && onlyAllowed({"FREQ", "INTERVAL", "BYDAY"}) && fields.contains("BYDAY")) {
    return ScheduleFrequencyPreset::Weekly;
  }
  if (freq == "MONTHLY" && onlyAllowed({"FREQ", "INTERVAL", "BYMONTHDAY", "BYSETPOS"}) &&
      fields.contains("BYMONTHDAY") && fields.contains("BYSETPOS") && fields["BYSETPOS"] == "1") {
    const std::string& md = fields["BYMONTHDAY"];
    const size_t comma = md.find(',');
    if (comma != std::string::npos && md.substr(comma) == ",-1" &&
        parseSingleIntInRange(std::string_view(md).substr(0, comma), 1, 31)) {
      return ScheduleFrequencyPreset::Monthly;
    }
  }
  return ScheduleFrequencyPreset::Advanced;
}

std::vector<int> parseByDayWeekdays(std::string_view byday) {
  std::vector<int> out;
  size_t i = 0;
  while (i < byday.size()) {
    size_t c = byday.find(',', i);
    std::string_view tok = (c == std::string_view::npos) ? byday.substr(i) : byday.substr(i, c - i);
    for (size_t k = 0; k < kRRuleWeekdays.size(); ++k) {
      if (tok == kRRuleWeekdays[k]) {
        out.push_back(static_cast<int>(k + 1));
        break;
      }
    }
    if (c == std::string_view::npos) break;
    i = c + 1;
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return out;
}

// 解析单段 5 字段 Cron 值为有序升序集合（用于自然语言描述）
bool parseCronFieldValues(std::string_view expr, int lo, int hi, bool fold_sun, std::vector<int>& out, bool& starred) {
  out.clear();
  starred = expr.starts_with('*');
  size_t i = 0;
  while (i < expr.size()) {
    size_t comma = expr.find(',', i);
    std::string_view part = (comma == std::string_view::npos) ? expr.substr(i) : expr.substr(i, comma - i);
    int step = 1;
    if (auto sl = part.find('/'); sl != std::string_view::npos) {
      auto sv = part.substr(sl + 1);
      auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), step);
      if (ec != std::errc{} || p != sv.data() + sv.size() || step <= 0) return false;
      part = part.substr(0, sl);
    }
    int a = lo, b = hi;
    if (part == "*") {
      a = lo; b = hi;
    } else if (auto dash = part.find('-'); dash != std::string_view::npos) {
      auto s1 = part.substr(0, dash);
      auto s2 = part.substr(dash + 1);
      auto [p1, ec1] = std::from_chars(s1.data(), s1.data() + s1.size(), a);
      auto [p2, ec2] = std::from_chars(s2.data(), s2.data() + s2.size(), b);
      if (ec1 != std::errc{} || p1 != s1.data() + s1.size() ||
          ec2 != std::errc{} || p2 != s2.data() + s2.size()) return false;
    } else {
      auto [p1, ec1] = std::from_chars(part.data(), part.data() + part.size(), a);
      if (ec1 != std::errc{} || p1 != part.data() + part.size()) return false;
      b = a;
    }
    if (a < lo || b > hi || a > b) return false;
    for (int v = a; v <= b; v += step) {
      out.push_back((fold_sun && v == 7) ? 0 : v);
    }
    if (comma == std::string_view::npos) break;
    i = comma + 1;
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  return !out.empty();
}

int detectFullRangeStep(const std::vector<int>& vals, int min_v, int max_v) {
  if (vals.size() < 2 || vals.front() != min_v) return 0;
  const int step = vals[1] - vals[0];
  for (size_t i = 1; i < vals.size(); ++i) {
    if (vals[i] - vals[i - 1] != step) return 0;
  }
  return (vals.back() + step > max_v) ? step : 0;
}

// 精简版 Vixie 5 段 Cron 自然语言预览
std::optional<std::wstring> describeCronExpression(std::string_view expr, bool en) {
  std::istringstream iss{std::string(expr)};
  std::string f[5];
  if (!(iss >> f[0] >> f[1] >> f[2] >> f[3] >> f[4])) return std::nullopt;
  std::string extra;
  if (iss >> extra) return std::nullopt;

  std::vector<int> mins, hrs, doms, mons, dows;
  bool ms = false, hs = false, doms_s = false, mons_s = false, dows_s = false;
  if (!parseCronFieldValues(f[0], 0, 59, false, mins, ms) ||
      !parseCronFieldValues(f[1], 0, 23, false, hrs, hs) ||
      !parseCronFieldValues(f[2], 1, 31, false, doms, doms_s) ||
      !parseCronFieldValues(f[3], 1, 12, false, mons, mons_s) ||
      !parseCronFieldValues(f[4], 0, 7, true, dows, dows_s)) {
    return std::nullopt;
  }

  const bool min_unr = ms && mins.size() == 60;
  const bool hr_unr = hs && hrs.size() == 24;
  const bool dom_full = doms.size() == 31;
  const bool dow_full = dows.size() == 7;
  const bool mon_full = mons.size() == 12;

  std::wstring day_phrase;
  bool every_day = false;
  if (mon_full && ((doms_s || dows_s) ? (dom_full && dow_full) : (dom_full || dow_full))) {
    every_day = true;
    day_phrase = en ? L"Every day" : L"每天";
  } else if (mon_full && dom_full && !dow_full) {
    std::vector<int> iso_dows;
    for (int d : dows) iso_dows.push_back(d == 0 ? 7 : d);
    std::sort(iso_dows.begin(), iso_dows.end());
    day_phrase = joinWeekdaysW(iso_dows, en);
  } else if (mon_full && dow_full && !dom_full) {
    std::wstring dlist;
    for (size_t i = 0; i < doms.size(); ++i) {
      if (i > 0) dlist += en ? L", " : L"、";
      dlist += std::to_wstring(doms[i]);
    }
    day_phrase = en ? (L"Day " + dlist + L" of every month") : (L"每月 " + dlist + L" 日");
  } else {
    return std::nullopt;
  }

  const int min_step = min_unr ? 0 : detectFullRangeStep(mins, 0, 59);
  if (hr_unr) {
    if (min_unr) return every_day ? (en ? L"Every minute" : L"每分钟") : (day_phrase + (en ? L" every minute" : L" 每分钟"));
    if (min_step >= 2) {
      std::wstring t = en ? (L"Every " + std::to_wstring(min_step) + L" minutes")
                          : (L"每 " + std::to_wstring(min_step) + L" 分钟");
      return every_day ? t : (day_phrase + L" " + t);
    }
    if (mins.size() == 1 && mins[0] == 0) {
      return every_day ? (en ? L"Every hour" : L"每小时") : (day_phrase + (en ? L" every hour" : L" 每小时"));
    }
  }
  const int hr_step = detectFullRangeStep(hrs, 0, 23);
  if (mins.size() == 1 && mins[0] == 0 && hr_step >= 2) {
    std::wstring t = en ? (L"Every " + std::to_wstring(hr_step) + L" hours")
                        : (L"每 " + std::to_wstring(hr_step) + L" 小时");
    return every_day ? t : (day_phrase + L" " + t);
  }
  if (hrs.size() * mins.size() <= 6) {
    std::wstring times;
    bool first = true;
    for (int h : hrs) {
      for (int m : mins) {
        if (!first) times += L", ";
        first = false;
        times += twoDigitsW(h) + L":" + twoDigitsW(m);
      }
    }
    return day_phrase + (en ? L" at " : L" ") + times;
  }
  return std::nullopt;
}

std::wstring formatZoneSuffix(std::string_view tz,
                              std::string_view system_tz,
                              bool en,
                              bool omit_system_tz) {
  if (tz.empty() || (omit_system_tz && tz == system_tz)) return {};
  return L" (" + formatTimeZoneOptionLabel(tz, system_tz, nowEpochMs(), en, false) + L")";
}

}  // namespace

std::wstring formatScheduleTargetLabel(const std::shared_ptr<AppController>& ctrl,
                                       const ScheduledItemView& task) {
  if (!ctrl || task.target_kind == "session") return {};
  if (!task.target_workspace_id.empty()) {
    for (const auto& ws : ctrl->knownWorkspaces()) {
      if (ws.id != task.target_workspace_id) continue;
      if (!ws.title.empty()) return utf::utf8ToWide(ws.title);
      if (!ws.path.empty()) return ctrl->formatAbbreviatedPath(ws.path);
      return utf::utf8ToWide(ws.id);
    }
    return std::wstring(ctrl->tr(L"工作区已删除", L"Deleted workspace"));
  }
  if ((task.target_destination_kind == "directory" || task.target_destination_kind == "legacy") &&
      !task.target_cwd.empty()) {
    return ctrl->formatAbbreviatedPath(task.target_cwd);
  }
  return std::wstring(ctrl->tr(L"默认项目目录", L"Default project directory"));
}

bool scheduleTargetWorkspaceMissing(const std::shared_ptr<AppController>& ctrl,
                                    const ScheduledItemView& task) {
  if (!ctrl || task.target_kind == "session" || task.target_workspace_id.empty()) return false;
  for (const auto& ws : ctrl->knownWorkspaces()) {
    if (ws.id == task.target_workspace_id) return false;
  }
  return true;
}

int64_t taskEffectiveNextRunMs(const ScheduledItemView& task) noexcept {
  if (task.delivery_floor_ends_at_ms > task.next_run_ms) {
    return task.delivery_floor_ends_at_ms;
  }
  return task.next_run_ms;
}

std::string taskLinkedSessionId(const ScheduledItemView& task) {
  if (task.target_kind == "new") {
    return task.delivery_history.empty() ? std::string{} : task.delivery_history.back().target_session_id;
  }
  return task.session_id;
}

std::string recordRuleTimeZone(const ScheduledItemView& task) {
  if (task.rule_kind == "after" || task.rule_kind == "at" || task.rule_kind == "every") {
    return {};
  }
  if (task.rule_kind == "rrule") {
    std::string tz, d, t;
    if (parseDtStartLine(task.rrule_text, tz, d, t)) return tz;
  }
  return utf::wideToUtf8(task.time_zone);
}

std::wstring formatScheduleFrequency(const ScheduledItemView& task,
                                     bool en,
                                     std::string_view system_tz,
                                     bool omit_system_tz) {
  const std::string tz = recordRuleTimeZone(task);
  if (task.rule_kind == "after" || task.rule_kind == "at") {
    return en ? L"Once" : L"仅一次";
  }
  if (task.rule_kind == "every") {
    const int64_t sec = std::max<int64_t>(1, task.every_seconds > 0 ? task.every_seconds : task.interval_sec);
    if (sec % 86400 == 0) {
      const int64_t v = sec / 86400;
      return en ? (L"Every " + std::to_wstring(v) + (v == 1 ? L" day" : L" days"))
                : (L"每 " + std::to_wstring(v) + L" 天");
    }
    if (sec % 3600 == 0) {
      const int64_t v = sec / 3600;
      return en ? (L"Every " + std::to_wstring(v) + (v == 1 ? L" hour" : L" hours"))
                : (L"每 " + std::to_wstring(v) + L" 小时");
    }
    if (sec % 60 == 0) {
      const int64_t v = sec / 60;
      return en ? (L"Every " + std::to_wstring(v) + (v == 1 ? L" minute" : L" minutes"))
                : (L"每 " + std::to_wstring(v) + L" 分钟");
    }
    return en ? (L"Every " + std::to_wstring(sec) + (sec == 1 ? L" second" : L" seconds"))
              : (L"每 " + std::to_wstring(sec) + L" 秒");
  }
  if (task.rule_kind == "daily") {
    const std::wstring clock = trimClockZeroSeconds(task.local_time);
    return (en ? (L"Every day at " + clock) : (L"每天 " + clock)) +
           formatZoneSuffix(tz, system_tz, en, omit_system_tz);
  }
  if (task.rule_kind == "weekly") {
    const std::wstring clock = trimClockZeroSeconds(task.local_time);
    const std::wstring wds = joinWeekdaysW(task.weekdays, en);
    return (en ? (wds + L" at " + clock) : (L"每" + wds + L" " + clock)) +
           formatZoneSuffix(tz, system_tz, en, omit_system_tz);
  }
  if (task.rule_kind == "cron") {
    auto desc = describeCronExpression(task.cron_expression, en);
    std::wstring base = desc.value_or(en ? L"Custom" : L"自定义");
    return base + formatZoneSuffix(tz, system_tz, en, omit_system_tz);
  }
  if (task.rule_kind == "rrule") {
    const auto preset = detectRRulePreset(task.rrule_text);
    if (preset == ScheduleFrequencyPreset::Advanced) {
      return en ? L"Custom" : L"自定义";
    }
    if (preset == ScheduleFrequencyPreset::Once) {
      return en ? L"Once" : L"仅一次";
    }
    std::string dt_tz, dt_date, dt_time;
    parseDtStartLine(task.rrule_text, dt_tz, dt_date, dt_time);
    auto fields = parseRRuleLineFields(task.rrule_text);
    int interval = 1;
    if (auto it = fields.find("INTERVAL"); it != fields.end()) {
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), interval);
      interval = std::max(1, interval);
    }
    if (preset == ScheduleFrequencyPreset::Minutely) {
      return en ? (L"Every " + std::to_wstring(interval) + (interval == 1 ? L" minute" : L" minutes"))
                : (L"每 " + std::to_wstring(interval) + L" 分钟");
    }
    if (preset == ScheduleFrequencyPreset::Hourly) {
      return en ? (L"Every " + std::to_wstring(interval) + (interval == 1 ? L" hour" : L" hours"))
                : (L"每 " + std::to_wstring(interval) + L" 小时");
    }
    std::string hh = dt_time.substr(0, 2);
    std::string mm = dt_time.substr(3, 2);
    if (auto it = fields.find("BYHOUR"); it != fields.end()) {
      int h = 0;
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), h);
      hh = twoDigitsA(h);
    }
    if (auto it = fields.find("BYMINUTE"); it != fields.end()) {
      int m = 0;
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), m);
      mm = twoDigitsA(m);
    }
    const std::wstring clock = trimClockZeroSeconds(hh + ":" + mm + ":" + dt_time.substr(6, 2));
    const std::wstring z_suf = formatZoneSuffix(dt_tz, system_tz, en, omit_system_tz);
    if (preset == ScheduleFrequencyPreset::Daily) {
      if (interval == 1) return (en ? (L"Every day at " + clock) : (L"每天 " + clock)) + z_suf;
      return (en ? (L"Every " + std::to_wstring(interval) + L" days at " + clock)
                 : (L"每 " + std::to_wstring(interval) + L" 天 " + clock)) + z_suf;
    }
    if (preset == ScheduleFrequencyPreset::Weekly) {
      const auto wds = parseByDayWeekdays(fields["BYDAY"]);
      const std::wstring wds_w = joinWeekdaysW(wds, en);
      if (interval == 1) {
        return (en ? (wds_w + L" at " + clock) : (wds_w + L" " + clock)) + z_suf;
      }
      return (en ? (L"Every " + std::to_wstring(interval) + L" weeks on " + wds_w + L" at " + clock)
                 : (L"每 " + std::to_wstring(interval) + L" 周 " + wds_w + L" " + clock)) + z_suf;
    }
    if (preset == ScheduleFrequencyPreset::Monthly) {
      int md = 1;
      const auto& md_s = fields["BYMONTHDAY"];
      std::from_chars(md_s.data(), md_s.data() + md_s.size(), md);
      if (interval == 1) {
        return (en ? (L"Monthly on day " + std::to_wstring(md) + L" at " + clock)
                   : (L"每月 " + std::to_wstring(md) + L" 日 " + clock)) + z_suf;
      }
      return (en ? (L"Every " + std::to_wstring(interval) + L" months on day " + std::to_wstring(md) + L" at " + clock)
                 : (L"每 " + std::to_wstring(interval) + L" 个月 " + std::to_wstring(md) + L" 日 " + clock)) + z_suf;
    }
  }
  return en ? L"Custom" : L"自定义";
}

std::wstring formatScheduleFrequencyFromJson(const nlohmann::json& j,
                                             bool en,
                                             std::string_view system_tz) {
  if (!j.is_object()) return en ? L"Scheduled task" : L"定时任务";
  ScheduledItemView tmp;
  tmp.rule_kind = j.value("kind", std::string{});
  if (tmp.rule_kind.empty() && j.contains("rrule") && j["rrule"].is_string()) {
    tmp.rule_kind = "rrule";
  }
  tmp.rrule_text = j.value("rrule", std::string{});
  tmp.cron_expression = j.value("expression", std::string{});
  tmp.local_time = j.value("time", std::string{});
  tmp.time_zone = utf::utf8ToWide(j.value("timeZone", std::string{}));
  tmp.every_seconds = j.value("everySeconds", int64_t{0});
  tmp.after_seconds = j.value("afterSeconds", int64_t{0});
  if (j.contains("weekdays") && j["weekdays"].is_array()) {
    for (const auto& w : j["weekdays"]) {
      if (w.is_number_integer()) tmp.weekdays.push_back(w.get<int>());
    }
  }
  if (tmp.rule_kind.empty()) return en ? L"Scheduled task" : L"定时任务";
  return formatScheduleFrequency(tmp, en, system_tz, true);
}

NextRunDisplay formatNextRunParts(int64_t target_ms, int64_t now_ms, bool en) {
  NextRunDisplay out;
  if (target_ms <= 0) return out;
  const std::string sys_tz = agent::detectSystemIanaTimeZone();
  auto loc = agent::utcMsToZonedLocal(target_ms, sys_tz);
  if (loc) {
    const auto& c = *loc;
    if (en) {
      out.absolute = std::wstring(kEnMonthsShort[static_cast<size_t>(std::clamp(c.month - 1, 0, 11))]) +
                     L" " + std::to_wstring(c.day) + L", " + std::to_wstring(c.year) + L", " +
                     twoDigitsW(c.hour) + L":" + twoDigitsW(c.minute);
    } else {
      out.absolute = std::to_wstring(c.month) + L"月" + std::to_wstring(c.day) + L"日 " +
                     twoDigitsW(c.hour) + L":" + twoDigitsW(c.minute);
    }
  }

  const int64_t diff = target_ms - now_ms;
  if (diff == 0) {
    out.relative = en ? L"(now)" : L"(现在)";
    return out;
  }
  const double abs_sec = static_cast<double>(std::llabs(diff)) / 1000.0;
  struct UnitDef { int64_t secs; const wchar_t* zh; const wchar_t* en_one; const wchar_t* en_many; };
  static constexpr UnitDef kUnits[] = {
      {86400, L"天", L"day", L"days"},
      {3600, L"小时", L"hour", L"hours"},
      {60, L"分钟", L"minute", L"minutes"},
      {1, L"秒", L"second", L"seconds"},
  };
  const UnitDef* u = &kUnits[3];
  for (const auto& cand : kUnits) {
    if (abs_sec >= static_cast<double>(cand.secs)) {
      u = &cand;
      break;
    }
  }
  const int64_t val = std::max<int64_t>(
      1, diff > 0 ? static_cast<int64_t>(std::ceil(abs_sec / static_cast<double>(u->secs)))
                  : static_cast<int64_t>(std::floor(abs_sec / static_cast<double>(u->secs))));
  if (en) {
    const std::wstring uw = (val == 1) ? u->en_one : u->en_many;
    out.relative = diff > 0 ? (L"(in " + std::to_wstring(val) + L" " + uw + L")")
                            : (L"(" + std::to_wstring(val) + L" " + uw + L" overdue)");
  } else {
    out.relative = diff > 0 ? (L"(" + std::to_wstring(val) + L" " + u->zh + L"后)")
                            : (L"(已逾期 " + std::to_wstring(val) + L" " + u->zh + L")");
  }
  return out;
}

std::wstring formatDeliveryTimestamp(std::string_view utc_iso,
                                     std::string_view rule_tz,
                                     bool en) {
  auto ms = agent::parseStrictOffsetInstantMs(utc_iso);
  if (!ms) return utf::utf8ToWide(utc_iso);
  const std::string tz = rule_tz.empty() ? agent::detectSystemIanaTimeZone() : std::string(rule_tz);
  auto loc = agent::utcMsToZonedLocal(*ms, tz);
  auto now_loc = agent::utcMsToZonedLocal(nowEpochMs(), tz);
  if (!loc) return utf::utf8ToWide(utc_iso);
  const bool same_year = (now_loc && now_loc->year == loc->year);
  if (en) {
    std::wstring s = std::wstring(kEnMonthsShort[static_cast<size_t>(std::clamp(loc->month - 1, 0, 11))]) +
                     L" " + std::to_wstring(loc->day);
    if (!same_year) s += L", " + std::to_wstring(loc->year);
    s += L", " + twoDigitsW(loc->hour) + L":" + twoDigitsW(loc->minute);
    return s;
  }
  std::wstring s;
  if (!same_year) s += std::to_wstring(loc->year) + L"年";
  s += std::to_wstring(loc->month) + L"月" + std::to_wstring(loc->day) + L"日 " +
       twoDigitsW(loc->hour) + L":" + twoDigitsW(loc->minute);
  return s;
}

std::wstring formatAvailableAtTime(int64_t target_ms, int64_t now_ms, bool en) {
  const std::string sys_tz = agent::detectSystemIanaTimeZone();
  auto loc = agent::utcMsToZonedLocal(target_ms, sys_tz);
  auto now_loc = agent::utcMsToZonedLocal(now_ms, sys_tz);
  if (!loc) return {};
  const bool today = (now_loc && now_loc->year == loc->year &&
                      now_loc->month == loc->month && now_loc->day == loc->day);
  const std::wstring hms = twoDigitsW(loc->hour) + L":" + twoDigitsW(loc->minute) + L":" + twoDigitsW(loc->second);
  if (today) return hms;
  if (en) {
    return std::wstring(kEnMonthsShort[static_cast<size_t>(std::clamp(loc->month - 1, 0, 11))]) +
           L" " + std::to_wstring(loc->day) + L", " + hms;
  }
  return std::to_wstring(loc->month) + L"月" + std::to_wstring(loc->day) + L"日 " + hms;
}

std::wstring formatTimeZoneOptionLabel(std::string_view tz_name,
                                       std::string_view system_tz,
                                       int64_t at_ms,
                                       bool en,
                                       bool mark_system) {
  std::wstring label;
  if (auto off = agent::timeZoneOffsetSecondsAt(tz_name, at_ms)) {
    label = utf::utf8ToWide(agent::formatUtcOffsetLabel(*off)) + L" · " + utf::utf8ToWide(tz_name);
  } else {
    label = utf::utf8ToWide(tz_name);
  }
  if (mark_system && !system_tz.empty() && tz_name == system_tz) {
    label += en ? L" (system)" : L"（系统）";
  }
  return label;
}

void splitInstantInZone(int64_t utc_ms,
                        std::string_view tz_name,
                        std::string& out_date,
                        std::string& out_time) {
  const std::string tz = tz_name.empty() ? agent::detectSystemIanaTimeZone() : std::string(tz_name);
  auto loc = agent::utcMsToZonedLocal(utc_ms, tz);
  if (!loc) {
    out_date = "2026-01-01";
    out_time = "09:00:00";
    return;
  }
  char dbuf[16]{};
  char tbuf[16]{};
  std::snprintf(dbuf, sizeof(dbuf), "%04d-%02d-%02d", loc->year, loc->month, loc->day);
  std::snprintf(tbuf, sizeof(tbuf), "%02d:%02d:%02d", loc->hour, loc->minute, loc->second);
  out_date = dbuf;
  out_time = tbuf;
}

ScheduleEditorDraft makeNewScheduleDraft(std::string_view default_workspace_id) {
  ScheduleEditorDraft d;
  d.target_kind = "new_once";
  d.workspace_id = std::string(default_workspace_id);
  d.time_zone = agent::detectSystemIanaTimeZone();
  const int64_t plus_hour = nowEpochMs() + 3600'000LL;
  splitInstantInZone(plus_hour, d.time_zone, d.start_date, d.start_time);
  d.start_time[6] = '0';
  d.start_time[7] = '0';
  d.daily_time = d.start_time.substr(0, 5);
  auto loc = agent::utcMsToZonedLocal(plus_hour, d.time_zone);
  if (loc) {
    d.weekdays = {loc->iso_weekday};
    d.month_day = loc->day;
  } else {
    d.weekdays = {1};
    d.month_day = 1;
  }
  d.frequency = ScheduleFrequencyPreset::Once;
  d.interval = 1;
  return d;
}

ScheduleEditorDraft makeDraftFromTask(const ScheduledItemView& task) {
  ScheduleEditorDraft d = makeNewScheduleDraft({});
  d.title = task.title;
  d.prompt = task.prompt;
  d.target_kind = task.target_kind.empty() ? "new_once" : task.target_kind;
  d.session_id = (d.target_kind == "session") ? task.session_id : std::string{};
  if (d.target_kind != "session") {
    d.workspace_id = task.target_workspace_id;
    if (task.target_destination_kind == "directory" || task.target_destination_kind == "legacy") {
      d.cwd = task.target_cwd;
    }
  }

  if (task.rule_kind == "cron") {
    d.frequency = ScheduleFrequencyPreset::Advanced;
    d.custom_rule = task.cron_expression;
    d.time_zone = utf::wideToUtf8(task.time_zone);
    if (d.time_zone.empty()) d.time_zone = agent::detectSystemIanaTimeZone();
    return d;
  }
  if (task.rule_kind == "rrule") {
    d.custom_rule = task.rrule_text;
    d.frequency = detectRRulePreset(task.rrule_text);
    std::string dt_tz, dt_date, dt_time;
    if (parseDtStartLine(task.rrule_text, dt_tz, dt_date, dt_time)) {
      d.time_zone = dt_tz;
      d.start_date = dt_date;
      d.start_time = dt_time;
    }
    auto fields = parseRRuleLineFields(task.rrule_text);
    if (auto it = fields.find("INTERVAL"); it != fields.end()) {
      int iv = 1;
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), iv);
      d.interval = std::max(1, iv);
    }
    if (auto it = fields.find("BYDAY"); it != fields.end()) {
      auto wds = parseByDayWeekdays(it->second);
      if (!wds.empty()) d.weekdays = std::move(wds);
    }
    if (auto it = fields.find("BYMONTHDAY"); it != fields.end()) {
      int md = 1;
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), md);
      d.month_day = std::clamp(md, 1, 31);
    }
    std::string hh = d.start_time.substr(0, 2);
    std::string mm = d.start_time.substr(3, 2);
    if (auto it = fields.find("BYHOUR"); it != fields.end()) {
      int h = 0;
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), h);
      hh = twoDigitsA(h);
    }
    if (auto it = fields.find("BYMINUTE"); it != fields.end()) {
      int m = 0;
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), m);
      mm = twoDigitsA(m);
    }
    d.daily_time = hh + ":" + mm;
    return d;
  }

  // after / at / every / daily / weekly 映射回引导表单并保留原 timing
  const std::string tz = recordRuleTimeZone(task);
  d.time_zone = tz.empty() ? (task.rule_kind == "every" ? "UTC" : agent::detectSystemIanaTimeZone()) : tz;
  if (task.next_run_ms > 0) {
    splitInstantInZone(task.next_run_ms, d.time_zone, d.start_date, d.start_time);
    d.daily_time = d.start_time.substr(0, 5);
    if (auto loc = agent::utcMsToZonedLocal(task.next_run_ms, d.time_zone)) {
      d.month_day = loc->day;
      d.weekdays = {loc->iso_weekday};
    }
  }
  if (task.rule_kind == "after" || task.rule_kind == "at") {
    d.frequency = ScheduleFrequencyPreset::Once;
    d.retained_timing = nlohmann::json{{"kind", "at"}, {"at", agent::formatCanonicalUtcIsoMs(task.next_run_ms)}};
  } else if (task.rule_kind == "every") {
    const int64_t sec = std::max<int64_t>(60, task.every_seconds > 0 ? task.every_seconds : task.interval_sec);
    d.retained_timing = nlohmann::json{{"kind", "every"}, {"every_seconds", sec}};
    if (sec % 3600 == 0) {
      d.frequency = ScheduleFrequencyPreset::Hourly;
      d.interval = static_cast<int>(sec / 3600);
    } else if (sec % 60 == 0) {
      d.frequency = ScheduleFrequencyPreset::Minutely;
      d.interval = static_cast<int>(sec / 60);
    } else {
      d.frequency = ScheduleFrequencyPreset::Advanced;
      d.custom_rule.clear();
    }
  } else if (task.rule_kind == "daily") {
    d.frequency = ScheduleFrequencyPreset::Daily;
    d.daily_time = task.local_time.size() >= 5 ? task.local_time.substr(0, 5) : "09:00";
    d.retained_timing = nlohmann::json{
        {"kind", "daily"}, {"daily", {{"time", task.local_time}, {"time_zone", d.time_zone}}}};
  } else if (task.rule_kind == "weekly") {
    d.frequency = ScheduleFrequencyPreset::Weekly;
    if (task.local_time.size() >= 8) d.start_time = task.local_time.substr(0, 8);
    if (!task.weekdays.empty()) d.weekdays = task.weekdays;
    d.retained_timing = nlohmann::json{
        {"kind", "weekly"},
        {"weekly", {{"time", task.local_time}, {"time_zone", d.time_zone}, {"weekdays", task.weekdays}}}};
  }
  return d;
}

std::string buildRRuleFromDraft(const ScheduleEditorDraft& draft, bool interval_from_now) {
  if (draft.frequency == ScheduleFrequencyPreset::Advanced) {
    return draft.custom_rule;
  }
  const std::string tz = draft.time_zone.empty() ? agent::detectSystemIanaTimeZone() : draft.time_zone;
  std::string anchor_date = draft.start_date;
  std::string anchor_time = draft.start_time;
  if (interval_from_now &&
      (draft.frequency == ScheduleFrequencyPreset::Minutely ||
       draft.frequency == ScheduleFrequencyPreset::Hourly)) {
    const int64_t floored_ms = (nowEpochMs() / 60'000LL) * 60'000LL;
    splitInstantInZone(floored_ms, tz, anchor_date, anchor_time);
  }
  const std::string eff_time =
      (draft.frequency == ScheduleFrequencyPreset::Daily) ? (draft.daily_time + ":00") : anchor_time;

  auto compactStamp = [](std::string_view d, std::string_view t) {
    std::string out;
    out.reserve(15);
    for (char c : d) if (c != '-') out.push_back(c);
    out.push_back('T');
    for (char c : t) if (c != ':') out.push_back(c);
    return out;
  };
  std::string start = compactStamp(anchor_date, eff_time);
  std::string rule;
  const int iv = std::max(1, draft.interval);
  switch (draft.frequency) {
    case ScheduleFrequencyPreset::Once:
      rule = "FREQ=DAILY;COUNT=1";
      break;
    case ScheduleFrequencyPreset::Minutely:
      rule = "FREQ=MINUTELY;INTERVAL=" + std::to_string(iv);
      break;
    case ScheduleFrequencyPreset::Hourly:
      rule = "FREQ=HOURLY;INTERVAL=" + std::to_string(iv);
      break;
    case ScheduleFrequencyPreset::Daily: {
      int h = 9, m = 0;
      if (draft.daily_time.size() >= 5) {
        std::from_chars(draft.daily_time.data(), draft.daily_time.data() + 2, h);
        std::from_chars(draft.daily_time.data() + 3, draft.daily_time.data() + 5, m);
      }
      rule = "FREQ=DAILY;INTERVAL=" + std::to_string(iv) + ";BYHOUR=" + std::to_string(h) +
             ";BYMINUTE=" + std::to_string(m);
      break;
    }
    case ScheduleFrequencyPreset::Weekly: {
      std::string byday;
      for (size_t i = 0; i < draft.weekdays.size(); ++i) {
        const int wd = std::clamp(draft.weekdays[i], 1, 7);
        if (i > 0) byday += ",";
        byday += kRRuleWeekdays[static_cast<size_t>(wd - 1)];
      }
      if (byday.empty()) byday = "MO";
      rule = "FREQ=WEEKLY;INTERVAL=" + std::to_string(iv) + ";BYDAY=" + byday;
      break;
    }
    case ScheduleFrequencyPreset::Monthly:
      rule = "FREQ=MONTHLY;INTERVAL=" + std::to_string(iv) + ";BYMONTHDAY=" +
             std::to_string(std::clamp(draft.month_day, 1, 31)) + ",-1;BYSETPOS=1";
      break;
    case ScheduleFrequencyPreset::Advanced:
      break;
  }
  return "DTSTART;TZID=" + tz + ":" + start + "\nRRULE:" + rule;
}

nlohmann::json buildTimingSpecFromDraft(const ScheduleEditorDraft& draft, bool interval_from_now) {
  // 对 every / daily / weekly 原生规则在参数未变时保留原 timing，避免后台推进 next_run_ms 造成误判脏状态或改写规则类型
  if (!interval_from_now && draft.retained_timing.has_value() && draft.retained_timing->is_object()) {
    const auto& rt = *draft.retained_timing;
    const std::string rkind = rt.value("kind", std::string{});
    if (rkind == "every") {
      const int64_t sec = rt.value("every_seconds", int64_t{0});
      if ((draft.frequency == ScheduleFrequencyPreset::Minutely &&
           static_cast<int64_t>(draft.interval) * 60 == sec) ||
          (draft.frequency == ScheduleFrequencyPreset::Hourly &&
           static_cast<int64_t>(draft.interval) * 3600 == sec)) {
        return rt;
      }
    } else if (rkind == "daily" && draft.frequency == ScheduleFrequencyPreset::Daily &&
               draft.interval == 1 && rt.contains("daily") && rt["daily"].is_object()) {
      const std::string rtime = rt["daily"].value("time", std::string{});
      const std::string rtz = rt["daily"].value("time_zone", std::string{});
      if (rtime.substr(0, 5) == draft.daily_time && rtz == draft.time_zone) {
        return rt;
      }
    } else if (rkind == "weekly" && draft.frequency == ScheduleFrequencyPreset::Weekly &&
               draft.interval == 1 && rt.contains("weekly") && rt["weekly"].is_object()) {
      const std::string rtime = rt["weekly"].value("time", std::string{});
      const std::string rtz = rt["weekly"].value("time_zone", std::string{});
      std::vector<int> rwd = rt["weekly"].value("weekdays", std::vector<int>{});
      std::sort(rwd.begin(), rwd.end());
      std::vector<int> dwd = draft.weekdays;
      std::sort(dwd.begin(), dwd.end());
      if (rtime.substr(0, 8) == draft.start_time.substr(0, 8) && rtz == draft.time_zone && rwd == dwd) {
        return rt;
      }
    }
  }
  if (draft.frequency == ScheduleFrequencyPreset::Advanced) {
    const std::string trimmed = trimAscii(draft.custom_rule);
    if (trimmed.empty() && draft.retained_timing.has_value()) {
      return *draft.retained_timing;
    }
    if (!trimmed.starts_with("DTSTART")) {
      const std::string tz = draft.time_zone.empty() ? agent::detectSystemIanaTimeZone() : draft.time_zone;
      return {{"kind", "cron"}, {"cron", {{"expression", trimmed}, {"time_zone", tz}}}};
    }
  }
  return {{"kind", "rrule"}, {"rrule", buildRRuleFromDraft(draft, interval_from_now)}};
}

bool isDraftDirtyVsNew(const ScheduleEditorDraft& draft, const ScheduleEditorDraft& initial) {
  return draft.title != initial.title || draft.prompt != initial.prompt ||
         draft.target_kind != initial.target_kind || draft.cwd != initial.cwd ||
         draft.workspace_id != initial.workspace_id ||
         draft.frequency != initial.frequency || draft.interval != initial.interval ||
         draft.start_date != initial.start_date || draft.start_time != initial.start_time ||
         draft.daily_time != initial.daily_time || draft.time_zone != initial.time_zone ||
         draft.weekdays != initial.weekdays || draft.month_day != initial.month_day ||
         draft.custom_rule != initial.custom_rule;
}

bool isDraftDirtyVsBase(const ScheduleEditorDraft& draft, const ScheduleEditorDraft& base) {
  if (trimWide(draft.title) != trimWide(base.title) ||
      trimWide(draft.prompt) != trimWide(base.prompt) ||
      draft.target_kind != base.target_kind || draft.session_id != base.session_id ||
      draft.cwd != base.cwd || draft.workspace_id != base.workspace_id) {
    return true;
  }
  return buildTimingSpecFromDraft(draft, false) != buildTimingSpecFromDraft(base, false);
}

agent::ScheduleTargetSpec scheduleTargetFromDraft(const ScheduleEditorDraft& draft,
                                                  const ScheduledItemView* original) {
  agent::ScheduleTargetSpec tgt;
  tgt.kind = draft.target_kind;
  if (tgt.kind == "session") {
    tgt.session_id = draft.session_id;
    return tgt;
  }
  if (!draft.workspace_id.empty()) {
    tgt.workspace_id = draft.workspace_id;
  } else if (original && original->target_kind != "session" &&
             (original->target_destination_kind == "directory" ||
              original->target_destination_kind == "legacy") &&
             !original->target_cwd.empty()) {
    // 编辑既有目录目标时保留原目录；未归属且无原目录则落到默认项目目录
    tgt.create_cwd = original->target_cwd;
  }
  if (original && original->target_kind != "session" &&
      original->target_workspace_id == draft.workspace_id &&
      !original->target_preset.empty()) {
    tgt.create_preset = original->target_preset;
  }
  return tgt;
}

agent::ScheduleService::EditPatch buildEditPatchFromDraft(const ScheduleEditorDraft& draft,
                                                          const ScheduledItemView& original,
                                                          bool interval_from_now) {
  const ScheduleEditorDraft seeded = makeDraftFromTask(original);
  agent::ScheduleService::EditPatch patch;
  if (trimWide(draft.title) != trimWide(seeded.title)) {
    patch.title = utf::wideToUtf8(trimWide(draft.title));
  }
  if (trimWide(draft.prompt) != trimWide(seeded.prompt)) {
    patch.prompt = utf::wideToUtf8(trimWide(draft.prompt));
  }
  const nlohmann::json cur_t = buildTimingSpecFromDraft(draft, false);
  const nlohmann::json orig_t = buildTimingSpecFromDraft(seeded, false);
  if (cur_t != orig_t) {
    patch.timing_spec = buildTimingSpecFromDraft(draft, interval_from_now);
  }
  if (draft.target_kind != seeded.target_kind || draft.session_id != seeded.session_id ||
      draft.workspace_id != seeded.workspace_id || draft.cwd != seeded.cwd) {
    patch.target = scheduleTargetFromDraft(draft, &original);
  }
  return patch;
}

bool isDraftDirtyVsTask(const ScheduleEditorDraft& draft, const ScheduledItemView& task) {
  const auto patch = buildEditPatchFromDraft(draft, task, false);
  return patch.title.has_value() || patch.prompt.has_value() ||
         patch.timing_spec.has_value() || patch.target.has_value();
}

std::wstring validateScheduleDraft(const ScheduleEditorDraft& draft,
                                   bool validate_timing,
                                   bool en) {
  const std::wstring title = trimWide(draft.title);
  const std::wstring prompt = trimWide(draft.prompt);
  if (title.empty() || prompt.empty() ||
      (draft.target_kind == "session" && draft.session_id.empty())) {
    return L"incomplete";
  }
  if (title.size() > 120) {
    return en ? L"Use a task name of 1–120 characters." : L"请输入 1 至 120 个字符的任务名称";
  }
  if (draft.frequency != ScheduleFrequencyPreset::Once &&
      draft.frequency != ScheduleFrequencyPreset::Advanced && draft.interval < 1) {
    return en ? L"Enter a whole number of at least 1 for the interval." : L"重复间隔需为不小于 1 的整数";
  }
  if (draft.frequency == ScheduleFrequencyPreset::Weekly && draft.weekdays.empty()) {
    return en ? L"Select at least one weekday." : L"请至少选择一天";
  }
  if (draft.frequency == ScheduleFrequencyPreset::Monthly &&
      (draft.month_day < 1 || draft.month_day > 31)) {
    return en ? L"Enter a day of the month from 1 to 31." : L"每月日期需为 1 至 31 之间的整数";
  }
  if (!validate_timing) return {};

  const nlohmann::json spec = buildTimingSpecFromDraft(draft, true);
  auto check = agent::buildScheduleTimingRecord(
      "validate", utf::wideToUtf8(title), utf::wideToUtf8(prompt), spec, nowEpochMs());
  if (!check) {
    const std::string& code = check.error().code;
    if (code == "invalid_time_zone") {
      return en ? L"Choose a valid time zone." : L"请选择有效的时区";
    }
    if (code == "not_future") {
      return en ? L"Choose a future schedule; edit the task timing before saving."
                : L"请选择未来的运行时间";
    }
    if (code == "frequency_too_high") {
      return en ? L"This rule is too frequent or complex. Choose another repeat option."
                : L"此规则的运行频率过高或过于复杂，请选择其他重复方式";
    }
    if (draft.frequency == ScheduleFrequencyPreset::Advanced) {
      return en ? L"Edit the custom rule, choose another repeat option, or ask the agent to correct it."
                : L"请修改自定义规则、选择其他重复方式，或让智能体协助修改";
    }
    return en ? L"Choose a valid date and time in the selected time zone."
              : L"请在所选时区内选择有效的日期和时间";
  }
  return {};
}

ScheduleEditorDraft reapplyScheduleDraftOnConflict(const ScheduleEditorDraft& draft,
                                                   const ScheduledItemView& latest,
                                                   const agent::ScheduleService::EditPatch& local_changes) {
  ScheduleEditorDraft merged = makeDraftFromTask(latest);
  if (local_changes.title.has_value()) merged.title = draft.title;
  if (local_changes.prompt.has_value()) merged.prompt = draft.prompt;
  if (local_changes.target.has_value()) {
    merged.target_kind = draft.target_kind;
    merged.session_id = draft.session_id;
    merged.cwd = draft.cwd;
    merged.workspace_id = draft.workspace_id;
  }
  if (local_changes.timing_spec.has_value()) {
    merged.frequency = draft.frequency;
    merged.interval = draft.interval;
    merged.start_date = draft.start_date;
    merged.start_time = draft.start_time;
    merged.daily_time = draft.daily_time;
    merged.time_zone = draft.time_zone;
    merged.weekdays = draft.weekdays;
    merged.month_day = draft.month_day;
    merged.custom_rule = draft.custom_rule;
    merged.retained_timing = draft.retained_timing;
  }
  return merged;
}

}  // namespace dsh::ui
