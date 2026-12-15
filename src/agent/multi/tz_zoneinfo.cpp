#include "agent/multi/tz_zoneinfo.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace dsh::agent {

namespace {

constexpr int64_t kMinFourDigitYearMs = -62135596800000LL;   // 0001-01-01T00:00:00.000Z
constexpr int64_t kMaxFourDigitYearMs = 253402300799999LL;   // 9999-12-31T23:59:59.999Z

bool isSafeTzChar(char c) noexcept {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
         c == '/' || c == '_' || c == '-' || c == '+';
}

// 解析 Etc/GMT[+-]N 固定偏移秒数（IANA 规范符号反转：Etc/GMT-8 表示 UTC+8 = +28800s）
std::optional<int> tryParseFixedZoneOffsetSec(std::string_view tz) noexcept {
  if (tz == "UTC" || tz == "Etc/UTC" || tz == "GMT" || tz == "Etc/GMT" || tz == "Etc/GMT+0" || tz == "Etc/GMT-0") {
    return 0;
  }
  if (tz.starts_with("Etc/GMT+") || tz.starts_with("Etc/GMT-")) {
    const char sign = tz[7];
    const std::string_view digits = tz.substr(8);
    if (digits.empty() || digits.size() > 2) return std::nullopt;
    int hours = -1;
    auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), hours);
    if (ec != std::errc{} || ptr != digits.data() + digits.size()) return std::nullopt;
    if (sign == '+' && hours >= 0 && hours <= 12) return -hours * 3600;
    if (sign == '-' && hours >= 0 && hours <= 14) return +hours * 3600;
  }
  return std::nullopt;
}

int64_t civilToEpochDays(int y, int m, int d) noexcept {
  const auto ymd = std::chrono::year{y} / std::chrono::month{static_cast<unsigned>(m)} /
                   std::chrono::day{static_cast<unsigned>(d)};
  return std::chrono::sys_days{ymd}.time_since_epoch().count();
}

void epochDaysToCivil(int64_t days, int& y, int& m, int& d) noexcept {
  const std::chrono::year_month_day ymd{std::chrono::sys_days{std::chrono::days{days}}};
  y = static_cast<int>(ymd.year());
  m = static_cast<unsigned>(ymd.month());
  d = static_cast<unsigned>(ymd.day());
}

CivilLocalTime decomposeLocalEpochMs(int64_t local_ms, int utc_offset_sec) noexcept {
  int64_t sec_total = local_ms / 1000;
  int ms = static_cast<int>(local_ms % 1000);
  if (ms < 0) {
    ms += 1000;
    --sec_total;
  }
  int64_t days = sec_total / 86400;
  int rem_sec = static_cast<int>(sec_total % 86400);
  if (rem_sec < 0) {
    rem_sec += 86400;
    --days;
  }
  CivilLocalTime out;
  epochDaysToCivil(days, out.year, out.month, out.day);
  out.hour = rem_sec / 3600;
  out.minute = (rem_sec % 3600) / 60;
  out.second = rem_sec % 60;
  out.millisecond = ms;
  out.iso_weekday = isoWeekdayOfDate(out.year, out.month, out.day);
  out.utc_offset_sec = utc_offset_sec;
  return out;
}

#if !defined(_WIN32)

// RFC 8536 §3.3 POSIX TZ 尾部规则（支持 slim 格式 zoneinfo 未来夏令时计算）
struct PosixTzRule {
  struct TransitionSpec {
    enum class Kind : uint8_t { MonthWeekDay, JulianNoLeap, ZeroBasedDay };
    Kind kind = Kind::MonthWeekDay;
    int month = 1;
    int week = 1;
    int weekday = 0;  // 0 = Sunday .. 6 = Saturday
    int day_of_year = 0;
    int time_sec = 7200;
  };

  int32_t std_utoff = 0;
  bool has_dst = false;
  int32_t dst_utoff = 0;
  TransitionSpec dst_start{};
  TransitionSpec dst_end{};

  static int64_t evalRuleDayEpoch(const TransitionSpec& sp, int year) noexcept {
    if (sp.kind == TransitionSpec::Kind::ZeroBasedDay) {
      return civilToEpochDays(year, 1, 1) + sp.day_of_year;
    }
    if (sp.kind == TransitionSpec::Kind::JulianNoLeap) {
      const bool leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
      int offset = sp.day_of_year - 1;
      if (leap && sp.day_of_year >= 60) ++offset;
      return civilToEpochDays(year, 1, 1) + offset;
    }
    const int dim = daysInMonth(year, sp.month);
    const int first_iso_wd = isoWeekdayOfDate(year, sp.month, 1);  // 1=Mon..7=Sun
    const int first_w0 = (first_iso_wd == 7) ? 0 : first_iso_wd;   // 0=Sun..6=Sat
    int day = 1 + ((sp.weekday - first_w0 + 7) % 7) + (sp.week - 1) * 7;
    while (day > dim) day -= 7;
    return civilToEpochDays(year, sp.month, day);
  }

  int32_t offsetAtUtcSec(int64_t utc_sec) const noexcept {
    if (!has_dst) return std_utoff;
    int y = 1970, m = 1, d = 1;
    const int64_t approx_local_days = (utc_sec + std_utoff) / 86400;
    epochDaysToCivil(approx_local_days, y, m, d);
    const int64_t start_utc = evalRuleDayEpoch(dst_start, y) * 86400LL + dst_start.time_sec - std_utoff;
    const int64_t end_utc = evalRuleDayEpoch(dst_end, y) * 86400LL + dst_end.time_sec - dst_utoff;
    const bool in_dst = (start_utc < end_utc)
                            ? (utc_sec >= start_utc && utc_sec < end_utc)
                            : (utc_sec >= start_utc || utc_sec < end_utc);
    return in_dst ? dst_utoff : std_utoff;
  }
};

std::optional<PosixTzRule> parsePosixTzFooter(std::string_view s) noexcept {
  while (!s.empty() && (s.front() == '\n' || s.front() == '\r')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1);
  if (s.empty()) return std::nullopt;

  size_t i = 0;
  auto skipTzAbbr = [&]() -> bool {
    if (i >= s.size()) return false;
    if (s[i] == '<') {
      const size_t close = s.find('>', i + 1);
      if (close == std::string_view::npos) return false;
      i = close + 1;
      return true;
    }
    const size_t start = i;
    while (i < s.size() && ((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= 'a' && s[i] <= 'z'))) ++i;
    return (i - start) >= 1;
  };
  auto parseUint = [&](int& out) -> bool {
    const size_t start = i;
    int v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
      v = v * 10 + (s[i] - '0');
      if (v > 100000) return false;
      ++i;
    }
    if (i == start) return false;
    out = v;
    return true;
  };
  auto parseSignedHms = [&](int& out_sec) -> bool {
    int sign = 1;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) {
      sign = (s[i] == '-') ? -1 : 1;
      ++i;
    }
    int hh = 0, mm = 0, ss = 0;
    if (!parseUint(hh)) return false;
    if (i < s.size() && s[i] == ':') {
      ++i;
      if (!parseUint(mm)) return false;
      if (i < s.size() && s[i] == ':') {
        ++i;
        if (!parseUint(ss)) return false;
      }
    }
    out_sec = sign * (hh * 3600 + mm * 60 + ss);
    return true;
  };
  auto parseRuleSpec = [&](PosixTzRule::TransitionSpec& sp) -> bool {
    if (i >= s.size()) return false;
    if (s[i] == 'M') {
      ++i;
      sp.kind = PosixTzRule::TransitionSpec::Kind::MonthWeekDay;
      if (!parseUint(sp.month) || i >= s.size() || s[i] != '.') return false;
      ++i;
      if (!parseUint(sp.week) || i >= s.size() || s[i] != '.') return false;
      ++i;
      if (!parseUint(sp.weekday)) return false;
      if (sp.month < 1 || sp.month > 12 || sp.week < 1 || sp.week > 5 || sp.weekday < 0 || sp.weekday > 6) {
        return false;
      }
    } else if (s[i] == 'J') {
      ++i;
      sp.kind = PosixTzRule::TransitionSpec::Kind::JulianNoLeap;
      if (!parseUint(sp.day_of_year) || sp.day_of_year < 1 || sp.day_of_year > 365) return false;
    } else {
      sp.kind = PosixTzRule::TransitionSpec::Kind::ZeroBasedDay;
      if (!parseUint(sp.day_of_year) || sp.day_of_year < 0 || sp.day_of_year > 365) return false;
    }
    sp.time_sec = 7200;
    if (i < s.size() && s[i] == '/') {
      ++i;
      if (!parseSignedHms(sp.time_sec)) return false;
    }
    return true;
  };

  PosixTzRule rule;
  if (!skipTzAbbr()) return std::nullopt;
  int posix_std_west = 0;
  if (!parseSignedHms(posix_std_west)) return std::nullopt;
  rule.std_utoff = -posix_std_west;
  if (i == s.size()) return rule;

  if (!skipTzAbbr()) return std::nullopt;
  rule.has_dst = true;
  rule.dst_utoff = rule.std_utoff + 3600;
  if (i < s.size() && s[i] != ',') {
    int posix_dst_west = 0;
    if (!parseSignedHms(posix_dst_west)) return std::nullopt;
    rule.dst_utoff = -posix_dst_west;
  }
  if (i >= s.size() || s[i] != ',') return std::nullopt;
  ++i;
  if (!parseRuleSpec(rule.dst_start) || i >= s.size() || s[i] != ',') return std::nullopt;
  ++i;
  if (!parseRuleSpec(rule.dst_end) || i != s.size()) return std::nullopt;
  return rule;
}

// RFC 8536 TZif v1/v2/v3 二进制时区数据库解析器（供 Linux /usr/share/zoneinfo 使用）
struct TzifZoneData {
  struct TypeInfo {
    int32_t utoff = 0;
    bool is_dst = false;
  };
  std::vector<int64_t> trans_times;
  std::vector<uint8_t> trans_types;
  std::vector<TypeInfo> types;
  int32_t fallback_utoff = 0;
  std::optional<PosixTzRule> posix_footer;

  int32_t offsetAtUtcSec(int64_t utc_sec) const noexcept {
    if (trans_times.empty()) {
      if (posix_footer.has_value()) return posix_footer->offsetAtUtcSec(utc_sec);
      if (types.empty()) return fallback_utoff;
      for (const auto& t : types) {
        if (!t.is_dst) return t.utoff;
      }
      return types.front().utoff;
    }
    if (utc_sec < trans_times.front()) {
      for (const auto& t : types) {
        if (!t.is_dst) return t.utoff;
      }
      return types.empty() ? fallback_utoff : types.front().utoff;
    }
    if (posix_footer.has_value() && utc_sec >= trans_times.back()) {
      return posix_footer->offsetAtUtcSec(utc_sec);
    }
    auto it = std::upper_bound(trans_times.begin(), trans_times.end(), utc_sec);
    const size_t idx = static_cast<size_t>(std::distance(trans_times.begin(), it) - 1);
    const uint8_t tidx = trans_types[idx];
    return tidx < types.size() ? types[tidx].utoff : fallback_utoff;
  }
};

uint32_t readBeU32(const uint8_t* p) noexcept {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

int32_t readBeI32(const uint8_t* p) noexcept {
  return static_cast<int32_t>(readBeU32(p));
}

int64_t readBeI64(const uint8_t* p) noexcept {
  const uint64_t hi = readBeU32(p);
  const uint64_t lo = readBeU32(p + 4);
  return static_cast<int64_t>((hi << 32) | lo);
}

std::optional<TzifZoneData> parseTzifBytes(const std::vector<uint8_t>& buf) {
  if (buf.size() < 44 || std::memcmp(buf.data(), "TZif", 4) != 0) return std::nullopt;
  const char ver = static_cast<char>(buf[4]);

  auto parseHeaderBlock = [&](size_t hdr_off, bool is_64bit, size_t& next_off) -> std::optional<TzifZoneData> {
    if (hdr_off + 44 > buf.size()) return std::nullopt;
    const uint8_t* h = buf.data() + hdr_off;
    if (std::memcmp(h, "TZif", 4) != 0) return std::nullopt;
    const uint32_t tzh_ttisutcnt = readBeU32(h + 20);
    const uint32_t tzh_ttisstdcnt = readBeU32(h + 24);
    const uint32_t tzh_leapcnt = readBeU32(h + 28);
    const uint32_t tzh_timecnt = readBeU32(h + 32);
    const uint32_t tzh_typecnt = readBeU32(h + 36);
    const uint32_t tzh_charcnt = readBeU32(h + 40);
    if (tzh_typecnt == 0 || tzh_timecnt > 20000 || tzh_typecnt > 1024) return std::nullopt;

    const size_t time_sz = is_64bit ? 8u : 4u;
    const size_t leap_sz = is_64bit ? 12u : 8u;
    const size_t data_bytes = static_cast<size_t>(tzh_timecnt) * (time_sz + 1u) +
                              static_cast<size_t>(tzh_typecnt) * 6u +
                              static_cast<size_t>(tzh_charcnt) +
                              static_cast<size_t>(tzh_leapcnt) * leap_sz +
                              static_cast<size_t>(tzh_ttisstdcnt) +
                              static_cast<size_t>(tzh_ttisutcnt);
    const size_t data_off = hdr_off + 44u;
    if (data_off + data_bytes > buf.size()) return std::nullopt;

    TzifZoneData zd;
    zd.trans_times.resize(tzh_timecnt);
    const uint8_t* p = buf.data() + data_off;
    for (uint32_t i = 0; i < tzh_timecnt; ++i) {
      zd.trans_times[i] = is_64bit ? readBeI64(p + i * 8u) : static_cast<int64_t>(readBeI32(p + i * 4u));
    }
    p += static_cast<size_t>(tzh_timecnt) * time_sz;

    zd.trans_types.assign(p, p + tzh_timecnt);
    p += tzh_timecnt;

    zd.types.resize(tzh_typecnt);
    for (uint32_t i = 0; i < tzh_typecnt; ++i) {
      zd.types[i].utoff = readBeI32(p + i * 6u);
      zd.types[i].is_dst = (p[i * 6u + 4u] != 0);
    }
    zd.fallback_utoff = zd.types.front().utoff;
    next_off = data_off + data_bytes;
    return zd;
  };

  size_t after_v1 = 0;
  auto v1 = parseHeaderBlock(0, false, after_v1);
  if (!v1.has_value()) return std::nullopt;
  if (ver == '2' || ver == '3' || ver == '4') {
    size_t after_v2 = 0;
    if (auto v2 = parseHeaderBlock(after_v1, true, after_v2); v2.has_value()) {
      if (after_v2 < buf.size() && buf[after_v2] == '\n') {
        const size_t end_nl =
            static_cast<size_t>(std::distance(buf.begin(), std::find(buf.begin() + static_cast<ptrdiff_t>(after_v2 + 1),
                                                                     buf.end(), static_cast<uint8_t>('\n'))));
        if (end_nl > after_v2 + 1 && end_nl < buf.size()) {
          std::string_view footer_sv(reinterpret_cast<const char*>(buf.data() + after_v2 + 1),
                                     end_nl - (after_v2 + 1));
          v2->posix_footer = parsePosixTzFooter(footer_sv);
        }
      }
      return v2;
    }
  }
  return v1;
}

Result<std::shared_ptr<const TzifZoneData>> loadLinuxTzifZone(std::string_view tz_name) {
  static std::mutex cache_mu;
  static std::unordered_map<std::string, std::shared_ptr<const TzifZoneData>> cache;

  const std::string key(tz_name);
  {
    std::scoped_lock lk(cache_mu);
    if (auto it = cache.find(key); it != cache.end()) {
      return it->second;
    }
  }

  std::filesystem::path zpath = std::filesystem::path("/usr/share/zoneinfo") / key;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(zpath, ec)) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                       "Unsupported or unknown IANA time zone: " + key);
  }
  std::ifstream in(zpath, std::ios::binary);
  if (!in) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                       "Unable to read zoneinfo for: " + key);
  }
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  auto parsed = parseTzifBytes(bytes);
  if (!parsed.has_value()) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                       "Malformed TZif data for: " + key);
  }

  auto ptr = std::make_shared<TzifZoneData>(std::move(*parsed));
  {
    std::scoped_lock lk(cache_mu);
    cache[key] = ptr;
  }
  return std::shared_ptr<const TzifZoneData>(std::move(ptr));
}

#endif

}  // namespace

bool isValidCivilDate(int year, int month, int day) noexcept {
  if (year < 1 || year > 9999 || month < 1 || month > 12 || day < 1) return false;
  return day <= daysInMonth(year, month);
}

int daysInMonth(int year, int month) noexcept {
  static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) return 30;
  if (month == 2) {
    const bool leap = ((year % 4 == 0) && (year % 100 != 0)) || (year % 400 == 0);
    return leap ? 29 : 28;
  }
  return kDays[month - 1];
}

int isoWeekdayOfDate(int year, int month, int day) noexcept {
  const std::chrono::sys_days sd{std::chrono::year{year} /
                                 std::chrono::month{static_cast<unsigned>(month)} /
                                 std::chrono::day{static_cast<unsigned>(day)}};
  const std::chrono::weekday wd{sd};
  return static_cast<int>(wd.iso_encoding());
}

void addCivilDays(int& year, int& month, int& day, int delta_days) noexcept {
  const int64_t d = civilToEpochDays(year, month, day) + delta_days;
  epochDaysToCivil(d, year, month, day);
}

#if defined(_WIN32)
namespace {
// 进程级缓存 Windows std::chrono::locate_zone 结果，避免热路径反复遍历系统 TZDB
const std::chrono::time_zone* findWinZoneCached(std::string_view tz_name) {
  static std::mutex mu;
  static std::unordered_map<std::string, const std::chrono::time_zone*> cache;
  const std::string key(tz_name);
  {
    std::scoped_lock lk(mu);
    if (auto it = cache.find(key); it != cache.end()) return it->second;
  }
  const std::chrono::time_zone* z = nullptr;
  try {
    z = std::chrono::locate_zone(tz_name);
  } catch (const std::exception&) {
    z = nullptr;
  }
  std::scoped_lock lk(mu);
  cache[key] = z;
  return z;
}
}  // namespace
#endif

Result<std::string> validateTimeZone(std::string_view tz_name) {
  if (tz_name.empty() || tz_name.size() > 128 || tz_name.front() == '/' || tz_name.back() == '/') {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone", "Invalid IANA time zone name");
  }
  if (tz_name.find("..") != std::string_view::npos || tz_name.find("//") != std::string_view::npos) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone", "Illegal path segment in time zone name");
  }
  for (char c : tz_name) {
    if (!isSafeTzChar(c)) {
      return Error::make(ErrorDomain::Tool, "invalid_time_zone", "Illegal character in time zone name");
    }
  }
  if (tz_name != "UTC" && tz_name.find('/') == std::string_view::npos) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                       "Time zone must be UTC or an IANA Area/Location identifier");
  }
  if (tryParseFixedZoneOffsetSec(tz_name).has_value()) {
    return std::string(tz_name);
  }
#if defined(_WIN32)
  const auto* z = findWinZoneCached(tz_name);
  if (z == nullptr) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                       "Unknown IANA time zone: " + std::string(tz_name));
  }
  return std::string(z->name());
#else
  auto z = loadLinuxTzifZone(tz_name);
  if (!z) return z.error();
  return std::string(tz_name);
#endif
}

std::string detectSystemIanaTimeZone() {
  const char* env_tz = std::getenv("TZ");
  const std::string env_key = (env_tz != nullptr) ? std::string(env_tz) : std::string{};
  const auto now_steady = std::chrono::steady_clock::now();
  static std::mutex cache_mu;
  static std::string cached_env;
  static std::string cached_tz;
  static std::chrono::steady_clock::time_point cached_at{};
  {
    std::scoped_lock lk(cache_mu);
    if (!cached_tz.empty() && cached_env == env_key &&
        (now_steady - cached_at) < std::chrono::seconds(30)) {
      return cached_tz;
    }
  }

  std::string resolved = "UTC";
  if (!env_key.empty()) {
    std::string_view sv(env_key);
    if (sv.front() == ':') sv.remove_prefix(1);
    if (validateTimeZone(sv)) resolved = std::string(sv);
  }
  if (resolved == "UTC" && env_key.empty()) {
#if defined(_WIN32)
    try {
      const auto* cz = std::chrono::current_zone();
      if (cz != nullptr) {
        const std::string name(cz->name());
        if (validateTimeZone(name)) resolved = name;
      }
    } catch (...) {
    }
#else
    std::error_code ec;
    const auto link = std::filesystem::read_symlink("/etc/localtime", ec);
    if (!ec) {
      const std::string s = link.generic_string();
      const auto pos = s.find("zoneinfo/");
      if (pos != std::string::npos) {
        const std::string sub = s.substr(pos + 9);
        if (validateTimeZone(sub)) resolved = sub;
      }
    }
#endif
  }

  {
    std::scoped_lock lk(cache_mu);
    cached_env = env_key;
    cached_tz = resolved;
    cached_at = now_steady;
  }
  return resolved;
}

Result<CivilLocalTime> utcMsToZonedLocal(int64_t utc_ms, std::string_view tz_name) {
  if (auto fixed_off = tryParseFixedZoneOffsetSec(tz_name)) {
    if (tz_name != "UTC" && tz_name.find('/') == std::string_view::npos) {
      return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                         "Time zone must be UTC or an IANA Area/Location identifier");
    }
    return decomposeLocalEpochMs(utc_ms + static_cast<int64_t>(*fixed_off) * 1000LL, *fixed_off);
  }

#if defined(_WIN32)
  if (tz_name.empty() || tz_name.size() > 128 || tz_name.front() == '/' || tz_name.back() == '/' ||
      tz_name.find("..") != std::string_view::npos || tz_name.find("//") != std::string_view::npos ||
      (tz_name != "UTC" && tz_name.find('/') == std::string_view::npos)) {
    auto valid_tz = validateTimeZone(tz_name);
    if (!valid_tz) return valid_tz.error();
  }
  const auto* zone = findWinZoneCached(tz_name);
  if (zone == nullptr) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                       "Unknown IANA time zone: " + std::string(tz_name));
  }
  try {
    const std::chrono::sys_time<std::chrono::milliseconds> tp{std::chrono::milliseconds{utc_ms}};
    const auto info = zone->get_info(tp);
    const int off_sec = static_cast<int>(info.offset.count());
    return decomposeLocalEpochMs(utc_ms + static_cast<int64_t>(off_sec) * 1000LL, off_sec);
  } catch (const std::exception& ex) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone", ex.what());
  }
#else
  auto valid_tz = validateTimeZone(tz_name);
  if (!valid_tz) return valid_tz.error();
  auto zd = loadLinuxTzifZone(tz_name);
  if (!zd) return zd.error();
  int64_t utc_sec = utc_ms / 1000;
  if (utc_ms % 1000 < 0) --utc_sec;
  const int off_sec = zd.value()->offsetAtUtcSec(utc_sec);
  return decomposeLocalEpochMs(utc_ms + static_cast<int64_t>(off_sec) * 1000LL, off_sec);
#endif
}

Result<LocalResolveResult> localCivilToUtcMs(int year,
                                             int month,
                                             int day,
                                             int hour,
                                             int minute,
                                             int second,
                                             int millisecond,
                                             std::string_view tz_name) {
  if (!isValidCivilDate(year, month, day) ||
      hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
      second < 0 || second > 59 || millisecond < 0 || millisecond > 999) {
    auto valid_tz = validateTimeZone(tz_name);
    if (!valid_tz) return valid_tz.error();
    return LocalResolveResult{LocalResolveKind::InvalidCalendarDate, 0};
  }

  const int64_t local_days = civilToEpochDays(year, month, day);
  const int64_t local_sec = local_days * 86400LL + hour * 3600LL + minute * 60LL + second;
  const int64_t local_ms = local_sec * 1000LL + millisecond;

  if (auto fixed_off = tryParseFixedZoneOffsetSec(tz_name)) {
    if (tz_name != "UTC" && tz_name.find('/') == std::string_view::npos) {
      return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                         "Time zone must be UTC or an IANA Area/Location identifier");
    }
    return LocalResolveResult{
        LocalResolveKind::Resolved,
        local_ms - static_cast<int64_t>(*fixed_off) * 1000LL,
    };
  }

#if defined(_WIN32)
  if (tz_name.empty() || tz_name.size() > 128 || tz_name.front() == '/' || tz_name.back() == '/' ||
      tz_name.find("..") != std::string_view::npos || tz_name.find("//") != std::string_view::npos ||
      (tz_name != "UTC" && tz_name.find('/') == std::string_view::npos)) {
    auto valid_tz = validateTimeZone(tz_name);
    if (!valid_tz) return valid_tz.error();
  }
  const auto* zone = findWinZoneCached(tz_name);
  if (zone == nullptr) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone",
                       "Unknown IANA time zone: " + std::string(tz_name));
  }
  try {
    const std::chrono::local_time<std::chrono::milliseconds> ltp{std::chrono::milliseconds{local_ms}};
    const auto info = zone->get_info(ltp);
    if (info.result == std::chrono::local_info::nonexistent) {
      return LocalResolveResult{LocalResolveKind::NonexistentGap, 0};
    }
    // info.first 在 unique 与 ambiguous（回拨重叠取较早瞬时）均直接给出准确偏移，省去二次 to_sys() 调用
    const int64_t off_ms = static_cast<int64_t>(info.first.offset.count()) * 1000LL;
    return LocalResolveResult{LocalResolveKind::Resolved, local_ms - off_ms};
  } catch (const std::exception& ex) {
    return Error::make(ErrorDomain::Tool, "invalid_time_zone", ex.what());
  }
#else
  auto valid_tz = validateTimeZone(tz_name);
  if (!valid_tz) return valid_tz.error();
  auto zd_res = loadLinuxTzifZone(tz_name);
  if (!zd_res) return zd_res.error();
  const auto& zd = *zd_res.value();

  // 收集前后 36 小时窗口内的候选偏移，筛选正向映射完全匹配的最小 UTC 秒（回拨重叠取较早瞬时）
  std::vector<int32_t> candidate_offsets;
  candidate_offsets.push_back(zd.offsetAtUtcSec(local_sec - 86400));
  candidate_offsets.push_back(zd.offsetAtUtcSec(local_sec));
  candidate_offsets.push_back(zd.offsetAtUtcSec(local_sec + 86400));
  for (const auto& t : zd.types) {
    candidate_offsets.push_back(t.utoff);
  }
  std::sort(candidate_offsets.begin(), candidate_offsets.end());
  candidate_offsets.erase(std::unique(candidate_offsets.begin(), candidate_offsets.end()),
                          candidate_offsets.end());

  std::optional<int64_t> earliest_utc_ms;
  for (int32_t off : candidate_offsets) {
    const int64_t cand_utc_sec = local_sec - off;
    if (zd.offsetAtUtcSec(cand_utc_sec) == off) {
      const int64_t cand_ms = cand_utc_sec * 1000LL + millisecond;
      if (!earliest_utc_ms.has_value() || cand_ms < *earliest_utc_ms) {
        earliest_utc_ms = cand_ms;
      }
    }
  }
  if (!earliest_utc_ms.has_value()) {
    return LocalResolveResult{LocalResolveKind::NonexistentGap, 0};
  }
  return LocalResolveResult{LocalResolveKind::Resolved, *earliest_utc_ms};
#endif
}

std::string formatCanonicalUtcIsoMs(int64_t utc_ms) {
  const CivilLocalTime c = decomposeLocalEpochMs(utc_ms, 0);
  char buf[40]{};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                c.year, c.month, c.day, c.hour, c.minute, c.second, c.millisecond);
  return std::string(buf);
}

std::string formatZonedLocalIsoSeconds(int64_t utc_ms, std::string_view tz_name) {
  auto z = utcMsToZonedLocal(utc_ms, tz_name);
  const CivilLocalTime c = z ? z.value() : decomposeLocalEpochMs(utc_ms, 0);
  const char sign = c.utc_offset_sec >= 0 ? '+' : '-';
  const int abs_off = std::abs(c.utc_offset_sec);
  const int off_h = abs_off / 3600;
  const int off_m = (abs_off % 3600) / 60;
  char buf[48]{};
  std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d",
                c.year, c.month, c.day, c.hour, c.minute, c.second, sign, off_h, off_m);
  return std::string(buf);
}

Result<int64_t> parseStrictOffsetInstantMs(std::string_view text) {
  // 格式：YYYY-MM-DDTHH:mm:ss[.S{1..3}](Z|[+-]HH:mm)
  if (text.size() < 20) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Malformed ISO-8601 instant: " + std::string(text));
  }
  auto parseDigits = [&](size_t pos, size_t len, int& out) -> bool {
    if (pos + len > text.size()) return false;
    for (size_t i = 0; i < len; ++i) {
      if (text[pos + i] < '0' || text[pos + i] > '9') return false;
    }
    auto [p, ec] = std::from_chars(text.data() + pos, text.data() + pos + len, out);
    return ec == std::errc{} && p == text.data() + pos + len;
  };

  int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
  if (!parseDigits(0, 4, y) || text[4] != '-' ||
      !parseDigits(5, 2, m) || text[7] != '-' ||
      !parseDigits(8, 2, d) || text[10] != 'T' ||
      !parseDigits(11, 2, hh) || text[13] != ':' ||
      !parseDigits(14, 2, mm) || text[16] != ':' ||
      !parseDigits(17, 2, ss)) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid ISO-8601 instant syntax");
  }
  if (!isValidCivilDate(y, m, d) || hh > 23 || mm > 59 || ss > 59) {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Calendar date or time out of range");
  }

  size_t idx = 19;
  int ms = 0;
  if (idx < text.size() && text[idx] == '.') {
    ++idx;
    size_t frac_len = 0;
    while (idx + frac_len < text.size() && text[idx + frac_len] >= '0' && text[idx + frac_len] <= '9') {
      ++frac_len;
    }
    if (frac_len == 0 || frac_len > 3) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "Fractional seconds must be 1..3 digits");
    }
    int mult = 100;
    for (size_t i = 0; i < frac_len; ++i) {
      ms += (text[idx + i] - '0') * mult;
      mult /= 10;
    }
    idx += frac_len;
  }

  int offset_sec = 0;
  if (idx + 1 == text.size() && text[idx] == 'Z') {
    offset_sec = 0;
  } else if (idx + 6 == text.size() && (text[idx] == '+' || text[idx] == '-') && text[idx + 3] == ':') {
    const int sign = (text[idx] == '+') ? 1 : -1;
    int oh = 0, om = 0;
    if (!parseDigits(idx + 1, 2, oh) || !parseDigits(idx + 4, 2, om) || oh > 23 || om > 59) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "Invalid UTC offset in instant");
    }
    if (sign < 0 && oh == 0 && om == 0) {
      return Error::make(ErrorDomain::Tool, "invalid_rule", "Negative zero UTC offset (-00:00) is not allowed");
    }
    offset_sec = sign * (oh * 3600 + om * 60);
  } else {
    return Error::make(ErrorDomain::Tool, "invalid_rule", "Instant must include Z or +-HH:mm offset");
  }

  const int64_t days = civilToEpochDays(y, m, d);
  const int64_t epoch_ms = (days * 86400LL + hh * 3600LL + mm * 60LL + ss - offset_sec) * 1000LL + ms;
  if (epoch_ms < kMinFourDigitYearMs || epoch_ms > kMaxFourDigitYearMs) {
    return Error::make(ErrorDomain::Tool, "time_out_of_range", "Instant year must be within 0001..9999");
  }
  return epoch_ms;
}

std::optional<int> timeZoneOffsetSecondsAt(std::string_view tz_name, int64_t utc_ms) {
  auto z = utcMsToZonedLocal(utc_ms, tz_name);
  if (!z) return std::nullopt;
  return z->utc_offset_sec;
}

std::string formatUtcOffsetLabel(int offset_sec) {
  const char sign = offset_sec >= 0 ? '+' : '-';
  const int abs_off = std::abs(offset_sec);
  const int oh = abs_off / 3600;
  const int om = (abs_off % 3600) / 60;
  char buf[16]{};
  std::snprintf(buf, sizeof(buf), "UTC%c%02d:%02d", sign, oh, om);
  return std::string(buf);
}

const std::vector<std::string>& listAvailableIanaTimeZones() {
  static const std::vector<std::string> kZones = []() {
    std::vector<std::string> out;
    out.push_back("UTC");
#if defined(_WIN32)
    try {
      const auto& db = std::chrono::get_tzdb();
      out.reserve(db.zones.size() + 1);
      for (const auto& z : db.zones) {
        const std::string_view name = z.name();
        if (name.find('/') == std::string_view::npos) continue;
        if (name.starts_with("Etc/") || name.starts_with("SystemV/")) continue;
        out.emplace_back(name);
      }
    } catch (...) {
    }
#endif
    if (out.size() <= 1) {
      static constexpr const char* kFallback[] = {
          "Pacific/Honolulu", "America/Anchorage", "America/Los_Angeles", "America/Denver",
          "America/Chicago",  "America/New_York",  "America/Toronto",     "America/Sao_Paulo",
          "Europe/London",    "Europe/Paris",      "Europe/Berlin",       "Europe/Moscow",
          "Asia/Dubai",       "Asia/Kolkata",      "Asia/Bangkok",        "Asia/Singapore",
          "Asia/Shanghai",    "Asia/Hong_Kong",    "Asia/Taipei",         "Asia/Tokyo",
          "Asia/Seoul",       "Australia/Sydney",  "Pacific/Auckland",
      };
      for (const char* z : kFallback) out.emplace_back(z);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
  }();
  return kZones;
}

}  // namespace dsh::agent
