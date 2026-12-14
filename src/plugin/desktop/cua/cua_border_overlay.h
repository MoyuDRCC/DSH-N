#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

namespace dsh::plugin::cua {

// 校验目标窗口是否满足反馈展示条件（可见、未最小化、未 DWM Cloak 且物理尺寸 >= 80 * scale）
bool canShowCuaFeedback(uintptr_t target_hwnd) noexcept;

// Computer Use 目标窗口原生钴蓝发光边框覆层：
// - 支持按 HWND 维护多目标独立表面与按 session_id 归属计数的 60s 持有 / 1.0s 淡出状态机
// - 覆层窗仅相对紧贴目标窗口正上方（PlaceAbove），启用 WDA_EXCLUDEFROMCAPTURE 绝不污染截屏
// - 自托管按目标 PID 作用域的 SetWinEventHook（销毁/移动/遮蔽/最小化/前景）与单定时器唤醒，无常驻轮询
// - 同时响应配置项 block_animations 与系统 SPI_GETCLIENTAREAANIMATION 减少动态效果切换
class CuaBorderOverlay {
public:
  CuaBorderOverlay();
  ~CuaBorderOverlay();

  CuaBorderOverlay(const CuaBorderOverlay&) = delete;
  CuaBorderOverlay& operator=(const CuaBorderOverlay&) = delete;

  // 同步 block_animations 减动偏好（静态呈现边框，取消扫光入场与淡出动画）
  void setReducedMotion(bool reduced);

  // 为目标窗口点亮或续期高亮边框（按 session_id 记录归属，同窗口续期 60s 而不重播入场）
  void showForWindow(uintptr_t target_hwnd, std::string_view session_id = {});

  // 释放指定会话持有的所有边框归属（若无其他会话持有则触发 1.0s 淡出或减动即刻隐藏）
  void clearSession(std::string_view session_id);

  // 目标窗口关闭或被外部终止时触发淡出/销毁
  void fadeOutIfTarget(uintptr_t target_hwnd);
  void hideImmediate();
  void shutdown();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace dsh::plugin::cua
