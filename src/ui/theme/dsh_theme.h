#pragma once

#include "el/ui.h"
#include "ui/theme/dsh_icons.h"

#include <string>
#include <string_view>

namespace dsh::ui {

// 精确对齐原版 DeepSeek Harness (ui-theme/src/styles/design-platform.css) 明暗双套色板
struct DshPalette {
  el::Color bg_canvas;            // 主画布底色 (--dsw-alias-bg-base: #FFFFFF / #151517)
  el::Color bg_sidebar;           // 侧边栏与 Windows 标题栏底色 (--dsw-specific-sidebar-fill: #F9FAFB / #1B1B1C)
  el::Color bg_surface;           // Layer 1 浮层/卡片底色 (--dsw-alias-bg-layer-1: #FFFFFF / #232324)
  el::Color bg_elevated;          // Layer 2 输入框/弹窗底色 (--dsw-alias-bg-layer-2: #FFFFFF / #2C2C2E)
  el::Color bg_elevated_btn;      // 抬起胶囊按钮底色 (--dsw-alias-button-elevated-fill: #FFFFFF / #43454A)
  el::Color bg_elevated_btn_hover;// 抬起按钮悬停底色 (--dsw-alias-button-floating-hover: #F1F3F5 / #353638)
  el::Color bg_subtle;            // 轻底色/代码块 (--dsw-alias-markdown-code-block: #F9FAFB / #1B1B1C)
  el::Color bg_module_platform;   // 设置编辑模块底色 (--dsw-alias-bg-module-platform: #F5F6F7 / #353638)
  el::Color bg_card_fill;         // 交付卡片底色 (--dsw-alias-card-fill: #FAFAFA / #212123)
  el::Color bg_card_fill_hover;   // 交付卡片悬停底色 (--dsw-alias-card-fill-hover: #F5F5F5 / #292929)
  el::Color bg_card_tile;         // 卡片图标瓦片底色 (--dsw-alias-card-tile-fill)
  el::Color bg_hover;             // 交互悬停淡底 (--dsw-alias-interactive-bg-hover)
  el::Color bg_active;            // 交互激活淡底 (--dsw-alias-interactive-bg-active)
  el::Color bg_skeleton;          // 骨架屏占位条底色 (--dsw-alias-skeleton: 4% 黑 / 8% 白)
  el::Color bg_user_bubble;       // 用户消息气泡 (--dsw-specific-bubble: #EDF3FE / #2C2C2E)
  el::Color bg_preview_badge;     // 预览版/业务徽章底色 (--dsw-alias-state-business-tertiary)
  el::Color text_preview_badge;   // 预览版/业务徽章字色 (--dsw-alias-label-primary-bluish)
  el::Color border_l1;            // 极淡卡片边框 (--dsw-alias-border-l1)
  el::Color border_hairline;      // 分割线/输入框边框 (--dsw-alias-border-l2)
  el::Color border_card;          // 卡片/按钮轻描边 (--dsw-alias-border-l3)
  el::Color border_l4;            // 面板外分隔/强调边框 (--dsw-alias-border-l4)
  el::Color accent;               // DeepSeek 业务品牌蓝 (--dsw-alias-state-business-primary: #4176E6 / #7AAAFF)
  el::Color accent_hover;         // 品牌蓝悬停态 (--dsw-alias-button-info-hover)
  el::Color accent_soft;          // 品牌淡底
  el::Color text_primary;         // 主文本 (--dsw-alias-label-primary: #0F1115 / #F9FAFB)
  el::Color text_secondary;       // 次级文本 (--dsw-alias-label-secondary: #61666B / #CFD3D6)
  el::Color text_tertiary;        // 三级说明/时间戳 (--dsw-alias-label-tertiary: #81858C / #ADB2B8)
  el::Color text_muted;           // 弱提示/占位字色 (--dsw-alias-label-caption: #ADB2B8 / #81858C)
  el::Color guide_hero;           // 右侧引导页水印指南针色 (--dsw-specific-guide-hero)
  el::Color success;              // 成功/新增绿 (--dsw-alias-state-success-primary)
  el::Color done_dot;             // 列表已完成未读绿 (--dsw-alias-state-success-primary)
  el::Color hovercard_done_dot;   // HoverCard 已完成紫 (--dsw-alias-hovercard-state-done: #A78BFA)
  el::Color danger;               // 错误/删除红 (--dsw-alias-state-error-primary)
  el::Color warning;              // 警示琥珀 (--dsw-alias-state-warn-primary)
  el::Color diff_add_bg;          // 内联 Diff 新增行底色 (--dsw-alias-code-diff-added)
  el::Color diff_del_bg;          // 内联 Diff 删除行底色 (--dsw-alias-code-diff-deleted)
  el::Color file_diff_add_bg;     // 文件审查 Diff 新增行底色 (--dsw-alias-file-diff-added-bg)
  el::Color file_diff_add_marker; // 文件审查 Diff 左侧 3px 新增色条 (--dsw-alias-file-diff-added-marker)
  el::Color file_diff_del_bg;     // 文件审查 Diff 删除行底色 (--dsw-alias-file-diff-deleted-bg)
  el::Color file_diff_del_marker; // 文件审查 Diff 左侧 3px 删除色条 (--dsw-alias-file-diff-deleted-marker)
  el::Color btn_primary_fill;     // 高对比主按钮底色 (--dsw-alias-button-primary-fill: #0F1115 / #F9FAFB)
  el::Color btn_primary_fg;       // 高对比主按钮字色 (--dsw-alias-label-primary-foreground: #FFFFFF / #0F1115)
  el::Color btn_primary_hover;    // 高对比主按钮悬停 (--dsw-alias-button-primary-hover: #43454A / #EBEEF2)
  el::Color hover_danger;         // 危险悬停淡红底 (--dsw-alias-interactive-bg-hover-danger)
  el::Color nav_active_bg;        // 设置导航选中底色 (--dsw-specific-sidebar-nav-item-active: #EBEEF2 / #43454A)
  el::Color border_selected;      // 选中卡片描边 (--dsw-alias-border-selected: #ADB2B8)
  el::Color switch_thumb_off;     // Switch 关闭态滑块色 (--dsw-alias-switch-thumb: #FFFFFF / #ADB2B8)
  el::Color border_image;         // 图片缩略图细描边 (--dsw-alias-border-l2-darkmode-thin)
};

// 规范化逗号分隔的字体列表，并提取首个可用字体族名
std::string normalizeFontFamilyList(std::string_view raw);
std::string extractPrimaryFontFamily(std::string_view raw);

const DshPalette& dshPalette(bool dark) noexcept;
// 深色悬浮详情卡片与悬浮 Toast 专用高对比文本 Token（对齐原版 --dsw-alias-hovercard-label-* / --dsw-alias-toast-action）
el::TokenId hoverCardSecondaryToken();
el::TokenId hoverCardTertiaryToken();
el::TokenId hoverCardActionToken();
// 执行步骤语义文本 Token（对齐原版 --dsw-alias-state-warn-label 与 --dsw-alias-label-caption）
el::TokenId warnLabelToken();
el::TokenId captionLabelToken();
// 高对比主按钮前景文本 Token（与 DshPalette::btn_primary_fg 保持一致）
el::TokenId primaryButtonFgToken();
// 执行步骤柔和流光高亮色（对齐原版 --dsw-alias-label-shimmer：浅色混 30% 黑，深色混 45% 白）
el::Color subtleShimmerHighlight(el::Color base, bool dark) noexcept;
void applyDshThemeTokens(bool dark,
                         std::string_view text_font_family = {},
                         std::string_view code_font_family = {});

}  // namespace dsh::ui
