#pragma once

#include "base/result.h"

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::llm {

struct NormalizedImageVariant {
  std::string attachment_id;  // "sha256:<64hex>"
  std::string variant_id;     // "sha256:<64hex>"
  std::string media_type;     // "image/png" | "image/jpeg" | "image/webp"
  int width = 0;
  int height = 0;
  int original_width = 0;   // 仅读取期规范化：图片被缩小前的原始宽高
  int original_height = 0;
  bool has_alpha = false;
  std::vector<uint8_t> bytes;
};

// 图像归一化策略：DeepSeek 默认沿用 v41 42px 网格预算，第三方路由可按单边上限、总像素与硬字节上限收敛
struct ImageNormalizePolicy {
  std::string cache_namespace = "v41";        // 缓存命名空间（DeepSeek 固定 "v41"，非 DeepSeek 路由使用 "std"）
  int max_grid_tokens = 1024;                 // > 0 时启用 v41 42px 网格块预算；0 表示关闭
  int max_width = 0;                          // > 0 时限制最大宽度（px）
  int max_height = 0;                         // > 0 时限制最大高度（px）
  int64_t max_pixels = 0;                     // > 0 时限制总像素数（width * height）
  int64_t max_bytes = 32LL * 1024 * 1024;     // 编码后硬字节上限
  int64_t target_bytes = 0;                   // > 0 时为软字节目标（DeepSeek 2 MiB）；0 表示与 max_bytes 相同
};

// 规范化哈希串为 "sha256:<64hex>" 与裸 "<64hex>"
std::string canonicalAttachmentId(std::string_view hash_or_id);
std::string bareSha256Hex(std::string_view hash_or_id);

// 计算 v41 图像网格 Token 数：gy * (gx + 1) + 2（其中 gx = ceil(w / 42), gy = ceil(h / 42)）
int computeV41ImageGridTokens(int width, int height) noexcept;

// 按策略校验或下采样重编码请求图像，结果缓存至 $DSH_HOME/cache/attachments/request-images
Result<NormalizedImageVariant> normalizeRequestImage(
    std::string_view attachment_hash,
    std::span<const uint8_t> raw_bytes,
    const ImageNormalizePolicy& policy,
    const std::filesystem::path& dsh_home = {});

// 按 v41 图像预算（单边 <= 4096px、<= 1024 网格 Token；2 MiB 软目标、32 MiB 硬上限）校验或下采样重编码；
// 质量梯度仍超硬上限时继续缩小长边，结果缓存至 $DSH_HOME/cache/attachments/request-images
Result<NormalizedImageVariant> normalizeDeepSeekRequestImage(
    std::string_view attachment_hash,
    std::span<const uint8_t> raw_bytes,
    const std::filesystem::path& dsh_home = {});

// 读取期准入：完整解码校验，对齐原版 50 MiB / 6400 万像素 / 65535 单边限制，
// 清理元数据并将结果限制在 2048x2048 总像素、8192 长边与 4 MiB 软目标内（梯度均超限时保留最小候选）；
// 干净的单帧 8-bit sRGB/sRGBA PNG/JPEG/WebP 在限制内逐字节直通。
Result<NormalizedImageVariant> normalizeReadImage(
    std::span<const uint8_t> raw_bytes);

}  // namespace dsh::llm
