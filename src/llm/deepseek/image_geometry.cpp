#include "llm/deepseek/image_geometry.h"

#include <algorithm>
#include <cmath>

namespace dsh::llm::image_geometry {

bool satisfiesDimensionPolicy(int width, int height, const ImageNormalizePolicy& policy) noexcept {
  if (width <= 0 || height <= 0) return false;
  if (policy.max_width > 0 && width > policy.max_width) return false;
  if (policy.max_height > 0 && height > policy.max_height) return false;
  if (policy.max_pixels > 0 &&
      static_cast<int64_t>(width) * static_cast<int64_t>(height) > policy.max_pixels) {
    return false;
  }
  if (policy.max_grid_tokens > 0 &&
      computeV41ImageGridTokens(width, height) > policy.max_grid_tokens) {
    return false;
  }
  return true;
}

// 原版 requestImageDimensions：长边向内取整、短边四舍五入，缩到像素预算内且不放大小图
std::pair<int, int> requestImageDimensionsOriginal(int width, int height, int64_t max_pixels,
                                                   int max_width, int max_height) noexcept {
  const double source_px = static_cast<double>(width) * static_cast<double>(height);
  double scale = 1.0;
  if (max_pixels > 0) scale = std::min(scale, std::sqrt(static_cast<double>(max_pixels) / source_px));
  if (max_width > 0) scale = std::min(scale, static_cast<double>(max_width) / width);
  if (max_height > 0) scale = std::min(scale, static_cast<double>(max_height) / height);
  if (scale >= 1.0) return {width, height};
  if (width >= height) {
    int pw = std::max(1, static_cast<int>(std::floor(width * scale)));
    int ph = std::max(1, static_cast<int>(std::lround(static_cast<double>(pw) * height / width)));
    while (max_pixels > 0 && static_cast<int64_t>(pw) * ph > max_pixels && pw > 1) {
      --pw;
      ph = std::max(1, static_cast<int>(std::lround(static_cast<double>(pw) * height / width)));
    }
    return {pw, ph};
  }
  int ph = std::max(1, static_cast<int>(std::floor(height * scale)));
  int pw = std::max(1, static_cast<int>(std::lround(static_cast<double>(ph) * width / height)));
  while (max_pixels > 0 && static_cast<int64_t>(pw) * ph > max_pixels && ph > 1) {
    --ph;
    pw = std::max(1, static_cast<int>(std::lround(static_cast<double>(ph) * width / height)));
  }
  return {pw, ph};
}

// 按原版长边尺寸计算短边
std::pair<int, int> longEdgeDimensionsOriginal(int width, int height, int longEdge) noexcept {
  if (longEdge >= std::max(width, height)) return {width, height};
  return width >= height
             ? std::make_pair(longEdge, std::max(1, static_cast<int>(std::lround(static_cast<double>(longEdge) * height / width))))
             : std::make_pair(std::max(1, static_cast<int>(std::lround(static_cast<double>(longEdge) * width / height))), longEdge);
}

// 原版 DeepSeek v41：42px 网格块拼接后的 1024 Token 求解器，未超限时原尺寸返回
std::pair<int, int> deepSeekRequestImageDimensionsOriginal(int width, int height) noexcept {
  auto grid_cells = [](int padded) noexcept { return (padded + 41) / 42; };
  const int64_t padded_w = ((static_cast<int64_t>(width) + 13) / 14) * 14;
  const int64_t padded_h = ((static_cast<int64_t>(height) + 13) / 14) * 14;
  const int64_t gx = static_cast<int64_t>(grid_cells(static_cast<int>(padded_w)));
  const int64_t gy = static_cast<int64_t>(grid_cells(static_cast<int>(padded_h)));
  if (gy * (gx + 1) + 2 <= 1024) return {width, height};
  constexpr double kBudget = 1024.0;
  constexpr double kCell = 42.0;
  const double aspect = static_cast<double>(height) / static_cast<double>(width);
  const double ideal_w = std::sqrt((kBudget - 2.0) / aspect + 0.25) - 0.5;
  const double ideal_h = ideal_w * aspect;
  int best_w = 0;
  int best_h = 0;
  if (ideal_w < 1.0) {
    best_w = 42;
    best_h = static_cast<int>(std::floor((kBudget - 2.0) / 2.0)) * 42;
  } else if (ideal_h < 1.0) {
    best_h = 42;
    best_w = (static_cast<int>(std::floor(kBudget - 2.0)) - 1) * 42;
  } else {
    const double solved_w = std::trunc(ideal_w);
    const double solved_h = std::trunc(ideal_h);
    const double scale = std::min(solved_w * kCell / width, solved_h * kCell / height);
    best_w = static_cast<int>(std::trunc(static_cast<double>(width) * scale / 14.0)) * 14;
    best_h = static_cast<int>(std::trunc(static_cast<double>(height) * scale / 14.0)) * 14;
  }
  int long_edge = (width >= height) ? best_w : best_h;
  // 原版对极端长宽比至少保持 1 像素目标
  if (long_edge <= 0) long_edge = 1;
  return longEdgeDimensionsOriginal(width, height, long_edge);
}

// 按原版几何预算计算请求尺寸：v41 走 Token 求解器并限制 4096 单边，其余路由走总像素/单边规则
std::pair<int, int> computeTargetDimensions(int width, int height,
                                            const ImageNormalizePolicy& policy) noexcept {
  if (policy.max_grid_tokens > 0) {
    auto projected = deepSeekRequestImageDimensionsOriginal(width, height);
    const int cap = std::max(policy.max_width, policy.max_height);
    if (cap > 0 && std::max(projected.first, projected.second) > cap) {
      return longEdgeDimensionsOriginal(width, height, cap);
    }
    return projected;
  }
  return requestImageDimensionsOriginal(width, height, policy.max_pixels, policy.max_width, policy.max_height);
}


}  // namespace dsh::llm::image_geometry
