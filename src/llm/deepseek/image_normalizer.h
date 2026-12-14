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
  bool has_alpha = false;
  std::vector<uint8_t> bytes;
};

// 规范化哈希串为 "sha256:<64hex>" 与裸 "<64hex>"
std::string canonicalAttachmentId(std::string_view hash_or_id);
std::string bareSha256Hex(std::string_view hash_or_id);

// 计算 v41 网格 Token 数：ceil(w / 42) * ceil(h / 42)
int computeV41ImageGridTokens(int width, int height) noexcept;

// 按 v41 图像预算（<= 1024 网格块且 <= 20 MiB）校验或下采样重编码，结果缓存至 $DSH_HOME/cache/attachments/request-images
Result<NormalizedImageVariant> normalizeDeepSeekRequestImage(
    std::string_view attachment_hash,
    std::span<const uint8_t> raw_bytes,
    const std::filesystem::path& dsh_home = {});

}  // namespace dsh::llm
