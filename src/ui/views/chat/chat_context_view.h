#pragma once

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"

#include <el/widgets/markdown.h>

#include <functional>
#include <memory>
#include <string_view>

namespace dsh::ui {

// 构造流式/落盘助手正文与方案预览共用的 MarkdownProps（保证流式→落盘零样式跳变）
el::ui::MarkdownProps buildChatMarkdownProps(
    const std::shared_ptr<AppController>& ctrl,
    std::wstring_view markdown,
    float body_fs,
    int active_turn,
    bool streaming,
    std::function<void(std::wstring_view, std::wstring_view)> on_image_click = {},
    std::function<void(std::wstring_view, el::Point)> on_link_context_menu = {},
    std::function<void(const el::ui::MarkdownSelection&)> on_selection_change = {});

// 结构化上下文注入行（完整支持 instructions / catalog / snapshot / notice / relay / recall / tool-update / opaque）
void renderContextInjectionItem(const std::shared_ptr<AppController>& ctrl,
                                const ChatDisplayItem& item,
                                const DshPalette& pal,
                                float body_fs,
                                float secondary_fs);

// 对话中段系统提示词增量更新行
void renderSystemPromptItem(const std::shared_ptr<AppController>& ctrl,
                            const ChatDisplayItem& item,
                            const DshPalette& pal,
                            float body_fs,
                            float secondary_fs);

}  // namespace dsh::ui
