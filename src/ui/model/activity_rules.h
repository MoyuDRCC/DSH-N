#pragma once

#include "ui/model/session_activity_hub.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace dsh::ui {

// 六语种翻译回调：参数为 (zh, en)，返回当前语言文案。
using ActivityTranslator = std::function<std::wstring(const wchar_t*, const wchar_t*)>;

// 一个活动分栏内部排序：active（attention/running/waiting）在前，同层时间新→旧；settled 按时间新→旧。
// 无时间或固定标签的行排在数值时间之后，并保持原输入顺序。
void sortActivityRows(std::vector<SessionPanelRow>& rows);

// 分栏拖拽排序的纯函数：按 target 的 before/after 移动；Environment 永远首位且只接受 after。
bool moveActivitySection(std::vector<std::string>& order,
                         const std::string& dragged,
                         const std::string& target,
                         bool after);

std::wstring formatActivityDuration(int64_t elapsed_ms, bool english);
std::wstring formatActivityRelativeTime(int64_t at_ms, int64_t now_ms, bool english);
std::wstring formatActivityTokens(int64_t tokens);
std::wstring formatActivityDuration(int64_t elapsed_ms, const ActivityTranslator& tr);
std::wstring formatActivityRelativeTime(int64_t at_ms, int64_t now_ms, const ActivityTranslator& tr);
std::wstring formatActivityTokens(int64_t tokens, const ActivityTranslator& tr);

// 尾随时间：Label 原样；Running+Timestamp 显示运行时长；Done/Failed/Canceled+Timestamp 显示相对时间；其余空。
std::wstring activityRowTime(const SessionPanelRow& row, int64_t now_ms, bool english);
std::wstring activityRowTime(const SessionPanelRow& row, int64_t now_ms, const ActivityTranslator& tr);

// 只根据实际显示的条目决定刷新周期：运行中 1s，已结束的相对时间 30s，否则 0。
int activityClockIntervalMs(const std::vector<const SessionPanelRow*>& visible_rows);

}  // namespace dsh::ui
