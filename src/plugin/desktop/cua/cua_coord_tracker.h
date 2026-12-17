#pragma once

#include "base/result.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace dsh::plugin::cua {

struct CuaWindowInfo;

struct CuaCoordFrame {
  std::string window_id;
  int left = 0;
  int top = 0;
  int width = 0;
  int height = 0;
  uint32_t dpi = 96;
  bool has_image = false;
  int img_w = 0;
  int img_h = 0;
};

// 坐标帧追踪器：绑定窗口最新截屏/观测几何，并在尺寸或 DPI 变更时自动失效
class CuaCoordTracker {
public:
  void observeWindow(std::string_view session_id, const CuaWindowInfo& win);
  void recordScreenshot(std::string_view session_id, const CuaWindowInfo& win, int img_w, int img_h);
  Result<std::pair<int, int>> mapToDesktopPixel(std::string_view session_id,
                                                const CuaWindowInfo& live_win,
                                                double x,
                                                double y,
                                                bool relative) const;
  void clearSession(std::string_view session_id);

private:
  static std::string makeKey(std::string_view session_id, std::string_view window_id);
  mutable std::mutex mu_;
  std::unordered_map<std::string, CuaCoordFrame> frames_;
};

}  // namespace dsh::plugin::cua
