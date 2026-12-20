#pragma once

#include "ui/theme/dsh_theme.h"

#include <string_view>

namespace dsh::ui {

// 判断插件是否内置 2× 功能预览图（官方连接器、自动电脑操作及实验性插件）
bool hasConnectorPreviewImage(std::string_view plugin_id) noexcept;

// 按 (plugin_id, english) 懒解码并渲染 640:300 比例 2× PNG 预览图（内置 2 槽 LRU 预算保护）；
// max_width > 0 时限制最大宽度，<= 0 时铺满容器宽度（无界容器按 960px 兜底）
void renderConnectorPreviewImage(std::string_view plugin_id,
                                 bool english,
                                 const DshPalette& pal,
                                 float max_width = 640.f);

// 主动释放全部已缓存的连接器预览位图，立即归还 ImageStore 32 MiB 共享预算
void releaseAllConnectorPreviewImages();

}  // namespace dsh::ui
