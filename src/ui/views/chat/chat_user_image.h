#pragma once

#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

namespace dsh::ui {

class AppController;
struct DshPalette;

struct UserMessageImage {
  std::wstring_view local_path;
  std::wstring_view file_name;
  int width = 0;
  int height = 0;
};

struct UserImagePresentation {
  bool compact = false;
  const std::vector<std::wstring>* previews = nullptr;
  size_t preview_index = 0;
};

// 绘制聊天区用户消息或待注入插话中的单张图片（对齐原版 MessageImage / ImageGallery）。
// compact 为 true 时渲染 64px 方砖；否则按单图规则限制长边 240px、比例 [0.25, 4]、不放大且画框至少 44px。
// previews 为空时不启用点击大图；非空时 preview_index 指向当前图在原列表中的位置。
void renderUserMessageImage(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            const UserMessageImage& image,
                            const UserImagePresentation& presentation);

}  // namespace dsh::ui
