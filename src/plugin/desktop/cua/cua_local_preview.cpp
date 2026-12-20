#include "plugin/desktop/cua/cua_backend.h"

#include "base/crypto.h"
#include "base/utf.h"
#include "compat/locks.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <vector>

#ifdef _WIN32
#  if defined(_MSC_VER)
#    pragma warning(push, 0)
#  endif
#  define STBIW_WINDOWS_UTF8
#  define STB_IMAGE_WRITE_STATIC
#  define STB_IMAGE_WRITE_IMPLEMENTATION
#  include <stb/stb_image_write.h>
#  if defined(_MSC_VER)
#    pragma warning(pop)
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shellapi.h>
#  include <objbase.h>
#  include <shlobj.h>
#  include <shobjidl.h>
#endif

namespace dsh::plugin::cua {

#ifdef _WIN32
namespace {

void jpegVecCallback(void* ctx, void* data, int size) {
  if (!ctx || !data || size <= 0) return;
  auto* out = static_cast<std::vector<uint8_t>*>(ctx);
  const auto* p = static_cast<const uint8_t*>(data);
  out->insert(out->end(), p, p + size);
}

std::filesystem::path cuaAppIconCachePath(std::string_view exe_path, const std::filesystem::path& cache_dir) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : toLowerAscii(exe_path)) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  std::ostringstream fn;
  fn << std::hex << h << ".png";
  return cache_dir / fn.str();
}

}  // namespace
#endif

std::string cachedCuaAppIconPng(std::string_view exe_path, const std::filesystem::path& cache_dir) {
#ifdef _WIN32
  if (exe_path.empty() || cache_dir.empty()) return {};
  std::error_code ec;
  const std::filesystem::path out_path = cuaAppIconCachePath(exe_path, cache_dir);
  if (std::filesystem::is_regular_file(out_path, ec) && std::filesystem::file_size(out_path, ec) > 0) {
    return utf::wideToUtf8(out_path.wstring());
  }
  return {};
#else
  (void)exe_path;
  (void)cache_dir;
  return {};
#endif
}

std::string extractCuaAppIconPng(std::string_view exe_path, const std::filesystem::path& cache_dir) {
#ifdef _WIN32
  if (exe_path.empty() || cache_dir.empty()) return {};
  if (std::string cached = cachedCuaAppIconPng(exe_path, cache_dir); !cached.empty()) return cached;
  std::error_code ec;
  std::filesystem::create_directories(cache_dir, ec);
  const std::filesystem::path out_path = cuaAppIconCachePath(exe_path, cache_dir);

  const std::wstring wexe = utf::utf8ToWide(exe_path);
  HICON hicon = nullptr;
  if (ExtractIconExW(wexe.c_str(), 0, &hicon, nullptr, 1) == 0 || !hicon) {
    SHFILEINFOW sfi{};
    if (SHGetFileInfoW(wexe.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON)) {
      hicon = sfi.hIcon;
    }
  }
  if (!hicon) return {};

  constexpr int kSz = 32;
  HDC hdc = CreateCompatibleDC(nullptr);
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = kSz;
  bi.bmiHeader.biHeight = -kSz;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = hdc ? CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
  std::string result_utf8;
  if (hdc && dib && bits) {
    std::memset(bits, 0, static_cast<size_t>(kSz) * kSz * 4u);
    HGDIOBJ old = SelectObject(hdc, dib);
    DrawIconEx(hdc, 0, 0, hicon, kSz, kSz, 0, nullptr, DI_NORMAL);
    SelectObject(hdc, old);
    std::vector<uint8_t> rgba(static_cast<size_t>(kSz) * kSz * 4u);
    const auto* src = static_cast<const uint8_t*>(bits);
    bool any_alpha = false;
    for (size_t i = 0; i < static_cast<size_t>(kSz) * kSz; ++i) {
      rgba[i * 4 + 0] = src[i * 4 + 2];
      rgba[i * 4 + 1] = src[i * 4 + 1];
      rgba[i * 4 + 2] = src[i * 4 + 0];
      rgba[i * 4 + 3] = src[i * 4 + 3];
      if (rgba[i * 4 + 3] != 0) any_alpha = true;
    }
    if (!any_alpha) {
      for (size_t i = 0; i < static_cast<size_t>(kSz) * kSz; ++i) {
        if (rgba[i * 4 + 0] || rgba[i * 4 + 1] || rgba[i * 4 + 2]) rgba[i * 4 + 3] = 255;
      }
    }
    std::vector<uint8_t> png_bytes;
    png_bytes.reserve(4096);
    if (stbi_write_png_to_func(&jpegVecCallback, &png_bytes, kSz, kSz, 4, rgba.data(), kSz * 4) != 0 &&
        !png_bytes.empty()) {
      const std::string_view bytes(reinterpret_cast<const char*>(png_bytes.data()), png_bytes.size());
      if (compat::writeFileAtomic(out_path, bytes)) result_utf8 = utf::wideToUtf8(out_path.wstring());
    }
  }
  if (dib) DeleteObject(dib);
  if (hdc) DeleteDC(hdc);
  DestroyIcon(hicon);
  return result_utf8;
#else
  (void)exe_path;
  (void)cache_dir;
  return {};
#endif
}

#ifdef _WIN32
namespace {

constexpr int kAppIconSize = 64;

// 将 HICON 绘制进 64×64 自顶向下 DIB，并还原成直通 alpha 的 RGBA。
std::vector<uint8_t> drawIconToRgba(HICON icon) {
  if (!icon) return {};
  HDC hdc = CreateCompatibleDC(nullptr);
  if (!hdc) return {};
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = kAppIconSize;
  bi.bmiHeader.biHeight = -kAppIconSize;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HBITMAP dib = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  std::vector<uint8_t> rgba;
  if (dib && bits) {
    std::memset(bits, 0, static_cast<size_t>(kAppIconSize) * kAppIconSize * 4u);
    HGDIOBJ old = SelectObject(hdc, dib);
    DrawIconEx(hdc, 0, 0, icon, kAppIconSize, kAppIconSize, 0, nullptr, DI_NORMAL);
    SelectObject(hdc, old);
    rgba.resize(static_cast<size_t>(kAppIconSize) * kAppIconSize * 4u);
    const auto* src = static_cast<const uint8_t*>(bits);
    bool any_alpha = false;
    for (size_t i = 0; i < static_cast<size_t>(kAppIconSize) * kAppIconSize; ++i) {
      rgba[i * 4 + 0] = src[i * 4 + 2];
      rgba[i * 4 + 1] = src[i * 4 + 1];
      rgba[i * 4 + 2] = src[i * 4 + 0];
      rgba[i * 4 + 3] = src[i * 4 + 3];
      if (rgba[i * 4 + 3] != 0) any_alpha = true;
    }
    // 无 alpha 通道的旧式图标以黑色为透明色，保留可见像素。
    if (!any_alpha) {
      for (size_t i = 0; i < static_cast<size_t>(kAppIconSize) * kAppIconSize; ++i) {
        if (rgba[i * 4 + 0] || rgba[i * 4 + 1] || rgba[i * 4 + 2]) rgba[i * 4 + 3] = 255;
      }
    }
  }
  if (dib) DeleteObject(dib);
  DeleteDC(hdc);
  return rgba;
}

std::string rgbaToPngDataUrl(const std::vector<uint8_t>& rgba, int width, int height) {
  if (width <= 0 || height <= 0 || rgba.size() != static_cast<size_t>(width) * height * 4u) return {};
  std::vector<uint8_t> png;
  png.reserve(8192);
  if (stbi_write_png_to_func(&jpegVecCallback, &png, width, height, 4, rgba.data(), width * 4) == 0 || png.empty()) {
    return {};
  }
  return "data:image/png;base64," + dsh::crypto::toBase64(std::span<const uint8_t>(png.data(), png.size()));
}

// Shell 图像工厂返回 32 位预乘 ARGB；PNG 使用直通 alpha，需先还原颜色通道再编码。
std::string hBitmapToPngDataUrl(HBITMAP hbitmap) {
  if (!hbitmap) return {};
  BITMAP bm{};
  if (!GetObjectW(hbitmap, sizeof(bm), &bm) || bm.bmWidth <= 0 || bm.bmHeight == 0 ||
      bm.bmWidth > 1024 || std::abs(bm.bmHeight) > 1024) {
    return {};
  }
  const int width = bm.bmWidth;
  const int height = std::abs(bm.bmHeight);
  HDC dc = CreateCompatibleDC(nullptr);
  if (!dc) return {};
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = width;
  bi.bmiHeader.biHeight = -height;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4u);
  const int lines = GetDIBits(dc, hbitmap, 0, static_cast<UINT>(height), bgra.data(), &bi, DIB_RGB_COLORS);
  DeleteDC(dc);
  if (lines != height) return {};
  std::vector<uint8_t> rgba(bgra.size());
  for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
    const uint8_t alpha = bgra[i * 4 + 3];
    auto straight = [alpha](uint8_t c) -> uint8_t {
      if (alpha == 0) return 0;
      return static_cast<uint8_t>(std::min(255, (static_cast<int>(c) * 255 + alpha / 2) / alpha));
    };
    rgba[i * 4 + 0] = straight(bgra[i * 4 + 2]);
    rgba[i * 4 + 1] = straight(bgra[i * 4 + 1]);
    rgba[i * 4 + 2] = straight(bgra[i * 4 + 0]);
    rgba[i * 4 + 3] = alpha;
  }
  return rgbaToPngDataUrl(rgba, width, height);
}

// 可执行文件自身没有可读 artwork 时，沿用系统“应用程序”通用图标。
std::string stockApplicationIconDataUrl() {
  SHSTOCKICONINFO sii{};
  sii.cbSize = sizeof(sii);
  if (FAILED(SHGetStockIconInfo(SIID_APPLICATION, SHGSI_ICON | SHGSI_LARGEICON, &sii)) || !sii.hIcon) return {};
  const std::string url = rgbaToPngDataUrl(drawIconToRgba(sii.hIcon), kAppIconSize, kAppIconSize);
  DestroyIcon(sii.hIcon);
  return url;
}

// 调用线程尚未进入 COM 公寓时临时初始化 STA；已有公寓则沿用以避免改变调用方状态。
struct IconComScope {
  bool owned = false;
  IconComScope() {
    const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    owned = SUCCEEDED(hr);
  }
  ~IconComScope() {
    if (owned) CoUninitialize();
  }
};

}  // namespace
#endif

std::string readCuaAppIconDataUrl(std::string_view path) {
#ifdef _WIN32
  if (path.empty()) return {};
  const std::wstring wpath = utf::utf8ToWide(path);
  if (path.starts_with("shell:AppsFolder\\")) {
    // 打包应用与快捷方式由 Shell 图像工厂按 64px 直接渲染（与上游 Windows ApplicationIcons 相同）。
    IconComScope com;
    IShellItemImageFactory* factory = nullptr;
    if (FAILED(SHCreateItemFromParsingName(wpath.c_str(), nullptr, IID_PPV_ARGS(&factory))) || !factory) return {};
    HBITMAP bitmap = nullptr;
    const HRESULT hr = factory->GetImage(SIZE{64, 64}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &bitmap);
    factory->Release();
    std::string url;
    if (SUCCEEDED(hr) && bitmap) {
      url = hBitmapToPngDataUrl(bitmap);
      DeleteObject(bitmap);
    }
    return url.empty() ? stockApplicationIconDataUrl() : url;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(std::filesystem::path(wpath), ec)) return {};
  HICON icon = nullptr;
  if (ExtractIconExW(wpath.c_str(), 0, &icon, nullptr, 1) == 0 || !icon) {
    SHFILEINFOW info{};
    if (SHGetFileInfoW(wpath.c_str(), 0, &info, sizeof(info), SHGFI_ICON | SHGFI_LARGEICON)) icon = info.hIcon;
  }
  std::string url;
  if (icon) {
    url = rgbaToPngDataUrl(drawIconToRgba(icon), kAppIconSize, kAppIconSize);
    DestroyIcon(icon);
  }
  // 目标存在即返回图标：自身 artwork 不可读时退回系统通用应用图标，只有目标不存在才缺省。
  return url.empty() ? stockApplicationIconDataUrl() : url;
#else
  (void)path;
  return {};
#endif
}

std::string writeCuaAppIconCachePng(std::string_view exe_path, const std::filesystem::path& cache_dir, std::string_view data_url) {
#ifdef _WIN32
  constexpr std::string_view kPrefix = "data:image/png;base64,";
  if (exe_path.empty() || cache_dir.empty() || data_url.size() > 65536 || !data_url.starts_with(kPrefix)) return {};
  const auto bytes = dsh::crypto::fromBase64(data_url.substr(kPrefix.size()));
  static constexpr uint8_t kPngSignature[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (!bytes || bytes->size() <= sizeof(kPngSignature) || std::memcmp(bytes->data(), kPngSignature, sizeof(kPngSignature)) != 0) {
    return {};
  }
  std::error_code ec;
  std::filesystem::create_directories(cache_dir, ec);
  const std::filesystem::path out_path = cuaAppIconCachePath(exe_path, cache_dir);
  const std::string_view raw(reinterpret_cast<const char*>(bytes->data()), bytes->size());
  if (!compat::writeFileAtomic(out_path, raw)) return {};
  return utf::wideToUtf8(out_path.wstring());
#else
  (void)exe_path;
  (void)cache_dir;
  (void)data_url;
  return {};
#endif
}

}  // namespace dsh::plugin::cua
