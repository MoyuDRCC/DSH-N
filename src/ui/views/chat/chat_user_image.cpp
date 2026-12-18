#include "ui/views/chat/chat_user_image.h"

#include "ui/state/app_controller.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/native_file_drag.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace dsh::ui {

namespace {

constexpr float kSingleLongEdge = 240.f;
constexpr float kSingleMinEdge = 44.f;
constexpr float kTileEdge = 64.f;
constexpr float kMinSingleRatio = 0.25f;
constexpr float kMaxSingleRatio = 4.f;
constexpr float kImageRadius = 20.f;
constexpr float kImageBorder = 0.5f;
constexpr float kMaxAnchoredCropSpan = 4096.f;  // 与位图解码单边上限一致，避免极端比例生成超大布局节点

enum class CropMode : uint8_t { Center, FromTop, FromLeft };

struct UserImageLayout {
  float frame_w = kSingleLongEdge;
  float frame_h = kSingleLongEdge;
  float inner_w = kSingleLongEdge;
  float inner_h = kSingleLongEdge;
  CropMode crop = CropMode::Center;
};

// 原版 singleFit：比例先夹到 [0.25, 4]，按长边 240 得到框；再按原图尺寸限制为不放大。
// 极宽图 object-position: left center，极高图 center top，普通比例则居中填满。
UserImageLayout resolveUserImageLayout(int width, int height, bool compact) noexcept {
  if (compact) return {kTileEdge, kTileEdge, kTileEdge, kTileEdge, CropMode::Center};
  // 原版未知预览尺寸按 240 方框裁切；DSH-N 的历史记录缺少尺寸时也沿用该回退。
  if (width <= 1 || height <= 1) {
    return {kSingleLongEdge, kSingleLongEdge, kSingleLongEdge, kSingleLongEdge, CropMode::Center};
  }
  const double natural = static_cast<double>(width) / static_cast<double>(height);
  const double ratio = std::clamp(natural, static_cast<double>(kMinSingleRatio),
                                  static_cast<double>(kMaxSingleRatio));
  const double box_w = ratio >= 1.0 ? kSingleLongEdge : kSingleLongEdge * ratio;
  const double box_h = ratio >= 1.0 ? kSingleLongEdge / ratio : kSingleLongEdge;
  const double scale = std::min({1.0, static_cast<double>(width) / box_w,
                                 static_cast<double>(height) / box_h});
  // CSS 的 inline 宽高之外还有 min-width/min-height: 44px，小图也保持可点击的 44px 画框。
  const float fit_w = static_cast<float>(std::max(1.0, std::round(box_w * scale)));
  const float fit_h = static_cast<float>(std::max(1.0, std::round(box_h * scale)));
  const float frame_w = std::max(kSingleMinEdge, fit_w);
  const float frame_h = std::max(kSingleMinEdge, fit_h);
  if (natural < kMinSingleRatio) {
    // 极高图：保持框宽，按原比例把图拉长后从顶部裁切，避免缩放成细线。
    const float inner_h = frame_w / static_cast<float>(natural);
    if (inner_h <= kMaxAnchoredCropSpan) return {frame_w, frame_h, frame_w, inner_h, CropMode::FromTop};
  }
  if (natural > kMaxSingleRatio) {
    // 极宽图：保持框高，按原比例把图拉宽后从左侧裁切。
    const float inner_w = frame_h * static_cast<float>(natural);
    if (inner_w <= kMaxAnchoredCropSpan) return {frame_w, frame_h, inner_w, frame_h, CropMode::FromLeft};
  }
  // 普通比例或超出解码上限的极端图：交给 ImageFit::Cover 在画框内居中裁切。
  return {frame_w, frame_h, frame_w, frame_h, CropMode::Center};
}

}  // namespace

void renderUserMessageImage(const std::shared_ptr<AppController>& ctrl,
                            const DshPalette& pal,
                            const UserMessageImage& image,
                            const UserImagePresentation& presentation) {
  if (!ctrl || image.local_path.empty()) return;
  const UserImageLayout layout = resolveUserImageLayout(image.width, image.height, presentation.compact);
  const std::wstring path(image.local_path);
  const std::wstring name =
      image.file_name.empty() ? std::wstring(ctrl->tr(L"图片", L"Image")) : std::wstring(image.file_name);

  // 拖拽起点保存在当前图片节点内；松开或开始原生拖拽后立即撤销，避免普通点击误触拖拽。
  auto drag_armed = el::ui::UseState(false);
  auto drag_press = el::ui::UseState(el::Point{});
  el::EventFn drag_handler = [path, name, drag_armed, drag_press](el::Event& ev) mutable {
    if (ev.type == el::EventType::PointerDown && ev.button == 0) {
      drag_press.set(ev.pos);
      drag_armed.set(true);
      return false;
    }
    if (ev.type == el::EventType::PointerLeave) {
      drag_armed.set(false);
      return false;
    }
    if (ev.type == el::EventType::PointerMove && drag_armed.peek()) {
      const el::Point start = drag_press.peek();
      if (exceedsSystemDragThreshold(ev.pos.x - start.x, ev.pos.y - start.y)) {
        drag_armed.set(false);
        (void)startNativeFileDrag(path, name);
        return true;
      }
    }
    if (ev.type == el::EventType::PointerUp && ev.button == 0) drag_armed.set(false);
    return false;
  };

  el::ui::ImageProps img;
  img.src = path;
  img.fit = el::ui::ImageFit::Cover;
  img.alt = name;
  img.previewList = presentation.previews;
  img.initialIndex = presentation.preview_index;
  img.hideOnClickModal = true;

  std::vector<el::ui::ContextMenuItem> items = {
      {L"copy_img", std::wstring(ctrl->tr(L"复制图片", L"Copy image")), L"copy"},
      {L"save_img", std::wstring(ctrl->tr(L"图片另存为…", L"Save image as…")), L"download"},
      {L"reveal_img", std::wstring(ctrl->tr(L"在资源管理器中显示", L"Reveal in Explorer")), L"folder", {}, false, true},
  };
  el::ui::ContextMenuProps menu;
  menu.items = &items;
  menu.minWidth = 180.f;
  menu.onCommand = [ctrl, path](const std::wstring& command) {
    if (command == L"copy_img") ctrl->copyImageToClipboard(path);
    else if (command == L"save_img") ctrl->saveImageAsDialog(path);
    else if (command == L"reveal_img") ctrl->revealPathInFileManager(path);
  };

  el::ui::ContextMenu(menu, [&]() {
    const el::Modifier frame_mod =
        el::Mod().fixedWidth(layout.frame_w).fixedHeight(layout.frame_h)
            .radius(kImageRadius).clipContent(true).cursorShape(el::CursorShape::ZoomIn);
    el::ui::Stack(frame_mod, drag_handler, [&]() {
      if (layout.crop != CropMode::Center) {
        // 极端比例：外层固定裁切框，内层图片按原始比例超出框体，Row 从起点排布实现顶部/左侧对齐。
        el::ui::Row(el::Mod().fixedWidth(layout.frame_w).fixedHeight(layout.frame_h).alignItems(el::Align::Start), [&]() {
          el::ui::Image(img, el::Mod().fixedWidth(layout.inner_w).fixedHeight(layout.inner_h)
                                   .background(pal.bg_hover).cursorShape(el::CursorShape::ZoomIn));
        });
      } else {
        el::ui::Image(img, el::Mod().fixedWidth(layout.frame_w).fixedHeight(layout.frame_h)
                                 .background(pal.bg_hover).cursorShape(el::CursorShape::ZoomIn));
      }
      // 通用描边在子内容之前绘制，会被铺满的图片盖住；用不参与命中的 PaintBox 在图片上再描一圈。
      el::ui::PaintBoxProps border;
      const el::Color border_color = pal.border_image;
      border.paint = [border_color](el::Canvas& canvas, const el::Rect& rect) {
        // Canvas 的内部描边会自行向内收半个线宽，整条 0.5px 都落在画框内，无需再缩放矩形。
        canvas.strokeRoundRect(rect, kImageRadius, border_color, kImageBorder);
      };
      el::ui::PaintBox(border, el::Mod().fixedWidth(layout.frame_w).fixedHeight(layout.frame_h));
    });
  });
}

}  // namespace dsh::ui
