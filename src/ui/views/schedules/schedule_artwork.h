#pragma once

#include "el/ui.h"

#include <string_view>

namespace dsh::ui {

// 原版推荐图标砖背景色 (--dsw-alias-illustration-background)
el::Color scheduleIllustrationBg(bool dark) noexcept;

// 渲染原版 110×110 空态文档+时钟插画（明暗双主题精确配色）
void renderScheduleEmptyIllustration(bool dark, float size = 110.f);

// 渲染 8 个官方推荐模板的 20×20 专属双层矢量图标（主形 16% 品牌蓝填充 + 1.25px 品牌蓝描边）
void renderScheduleRecommendationGlyph(std::string_view rec_id, float size, el::Color accent);

}  // namespace dsh::ui
