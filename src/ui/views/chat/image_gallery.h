#pragma once

#include "ui/model/chat_models.h"
#include "ui/views/chat/chat_views.h"
#include "ui/widgets/view_common.h"

#include <memory>
#include <vector>

namespace dsh::ui {

// 顶层工具卡与 PTC 子调用共用的 read_image 多图画廊；调用方负责先解析全部持久附件。
void renderReadImageGallery(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            const std::vector<ToolImageRef>& images,
                            const std::vector<std::wstring>& urls,
                            const std::vector<std::wstring>& preview_urls);

}  // namespace dsh::ui
