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
#include <span>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <limits>
#  include <windows.h>
#  include <objbase.h>
#  include <wincodec.h>
#endif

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

// 按单边上限、总像素预算与 v41 网格块预算计算等比下采样后的目标尺寸
std::pair<int, int> computeTargetDimensions(int width, int height,
                                            const ImageNormalizePolicy& policy) noexcept {
  if (satisfiesDimensionPolicy(width, height, policy)) {
    return {width, height};
  }
  double scale = 1.0;
  if (policy.max_width > 0 && width > policy.max_width) {
    scale = std::min(scale, static_cast<double>(policy.max_width) / static_cast<double>(width));
  }
  if (policy.max_height > 0 && height > policy.max_height) {
    scale = std::min(scale, static_cast<double>(policy.max_height) / static_cast<double>(height));
  }
  if (policy.max_pixels > 0) {
    const double cur_pixels = static_cast<double>(width) * static_cast<double>(height);
    if (cur_pixels > static_cast<double>(policy.max_pixels)) {
      scale = std::min(scale, std::sqrt(static_cast<double>(policy.max_pixels) / cur_pixels));
    }
  }
  if (policy.max_grid_tokens > 0) {
    const int cur_tokens = computeV41ImageGridTokens(width, height);
    if (cur_tokens > policy.max_grid_tokens) {
      scale = std::min(scale, std::sqrt(static_cast<double>(policy.max_grid_tokens) /
                                        static_cast<double>(cur_tokens)));
    }
  }
  int tw = std::max(1, static_cast<int>(std::floor(width * scale)));
  int th = std::max(1, static_cast<int>(std::floor(height * scale)));
  while (!satisfiesDimensionPolicy(tw, th, policy) && (tw > 1 || th > 1)) {
    scale *= 0.97;
    tw = std::max(1, static_cast<int>(std::floor(width * scale)));
    th = std::max(1, static_cast<int>(std::floor(height * scale)));
  }
  return {tw, th};
}

// 将 RGBA8 图像按指定质量梯度编码为 JPEG 并收敛至字节上限；composite_white 为 true 时按白底合成 Alpha
bool encodeRgbaAsJpeg(const std::vector<uint8_t>& rgba,
                      int width,
                      int height,
                      bool composite_white,
                      int64_t max_bytes,
                      std::vector<uint8_t>& out_bytes,
                      std::span<const int> qualities) {
  std::vector<uint8_t> rgb(static_cast<size_t>(width) * static_cast<size_t>(height) * 3u);
  for (size_t px = 0, dst = 0; px + 3 < rgba.size(); px += 4, dst += 3) {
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
  for (int quality : qualities) {
    out_bytes.clear();
    if (stbi_write_jpg_to_func(&appendStbiBytes, &out_bytes, width, height, 3, rgb.data(), quality) != 0 &&
        !out_bytes.empty() && static_cast<int64_t>(out_bytes.size()) <= max_bytes) {
      return true;
    }
  }
  return !out_bytes.empty();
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
      const uint8_t* tiff = bytes.data() + pos + 8;
      const size_t tiff_len = seg_len - 8;
      if (tiff_len >= 8) {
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
        if ((little || big) && r16(2) == 42) {
          const size_t ifd0 = r32(4);
          if (ifd0 + 2 <= tiff_len) {
            const size_t count = r16(ifd0);
            for (size_t i = 0; i < count; ++i) {
              const size_t entry = ifd0 + 2 + i * 12;
              if (entry + 12 > tiff_len) break;
              if (r16(entry) == 0x0112 && r16(entry + 2) == 3 && r32(entry + 4) >= 1) {
                const int value = static_cast<int>(r16(entry + 8));
                if (value >= 1 && value <= 8) return value;
              }
            }
          }
        }
      }
    }
    pos += seg_len;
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
      if ((flags & 0x3E) != 0) return false;  // 动画/ICC/EXIF/XMP 均触发转换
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

#ifdef _WIN32
// 通过 Windows 原生 WIC 解码系统支持的图像格式（如 WebP）为 RGBA8，本地定义标准 GUID 避免额外链接 windowscodecs
bool decodeImageWithWicRgba8(std::span<const uint8_t> raw_bytes,
                             int& out_w,
                             int& out_h,
                             std::vector<uint8_t>& out_rgba,
                             uint64_t max_pixels = static_cast<uint64_t>(kMaxDecodePixels)) {
  if (raw_bytes.empty() || raw_bytes.size() > static_cast<size_t>((std::numeric_limits<DWORD>::max)())) {
    return false;
  }
  constexpr CLSID kClsidWicImagingFactory = {
      0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
  constexpr GUID kWicPixelFormat32bppRgba = {
      0xf5c7ad2d, 0x6a8d, 0x43dd, {0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9}};

  const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  if (FAILED(com_hr) && com_hr != RPC_E_CHANGED_MODE) {
    return false;
  }

  // 局部 RAII 守卫确保任意早退或缓冲分配抛异常时均逆序释放 COM 接口并反初始化 COM
  struct ComInitGuard {
    bool owned = false;
    ~ComInitGuard() {
      if (owned) CoUninitialize();
    }
  } com_guard{SUCCEEDED(com_hr)};

  struct WicResources {
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    ~WicResources() {
      if (converter) converter->Release();
      if (frame) frame->Release();
      if (decoder) decoder->Release();
      if (stream) stream->Release();
      if (factory) factory->Release();
    }
  } wic;

  if (SUCCEEDED(CoCreateInstance(kClsidWicImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&wic.factory))) &&
      wic.factory &&
      SUCCEEDED(wic.factory->CreateStream(&wic.stream)) && wic.stream &&
      SUCCEEDED(wic.stream->InitializeFromMemory(
          const_cast<BYTE*>(reinterpret_cast<const BYTE*>(raw_bytes.data())),
          static_cast<DWORD>(raw_bytes.size()))) &&
      SUCCEEDED(wic.factory->CreateDecoderFromStream(
          wic.stream, nullptr, WICDecodeMetadataCacheOnLoad, &wic.decoder)) &&
      wic.decoder &&
      SUCCEEDED(wic.decoder->GetFrame(0, &wic.frame)) && wic.frame) {
    UINT w = 0, h = 0;
    // 无符号先判单边与总像素及步长上限，避免乘法溢出与 UINT 步长截断
    if (SUCCEEDED(wic.frame->GetSize(&w, &h)) && w > 0 && h > 0 &&
        w <= static_cast<UINT>(max_pixels) &&
        h <= static_cast<UINT>(max_pixels) &&
        static_cast<uint64_t>(w) * static_cast<uint64_t>(h) <= max_pixels &&
        static_cast<uint64_t>(w) * 4ull <= static_cast<uint64_t>((std::numeric_limits<UINT>::max)()) &&
        SUCCEEDED(wic.factory->CreateFormatConverter(&wic.converter)) && wic.converter &&
        SUCCEEDED(wic.converter->Initialize(wic.frame, kWicPixelFormat32bppRgba, WICBitmapDitherTypeNone,
                                            nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
      const uint64_t stride = static_cast<uint64_t>(w) * 4ull;
      const uint64_t total_bytes = stride * static_cast<uint64_t>(h);
      if (total_bytes <= static_cast<uint64_t>((std::numeric_limits<UINT>::max)())) {
        out_rgba.resize(static_cast<size_t>(total_bytes));
        if (SUCCEEDED(wic.converter->CopyPixels(nullptr, static_cast<UINT>(stride),
                                                static_cast<UINT>(total_bytes), out_rgba.data()))) {
          out_w = static_cast<int>(w);
          out_h = static_cast<int>(h);
          return true;
        }
        out_rgba.clear();
      }
    }
  }
  return false;
}
#endif

// 按 EXIF 方向重排 RGBA 像素（方向 5-8 会交换宽高）
void applyExifOrientation(std::vector<uint8_t>& rgba, int& width, int& height, int orientation) {
  if (orientation <= 1 || orientation > 8 || rgba.empty()) return;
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
      std::memcpy(dst.data() + dst_off, rgba.data() + src_off, 4u);
    }
  }
  rgba = std::move(dst);
  width = dw;
  height = dh;
}

// 完整解码任意支持格式为 RGBA8；PNG/JPEG/GIF 走 stb，WebP 在 Windows 走 WIC
bool decodeAnyImageRgba8(std::span<const uint8_t> raw_bytes,
                         std::string_view media_type,
                         int& width,
                         int& height,
                         std::vector<uint8_t>& out_rgba) {
  if (raw_bytes.empty() || raw_bytes.size() > static_cast<size_t>(INT32_MAX)) return false;
  if (media_type == "image/webp") {
#ifdef _WIN32
    return decodeImageWithWicRgba8(raw_bytes, width, height, out_rgba,
                                   static_cast<uint64_t>(kReadMaxSourcePixels));
#else
    return false;
#endif
  }
  int comp = 0;
  stbi_uc* decoded = stbi_load_from_memory(raw_bytes.data(), static_cast<int>(raw_bytes.size()),
                                           &width, &height, &comp, 4);
  if (decoded == nullptr) return false;
  out_rgba.assign(decoded, decoded + static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
  stbi_image_free(decoded);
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

  const bool passthrough_format =
      (meta->media_type == "image/png" || meta->media_type == "image/jpeg" || meta->media_type == "image/webp");
  if (passthrough_format &&
      satisfiesDimensionPolicy(meta->width, meta->height, policy) &&
      static_cast<int64_t>(raw_bytes.size()) <= max_bytes) {
    int info_w = 0, info_h = 0, info_comp = 0;
    bool has_alpha = false;
    if (stbi_info_from_memory(raw_bytes.data(), static_cast<int>(raw_bytes.size()), &info_w, &info_h, &info_comp) != 0) {
      has_alpha = (info_comp == 2 || info_comp == 4);
    }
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
  // DeepSeek 默认 v41 策略沿用既有缓存键以稳定复用历史磁盘缓存；其余策略附带命名空间与字节上限避免串缓存
  const bool use_legacy_v41_key =
      (ns == "v41" && policy.max_grid_tokens == kMaxGridTokens &&
       (policy.max_width == 0 || policy.max_width == kMaxDeepSeekDimension) &&
       (policy.max_height == 0 || policy.max_height == kMaxDeepSeekDimension) &&
       policy.max_pixels <= 0 && policy.max_bytes == kMaxNormalizedBytes);
  const std::string cache_key =
      use_legacy_v41_key
          ? ("v41:norm:" + bare_hex + ":" + std::to_string(target_w) + "x" + std::to_string(target_h))
          : (std::string(ns) + ":norm:" + bare_hex + ":" + std::to_string(target_w) + "x" +
             std::to_string(target_h) + ":" + std::to_string(max_bytes));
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
  struct StbiFreeGuard {
    stbi_uc* p;
    ~StbiFreeGuard() {
      if (p) stbi_image_free(p);
    }
  } guard{decoded};

  const uint8_t* decoded_rgba = decoded;
#ifdef _WIN32
  std::vector<uint8_t> wic_rgba;
  if (decoded_rgba == nullptr && meta->media_type == "image/webp") {
    if (decodeImageWithWicRgba8(raw_bytes, dec_w, dec_h, wic_rgba)) {
      decoded_rgba = wic_rgba.data();
    }
  }
#endif
  if (decoded_rgba == nullptr) {
    // 走到此处意味着图像已超出目标尺寸或字节预算，无法解码时拒绝静默违规透传
    if (meta->media_type == "image/webp") {
      return Error::make(ErrorDomain::Llm, "UNSUPPORTED_CONTENT",
                         "WebP image exceeds target size/dimension limits and cannot be transcoded");
    }
    return Error::make(ErrorDomain::Llm, "UNSUPPORTED_CONTENT", "Failed to decode image bytes for normalization");
  }

  if (dec_w <= 0 || dec_h <= 0 ||
      static_cast<int64_t>(dec_w) * static_cast<int64_t>(dec_h) > kMaxDecodePixels) {
    return Error::make(ErrorDomain::Llm, "IMAGE_DECODE_BOMB",
                       "Decoded image dimensions exceed 36M pixel safety threshold");
  }

  auto [final_w, final_h] = computeTargetDimensions(dec_w, dec_h, policy);
  const std::vector<uint8_t> resized = downsampleRgba8(decoded_rgba, dec_w, dec_h, final_w, final_h);

  bool has_alpha = false;
  for (size_t i = 3; i < resized.size(); i += 4) {
    if (resized[i] < 255) {
      has_alpha = true;
      break;
    }
  }

  static constexpr int kInitialJpegQualities[] = {85, 75, 60};
  static constexpr int kIterJpegQualities[] = {80, 65};

  std::vector<uint8_t> encoded;
  std::string out_mime;
  if (has_alpha) {
    out_mime = "image/png";
    if (stbi_write_png_to_func(&appendStbiBytes, &encoded, final_w, final_h, 4,
                               resized.data(), final_w * 4) == 0 ||
        encoded.empty()) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED", "PNG normalization encode failed");
    }
    // 透明 PNG 超出字节上限时，回退为白底合成 JPEG（85/75/60）
    if (static_cast<int64_t>(encoded.size()) > max_bytes) {
      std::vector<uint8_t> jpeg_bytes;
      if (encodeRgbaAsJpeg(resized, final_w, final_h, /*composite_white=*/true,
                           max_bytes, jpeg_bytes, kInitialJpegQualities) &&
          !jpeg_bytes.empty()) {
        encoded = std::move(jpeg_bytes);
        out_mime = "image/jpeg";
        has_alpha = false;
      }
    }
  } else {
    out_mime = "image/jpeg";
    if (!encodeRgbaAsJpeg(resized, final_w, final_h, /*composite_white=*/false,
                          max_bytes, encoded, kInitialJpegQualities)) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED", "JPEG normalization encode failed");
    }
  }

  // 若仍超字节上限，按最多 10 轮迭代从原始解码缓冲重新下采样并转 JPEG（80/65）收敛
  constexpr int kMaxByteConvergenceRounds = 10;
  for (int round = 0;
       round < kMaxByteConvergenceRounds &&
       static_cast<int64_t>(encoded.size()) > max_bytes &&
       (final_w > 1 || final_h > 1);
       ++round) {
    const double shrink = std::clamp(
        std::sqrt(static_cast<double>(max_bytes) * 0.88 / static_cast<double>(encoded.size())),
        0.35, 0.88);
    int next_w = std::max(1, static_cast<int>(std::floor(final_w * shrink)));
    int next_h = std::max(1, static_cast<int>(std::floor(final_h * shrink)));
    // 每轮至少缩减 1 像素（直至 1x1），防止小尺寸取整停滞
    if (next_w == final_w && final_w > 1) --next_w;
    if (next_h == final_h && final_h > 1) --next_h;
    final_w = next_w;
    final_h = next_h;

    const std::vector<uint8_t> shrunk = downsampleRgba8(decoded_rgba, dec_w, dec_h, final_w, final_h);
    std::vector<uint8_t> shrunk_jpeg;
    if (!encodeRgbaAsJpeg(shrunk, final_w, final_h, /*composite_white=*/true,
                          max_bytes, shrunk_jpeg, kIterJpegQualities) ||
        shrunk_jpeg.empty()) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED", "JPEG normalization encode failed");
    }
    encoded = std::move(shrunk_jpeg);
    out_mime = "image/jpeg";
    has_alpha = false;
  }

  if (static_cast<int64_t>(encoded.size()) > max_bytes) {
    return Error::make(ErrorDomain::Llm, "INVALID_REQUEST",
                       "Normalized image still exceeds " + std::to_string(max_bytes) + " byte budget");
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
  return normalizeRequestImage(attachment_hash, raw_bytes, policy, dsh_home);
}

Result<NormalizedImageVariant> normalizeReadImage(std::span<const uint8_t> raw_bytes) {
  if (raw_bytes.empty()) {
    return Error::make(ErrorDomain::Format, "INVALID_IMAGE", "Image file is empty");
  }
  if (static_cast<int64_t>(raw_bytes.size()) > kReadMaxSourceBytes) {
    return Error::make(ErrorDomain::Format, "IMAGE_TOO_LARGE", "Image exceeds the 50 MiB per-image limit");
  }
  const auto meta = compat::inspectImageBytes(raw_bytes);
  if (!meta.has_value() || meta->width <= 0 || meta->height <= 0) {
    return Error::make(ErrorDomain::Format, "UNSUPPORTED_IMAGE_FORMAT",
                       "The file content is not a supported PNG/JPEG/WebP/GIF image");
  }
  const int orientation = meta->media_type == "image/jpeg" ? readJpegExifOrientation(raw_bytes) : 1;
  int source_w = meta->width;
  int source_h = meta->height;
  if (orientation >= 5 && orientation <= 8) std::swap(source_w, source_h);
  if (source_w > kReadMaxSourceDimension || source_h > kReadMaxSourceDimension) {
    return Error::make(ErrorDomain::Format, "IMAGE_DIMENSION_TOO_LARGE",
                       "Image side exceeds the 65535px limit; downscale the image and read the smaller copy");
  }
  if (static_cast<int64_t>(source_w) * static_cast<int64_t>(source_h) > kReadMaxSourcePixels) {
    return Error::make(ErrorDomain::Format, "IMAGE_TOO_MANY_PIXELS",
                       "Image exceeds the 64000000-pixel decoded-size limit; downscale the image and read the smaller copy");
  }

  int decoded_w = 0;
  int decoded_h = 0;
  std::vector<uint8_t> decoded_rgba;
  if (!decodeAnyImageRgba8(raw_bytes, meta->media_type, decoded_w, decoded_h, decoded_rgba)) {
    return Error::make(ErrorDomain::Format, "INVALID_IMAGE",
                       "The bytes do not decode as a supported PNG/JPEG/WebP/GIF image; the file may be truncated or corrupt");
  }
  if (decoded_w <= 0 || decoded_h <= 0 ||
      static_cast<int64_t>(decoded_w) * static_cast<int64_t>(decoded_h) > kReadMaxSourcePixels) {
    return Error::make(ErrorDomain::Format, "INVALID_IMAGE", "Decoded image dimensions are invalid or exceed the limit");
  }
  applyExifOrientation(decoded_rgba, decoded_w, decoded_h, orientation);

  ImageNormalizePolicy policy;
  policy.cache_namespace = "read";
  policy.max_grid_tokens = 0;
  policy.max_width = kReadMaxOutputDimension;
  policy.max_height = kReadMaxOutputDimension;
  policy.max_pixels = kReadMaxOutputPixels;
  policy.max_bytes = kReadMaxOutputBytes;

  const std::string normalized_id = "sha256:" + crypto::sha256Hex(
      std::string_view(reinterpret_cast<const char*>(raw_bytes.data()), raw_bytes.size()));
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
    out.has_alpha = false;
    out.bytes.assign(raw_bytes.begin(), raw_bytes.end());
    return out;
  }

  auto [final_w, final_h] = computeTargetDimensions(decoded_w, decoded_h, policy);
  const std::vector<uint8_t> resized = downsampleRgba8(decoded_rgba.data(), decoded_w, decoded_h, final_w, final_h);
  bool has_alpha = false;
  for (size_t i = 3; i < resized.size(); i += 4) {
    if (resized[i] < 255) { has_alpha = true; break; }
  }

  static constexpr int kInitialJpegQualities[] = {85, 75, 60};
  static constexpr int kIterJpegQualities[] = {80, 65};
  std::vector<uint8_t> encoded;
  std::string out_mime;
  if (has_alpha) {
    out_mime = "image/png";
    if (stbi_write_png_to_func(&appendStbiBytes, &encoded, final_w, final_h, 4,
                               resized.data(), final_w * 4) == 0 || encoded.empty()) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED", "PNG normalization encode failed");
    }
    if (static_cast<int64_t>(encoded.size()) > kReadMaxOutputBytes) {
      std::vector<uint8_t> jpeg_bytes;
      if (encodeRgbaAsJpeg(resized, final_w, final_h, /*composite_white=*/true,
                           kReadMaxOutputBytes, jpeg_bytes, kInitialJpegQualities) && !jpeg_bytes.empty()) {
        encoded = std::move(jpeg_bytes);
        out_mime = "image/jpeg";
        has_alpha = false;
      }
    }
  } else {
    out_mime = "image/jpeg";
    if (!encodeRgbaAsJpeg(resized, final_w, final_h, /*composite_white=*/false,
                          kReadMaxOutputBytes, encoded, kInitialJpegQualities)) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED", "JPEG normalization encode failed");
    }
  }

  constexpr int kMaxByteConvergenceRounds = 10;
  for (int round = 0;
       round < kMaxByteConvergenceRounds &&
       static_cast<int64_t>(encoded.size()) > kReadMaxOutputBytes && (final_w > 1 || final_h > 1);
       ++round) {
    const double shrink = std::clamp(
        std::sqrt(static_cast<double>(kReadMaxOutputBytes) * 0.88 / static_cast<double>(encoded.size())),
        0.35, 0.88);
    int next_w = std::max(1, static_cast<int>(std::floor(final_w * shrink)));
    int next_h = std::max(1, static_cast<int>(std::floor(final_h * shrink)));
    if (next_w == final_w && final_w > 1) --next_w;
    if (next_h == final_h && final_h > 1) --next_h;
    final_w = next_w;
    final_h = next_h;
    const std::vector<uint8_t> shrunk = downsampleRgba8(decoded_rgba.data(), decoded_w, decoded_h, final_w, final_h);
    std::vector<uint8_t> shrunk_jpeg;
    if (!encodeRgbaAsJpeg(shrunk, final_w, final_h, /*composite_white=*/true,
                          kReadMaxOutputBytes, shrunk_jpeg, kIterJpegQualities) || shrunk_jpeg.empty()) {
      return Error::make(ErrorDomain::Internal, "IMAGE_ENCODE_FAILED", "JPEG normalization encode failed");
    }
    encoded = std::move(shrunk_jpeg);
    out_mime = "image/jpeg";
    has_alpha = false;
  }
  if (static_cast<int64_t>(encoded.size()) > kReadMaxOutputBytes) {
    return Error::make(ErrorDomain::Format, "IMAGE_TOO_LARGE", "Normalized image still exceeds the 4 MiB byte budget");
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
  (void)normalized_id;
  return result;
}

}  // namespace dsh::llm
