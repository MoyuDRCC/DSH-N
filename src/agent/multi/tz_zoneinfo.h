#pragma once

#include "base/result.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::agent {

struct CivilLocalTime {
  int year = 1970;
  int month = 1;        // 1..12
  int day = 1;          // 1..31
  int hour = 0;         // 0..23
  int minute = 0;       // 0..59
  int second = 0;       // 0..59
  int millisecond = 0;  // 0..999
  int iso_weekday = 1;  // 1 (Mon) .. 7 (Sun)
  int utc_offset_sec = 0;
};

enum class LocalResolveKind : uint8_t {
  Resolved,
  NonexistentGap,
  InvalidCalendarDate,
};

struct LocalResolveResult {
  LocalResolveKind kind = LocalResolveKind::InvalidCalendarDate;
  int64_t utc_ms = 0;
};

// 校验并规范化 IANA 时区名（拒绝路径穿越字符；非法时区返回 Error code = "invalid_time_zone"）
Result<std::string> validateTimeZone(std::string_view tz_name);

// 获取宿主当前默认 IANA 时区名（无法识别时回退 "UTC"）
std::string detectSystemIanaTimeZone();

// UTC 毫秒时间戳转指定时区的本地日历时间
Result<CivilLocalTime> utcMsToZonedLocal(int64_t utc_ms, std::string_view tz_name);

// 本地日历时间转 UTC 毫秒：夏令时回拨重叠取较早瞬时，春进缺口返回 NonexistentGap
Result<LocalResolveResult> localCivilToUtcMs(int year,
                                             int month,
                                             int day,
                                             int hour,
                                             int minute,
                                             int second,
                                             int millisecond,
                                             std::string_view tz_name);

// 格式化四位年份毫秒精度 RFC 3339 UTC 字符串（如 "2026-12-02T08:00:00.000Z"）
std::string formatCanonicalUtcIsoMs(int64_t utc_ms);

// 格式化带数值偏移的本地 ISO 字符串（如 "2026-12-02T16:00:00+08:00"）
std::string formatZonedLocalIsoSeconds(int64_t utc_ms, std::string_view tz_name);

// 解析 RFC 3339 / ISO-8601 带 Z 或数值偏移的时间串为 UTC 毫秒
Result<int64_t> parseStrictOffsetInstantMs(std::string_view text);

// 公历辅助计算
bool isValidCivilDate(int year, int month, int day) noexcept;
int daysInMonth(int year, int month) noexcept;
int isoWeekdayOfDate(int year, int month, int day) noexcept;  // 1=Mon .. 7=Sun
void addCivilDays(int& year, int& month, int& day, int delta_days) noexcept;

// 枚举宿主可用的标准 IANA 时区清单（按字典序去重排列，包含 UTC 与常见 Area/Location 时区）
const std::vector<std::string>& listAvailableIanaTimeZones();

// 计算指定瞬时下某 IANA 时区的 UTC 偏移秒数与标准 "+HH:mm" / "-HH:mm" 标签
std::optional<int> timeZoneOffsetSecondsAt(std::string_view tz_name, int64_t utc_ms);
std::string formatUtcOffsetLabel(int offset_sec);

}  // namespace dsh::agent
