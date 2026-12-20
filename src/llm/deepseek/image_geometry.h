#pragma once

#include "llm/deepseek/image_normalizer.h"

#include <cstdint>
#include <utility>

namespace dsh::llm::image_geometry {

bool satisfiesDimensionPolicy(int width, int height, const ImageNormalizePolicy& policy) noexcept;
std::pair<int, int> requestImageDimensionsOriginal(int width, int height, int64_t max_pixels,
                                                   int max_width, int max_height) noexcept;
std::pair<int, int> longEdgeDimensionsOriginal(int width, int height, int longEdge) noexcept;
std::pair<int, int> computeTargetDimensions(int width, int height, const ImageNormalizePolicy& policy) noexcept;

}  // namespace dsh::llm::image_geometry
