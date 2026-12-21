#pragma once

#include "el/ui.h"
#include "ui/surface/slot_surface.h"

#include <functional>
#include <memory>

namespace dsh::ui {

// 首切片的 host 入口示例：组装原生 SlotBroker 演示槽位、独立 WebView2 Surface 与可渲染宿主视图。
std::shared_ptr<SlotBroker> createSlotSurfaceDemoBroker();
std::shared_ptr<SlotSurface> createSlotSurfaceDemo(
    std::function<void(const nlohmann::json&)> on_intent = {});

// 任意 Elcpp 视图可直接调用：在给定区域嵌入独立 WebView2 React Surface。
// 注意：React DOM 只能占这个 NativeWebView 矩形；与主 UI 像素级融合留给后续布局迁移。
void renderSlotSurfaceDemo(const std::shared_ptr<SlotSurface>& surface,
                           el::Modifier mod = {});

}  // namespace dsh::ui
