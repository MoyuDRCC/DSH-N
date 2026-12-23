#include "plugin/desktop/cua/cua_coord_tracker.h"
#include "plugin/desktop/cua/cua_types.h"

#include <algorithm>
#include <cmath>

namespace dsh::plugin::cua {

std::string CuaCoordTracker::makeKey(std::string_view session_id, std::string_view window_id) {
  return std::string(session_id) + "|" + std::string(window_id);
}

void CuaCoordTracker::observeWindow(std::string_view session_id, const CuaWindowInfo& win) {
  std::scoped_lock lk(mu_);
  const std::string key = makeKey(session_id, win.window_id);
  auto it = frames_.find(key);
  // 若仅发生窗口平移而宽高与 DPI 均未变，保留既有截图缩放基准以支持平移动作自动跟随
  if (it != frames_.end() && it->second.width == win.width && it->second.height == win.height &&
      it->second.dpi == win.dpi) {
    it->second.left = win.left;
    it->second.top = win.top;
    return;
  }
  // 窗口发生尺寸或 DPI 变更时重置参考帧，清除失效截图基准以强制后续重新截屏防误点
  CuaCoordFrame f;
  f.window_id = win.window_id;
  f.left = win.left;
  f.top = win.top;
  f.width = win.width;
  f.height = win.height;
  f.dpi = win.dpi;
  frames_[key] = f;
}

void CuaCoordTracker::recordScreenshot(std::string_view session_id, const CuaWindowInfo& win, int img_w, int img_h) {
  // 记录最新截图对应的窗口几何、DPI 与图像像素宽高，供后续截图像素坐标映射使用
  std::scoped_lock lk(mu_);
  CuaCoordFrame f;
  f.window_id = win.window_id;
  f.left = win.left;
  f.top = win.top;
  f.width = win.width;
  f.height = win.height;
  f.dpi = win.dpi;
  f.has_image = (img_w > 0 && img_h > 0);
  f.img_w = img_w;
  f.img_h = img_h;
  frames_[makeKey(session_id, win.window_id)] = f;
}

Result<std::pair<int, int>> CuaCoordTracker::mapToDesktopPixel(std::string_view session_id,
                                                               const CuaWindowInfo& live_win,
                                                               double x,
                                                               double y,
                                                               bool relative) const {
  if (live_win.width <= 0 || live_win.height <= 0) {
    return Error::make(ErrorDomain::Tool, "WINDOW_MINIMIZED", "Target window has empty bounds");
  }
  // 模式 1：窗口千分比相对坐标 [0..999] 直接线性映射到实时窗口矩形，无需先截屏
  if (relative) {
    if (x < 0.0 || x >= 1000.0 || y < 0.0 || y >= 1000.0) {
      return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                         "Relative coordinates must be in [0, 999]");
    }
    const int lx = std::clamp<int>(static_cast<int>(std::lround((x / 1000.0) * live_win.width)), 0, live_win.width - 1);
    const int ly = std::clamp<int>(static_cast<int>(std::lround((y / 1000.0) * live_win.height)), 0, live_win.height - 1);
    return std::make_pair(live_win.left + lx, live_win.top + ly);
  }

  // 模式 2：截图像素坐标映射，严格校验窗口宽高与 DPI 与截屏时刻一致（防 TOCTOU 错位点击）
  std::scoped_lock lk(mu_);
  auto it = frames_.find(makeKey(session_id, live_win.window_id));
  if (it == frames_.end() || !it->second.has_image || it->second.img_w <= 0 || it->second.img_h <= 0) {
    return Error::make(ErrorDomain::Tool, "SCREENSHOT_REQUIRED",
                       "Take a screenshot of this window first, or pass relative=true (0..999) or element_id");
  }
  const auto& f = it->second;
  if (f.width != live_win.width || f.height != live_win.height || f.dpi != live_win.dpi) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "Window size or DPI changed since last screenshot; take a fresh screenshot first");
  }
  if (x < 0.0 || x >= static_cast<double>(f.img_w) || y < 0.0 || y >= static_cast<double>(f.img_h)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                       "Coordinates (" + std::to_string(static_cast<int>(x)) + "," +
                           std::to_string(static_cast<int>(y)) + ") out of screenshot bounds (" +
                           std::to_string(f.img_w) + "x" + std::to_string(f.img_h) + ")");
  }
  // 将归一化截图坐标按实际窗口像素比例还原，并叠加实时窗口左上角以兼容截屏后纯平移
  const int lx = std::clamp<int>(
      static_cast<int>(std::lround((x * static_cast<double>(live_win.width)) / static_cast<double>(f.img_w))),
      0, live_win.width - 1);
  const int ly = std::clamp<int>(
      static_cast<int>(std::lround((y * static_cast<double>(live_win.height)) / static_cast<double>(f.img_h))),
      0, live_win.height - 1);
  return std::make_pair(live_win.left + lx, live_win.top + ly);
}

void CuaCoordTracker::clearSession(std::string_view session_id) {
  std::scoped_lock lk(mu_);
  if (session_id.empty()) {
    frames_.clear();
    return;
  }
  const std::string prefix = std::string(session_id) + "|";
  for (auto it = frames_.begin(); it != frames_.end();) {
    if (it->first.starts_with(prefix)) it = frames_.erase(it);
    else ++it;
  }
}

}  // namespace dsh::plugin::cua
