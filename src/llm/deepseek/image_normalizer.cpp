#include "llm/deepseek/image_normalizer.h"
#include "llm/deepseek/image_geometry.h"

#include "base/crypto.h"
#include "compat/attachments.h"
#include "compat/locks.h"
#include "compat/paths.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <span>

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

#include <webp/decode.h>
#include <webp/encode.h>

#if defined(_MSC_VER)
#pragma warning(pop)
#elif defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace dsh::llm {

namespace {

constexpr int64_t kMaxRawImageBytes = 32LL * 1024 * 1024;
constexpr int64_t kMaxNormalizedBytes = 32LL * 1024 * 1024;
// 原版 DeepSeek 请求图软字节目标：质量梯度内优先不超过 2 MiB，否则保留最小候选
constexpr int64_t kMaxRequestTargetBytes = 2LL * 1024 * 1024;
// 请求图转换身份版本：编码器、质量梯度、几何或预算语义变化时递增，避免复用旧缓存
constexpr std::string_view kRequestTransformVersion = "request-image-v1-libwebp-jpeg85/75/60";
constexpr int64_t kMaxDecodePixels = 36'000'000;
constexpr int kMaxGridTokens = 1024;
constexpr int kMaxDeepSeekDimension = 4096;
constexpr int64_t kReadMaxSourceBytes = 50LL * 1024 * 1024;
constexpr int64_t kReadMaxSourcePixels = 64'000'000;
constexpr int kReadMaxSourceDimension = 65535;
constexpr int64_t kReadMaxOutputBytes = 4LL * 1024 * 1024;
constexpr int kReadMaxOutputDimension = 8192;
constexpr int64_t kReadMaxOutputPixels = 2048LL * 2048;

void appendStbiBytes(void* context, void* data, int size) {
  if (size <= 0 || data == nullptr || context == nullptr) return;
  auto* out = static_cast<std::vector<uint8_t>*>(context);
  const auto* ptr = static_cast<const uint8_t*>(data);
  out->insert(out->end(), ptr, ptr + size);
}

// 预计算水平面积积分覆盖率，避免在每条源行上重复做边界浮点运算
struct AreaSpanPlan {
  std::vector<int> offsets;
  std::vector<int> indices;
  std::vector<double> weights;
};

AreaSpanPlan buildHorizontalSpanPlan(int sw, int dw) {
  AreaSpanPlan plan;
  plan.offsets.reserve(static_cast<size_t>(dw) + 1u);
  plan.indices.reserve(static_cast<size_t>(sw) + static_cast<size_t>(dw));
  plan.weights.reserve(static_cast<size_t>(sw) + static_cast<size_t>(dw));
  plan.offsets.push_back(0);
  const double scale_x = static_cast<double>(sw) / static_cast<double>(dw);
  for (int x = 0; x < dw; ++x) {
    const double sx0 = x * scale_x;
    const double sx1 = (x + 1) * scale_x;
    const int ix0 = std::clamp(static_cast<int>(std::floor(sx0)), 0, sw - 1);
    const int ix1 = std::clamp(static_cast<int>(std::ceil(sx1)) - 1, 0, sw - 1);
    for (int ix = ix0; ix <= ix1; ++ix) {
      const double left = std::max(sx0, static_cast<double>(ix));
      const double right = std::min(sx1, static_cast<double>(ix + 1));
      const double weight = std::max(0.0, right - left);
      if (weight <= 0.0) continue;
      plan.indices.push_back(ix);
      plan.weights.push_back(weight);
    }
    plan.offsets.push_back(static_cast<int>(plan.indices.size()));
  }
  return plan;
}

// 预乘 Alpha 的可分离面积积分下采样器，避免透明边缘产生黑边伪影
std::vector<uint8_t> downsampleRgba8(const uint8_t* src, int sw, int sh, int dw, int dh) {
  if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return {};
  if (sw == dw && sh == dh) {
    return std::vector<uint8_t>(src, src + static_cast<size_t>(sw) * static_cast<size_t>(sh) * 4u);
  }

  const AreaSpanPlan plan = buildHorizontalSpanPlan(sw, dw);
  const double scale_y = static_cast<double>(sh) / static_cast<double>(dh);
  // 仅保留当前/缓存两条水平行与一个输出行累积器；缓存行可供相邻输出行边界复用
  std::vector<float> row_buffer(static_cast<size_t>(dw) * 4u);
  std::vector<float> cached_row(static_cast<size_t>(dw) * 4u);
  std::vector<float> accum(static_cast<size_t>(dw) * 4u);
  int cached_iy = -1;
  std::vector<uint8_t> out(static_cast<size_t>(dh) * static_cast<size_t>(dw) * 4u, 0);
  for (int y = 0; y < dh; ++y) {
    const double sy0 = y * scale_y;
    const double sy1 = (y + 1) * scale_y;
    const int iy0 = std::clamp(static_cast<int>(std::floor(sy0)), 0, sh - 1);
    const int iy1 = std::clamp(static_cast<int>(std::ceil(sy1)) - 1, 0, sh - 1);
    std::fill(accum.begin(), accum.end(), 0.0f);
    double vertical_sum = 0.0;
    for (int iy = iy0; iy <= iy1; ++iy) {
      const double top = std::max(sy0, static_cast<double>(iy));
      const double bottom = std::min(sy1, static_cast<double>(iy + 1));
      const double weight_y = std::max(0.0, bottom - top);
      if (weight_y <= 0.0) continue;

      if (iy != cached_iy) {
        const size_t row_off = static_cast<size_t>(iy) * static_cast<size_t>(sw) * 4u;
        for (int x = 0; x < dw; ++x) {
          double r = 0.0, g = 0.0, b = 0.0, a = 0.0, weight_sum = 0.0;
          const int begin = plan.offsets[x];
          const int end = plan.offsets[x + 1];
          for (int k = begin; k < end; ++k) {
            const uint8_t* px = src + row_off + static_cast<size_t>(plan.indices[k]) * 4u;
            const double weight = plan.weights[k];
            const double pa = static_cast<double>(px[3]) / 255.0;
            r += static_cast<double>(px[0]) * pa * weight;
            g += static_cast<double>(px[1]) * pa * weight;
            b += static_cast<double>(px[2]) * pa * weight;
            a += pa * weight;
            weight_sum += weight;
          }
          float* dst = row_buffer.data() + static_cast<size_t>(x) * 4u;
          if (weight_sum > 0.0) {
            const double inv = 1.0 / weight_sum;
            dst[0] = static_cast<float>(r * inv);
            dst[1] = static_cast<float>(g * inv);
            dst[2] = static_cast<float>(b * inv);
            dst[3] = static_cast<float>(a * inv);
          } else {
            dst[0] = dst[1] = dst[2] = dst[3] = 0.0f;
          }
        }
        cached_row.swap(row_buffer);
        cached_iy = iy;
      }
      const float* src_row = cached_row.data();
      for (int x = 0; x < dw; ++x) {
        const float* px = src_row + static_cast<size_t>(x) * 4u;
        float* acc = accum.data() + static_cast<size_t>(x) * 4u;
        acc[0] += px[0] * static_cast<float>(weight_y);
        acc[1] += px[1] * static_cast<float>(weight_y);
        acc[2] += px[2] * static_cast<float>(weight_y);
        acc[3] += px[3] * static_cast<float>(weight_y);
      }
      vertical_sum += weight_y;
    }

    uint8_t* dst_row = out.data() + static_cast<size_t>(y) * static_cast<size_t>(dw) * 4u;
    for (int x = 0; x < dw; ++x) {
      const float* acc = accum.data() + static_cast<size_t>(x) * 4u;
      uint8_t* dst = dst_row + static_cast<size_t>(x) * 4u;
      if (vertical_sum <= 0.0) continue;
      const double pa = acc[3] / vertical_sum;
      if (pa > 1e-6) {
        const double inv_pa = 1.0 / (vertical_sum * pa);
        dst[0] = static_cast<uint8_t>(std::clamp(std::llround(acc[0] * inv_pa), 0LL, 255LL));
        dst[1] = static_cast<uint8_t>(std::clamp(std::llround(acc[1] * inv_pa), 0LL, 255LL));
        dst[2] = static_cast<uint8_t>(std::clamp(std::llround(acc[2] * inv_pa), 0LL, 255LL));
        dst[3] = static_cast<uint8_t>(std::clamp(std::llround(pa * 255.0), 0LL, 255LL));
      }
    }
  }
  return out;
}

using namespace image_geometry;
// 将 RGBA8 图像按指定质量梯度编码为 JPEG 并收敛至字节上限；composite_white 为 true 时按白底合成 Alpha
bool encodeRgbaAsJpeg(const uint8_t* rgba,
                      int width,
                      int height,
                      bool composite_white,
                      int64_t max_bytes,
                      std::vector<uint8_t>& out_bytes,
                      std::span<const int> qualities) {
  const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
  std::vector<uint8_t> rgb(pixels * 3u);
  for (size_t px = 0, dst = 0; dst < rgb.size(); px += 4, dst += 3) {
    if (composite_white && rgba[px + 3] < 255) {
      const uint32_t a = rgba[px + 3];
      const uint32_t inv_a = 255u - a;
      rgb[dst + 0] = static_cast<uint8_t>((static_cast<uint32_t>(rgba[px + 0]) * a + 255u * inv_a + 127u) / 255u);
      rgb[dst + 1] = static_cast<uint8_t>((static_cast<uint32_t>(rgba[px + 1]) * a + 255u * inv_a + 127u) / 255u);
      rgb[dst + 2] = static_cast<uint8_t>((static_cast<uint32_t>(rgba[px + 2]) * a + 255u * inv_a + 127u) / 255u);
    } else {
      rgb[dst + 0] = rgba[px + 0];
      rgb[dst + 1] = rgba[px + 1];
      rgb[dst + 2] = rgba[px + 2];
    }
  }
  std::vector<uint8_t> smallest;
  for (int quality : qualities) {
    std::vector<uint8_t> candidate;
    if (stbi_write_jpg_to_func(&appendStbiBytes, &candidate, width, height, 3, rgb.data(), quality) == 0 ||
        candidate.empty()) {
      continue;
    }
    if (static_cast<int64_t>(candidate.size()) <= max_bytes) {
      out_bytes = std::move(candidate);
      return true;
    }
    if (smallest.empty() || candidate.size() < smallest.size()) smallest = std::move(candidate);
  }
  out_bytes = std::move(smallest);
  return !out_bytes.empty();
}

// 按原版 85/75/60 梯度编码透明 WebP；首个满足字节目标的候选胜出，否则保留最小候选
bool encodeRgbaAsWebp(const uint8_t* rgba,
                      int width,
                      int height,
                      int64_t max_bytes,
                      std::vector<uint8_t>& out_bytes) {
  static constexpr float kQualities[] = {85.f, 75.f, 60.f};
  WebPConfig config;
  WebPPicture picture;
  if (!WebPConfigInit(&config) || !WebPPictureInit(&picture)) return false;
  struct PictureGuard {
    WebPPicture* picture;
    ~PictureGuard() { WebPPictureFree(picture); }
  } guard{&picture};
  config.lossless = 0;
  config.method = 0;  // 对齐原版 effort=0
  config.alpha_quality = 100;
  picture.width = width;
  picture.height = height;
  picture.use_argb = 1;
  // 三档质量共用同一次 RGBA→ARGB 导入，避免重复转换与临时分配
  if (!WebPPictureImportRGBA(&picture, rgba, width * 4)) return false;
  std::vector<uint8_t> smallest;
  for (float quality : kQualities) {
    config.quality = quality;
    WebPMemoryWriter writer;
    WebPMemoryWriterInit(&writer);
    picture.writer = WebPMemoryWrite;
    picture.custom_ptr = &writer;
    const int ok = WebPEncode(&config, &picture);
    if (!ok || writer.size == 0) {
      WebPMemoryWriterClear(&writer);
      return false;
    }
    std::vector<uint8_t> candidate(writer.mem, writer.mem + writer.size);
    WebPMemoryWriterClear(&writer);
    if (static_cast<int64_t>(candidate.size()) <= max_bytes) {
      out_bytes = std::move(candidate);
      return true;
    }
    if (smallest.empty() || candidate.size() < smallest.size()) smallest = std::move(candidate);
  }
  out_bytes = std::move(smallest);
  return !out_bytes.empty();
}

// 透明图走 WebP、不透明图走 JPEG 的统一规范化编码出口（对齐原版 encodingLadder）
bool encodeNormalizedRgba(const uint8_t* rgba,
                          int width,
                          int height,
                          int64_t max_bytes,
                          bool has_alpha,
                          std::vector<uint8_t>& out_bytes,
                          std::string& out_mime) {
  if (has_alpha) {
    out_mime = "image/webp";
    return encodeRgbaAsWebp(rgba, width, height, max_bytes, out_bytes);
  }
  out_mime = "image/jpeg";
  static constexpr int kQualities[] = {85, 75, 60};
  return encodeRgbaAsJpeg(rgba, width, height, /*composite_white=*/false, max_bytes, out_bytes, kQualities);
}

uint16_t readBe16(const uint8_t* p) noexcept {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) noexcept {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint32_t readLe32(const uint8_t* p) noexcept {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

bool fourccIs(std::span<const uint8_t> bytes, size_t at, const char* name) noexcept {
  if (at + 4 > bytes.size()) return false;
  return std::memcmp(bytes.data() + at, name, 4) == 0;
}

// 干净的 8-bit 单帧 PNG（无透明度块/动画/元数据/ICC）可逐字节直通
bool isCleanPng(std::span<const uint8_t> bytes) {
  if (bytes.size() < 33) return false;
  size_t pos = 8;
  bool saw_ihdr = false;
  while (pos + 12 <= bytes.size()) {
    const uint32_t len = readBe32(bytes.data() + pos);
    if (len > bytes.size() - pos - 12 || pos + 12 + len > bytes.size()) return false;
    const uint8_t* type = bytes.data() + pos + 4;
    if (std::memcmp(type, "IHDR", 4) == 0) {
      if (len != 13) return false;
      const uint8_t bit_depth = bytes[pos + 16];
      const uint8_t color_type = bytes[pos + 17];
      if (bit_depth != 8 || (color_type != 2 && color_type != 6) ||
          bytes[pos + 18] != 0 || bytes[pos + 19] != 0 || bytes[pos + 20] > 1) return false;
      saw_ihdr = true;
    } else {
      static constexpr const char* kConvertChunks[] = {
          "tEXt", "zTXt", "iTXt", "eXIf", "iCCP", "gAMA", "cHRM", "tRNS", "acTL", "fcTL", "fdAT",
      };
      for (const char* chunk : kConvertChunks) {
        if (std::memcmp(type, chunk, 4) == 0) return false;
      }
    }
    if (std::memcmp(type, "IEND", 4) == 0) break;
    pos += 12 + len;
  }
  return saw_ihdr;
}

// 解析 TIFF/EXIF IFD0 的方向标签（1-8），失败按未旋转处理
int readTiffExifOrientation(const uint8_t* tiff, size_t tiff_len) {
  if (tiff == nullptr || tiff_len < 8) return 1;
  const bool little = tiff[0] == 'I' && tiff[1] == 'I';
  const bool big = tiff[0] == 'M' && tiff[1] == 'M';
  auto r16 = [&](size_t off) noexcept -> uint16_t {
    const uint8_t* p = tiff + off;
    return little ? static_cast<uint16_t>(p[0] | (p[1] << 8))
                  : static_cast<uint16_t>((p[0] << 8) | p[1]);
  };
  auto r32 = [&](size_t off) noexcept -> uint32_t {
    const uint8_t* p = tiff + off;
    return little ? (static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                     (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24))
                  : readBe32(p);
  };
  if ((!little && !big) || r16(2) != 42) return 1;
  const size_t ifd0 = r32(4);
  if (ifd0 + 2 > tiff_len) return 1;
  const size_t count = r16(ifd0);
  for (size_t i = 0; i < count; ++i) {
    const size_t entry = ifd0 + 2 + i * 12;
    if (entry + 12 > tiff_len) break;
    if (r16(entry) == 0x0112 && r16(entry + 2) == 3 && r32(entry + 4) >= 1) {
      const int value = static_cast<int>(r16(entry + 8));
      if (value >= 1 && value <= 8) return value;
    }
  }
  return 1;
}

// 扫描 JPEG APP1 EXIF 的方向标记；无 EXIF 或解析失败时按未旋转处理
int readJpegExifOrientation(std::span<const uint8_t> bytes) {
  size_t pos = 2;
  while (pos + 4 <= bytes.size()) {
    if (bytes[pos] != 0xFF) { ++pos; continue; }
    while (pos < bytes.size() && bytes[pos] == 0xFF) ++pos;
    if (pos >= bytes.size()) break;
    const uint8_t marker = bytes[pos++];
    if (marker == 0xD9 || marker == 0xDA) break;
    if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) continue;
    if (pos + 2 > bytes.size()) break;
    const size_t seg_len = readBe16(bytes.data() + pos);
    if (seg_len < 2 || pos + seg_len > bytes.size()) break;
    if (marker == 0xE1 && seg_len >= 16 && std::memcmp(bytes.data() + pos + 2, "Exif\0\0", 6) == 0) {
      const int value = readTiffExifOrientation(bytes.data() + pos + 8, seg_len - 8);
      if (value != 1) return value;
    }
    pos += seg_len;
  }
  return 1;
}

// PNG eXIf 块方向（TIFF 头直接置于块数据）
int readPngExifOrientation(std::span<const uint8_t> bytes) {
  size_t pos = 8;
  while (pos + 12 <= bytes.size()) {
    const uint32_t len = readBe32(bytes.data() + pos);
    if (len > bytes.size() - pos - 12) break;
    const uint8_t* type = bytes.data() + pos + 4;
    if (std::memcmp(type, "eXIf", 4) == 0) return readTiffExifOrientation(bytes.data() + pos + 8, len);
    if (std::memcmp(type, "IEND", 4) == 0) break;
    pos += 12 + len;
  }
  return 1;
}

// WebP EXIF 块方向（部分编码器在 TIFF 头前附带 Exif\0\0）
int readWebpExifOrientation(std::span<const uint8_t> bytes) {
  size_t pos = 12;
  while (pos + 8 <= bytes.size()) {
    const size_t len = readLe32(bytes.data() + pos + 4);
    if (len > bytes.size() - pos - 8) break;
    if (fourccIs(bytes, pos, "EXIF")) {
      const uint8_t* data = bytes.data() + pos + 8;
      size_t tlen = len;
      if (tlen >= 6 && std::memcmp(data, "Exif\0\0", 6) == 0) { data += 6; tlen -= 6; }
      return readTiffExifOrientation(data, tlen);
    }
    pos += 8 + len + (len & 1u);
  }
  return 1;
}

// 干净的 8-bit 三通道 JPEG（无 EXIF/XMP/ICC/IPTC/注释等元数据）可逐字节直通
bool isCleanJpeg(std::span<const uint8_t> bytes) {
  size_t pos = 2;
  bool saw_sof = false;
  int components = 0;
  int precision = 0;
  while (pos + 2 <= bytes.size()) {
    if (bytes[pos] != 0xFF) { ++pos; continue; }
    while (pos < bytes.size() && bytes[pos] == 0xFF) ++pos;
    if (pos >= bytes.size()) break;
    const uint8_t marker = bytes[pos++];
    if (marker == 0xD9 || marker == 0xDA) break;
    if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) continue;
    if (pos + 2 > bytes.size()) return false;
    const size_t seg_len = readBe16(bytes.data() + pos);
    if (seg_len < 2 || pos + seg_len > bytes.size()) return false;
    const uint8_t* data = bytes.data() + pos + 2;
    if (marker >= 0xE1 && marker <= 0xEF) return false;
    if (marker == 0xFE) return false;
    const bool is_sof = (marker >= 0xC0 && marker <= 0xC3) || (marker >= 0xC5 && marker <= 0xC7) ||
                        (marker >= 0xC9 && marker <= 0xCB) || (marker >= 0xCD && marker <= 0xCF);
    if (is_sof) {
      if (seg_len < 8) return false;
      precision = data[0];
      components = data[5];
      saw_sof = true;
    }
    pos += seg_len;
  }
  return saw_sof && precision == 8 && components == 3;
}

// 干净的 8-bit 单帧 WebP（无 EXIF/XMP/ICC/动画）可逐字节直通
bool isCleanWebp(std::span<const uint8_t> bytes) {
  size_t pos = 12;
  bool has_bitstream = false;
  while (pos + 8 <= bytes.size()) {
    const size_t len = readLe32(bytes.data() + pos + 4);
    if (len > bytes.size() - pos - 8) return false;
    if (fourccIs(bytes, pos, "VP8X")) {
      if (len < 10) return false;
      const uint8_t flags = bytes[pos + 8];
      if ((flags & 0x2E) != 0) return false;  // 动画/ICC/EXIF/XMP 触发转换，alpha 位允许直通
    } else if (fourccIs(bytes, pos, "EXIF") || fourccIs(bytes, pos, "XMP ") ||
               fourccIs(bytes, pos, "ICCP") || fourccIs(bytes, pos, "ANIM") ||
               fourccIs(bytes, pos, "ANMF")) {
      return false;
    } else if (fourccIs(bytes, pos, "VP8 ") || fourccIs(bytes, pos, "VP8L")) {
      has_bitstream = true;
    }
    pos += 8 + len + (len & 1u);
  }
  return has_bitstream;
}

// 用内置 libwebp 完整解码 WebP 为 RGBA8，跨平台且不依赖系统 WIC 编解码器
bool decodeWebpRgba8(std::span<const uint8_t> raw_bytes,
                     uint64_t max_pixels,
                     int& width,
                     int& height,
                     std::vector<uint8_t>& out_rgba) {
  if (raw_bytes.empty() || raw_bytes.size() > static_cast<size_t>(INT32_MAX)) return false;
  WebPBitstreamFeatures features;
  if (WebPGetFeatures(raw_bytes.data(), raw_bytes.size(), &features) != VP8_STATUS_OK ||
      features.width <= 0 || features.height <= 0) return false;
  const uint64_t pixels = static_cast<uint64_t>(features.width) * static_cast<uint64_t>(features.height);
  if (pixels > max_pixels || pixels * 4ull > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) return false;
  std::vector<uint8_t> rgba(static_cast<size_t>(pixels) * 4u);
  if (WebPDecodeRGBAInto(raw_bytes.data(), raw_bytes.size(), rgba.data(), rgba.size(), features.width * 4) == nullptr) {
    return false;
  }
  width = features.width;
  height = features.height;
  out_rgba = std::move(rgba);
  return true;
}

// 按 EXIF 方向重排 RGBA 像素（方向 5-8 会交换宽高）
void applyExifOrientation(uint8_t* rgba, size_t rgba_size, int& width, int& height, int orientation) {
  if (orientation <= 1 || orientation > 8 || rgba == nullptr ||
      rgba_size < static_cast<size_t>(width) * static_cast<size_t>(height) * 4u) return;
  const int sw = width;
  const int sh = height;
  const bool swap = orientation >= 5;
  const int dw = swap ? sh : sw;
  const int dh = swap ? sw : sh;
  std::vector<uint8_t> dst(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);
  for (int y = 0; y < sh; ++y) {
    for (int x = 0; x < sw; ++x) {
      int dx = x;
      int dy = y;
      switch (orientation) {
        case 2: dx = sw - 1 - x; dy = y; break;
        case 3: dx = sw - 1 - x; dy = sh - 1 - y; break;
        case 4: dx = x; dy = sh - 1 - y; break;
        case 5: dx = y; dy = x; break;
        case 6: dx = sh - 1 - y; dy = x; break;
        case 7: dx = sh - 1 - y; dy = sw - 1 - x; break;
        case 8: dx = y; dy = sw - 1 - x; break;
        default: break;
      }
      const size_t src_off = (static_cast<size_t>(y) * sw + x) * 4u;
      const size_t dst_off = (static_cast<size_t>(dy) * dw + dx) * 4u;
      std::memcpy(dst.data() + dst_off, rgba + src_off, 4u);
    }
  }
  std::memcpy(rgba, dst.data(), dst.size());
  width = dw;
  height = dh;
}

// 读取源文件声明的 alpha 通道事实（而非降采样后是否出现透明像素），对齐原版 metadata.hasAlpha
bool sourceImageHasAlpha(std::span<const uint8_t> bytes, std::string_view media_type) {
  if (media_type == "image/webp") {
    WebPBitstreamFeatures features;
    return WebPGetFeatures(bytes.data(), bytes.size(), &features) == VP8_STATUS_OK && features.has_alpha != 0;
  }
  if (media_type == "image/png") {
    if (bytes.size() < 26) return false;
    const uint8_t color_type = bytes[25];
    if (color_type == 4 || color_type == 6) return true;
    size_t pos = 8;
    while (pos + 12 <= bytes.size()) {
      const uint32_t len = readBe32(bytes.data() + pos);
      if (len > bytes.size() - pos - 12) break;
      if (std::memcmp(bytes.data() + pos + 4, "tRNS", 4) == 0) return true;
      if (std::memcmp(bytes.data() + pos + 4, "IEND", 4) == 0) break;
      pos += 12 + len;
    }
    return false;
  }
  if (media_type == "image/gif") {
    if (bytes.size() < 13) return false;
    size_t pos = 13;
    if ((bytes[10] & 0x80u) != 0) pos += 3u * (1u << ((bytes[10] & 0x07u) + 1u));
    auto skip_sub_blocks = [&]() noexcept {
      while (pos < bytes.size()) {
        const uint8_t len = bytes[pos++];
        if (len == 0) return true;
        if (len > bytes.size() - pos) { pos = bytes.size(); return false; }
        pos += len;
      }
      return false;
    };
    while (pos < bytes.size()) {
      const uint8_t introducer = bytes[pos++];
      if (introducer == 0x3B) break;
      if (introducer == 0x21 && pos < bytes.size()) {
        const uint8_t label = bytes[pos++];
        if (label == 0xF9 && pos + 2 < bytes.size() && bytes[pos] >= 1 && (bytes[pos + 1] & 0x01u) != 0) return true;
        if (!skip_sub_blocks()) break;
      } else if (introducer == 0x2C && pos + 9 <= bytes.size()) {
        const uint8_t packed = bytes[pos + 8];
        pos += 9;
        if ((packed & 0x80u) != 0) pos += 3u * (1u << ((packed & 0x07u) + 1u));
        if (pos >= bytes.size()) break;
        ++pos;  // LZW minimum code size
        if (!skip_sub_blocks()) break;
      } else {
        break;
      }
    }
  }
  return false;
}

// stb 对部分尾部缺失文件会补色解码；准入前要求格式结束标记完整，贴近 sharp failOn=error
bool hasCompleteImageTrailer(std::span<const uint8_t> bytes, std::string_view media_type) {
  if (media_type == "image/jpeg") {
    for (size_t i = bytes.size(); i >= 2; --i) {
      if (bytes[i - 2] == 0xFF && bytes[i - 1] == 0xD9) return true;
    }
    return false;
  }
  if (media_type == "image/png") {
    size_t pos = 8;
    while (pos + 12 <= bytes.size()) {
      const uint32_t len = readBe32(bytes.data() + pos);
      if (len > bytes.size() - pos - 12) break;
      if (std::memcmp(bytes.data() + pos + 4, "IEND", 4) == 0) return true;
      pos += 12 + len;
    }
    return false;
  }
  if (media_type == "image/gif") {
    return std::find(bytes.begin(), bytes.end(), static_cast<uint8_t>(0x3B)) != bytes.end();
  }
  return true;
}
// 解码结果：stb 保留其已分配缓冲所有权，WebP 使用 libwebp 写入自有 vector，避免整幅 RGBA 复制
struct DecodedRgba8 {
  struct StbiDeleter {
    void operator()(stbi_uc* p) const noexcept {
      if (p) stbi_image_free(p);
    }
  };
  int width = 0;
  int height = 0;
  std::unique_ptr<stbi_uc, StbiDeleter> stbi;
  std::vector<uint8_t> owned;
  const uint8_t* data() const noexcept { return stbi ? stbi.get() : owned.data(); }
  uint8_t* mutable_data() noexcept { return stbi ? stbi.get() : owned.data(); }
};

// 完整解码任意支持格式为 RGBA8；PNG/JPEG/GIF 走 stb，WebP 走内置 libwebp
bool decodeAnyImageRgba8(std::span<const uint8_t> raw_bytes,
                         std::string_view media_type,
                         DecodedRgba8& out,
                         uint64_t max_pixels) {
  out = DecodedRgba8{};
  if (raw_bytes.empty() || raw_bytes.size() > static_cast<size_t>(INT32_MAX)) return false;
  if (media_type == "image/webp") {
    return decodeWebpRgba8(raw_bytes, max_pixels, out.width, out.height, out.owned);
  }
  if (!hasCompleteImageTrailer(raw_bytes, media_type)) return false;
  int comp = 0;
  stbi_uc* decoded = stbi_load_from_memory(raw_bytes.data(), static_cast<int>(raw_bytes.size()),
                                           &out.width, &out.height, &comp, 4);
  if (decoded == nullptr || out.width <= 0 || out.height <= 0 ||
      static_cast<uint64_t>(out.width) * static_cast<uint64_t>(out.height) > max_pixels) {
    if (decoded) stbi_image_free(decoded);
    return false;
  }
  out.stbi.reset(decoded);
  return true;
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
  // 按原版 v41 视觉编码行换行符与起止标记计费公式：gy * (gx + 1) + 2
  const int64_t tokens = gy * (gx + 1) + 2;
  return tokens > INT32_MAX ? INT32_MAX : static_cast<int>(tokens);
}

Result<NormalizedImageVariant> normalizeRequestImage(
    std::string_view attachment_hash,
    std::span<const uint8_t> raw_bytes,
    const ImageNormalizePolicy& policy,
    const std::filesystem::path& dsh_home) {
  if (raw_bytes.empty()) {
    return Error::make(ErrorDomain::Llm, "INVALID_REQUEST", "Image attachment payload is empty");
  }
  if (static_cast<int64_t>(raw_bytes.size()) > kMaxRawImageBytes) {
    return Error::make(ErrorDomain::Llm, "INVALID_REQUEST",
                       "Image exceeds the 32 MiB per-image limit");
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
  const std::string_view ns =
      policy.cache_namespace.empty() ? std::string_view("std") : std::string_view(policy.cache_namespace);
  const int64_t max_bytes = (policy.max_bytes > 0) ? policy.max_bytes : kMaxNormalizedBytes;
  const int64_t target_bytes =
      (policy.target_bytes > 0 && policy.target_bytes <= max_bytes) ? policy.target_bytes : max_bytes;

  const bool passthrough_format =
      (meta->media_type == "image/png" || meta->media_type == "image/jpeg" || meta->media_type == "image/webp");
  // 原版仅在原尺寸满足目标且原字节不超过软目标时直通，不入请求缓存
  if (passthrough_format &&
      satisfiesDimensionPolicy(meta->width, meta->height, policy) &&
      static_cast<int64_t>(raw_bytes.size()) <= target_bytes) {
    const bool has_alpha = sourceImageHasAlpha(raw_bytes, meta->media_type);
    NormalizedImageVariant out;
    out.attachment_id = att_id;
    out.variant_id = "sha256:" + crypto::sha256Hex(std::string(ns) + ":passthrough:" + bare_hex);
    out.media_type = meta->media_type;
    out.width = meta->width;
    out.height = meta->height;
    out.has_alpha = has_alpha;
    out.bytes.assign(raw_bytes.begin(), raw_bytes.end());
    return out;
  }

  const auto [target_w, target_h] = computeTargetDimensions(meta->width, meta->height, policy);
  // 缓存键包含命名空间、目标尺寸、软硬字节预算，避免不同路由或历史策略串用
  const std::string cache_key = std::string(kRequestTransformVersion) + ":" + std::string(ns) + ":" +
                                bare_hex + ":" + std::to_string(target_w) + "x" + std::to_string(target_h) + ":" +
                                std::to_string(target_bytes) + ":" + std::to_string(max_bytes);
  const std::string variant_hex = crypto::sha256Hex(cache_key);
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
        if (!cbytes.empty() && static_cast<int64_t>(cbytes.size()) <= max_bytes && mj.is_object()) {
          const std::string media = mj.value("mediaType", std::string{});
          const int cw = mj.value("width", 0);
          const int ch = mj.value("height", 0);
          const auto detected = compat::inspectImageBytes(cbytes);
          // 缓存命中必须由当前字节重新核实格式与尺寸，避免损坏或不同步的元数据进入模型请求
          if ((media == "image/jpeg" || media == "image/webp") && cw > 0 && ch > 0 &&
              cw <= target_w && ch <= target_h && detected.has_value() &&
              detected->media_type == media && detected->width == cw && detected->height == ch) {
            NormalizedImageVariant cached;
            cached.attachment_id = att_id;
            cached.variant_id = variant_id;
            cached.media_type = media;
            cached.width = cw;
            cached.height = ch;
            cached.has_alpha = mj.value("hasAlpha", false);
            cached.bytes = std::move(cbytes);
            return cached;
          }
        }
      } catch (...) {
      }
    }
  }

  DecodedRgba8 decoded;
  if (!decodeAnyImageRgba8(raw_bytes, meta->media_type, decoded,
                           static_cast<uint64_t>(kMaxDecodePixels))) {
    return Error::make(ErrorDomain::Llm, "UNSUPPORTED_CONTENT",
                       "Failed to decode image bytes for normalization");
  }
  const int dec_w = decoded.width;
  const int dec_h = decoded.height;
  const uint8_t* decoded_rgba = decoded.data();

  auto [final_w, final_h] = computeTargetDimensions(dec_w, dec_h, policy);
  const bool has_alpha = sourceImageHasAlpha(raw_bytes, meta->media_type);
  std::vector<uint8_t> encoded;
  std::string out_mime;
  // 原版请求期在质量梯度仍超硬上限时按长边循环缩小；只有 1x1 仍超限才失败
  for (;;) {
    std::vector<uint8_t> resized;
    const uint8_t* pixels = decoded_rgba;
    if (final_w != dec_w || final_h != dec_h) {
      resized = downsampleRgba8(decoded_rgba, dec_w, dec_h, final_w, final_h);
      pixels = resized.data();
    }
    if (!encodeNormalizedRgba(pixels, final_w, final_h, target_bytes, has_alpha, encoded, out_mime)) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED",
                         has_alpha ? "WebP normalization encode failed" : "JPEG normalization encode failed");
    }
    if (static_cast<int64_t>(encoded.size()) <= max_bytes) break;
    const int long_edge = std::max(final_w, final_h);
    if (long_edge == 1) {
      return Error::make(ErrorDomain::Llm, "IMAGE_REQUEST_TOO_LARGE",
                         "Image still exceeds the " + std::to_string(max_bytes) + "-byte request limit at 1x1 pixels");
    }
    const double divisor = std::max(1.1, std::sqrt(static_cast<double>(encoded.size()) /
                                                  (0.95 * static_cast<double>(max_bytes))));
    const int next_edge = std::max(1, std::min(long_edge - 1, static_cast<int>(std::floor(long_edge / divisor))));
    std::tie(final_w, final_h) = longEdgeDimensionsOriginal(dec_w, dec_h, next_edge);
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

Result<NormalizedImageVariant> normalizeDeepSeekRequestImage(
    std::string_view attachment_hash,
    std::span<const uint8_t> raw_bytes,
    const std::filesystem::path& dsh_home) {
  ImageNormalizePolicy policy;
  policy.cache_namespace = "v41";
  policy.max_grid_tokens = kMaxGridTokens;
  policy.max_width = kMaxDeepSeekDimension;
  policy.max_height = kMaxDeepSeekDimension;
  policy.max_bytes = kMaxNormalizedBytes;
  policy.target_bytes = kMaxRequestTargetBytes;
  return normalizeRequestImage(attachment_hash, raw_bytes, policy, dsh_home);
}

Result<NormalizedImageVariant> normalizeReadImage(std::span<const uint8_t> raw_bytes) {
  if (raw_bytes.empty()) {
    return Error::make(ErrorDomain::Format, "INVALID_IMAGE", "Image file is empty");
  }
  if (static_cast<int64_t>(raw_bytes.size()) > kReadMaxSourceBytes) {
    return Error::make(ErrorDomain::Format, "IMAGE_TOO_LARGE", "Image exceeds the 50 MiB per-image limit");
  }
  // PNG 头部自带未旋转尺寸；先按原版顺序检查总像素，再检查单边，inspector 对超大单边可能直接拒绝
  if (raw_bytes.size() >= 24 && raw_bytes[0] == 0x89 && raw_bytes[1] == 0x50 &&
      raw_bytes[2] == 0x4E && raw_bytes[3] == 0x47) {
    const uint32_t png_w = readBe32(raw_bytes.data() + 16);
    const uint32_t png_h = readBe32(raw_bytes.data() + 20);
    if (static_cast<uint64_t>(png_w) * static_cast<uint64_t>(png_h) > static_cast<uint64_t>(kReadMaxSourcePixels)) {
      return Error::make(ErrorDomain::Format, "IMAGE_TOO_MANY_PIXELS",
                         "Image exceeds the 64000000-pixel decoded-size limit; downscale the image and read the smaller copy");
    }
    if (png_w > static_cast<uint32_t>(kReadMaxSourceDimension) ||
        png_h > static_cast<uint32_t>(kReadMaxSourceDimension)) {
      return Error::make(ErrorDomain::Format, "IMAGE_DIMENSION_TOO_LARGE",
                         "Image side exceeds the 65535px limit; downscale the image and read the smaller copy");
    }
  }
  const auto meta = compat::inspectImageBytes(raw_bytes);
  if (!meta.has_value() || meta->width <= 0 || meta->height <= 0) {
    return Error::make(ErrorDomain::Format, "INVALID_IMAGE",
                       "The file content is not a supported PNG/JPEG/WebP/GIF image");
  }
  int orientation = 1;
  if (meta->media_type == "image/jpeg") orientation = readJpegExifOrientation(raw_bytes);
  else if (meta->media_type == "image/png") orientation = readPngExifOrientation(raw_bytes);
  else if (meta->media_type == "image/webp") orientation = readWebpExifOrientation(raw_bytes);
  int source_w = meta->width;
  int source_h = meta->height;
  if (orientation >= 5 && orientation <= 8) std::swap(source_w, source_h);
  if (static_cast<int64_t>(source_w) * static_cast<int64_t>(source_h) > kReadMaxSourcePixels) {
    return Error::make(ErrorDomain::Format, "IMAGE_TOO_MANY_PIXELS",
                       "Image exceeds the 64000000-pixel decoded-size limit; downscale the image and read the smaller copy");
  }
  if (source_w > kReadMaxSourceDimension || source_h > kReadMaxSourceDimension) {
    return Error::make(ErrorDomain::Format, "IMAGE_DIMENSION_TOO_LARGE",
                       "Image side exceeds the 65535px limit; downscale the image and read the smaller copy");
  }

  DecodedRgba8 decoded;
  if (!decodeAnyImageRgba8(raw_bytes, meta->media_type, decoded,
                           static_cast<uint64_t>(kReadMaxSourcePixels))) {
    return Error::make(ErrorDomain::Format, "INVALID_IMAGE",
                       "The bytes do not decode as a supported PNG/JPEG/WebP/GIF image; the file may be truncated or corrupt");
  }
  int decoded_w = decoded.width;
  int decoded_h = decoded.height;
  const size_t decoded_size = static_cast<size_t>(decoded_w) * static_cast<size_t>(decoded_h) * 4u;
  applyExifOrientation(decoded.mutable_data(), decoded_size, decoded_w, decoded_h, orientation);

  ImageNormalizePolicy policy;
  policy.cache_namespace = "read";
  policy.max_grid_tokens = 0;
  policy.max_width = kReadMaxOutputDimension;
  policy.max_height = kReadMaxOutputDimension;
  policy.max_pixels = kReadMaxOutputPixels;
  policy.max_bytes = kReadMaxOutputBytes;

  bool clean = false;
  if (meta->media_type == "image/png") clean = isCleanPng(raw_bytes);
  else if (meta->media_type == "image/jpeg") clean = isCleanJpeg(raw_bytes);
  else if (meta->media_type == "image/webp") clean = isCleanWebp(raw_bytes);
  const bool passthrough = clean && satisfiesDimensionPolicy(decoded_w, decoded_h, policy) &&
                           static_cast<int64_t>(raw_bytes.size()) <= kReadMaxOutputBytes;
  if (passthrough) {
    NormalizedImageVariant out;
    out.attachment_id = "sha256:" + crypto::sha256Hex(
        std::string_view(reinterpret_cast<const char*>(raw_bytes.data()), raw_bytes.size()));
    out.variant_id = out.attachment_id;
    out.media_type = meta->media_type;
    out.width = decoded_w;
    out.height = decoded_h;
    out.has_alpha = sourceImageHasAlpha(raw_bytes, meta->media_type);
    out.bytes.assign(raw_bytes.begin(), raw_bytes.end());
    return out;
  }

  // 原版 initialDimensions：先按总像素预算等比缩小，再按长边上限独立向下取整
  auto [final_w, final_h] = requestImageDimensionsOriginal(decoded_w, decoded_h,
                                                           kReadMaxOutputPixels, 0, 0);
  const int budget_long = std::max(final_w, final_h);
  if (budget_long > kReadMaxOutputDimension) {
    const double scale = static_cast<double>(kReadMaxOutputDimension) / budget_long;
    final_w = std::max(1, static_cast<int>(std::floor(final_w * scale)));
    final_h = std::max(1, static_cast<int>(std::floor(final_h * scale)));
  }
  std::vector<uint8_t> resized;
  const uint8_t* pixels = decoded.data();
  if (final_w != decoded_w || final_h != decoded_h) {
    resized = downsampleRgba8(pixels, decoded_w, decoded_h, final_w, final_h);
    pixels = resized.data();
  }
  const bool has_alpha = sourceImageHasAlpha(raw_bytes, meta->media_type);

  std::vector<uint8_t> encoded;
  std::string out_mime;
  if (!encodeNormalizedRgba(pixels, final_w, final_h, kReadMaxOutputBytes, has_alpha, encoded, out_mime)) {
    return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED",
                       has_alpha ? "WebP normalization encode failed" : "JPEG normalization encode failed");
  }

  NormalizedImageVariant result;
  result.attachment_id = "sha256:" + crypto::sha256Hex(
      std::string_view(reinterpret_cast<const char*>(encoded.data()), encoded.size()));
  result.variant_id = result.attachment_id;
  result.media_type = std::move(out_mime);
  result.width = final_w;
  result.height = final_h;
  result.has_alpha = has_alpha;
  if (final_w != decoded_w || final_h != decoded_h) {
    result.original_width = decoded_w;
    result.original_height = decoded_h;
  }
  result.bytes = std::move(encoded);
  return result;
}

}  // namespace dsh::llm
