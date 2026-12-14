#pragma once

#include <string_view>

namespace dsh::ui {

// 判断指针位移是否越过系统原生拖拽判定阈值（SM_CXDRAG / SM_CYDRAG）
bool exceedsSystemDragThreshold(float dx, float dy) noexcept;

// 对本地文件发起原生 OLE 文件拖出（CF_HDROP）；若提供 preferred_name 且与源文件基名不同，则以友好文件名暂存后拖出
bool startNativeFileDrag(std::wstring_view file_path, std::wstring_view preferred_name = {});

}  // namespace dsh::ui
