#pragma once

#include "el/ui.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

// 轻量文本渲染辅助（统一字号、字重与单行省略）
void renderScheduleText(std::wstring_view text,
                        float size,
                        int weight,
                        el::TokenId color_tok,
                        el::Modifier mod = {},
                        bool single_line = true,
                        el::TokenId font_tok = el::Tk::kFontBase);

struct RuleSelectOption {
  std::string value;
  std::wstring label;
  std::wstring description;  // 非空时渲染双行说明菜单项（如投递目标/工作区路径）
  bool disabled = false;
};

// 全行可点击下拉选择行（对齐原版 RuleSelect：左标签、右悬停药丸值 + 旋转箭头）
void renderRuleSelectRow(uint64_t key,
                         const DshPalette& pal,
                         std::wstring_view label,
                         std::wstring_view display_value,
                         const std::string& current_value,
                         const std::vector<RuleSelectOption>& options,
                         float menu_width,
                         bool disabled,
                         std::function<void(std::string)> on_select);

// 紧凑模块底色数字步进器（对齐原版 RuleStepper：悬停/聚焦显隐右侧上下微调箭头）
void renderRuleStepper(uint64_t key,
                       const DshPalette& pal,
                       int value,
                       int min_val,
                       int max_val,
                       std::wstring_view suffix,
                       bool disabled,
                       std::function<void(int)> on_change);

// 周一至周日七钮多选条（对齐原版 WeekdayRow：至少保留 1 天选中）
void renderWeekdayRow(const DshPalette& pal,
                      const std::vector<int>& selected_days,
                      bool en,
                      bool disabled,
                      std::function<void(std::vector<int>)> on_change);

// 232px 锚定月历选择器（对齐原版 DatePicker：周一为首列、今日发丝环、选中高亮）
void renderDatePickerChip(uint64_t key,
                          const DshPalette& pal,
                          const std::string& value_ymd,
                          bool en,
                          bool disabled,
                          std::function<void(std::string)> on_change);

// 双列/三列滚轮式时刻选择器（对齐原版 ClockPicker：HH:MM 或 HH:MM:SS，每列 52px × 最大 216px）
void renderClockPickerChip(uint64_t key,
                           const DshPalette& pal,
                           const std::string& value_hms,
                           bool show_seconds,
                           bool en,
                           bool disabled,
                           std::function<void(std::string)> on_change);

// 可搜索 IANA 时区选择行（对齐原版 TimeZonePicker：顶部搜索 + 最近使用分组 + UTC 偏移展示）
void renderTimeZonePickerRow(uint64_t key,
                             const std::shared_ptr<AppController>& ctrl,
                             const DshPalette& pal,
                             const std::string& current_tz,
                             bool disabled,
                             std::function<void(std::string)> on_select);

}  // namespace dsh::ui
