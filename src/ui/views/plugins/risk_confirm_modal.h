#pragma once

#include "el/ui.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <string>

namespace dsh::ui {

struct RiskConfirmModalProps {
  bool open = false;
  bool busy = false;
  std::wstring title;
  std::wstring body;
  std::wstring acknowledge_label;
  std::wstring cancel_label;
  std::wstring confirm_label;
  std::function<void()> on_cancel;
  std::function<void()> on_confirm;
};

// 通用高风险操作二次确认弹窗（对齐原版 RiskConfirmation.tsx：警告标题、14×14 必选确认勾选与宽门控主按钮）
void renderRiskConfirmModal(const RiskConfirmModalProps& props,
                            const DshPalette& pal,
                            el::ui::MemoCallSite site = el::ui::MemoCallSite::current());

}  // namespace dsh::ui
