#include "llm/deepseek/image_normalizer.h"

#include "base/crypto.h"
#include "compat/attachments.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>

#if defined(_MSC_VER)
#pragma warning(push, 0)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#include <stb_image.h>

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace dsh::llm {

namespace {

constexpr int64_t kMaxRawImageBytes = 32LL * 1024 * 1024;
constexpr int64_t kMaxNormalizedBytes = 20LL * 1024 * 1024;
constexpr int64_t kMaxDecodePixels = 36'000'000;
constexpr int kMaxGridTokens = 1024;

void appendStbiBytes(void* context, void* data, int size) {
  if (size <= 0 || data == nullptr || context == nullptr) return;
  auto* out = static_cast<std::vector<uint8_t>*>(context);
  const auto* ptr = static_cast<const uint8_t*>(data);
  out->insert(out->end(), ptr, ptr + size);
}

// 预乘 Alpha 的可分离面积积分下采样器，避免透明边缘产生黑边伪影
std::vector<uint8_t> downsampleRgba8(const uint8_t* src, int sw, int sh, int dw, int dh) {
  if (sw == dw && sh == dh) {
    return std::vector<uint8_t>(src, src + static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4u);
  }

  // 水平方向重采样至中间浮点缓冲 (sh * dw * 4)
  std::vector<float> tmp(static_cast<size_t>(sh) * static_cast<size_t>(dw) * 4u, 0.0f);
  const double scale_x = static_cast<double>(sw) / static_cast<double>(dw);
  for (int x = 0; x < dw; ++x) {
    const double sx0 = x * scale_x;
    const double sx1 = (x + 1) * scale_x;
    const int ix0 = std::clamp(static_cast<int>(std::floor(sx0)), 0, sw - 1);
    const int ix1 = std::clamp(static_cast<int>(std::ceil(sx1)) - 1, 0, sw - 1);

    for (int y = 0; y < sh; ++y) {
      double r = 0.0, g = 0.0, b = 0.0, a = 0.0, wsum = 0.0;
      const size_t row_off = static_cast<size_t>(y) * static_cast<size_t>(sw) * 4u;
      for (int ix = ix0; ix <= ix1; ++ix) {
        const double left = std::max(sx0, static_cast<double>(ix));
        const double right = std::min(sx1, static_cast<double>(ix + 1));
        const double w = std::max(0.0, right - left);
        if (w <= 0.0) continue;
        const uint8_t* px = src + row_off + static_cast<size_t>(ix) * 4u;
        const double pa = static_cast<double>(px[3]) / 255.0;
        r += static_cast<double>(px[0]) * pa * w;
        g += static_cast<double>(px[1]) * pa * w;
        b += static_cast<double>(px[2]) * pa * w;
        a += pa * w;
        wsum += w;
      }
      float* dst_px = tmp.data() + (static_cast<size_t>(y) * static_cast<size_t>(dw) + static_cast<size_t>(x)) * 4u;
      if (wsum > 0.0) {
        const float inv = static_cast<float>(1.0 / wsum);
        dst_px[0] = static_cast<float>(r) * inv;
        dst_px[1] = static_cast<float>(g) * inv;
        dst_px[2] = static_cast<float>(b) * inv;
        dst_px[3] = static_cast<float>(a) * inv;
      }
    }
  }

  // 垂直方向重采样并解除预乘输出 RGBA8
  std::vector<uint8_t> out(static_cast<size_t>(dh) * static_cast<size_t>(dw) * 4u, 0);
  const double scale_y = static_cast<double>(sh) / static_cast<double>(dh);
  for (int y = 0; y < dh; ++y) {
    const double sy0 = y * scale_y;
    const double sy1 = (y + 1) * scale_y;
    const int iy0 = std::clamp(static_cast<int>(std::floor(sy0)), 0, sh - 1);
    const int iy1 = std::clamp(static_cast<int>(std::ceil(sy1)) - 1, 0, sh - 1);

    for (int x = 0; x < dw; ++x) {
      double r = 0.0, g = 0.0, b = 0.0, a = 0.0, wsum = 0.0;
      for (int iy = iy0; iy <= iy1; ++iy) {
        const double top = std::max(sy0, static_cast<double>(iy));
        const double bot = std::min(sy1, static_cast<double>(iy + 1));
        const double w = std::max(0.0, bot - top);
        if (w <= 0.0) continue;
        const float* px = tmp.data() + (static_cast<size_t>(iy) * static_cast<size_t>(dw) + static_cast<size_t>(x)) * 4u;
        r += static_cast<double>(px[0]) * w;
        g += static_cast<double>(px[1]) * w;
        b += static_cast<double>(px[2]) * w;
        a += static_cast<double>(px[3]) * w;
        wsum += w;
      }
      uint8_t* dst = out.data() + (static_cast<size_t>(y) * static_cast<size_t>(dw) + static_cast<size_t>(x)) * 4u;
      if (wsum > 0.0) {
        const double pa = a / wsum;
        if (pa > 1e-6) {
          const double inv_pa = 1.0 / (wsum * pa);
          dst[0] = static_cast<uint8_t>(std::clamp(std::llround(r * inv_pa), 0LL, 255LL));
          dst[1] = static_cast<uint8_t>(std::clamp(std::llround(g * inv_pa), 0LL, 255LL));
          dst[2] = static_cast<uint8_t>(std::clamp(std::llround(b * inv_pa), 0LL, 255LL));
          dst[3] = static_cast<uint8_t>(std::clamp(std::llround(pa * 255.0), 0LL, 255LL));
        }
      }
    }
  }
  return out;
}

std::pair<int, int> computeTargetDimensions(int width, int height) noexcept {
  if (computeV41ImageGridTokens(width, height) <= kMaxGridTokens) {
    return {width, height};
  }
  const int cur_tokens = computeV41ImageGridTokens(width, height);
  double scale = std::sqrt(static_cast<double>(kMaxGridTokens) / static_cast<double>(cur_tokens));
  int tw = std::max(1, static_cast<int>(std::floor(width * scale)));
  int th = std::max(1, static_cast<int>(std::floor(height * scale)));
  while (computeV41ImageGridTokens(tw, th) > kMaxGridTokens && (tw > 1 || th > 1)) {
    scale *= 0.97;
    tw = std::max(1, static_cast<int>(std::floor(width * scale)));
    th = std::max(1, static_cast<int>(std::floor(height * scale)));
  }
  return {tw, th};
}

}  // namespace

std::string bareSha256Hex(std::string_view hash_or_id) {
  return compat::bareAttachmentHex(hash_or_id);
}

std::string canonicalAttachmentId(std::string_view hash_or_id) {
  const std::string hex = compat::bareAttachmentHex(hash_or_id);
  if (!hex.empty()) return "sha256:" + hex;
  if (hash_or_id.starts_with("sha256:")) return std::string(hash_or_id);
  return "sha256:" + std::string(hash_or_id);
}

int computeV41ImageGridTokens(int width, int height) noexcept {
  if (width <= 0 || height <= 0) return 0;
  const int64_t gx = (static_cast<int64_t>(width) + 41) / 42;
  const int64_t gy = (static_cast<int64_t>(height) + 41) / 42;
  const int64_t prod = gx * gy;
  return prod > INT32_MAX ? INT32_MAX : static_cast<int>(prod);
}

Result<NormalizedImageVariant> normalizeDeepSeekRequestImage(
    std::string_view attachment_hash,
    std::span<const uint8_t> raw_bytes,
    const std::filesystem::path& dsh_home) {
  if (raw_bytes.empty()) {
    return Error::make(ErrorDomain::Llm, "INVALID_REQUEST", "Image attachment payload is empty");
  }
  if (static_cast<int64_t>(raw_bytes.size()) > kMaxRawImageBytes) {
    return Error::make(ErrorDomain::Llm, "INVALID_REQUEST",
                       "DeepSeek image exceeds the 32 MiB per-image limit");
  }

  // 先用零依赖文件头检查器拦截超大像素解压炸弹
  const auto meta = compat::inspectImageBytes(raw_bytes);
  if (!meta.has_value() || meta->width <= 0 || meta->height <= 0) {
    return Error::make(ErrorDomain::Llm, "UNSUPPORTED_CONTENT", "Unsupported or corrupted image header");
  }
  if (static_cast<int64_t>(meta->width) * static_cast<int64_t>(meta->height) > kMaxDecodePixels) {
    return Error::make(ErrorDomain::Llm, "IMAGE_DECODE_BOMB",
                       "Image pixel count exceeds 36M safety threshold (" +
                           std::to_string(meta->width) + "x" + std::to_string(meta->height) + ")");
  }

  std::string bare_hex = bareSha256Hex(attachment_hash);
  if (bare_hex.empty()) {
    bare_hex = crypto::toHexLower(crypto::sha256(raw_bytes));
  }
  const std::string att_id = "sha256:" + bare_hex;

  const bool passthrough_format =
      (meta->media_type == "image/png" || meta->media_type == "image/jpeg" || meta->media_type == "image/webp");
  if (passthrough_format &&
      computeV41ImageGridTokens(meta->width, meta->height) <= kMaxGridTokens &&
      static_cast<int64_t>(raw_bytes.size()) <= kMaxNormalizedBytes) {
    int info_w = 0, info_h = 0, info_comp = 0;
    bool has_alpha = false;
    if (stbi_info_from_memory(raw_bytes.data(), static_cast<int>(raw_bytes.size()), &info_w, &info_h, &info_comp) != 0) {
      has_alpha = (info_comp == 2 || info_comp == 4);
    }
    NormalizedImageVariant out;
    out.attachment_id = att_id;
    out.variant_id = "sha256:" + crypto::sha256Hex("v41:passthrough:" + bare_hex);
    out.media_type = meta->media_type;
    out.width = meta->width;
    out.height = meta->height;
    out.has_alpha = has_alpha;
    out.bytes.assign(raw_bytes.begin(), raw_bytes.end());
    return out;
  }

  const auto [target_w, target_h] = computeTargetDimensions(meta->width, meta->height);
  const std::string variant_hex = crypto::sha256Hex(
      "v41:norm:" + bare_hex + ":" + std::to_string(target_w) + "x" + std::to_string(target_h));
  const std::string variant_id = "sha256:" + variant_hex;

  std::filesystem::path cache_bin;
  std::filesystem::path cache_meta;
  if (!dsh_home.empty() && variant_hex.size() >= 2) {
    const auto bucket = dsh_home / "cache" / "attachments" / "request-images" / variant_hex.substr(0, 2);
    cache_bin = bucket / variant_hex;
    cache_meta = bucket / (variant_hex + ".json");

    std::ifstream in_meta(compat::toNativeLongPath(cache_meta), std::ios::binary);
    std::ifstream in_bin(compat::toNativeLongPath(cache_bin), std::ios::binary);
    if (in_meta && in_bin) {
      try {
        std::string mtxt((std::istreambuf_iterator<char>(in_meta)), std::istreambuf_iterator<char>());
        auto mj = nlohmann::json::parse(mtxt);
        std::vector<uint8_t> cbytes((std::istreambuf_iterator<char>(in_bin)), std::istreambuf_iterator<char>());
        if (!cbytes.empty() && mj.is_object()) {
          NormalizedImageVariant cached;
          cached.attachment_id = att_id;
          cached.variant_id = variant_id;
          cached.media_type = mj.value("mediaType", std::string{"image/jpeg"});
          cached.width = mj.value("width", target_w);
          cached.height = mj.value("height", target_h);
          cached.has_alpha = mj.value("hasAlpha", false);
          cached.bytes = std::move(cbytes);
          return cached;
        }
      } catch (...) {
      }
    }
  }

  int dec_w = 0, dec_h = 0, dec_comp = 0;
  stbi_uc* decoded = stbi_load_from_memory(
      raw_bytes.data(), static_cast<int>(raw_bytes.size()), &dec_w, &dec_h, &dec_comp, 4);
  if (decoded == nullptr) {
    // WebP 超限图像若当前构建未附带 WebP 解码器且体积未超 20 MiB，原样透传由服务端处理
    if (meta->media_type == "image/webp" && static_cast<int64_t>(raw_bytes.size()) <= kMaxNormalizedBytes) {
      NormalizedImageVariant wp;
      wp.attachment_id = att_id;
      wp.variant_id = "sha256:" + crypto::sha256Hex("v41:passthrough:" + bare_hex);
      wp.media_type = "image/webp";
      wp.width = meta->width;
      wp.height = meta->height;
      wp.bytes.assign(raw_bytes.begin(), raw_bytes.end());
      return wp;
    }
    return Error::make(ErrorDomain::Llm, "UNSUPPORTED_CONTENT", "Failed to decode image bytes for normalization");
  }

  struct StbiFreeGuard {
    stbi_uc* p;
    ~StbiFreeGuard() { stbi_image_free(p); }
  } guard{decoded};

  if (dec_w <= 0 || dec_h <= 0 ||
      static_cast<int64_t>(dec_w) * static_cast<int64_t>(dec_h) > kMaxDecodePixels) {
    return Error::make(ErrorDomain::Llm, "IMAGE_DECODE_BOMB",
                       "Decoded image dimensions exceed 36M pixel safety threshold");
  }

  const auto [final_w, final_h] = computeTargetDimensions(dec_w, dec_h);
  const std::vector<uint8_t> resized = downsampleRgba8(decoded, dec_w, dec_h, final_w, final_h);

  bool has_alpha = false;
  for (size_t i = 3; i < resized.size(); i += 4) {
    if (resized[i] < 255) {
      has_alpha = true;
      break;
    }
  }

  std::vector<uint8_t> encoded;
  std::string out_mime;
  if (has_alpha) {
    out_mime = "image/png";
    if (stbi_write_png_to_func(&appendStbiBytes, &encoded, final_w, final_h, 4,
                               resized.data(), final_w * 4) == 0 ||
        encoded.empty()) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED", "PNG normalization encode failed");
    }
  } else {
    out_mime = "image/jpeg";
    std::vector<uint8_t> rgb(static_cast<size_t>(final_w) * static_cast<size_t>(final_h) * 3u);
    for (size_t px = 0, dst = 0; px + 3 < resized.size(); px += 4, dst += 3) {
      rgb[dst + 0] = resized[px + 0];
      rgb[dst + 1] = resized[px + 1];
      rgb[dst + 2] = resized[px + 2];
    }
    for (int quality : {85, 75, 60}) {
      encoded.clear();
      if (stbi_write_jpg_to_func(&appendStbiBytes, &encoded, final_w, final_h, 3, rgb.data(), quality) != 0 &&
          !encoded.empty() && static_cast<int64_t>(encoded.size()) <= kMaxNormalizedBytes) {
        break;
      }
    }
    if (encoded.empty()) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED", "JPEG normalization encode failed");
    }
  }

  if (static_cast<int64_t>(encoded.size()) > kMaxNormalizedBytes) {
    return Error::make(ErrorDomain::Llm, "INVALID_REQUEST",
                       "Normalized image still exceeds 20 MiB budget");
  }

  if (!cache_bin.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(compat::toNativeLongPath(cache_bin.parent_path()), ec);
    const std::string_view bin_sv(reinterpret_cast<const char*>(encoded.data()), encoded.size());
    (void)compat::writeFileAtomic(cache_bin, bin_sv, false);
    const nlohmann::json mj = {
        {"mediaType", out_mime},
        {"width", final_w},
        {"height", final_h},
        {"hasAlpha", has_alpha},
    };
    (void)compat::writeFileAtomic(cache_meta, mj.dump() + "\n", false);
  }

  NormalizedImageVariant res;
  res.attachment_id = att_id;
  res.variant_id = variant_id;
  res.media_type = std::move(out_mime);
  res.width = final_w;
  res.height = final_h;
  res.has_alpha = has_alpha;
  res.bytes = std::move(encoded);
  return res;
}

}  // namespace dsh::llm
