#include "ui/model/activity_rules.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <initializer_list>
#include <sstream>
#include <string_view>
#include <utility>

namespace dsh::ui {
namespace {

int activeTierOf(SessionActivityStatus st) noexcept {
  switch (st) {
    case SessionActivityStatus::Attention: return 0;
    case SessionActivityStatus::Running: return 1;
    case SessionActivityStatus::Waiting: return 2;
    default: return 3;
  }
}

bool hasTimestamp(const SessionPanelRow& row) noexcept {
  return row.time.kind == ActivityTimeKind::Timestamp;
}

bool hasStoppedTime(SessionActivityStatus st) noexcept {
  return st == SessionActivityStatus::Done || st == SessionActivityStatus::Failed ||
         st == SessionActivityStatus::Canceled;
}

bool newerTimestampFirst(const SessionPanelRow& a, const SessionPanelRow& b) noexcept {
  const bool at = hasTimestamp(a);
  const bool bt = hasTimestamp(b);
  if (at != bt) return at;
  return at && a.time.at_ms > b.time.at_ms;
}

std::wstring compactNumber(double value) {
  // 100 及以上取整；以下最多保留一位小数。直接计算输出，避免 locale 依赖。
  const double rounded = value >= 100.0 ? std::round(value) : std::round(value * 10.0) / 10.0;
  std::wostringstream os;
  os.setf(std::ios::fixed);
  os.precision(1);
  os << rounded;
  std::wstring s = os.str();
  if (s.size() >= 2 && s.compare(s.size() - 2, 2, L".0") == 0) s.resize(s.size() - 2);
  return s;
}

std::wstring trTemplate(const ActivityTranslator& tr, const wchar_t* zh, const wchar_t* en,
                        std::initializer_list<std::pair<std::wstring_view, std::wstring>> vars) {
  std::wstring out = tr ? tr(zh, en) : std::wstring(en);
  for (const auto& [token, value] : vars) {
    const size_t pos = out.find(token);
    if (pos != std::wstring::npos) out.replace(pos, token.size(), value);
  }
  return out;
}

}  // namespace

void sortActivityRows(std::vector<SessionPanelRow>& rows) {
  std::stable_sort(rows.begin(), rows.end(), [](const SessionPanelRow& a, const SessionPanelRow& b) {
    const bool aa = isActivityActiveGroup(a.status);
    const bool ba = isActivityActiveGroup(b.status);
    if (aa != ba) return aa;
    if (aa) {
      const int at = activeTierOf(a.status);
      const int bt = activeTierOf(b.status);
      if (at != bt) return at < bt;
    }
    return newerTimestampFirst(a, b);
  });
}

std::wstring formatActivityDuration(int64_t elapsed_ms, const ActivityTranslator& tr) {
  const int64_t total_seconds = std::max<int64_t>(0, elapsed_ms) / 1000;
  const int64_t seconds = total_seconds % 60;
  const int64_t total_minutes = total_seconds / 60;
  const int64_t minutes = total_minutes % 60;
  const int64_t total_hours = total_minutes / 60;
  const int64_t hours = total_hours % 24;
  const int64_t days = total_hours / 24;
  if (days > 0) {
    return trTemplate(tr, L"{days}天{hours}小时", L"{days}d {hours}h",
                      {{L"{days}", std::to_wstring(days)}, {L"{hours}", std::to_wstring(hours)}});
  }
  if (total_hours > 0) {
    return trTemplate(tr, L"{hours}小时{minutes}分", L"{hours}h {minutes}m",
                      {{L"{hours}", std::to_wstring(total_hours)}, {L"{minutes}", std::to_wstring(minutes)}});
  }
  if (total_minutes > 0) {
    return trTemplate(tr, L"{minutes}分{seconds}秒", L"{minutes}m {seconds}s",
                      {{L"{minutes}", std::to_wstring(total_minutes)}, {L"{seconds}", std::to_wstring(seconds)}});
  }
  return trTemplate(tr, L"{seconds}秒", L"{seconds}s", {{L"{seconds}", std::to_wstring(seconds)}});
}

std::wstring formatActivityDuration(int64_t elapsed_ms, bool english) {
  return formatActivityDuration(elapsed_ms, ActivityTranslator([english](const wchar_t* zh, const wchar_t* en) {
    return std::wstring(english ? en : zh);
  }));
}

std::wstring formatActivityRelativeTime(int64_t at_ms, int64_t now_ms, const ActivityTranslator& tr) {
  if (at_ms <= 0) return {};
  const int64_t diff = std::max<int64_t>(0, now_ms - at_ms);
  const int64_t seconds = diff / 1000;
  if (seconds < 60) return trTemplate(tr, L"刚刚", L"now", {});
  const int64_t minutes = seconds / 60;
  if (minutes < 60) return trTemplate(tr, L"{n}分钟前", L"{n}m ago", {{L"{n}", std::to_wstring(minutes)}});
  const int64_t hours = minutes / 60;
  if (hours < 24) return trTemplate(tr, L"{n}小时前", L"{n}h ago", {{L"{n}", std::to_wstring(hours)}});
  const int64_t days = hours / 24;
  if (days < 30) return trTemplate(tr, L"{n}天前", L"{n}d ago", {{L"{n}", std::to_wstring(days)}});
  const int64_t months = days / 30;
  if (months < 12) return trTemplate(tr, L"{n}个月前", L"{n}mo ago", {{L"{n}", std::to_wstring(months)}});
  return trTemplate(tr, L"{n}年前", L"{n}y ago", {{L"{n}", std::to_wstring(months / 12)}});
}

std::wstring formatActivityRelativeTime(int64_t at_ms, int64_t now_ms, bool english) {
  return formatActivityRelativeTime(at_ms, now_ms, ActivityTranslator([english](const wchar_t* zh, const wchar_t* en) {
    return std::wstring(english ? en : zh);
  }));
}

std::wstring formatActivityTokens(int64_t tokens, const ActivityTranslator& tr) {
  const int64_t value = std::max<int64_t>(0, tokens);
  std::wstring compact;
  if (value < 1000) compact = std::to_wstring(value);
  else if (value < 1000000) compact = compactNumber(static_cast<double>(value) / 1000.0) + L"K";
  else compact = compactNumber(static_cast<double>(value) / 1000000.0) + L"M";
  return trTemplate(tr, L"{value} tok", L"{value} tok", {{L"{value}", compact}});
}

std::wstring formatActivityTokens(int64_t tokens) {
  return formatActivityTokens(tokens, ActivityTranslator([](const wchar_t*, const wchar_t* en) {
    return std::wstring(en);
  }));
}

std::wstring activityRowTime(const SessionPanelRow& row, int64_t now_ms, const ActivityTranslator& tr) {
  if (row.time.kind == ActivityTimeKind::Label) return row.time.label;
  if (row.time.kind != ActivityTimeKind::Timestamp) return {};
  if (row.status == SessionActivityStatus::Running) {
    return formatActivityDuration(std::max<int64_t>(0, now_ms - row.time.at_ms), tr);
  }
  if (hasStoppedTime(row.status)) return formatActivityRelativeTime(row.time.at_ms, now_ms, tr);
  return {};
}

std::wstring activityRowTime(const SessionPanelRow& row, int64_t now_ms, bool english) {
  return activityRowTime(row, now_ms, ActivityTranslator([english](const wchar_t* zh, const wchar_t* en) {
    return std::wstring(english ? en : zh);
  }));
}

int activityClockIntervalMs(const std::vector<const SessionPanelRow*>& visible_rows) {
  bool has_running = false;
  bool has_stopped = false;
  for (const SessionPanelRow* row : visible_rows) {
    if (row == nullptr || !hasTimestamp(*row)) continue;
    if (row->status == SessionActivityStatus::Running) has_running = true;
    else if (hasStoppedTime(row->status)) has_stopped = true;
  }
  if (has_running) return 1000;
  return has_stopped ? 30000 : 0;
}


bool moveActivitySection(std::vector<std::string>& order,
                         const std::string& dragged,
                         const std::string& target,
                         bool after) {
  if (dragged.empty() || dragged == target || dragged == "environment") return false;
  auto src = std::find(order.begin(), order.end(), dragged);
  auto dst = std::find(order.begin(), order.end(), target);
  if (src == order.end() || dst == order.end()) return false;
  if (target == "environment") after = true;
  order.erase(src);
  dst = std::find(order.begin(), order.end(), target);
  if (dst == order.end()) return false;
  const size_t pos = static_cast<size_t>(dst - order.begin()) + (after ? 1u : 0u);
  order.insert(order.begin() + static_cast<std::ptrdiff_t>(pos), dragged);
  return true;
}

}  // namespace dsh::ui
