#pragma once

#include "el/ui.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::ui {

// 单调时钟毫秒戳（供悬浮窗动画回弹与淡出计时共用，不受系统校时影响）
inline int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// 按 ImageFit::Contain 语义在容器尺寸 (box_w, box_h) 中计算内接内容矩形（相对容器左上角）
el::Rect computeContainRectForSize(int frame_w, int frame_h, float box_w, float box_h) noexcept;
el::Rect computeContainRectForAspect(double frame_aspect, float box_w, float box_h) noexcept;

// 查询当前物理主鼠标按键是否按下（Windows 下尊重系统左手鼠标 SM_SWAPBUTTON 设置）
bool isPrimaryMouseButtonDown() noexcept;

#ifdef _WIN32

struct GdiCaptureFrame {
  int width = 0;
  int height = 0;
  uint64_t hash = 0;
  bool changed = false;
  std::vector<uint8_t> rgba;
};

// 查询指定窗口所在显示器的工作区矩形（多屏安全，绝不硬编码主屏）
RECT monitorWorkAreaForWindow(HWND hwnd) noexcept;

// 查询窗口 Per-Monitor DPI 缩放比与 DIP→物理像素换算
float dpiScaleForWindow(HWND hwnd) noexcept;
int scaleDipToPx(HWND hwnd, int dip) noexcept;

// 安全捕获目标 HWND 并缩放至 <= max_edge_px 长边的 RGBA8888 缓冲（静态帧按采样哈希跳过整帧转换）
bool captureWindowRgba(HWND target_hwnd,
                       int max_edge_px,
                       GdiCaptureFrame& out,
                       uint64_t prev_hash,
                       bool force_convert);

// Win32 UTF-8 剪贴板读写辅助（供沙盒剪贴板推拉与配置页复制命令共用）
void copyUtf8ToWinClipboard(std::string_view utf8);
std::string readUtf8FromWinClipboard();

#endif

}  // namespace dsh::ui
