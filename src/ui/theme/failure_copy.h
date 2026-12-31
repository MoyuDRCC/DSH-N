#pragma once

#include "base/utf.h"

#include <string>
#include <string_view>

namespace dsh::ui {

// 单个稳定失败码的本地化文案规则（对齐上游 FAILURE_RULES；DSH-N 保留 ACCOUNT_EXPIRED 与 INTERRUPTED 文案）。
struct FailureCopyRule {
  const wchar_t* cause_zh;
  const wchar_t* cause_en;
  const wchar_t* action_zh;  // nullptr 表示原因已完整，不再追加下一步
  const wchar_t* action_en;
  bool diagnostic;           // 是否允许展示原始诊断；false 的码绝不显示原文，避免回显凭据
};

// 按稳定失败码查表：未知码按 internal；HTTP_<数字> 命中状态模板并通过 http_status 回填状态码。
const FailureCopyRule& failureCopyRule(std::string_view code, std::string_view* http_status = nullptr) noexcept;

// 按界面语言连接原因与下一步：中文用逗号、日文用句号、其余语言用英文句读。
inline std::wstring failureCopyJoin(std::wstring cause, std::wstring action, std::string_view language) {
  if (language.starts_with("zh")) return cause + L"，" + action;
  if (language.starts_with("ja")) return cause + L"。" + action;
  return cause + L". " + action + L".";
}

// 用调用方翻译函数按表渲染「原因 + 下一步」；传入翻译函数的必须是表内 zh/en 原文，不是成品文案。
template <typename Tr>
std::wstring failureCopyWithTr(Tr&& tr, std::string_view code, std::string_view language) {
  std::string_view status;
  const FailureCopyRule& rule = failureCopyRule(code, &status);
  std::wstring cause(tr(rule.cause_zh, rule.cause_en));
  if (!status.empty()) {
    const std::wstring placeholder = L"{status}";
    if (const auto pos = cause.find(placeholder); pos != std::wstring::npos) {
      cause.replace(pos, placeholder.size(), utf::utf8ToWide(status));
    }
  }
  if (rule.action_zh == nullptr) return cause;
  std::wstring action(tr(rule.action_zh, rule.action_en));
  return failureCopyJoin(std::move(cause), std::move(action), language);
}

// 固定 zh/en 渲染（投影层 formatFailureMessage 复用，不经界面 tr）。
std::wstring formatFailureCopyText(std::string_view code, bool english);

}  // namespace dsh::ui
