#include "plugin/desktop/cua/cua_backend.h"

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

}  // namespace dsh::plugin::cua
