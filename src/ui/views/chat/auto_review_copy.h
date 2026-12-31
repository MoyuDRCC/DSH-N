#pragma once

#include "base/utf.h"
#include "ui/model/chat_models.h"
#include "ui/state/app_controller.h"

#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

// Auto 未执行调用的四类来源 + 预设不可用（旧盾牌短标签仍区分）；结构化 code 优先，旧日志按 summary 前缀兜底。
enum class AutoDenialKind : uint8_t { None, Denied, Stopped, UserRejected, Failed, Unavailable };

inline AutoDenialKind autoDenialKindOf(const ChatDisplayItem& item) {
  if (!item.tool_error_code.empty()) {
    if (item.tool_error_code == L"AUTO_REVIEW_DENIED") return AutoDenialKind::Denied;
    if (item.tool_error_code == L"AUTO_REVIEW_STOPPED") return AutoDenialKind::Stopped;
    if (item.tool_error_code == L"AUTO_REVIEW_USER_REJECTED") return AutoDenialKind::UserRejected;
    if (item.tool_error_code == L"AUTO_REVIEW_FAILED") return AutoDenialKind::Failed;
    if (item.tool_error_code == L"AUTO_PRESET_UNAVAILABLE") return AutoDenialKind::Unavailable;
    return AutoDenialKind::None;
  }
  if (!item.is_error) return AutoDenialKind::None;
  const std::wstring& summary = item.tool_error_summary;
  if (summary.starts_with(L"The auto-permission reviewer rejected call ")) return AutoDenialKind::Denied;
  if (summary.starts_with(L"The auto-permission reviewer allowed call ")) return AutoDenialKind::Stopped;
  if (summary.starts_with(L"The user rejected call ")) return AutoDenialKind::UserRejected;
  if (summary.starts_with(L"The auto-permission reviewer couldn't review call ")) return AutoDenialKind::Failed;
  if (summary.starts_with(L"Auto mode is not available, so this call was not executed.")) {
    return AutoDenialKind::Unavailable;
  }
  return AutoDenialKind::None;
}

// 上游 normalizeAutoReviewReason：裁剪首尾空白并把换行折成空格；空串视为无文案。
inline std::wstring normalizeAutoReviewReason(std::wstring_view reason) {
  auto is_break = [](wchar_t c) { return c == L'\r' || c == L'\n' || c == 0x2028 || c == 0x2029; };
  size_t b = 0;
  size_t e = reason.size();
  while (b < e && std::iswspace(static_cast<wint_t>(reason[b]))) ++b;
  while (e > b && std::iswspace(static_cast<wint_t>(reason[e - 1]))) --e;
  std::wstring out;
  out.reserve(e - b);
  for (size_t i = b; i < e; ++i) out.push_back(is_break(reason[i]) ? L' ' : reason[i]);
  return out;
}

// 判断 pos 处是否为 "Call N:" 标签（N 为一位或多位数字）。
inline bool autoStoppedCallLabelAt(std::wstring_view text, size_t pos) {
  constexpr std::wstring_view kPrefix = L"Call ";
  if (pos + kPrefix.size() >= text.size() || text.compare(pos, kPrefix.size(), kPrefix) != 0) return false;
  size_t i = pos + kPrefix.size();
  const size_t digits_start = i;
  while (i < text.size() && text[i] >= L'0' && text[i] <= L'9') ++i;
  return i > digits_start && i < text.size() && text[i] == L':';
}

// 上游 normalizeStoppedReason：去掉 "Call N:" 标签与行号，逐条归一化后用 "; " 合并。
inline std::wstring normalizeStoppedReason(std::wstring_view reason) {
  auto is_break = [](wchar_t c) { return c == L'\r' || c == L'\n' || c == 0x2028 || c == 0x2029; };
  size_t b = 0;
  size_t e = reason.size();
  while (b < e && std::iswspace(static_cast<wint_t>(reason[b]))) ++b;
  while (e > b && std::iswspace(static_cast<wint_t>(reason[e - 1]))) --e;
  const std::wstring_view trimmed = reason.substr(b, e - b);
  std::vector<std::wstring_view> entries;
  size_t start = 0;
  for (size_t i = 0; i < trimmed.size();) {
    if (!is_break(trimmed[i])) {
      ++i;
      continue;
    }
    size_t j = i;
    while (j < trimmed.size() && is_break(trimmed[j])) ++j;
    if (autoStoppedCallLabelAt(trimmed, j)) {
      entries.push_back(trimmed.substr(start, i - start));
      start = j;
      i = j;
    } else {
      i = j;
    }
  }
  entries.push_back(trimmed.substr(start));
  std::wstring joined;
  for (std::wstring_view entry : entries) {
    if (autoStoppedCallLabelAt(entry, 0)) {
      size_t colon = 5;
      while (colon < entry.size() && entry[colon] >= L'0' && entry[colon] <= L'9') ++colon;
      entry.remove_prefix(colon + 1);
    }
    const std::wstring part = normalizeAutoReviewReason(entry);
    if (part.empty()) continue;
    if (!joined.empty()) joined += L"; ";
    joined += part;
  }
  return joined;
}

// 盾牌旁短标签（单工具行摘要位与旧日志兜底共用）
inline std::wstring autoDenialShortLabel(const AppController& ctrl, AutoDenialKind kind) {
  switch (kind) {
    case AutoDenialKind::Denied: return std::wstring(ctrl.tr(L"自动审核已拦截", L"Denied by auto-review"));
    case AutoDenialKind::Stopped:
      return std::wstring(ctrl.tr(L"已停止：同回复其他调用被拒", L"Stopped: another call was denied"));
    case AutoDenialKind::UserRejected: return std::wstring(ctrl.tr(L"用户已拒绝", L"Rejected by user"));
    case AutoDenialKind::Failed: return std::wstring(ctrl.tr(L"审查失败", L"Auto review failed"));
    case AutoDenialKind::Unavailable:
      return std::wstring(ctrl.tr(L"自动审核不可用", L"Auto review unavailable"));
    case AutoDenialKind::None: break;
  }
  return {};
}

// 展开 OUT 的本地化「工具未执行」文案；replacement 只替换 {reason}/{cause} 占位，不再经 tr。
inline std::wstring autoDenialOutput(const AppController& ctrl, const ChatDisplayItem& item) {
  const AutoDenialKind kind = autoDenialKindOf(item);
  if (kind == AutoDenialKind::None) return {};
  auto replace_placeholder = [](std::wstring text, std::wstring_view placeholder, const std::wstring& value) {
    if (const auto pos = text.find(placeholder); pos != std::wstring::npos) {
      text.replace(pos, placeholder.size(), value);
    }
    return text;
  };
  const std::wstring fallback_reason(ctrl.tr(L"自动模式未授权此次操作", L"Auto mode did not authorize this action"));
  const std::wstring fallback_cause(ctrl.tr(L"原因未知", L"Unknown cause"));
  if (kind == AutoDenialKind::Denied) {
    std::wstring reason = normalizeAutoReviewReason(item.tool_error_reason);
    if (reason.empty()) reason = fallback_reason;
    const std::wstring tpl(ctrl.tr(L"工具未执行。原因：{reason}", L"Tool was not executed. Reason: {reason}"));
    return replace_placeholder(tpl, L"{reason}", reason);
  }
  if (kind == AutoDenialKind::Stopped) {
    const std::wstring reason = normalizeStoppedReason(item.tool_error_reason);
    if (reason.empty()) {
      return std::wstring(ctrl.tr(
          L"自动模式允许了此调用，但拒绝了同一回复中的其他调用，因此工具未执行。",
          L"Auto mode allowed this call but rejected another call in the same response, so the tool was not executed."));
    }
    const std::wstring tpl(ctrl.tr(
        L"自动模式允许了此调用，但拒绝了同一回复中的其他调用，因此工具未执行。{reason}",
        L"Auto mode allowed this call but rejected another call in the same response, so the tool was not executed. {reason}"));
    return replace_placeholder(tpl, L"{reason}", reason);
  }
  if (kind == AutoDenialKind::Unavailable) {
    return std::wstring(ctrl.tr(L"自动模式不可用，因此此调用未执行。",
                                L"Auto mode is not available, so this call was not executed."));
  }
  std::wstring cause = normalizeAutoReviewReason(item.tool_error_reason);
  if (cause.empty()) cause = fallback_cause;
  const std::wstring tpl = kind == AutoDenialKind::UserRejected
      ? std::wstring(ctrl.tr(
            L"自动授权无法运行，用户拒绝了此调用，因此工具未执行。原因：{cause}",
            L"Auto authorization couldn't run and the user rejected this call, so the tool was not executed. Cause: {cause}"))
      : std::wstring(ctrl.tr(
            L"自动授权无法检查此调用，因此工具未执行。原因：{cause}",
            L"Auto authorization couldn't check this call, so the tool was not executed. Cause: {cause}"));
  return replace_placeholder(tpl, L"{cause}", cause);
}

}  // namespace dsh::ui
