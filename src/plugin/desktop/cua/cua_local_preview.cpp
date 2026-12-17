#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_rpc_proto.h"

#include "base/utf.h"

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

uint64_t hashSamplePixels(const uint8_t* rgb, size_t len) noexcept {
  uint64_t h = 14695981039346656037ULL;
  const size_t step = std::max<size_t>(1u, len / 4096u);
  for (size_t i = 0; i < len; i += step) {
    h ^= static_cast<uint64_t>(rgb[i]);
    h *= 1099511628211ULL;
  }
  return h;
}

}  // namespace
#endif

std::string extractCuaAppIconPng(std::string_view exe_path, const std::filesystem::path& cache_dir) {
#ifdef _WIN32
  if (exe_path.empty() || cache_dir.empty()) return {};
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : toLowerAscii(exe_path)) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  std::ostringstream fn;
  fn << std::hex << h << ".png";
  std::error_code ec;
  std::filesystem::create_directories(cache_dir, ec);
  const std::filesystem::path out_path = cache_dir / fn.str();
  if (std::filesystem::is_regular_file(out_path, ec) && std::filesystem::file_size(out_path, ec) > 0) {
    return utf::wideToUtf8(out_path.wstring());
  }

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
        !png_bytes.empty() && writeFileAtomic(out_path, png_bytes)) {
      result_utf8 = utf::wideToUtf8(out_path.wstring());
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

CuaCaptureRect LocalCuaBackend::currentPreviewRect() const {
  {
    std::scoped_lock lk(preview_mu_);
    if (last_capture_rect_.width > 0 && last_capture_rect_.height > 0) {
      return last_capture_rect_;
    }
  }
#ifdef _WIN32
  CuaCaptureRect rc;
  rc.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
  rc.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
  rc.width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  rc.height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (rc.width <= 0 || rc.height <= 0) {
    rc.left = 0;
    rc.top = 0;
    rc.width = GetSystemMetrics(SM_CXSCREEN);
    rc.height = GetSystemMetrics(SM_CYSCREEN);
  }
  return rc;
#else
  return {};
#endif
}

bool LocalCuaBackend::sendTakeoverEvent(const CuaTakeoverEvent& ev) {
#ifdef _WIN32
  if (auto desk = requireInteractiveDesktop(); !desk) return false;
  // 严格按最近一次预览帧记录的真实截图矩形（全虚拟屏或回退单窗矩形）映射归一化坐标，彻底消除多屏/负坐标偏移
  const CuaCaptureRect cap_rc = currentPreviewRect();
  if (cap_rc.width <= 0 || cap_rc.height <= 0) return false;
  const int sx = cap_rc.left + static_cast<int>(std::lround(std::clamp(ev.norm_x, 0.0, 1.0) * std::max(0, cap_rc.width - 1)));
  const int sy = cap_rc.top + static_cast<int>(std::lround(std::clamp(ev.norm_y, 0.0, 1.0) * std::max(0, cap_rc.height - 1)));

  const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
  const int vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
  const LONG abs_x = std::clamp<LONG>(
      static_cast<LONG>(std::lround(static_cast<double>(sx - vx) * 65535.0 / std::max(1, vw - 1))), 0, 65535);
  const LONG abs_y = std::clamp<LONG>(
      static_cast<LONG>(std::lround(static_cast<double>(sy - vy) * 65535.0 / std::max(1, vh - 1))), 0, 65535);

  INPUT in{};
  if (ev.kind == "move" || ev.kind == "down" || ev.kind == "up" || ev.kind == "wheel") {
    in.type = INPUT_MOUSE;
    in.mi.dx = abs_x;
    in.mi.dy = abs_y;
    in.mi.dwFlags = MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE;
    if (ev.kind == "down") {
      in.mi.dwFlags |= (ev.button == 1 ? MOUSEEVENTF_RIGHTDOWN : (ev.button == 2 ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_LEFTDOWN));
    } else if (ev.kind == "up") {
      in.mi.dwFlags |= (ev.button == 1 ? MOUSEEVENTF_RIGHTUP : (ev.button == 2 ? MOUSEEVENTF_MIDDLEUP : MOUSEEVENTF_LEFTUP));
    } else if (ev.kind == "wheel") {
      in.mi.dwFlags |= MOUSEEVENTF_WHEEL;
      in.mi.mouseData = static_cast<DWORD>(ev.wheel_delta);
    }
    return SendInput(1, &in, sizeof(INPUT)) == 1;
  }
  if (ev.kind == "key_down" || ev.kind == "key_up") {
    in.type = INPUT_KEYBOARD;
    const WORD vk = static_cast<WORD>(ev.vk);
    in.ki.wVk = vk;
    const bool extended =
        (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
         vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END ||
         vk == VK_PRIOR || vk == VK_NEXT || vk == VK_RCONTROL || vk == VK_RMENU ||
         vk == VK_LWIN || vk == VK_RWIN || vk == VK_APPS || vk == VK_DIVIDE ||
         vk == VK_NUMLOCK || vk == VK_SNAPSHOT || vk == VK_CANCEL);
    in.ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0u) | ((ev.kind == "key_up") ? KEYEVENTF_KEYUP : 0u);
    return SendInput(1, &in, sizeof(INPUT)) == 1;
  }
  if (ev.kind == "char" && ev.ch != 0) {
    INPUT seq[2]{};
    seq[0].type = INPUT_KEYBOARD;
    seq[0].ki.wScan = static_cast<WORD>(ev.ch);
    seq[0].ki.dwFlags = KEYEVENTF_UNICODE;
    seq[1] = seq[0];
    seq[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    return SendInput(2, seq, sizeof(INPUT)) == 2;
  }
#else
  (void)ev;
#endif
  return false;
}

bool LocalCuaBackend::captureDesktopPreviewJpeg(int max_width, int jpeg_quality, CuaPreviewFrame& out, uint64_t& last_hash) {
#ifdef _WIN32
  // 捕获完整虚拟桌面（含多显示器与负坐标副屏），并同步记录真实坐标矩形供接管点击与落点标记对齐
  int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
  int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
  if (vw <= 0 || vh <= 0) {
    vx = 0;
    vy = 0;
    vw = GetSystemMetrics(SM_CXSCREEN);
    vh = GetSystemMetrics(SM_CYSCREEN);
  }
  if (vw <= 0 || vh <= 0) return false;

  const int target_w = std::clamp(std::min(vw, max_width), 320, 1280);
  const int target_h = std::max(180, static_cast<int>(std::lround(static_cast<double>(vh) * target_w / vw)));

  HDC hdc_screen = GetDC(nullptr);
  bool blt_ok = false;
  int rows = 0;
  const size_t src_stride = ((static_cast<size_t>(vw) * 3u + 3u) & ~3u);
  std::vector<uint8_t> bgr;

  if (hdc_screen) {
    HDC hdc_mem = CreateCompatibleDC(hdc_screen);
    HBITMAP hbm = hdc_mem ? CreateCompatibleBitmap(hdc_screen, vw, vh) : nullptr;
    if (hdc_mem && hbm) {
      HGDIOBJ old = SelectObject(hdc_mem, hbm);
      blt_ok = (BitBlt(hdc_mem, 0, 0, vw, vh, hdc_screen, vx, vy, SRCCOPY) != FALSE);
      // Win32 GetDIBits 要求目标位图不得处于选中到 DC 状态，须先还原旧位图后再读取像素
      SelectObject(hdc_mem, old);
      if (blt_ok) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = vw;
        bi.bmiHeader.biHeight = -vh;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 24;
        bi.bmiHeader.biCompression = BI_RGB;
        bgr.resize(src_stride * static_cast<size_t>(vh));
        rows = GetDIBits(hdc_mem, hbm, 0, static_cast<UINT>(vh), bgr.data(), &bi, DIB_RGB_COLORS);
      }
    }
    if (hbm) DeleteObject(hbm);
    if (hdc_mem) DeleteDC(hdc_mem);
    ReleaseDC(nullptr, hdc_screen);
  }

  CuaCaptureRect used_rect{vx, vy, vw, vh};
  std::vector<uint8_t> rgb(static_cast<size_t>(target_w) * static_cast<size_t>(target_h) * 3u);
  if (blt_ok && rows > 0) {
    for (int y = 0; y < target_h; ++y) {
      const int sy = std::min(vh - 1, (y * vh) / target_h);
      const uint8_t* src = bgr.data() + static_cast<size_t>(sy) * src_stride;
      uint8_t* dst = rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(target_w) * 3u;
      for (int x = 0; x < target_w; ++x) {
        const int sx = std::min(vw - 1, (x * vw) / target_w);
        dst[x * 3 + 0] = src[sx * 3 + 2];
        dst[x * 3 + 1] = src[sx * 3 + 1];
        dst[x * 3 + 2] = src[sx * 3 + 0];
      }
    }
  } else {
    // 非活动隔离桌面下 GetDC(nullptr) 无显示表面：回退到合成桌面底图 + 首个可见顶层窗口 PrintWindow
    for (int y = 0; y < target_h; ++y) {
      const uint8_t v = static_cast<uint8_t>(20 + (y * 18) / target_h);
      uint8_t* dst = rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(target_w) * 3u;
      for (int x = 0; x < target_w; ++x) {
        dst[x * 3 + 0] = v;
        dst[x * 3 + 1] = static_cast<uint8_t>(v + 4);
        dst[x * 3 + 2] = static_cast<uint8_t>(v + 12);
      }
    }
    HWND top_vis = nullptr;
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
          if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
          RECT rc{};
          if (!GetWindowRect(hwnd, &rc) || (rc.right - rc.left) < 120 || (rc.bottom - rc.top) < 80) return TRUE;
          *reinterpret_cast<HWND*>(lp) = hwnd;
          return FALSE;
        },
        reinterpret_cast<LPARAM>(&top_vis));
    if (top_vis) {
      RECT rc{};
      if (GetWindowRect(top_vis, &rc)) {
        const int ww = std::max(1, static_cast<int>(rc.right - rc.left));
        const int wh = std::max(1, static_cast<int>(rc.bottom - rc.top));
        HDC wdc = CreateCompatibleDC(nullptr);
        BITMAPINFO wbi{};
        wbi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        wbi.bmiHeader.biWidth = ww;
        wbi.bmiHeader.biHeight = -wh;
        wbi.bmiHeader.biPlanes = 1;
        wbi.bmiHeader.biBitCount = 32;
        wbi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP wbm = wdc ? CreateDIBSection(wdc, &wbi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        if (wdc && wbm && bits) {
          HGDIOBJ old = SelectObject(wdc, wbm);
          if (PrintWindow(top_vis, wdc, PW_RENDERFULLCONTENT) || PrintWindow(top_vis, wdc, 0)) {
            used_rect = {rc.left, rc.top, ww, wh};
            const auto* px = static_cast<const uint8_t*>(bits);
            for (int y = 0; y < target_h; ++y) {
              const int sy = std::min(wh - 1, (y * wh) / target_h);
              uint8_t* dst = rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(target_w) * 3u;
              for (int x = 0; x < target_w; ++x) {
                const int sx = std::min(ww - 1, (x * ww) / target_w);
                const size_t idx = (static_cast<size_t>(sy) * static_cast<size_t>(ww) + static_cast<size_t>(sx)) * 4u;
                dst[x * 3 + 0] = px[idx + 2];
                dst[x * 3 + 1] = px[idx + 1];
                dst[x * 3 + 2] = px[idx + 0];
              }
            }
          }
          SelectObject(wdc, old);
        }
        if (wbm) DeleteObject(wbm);
        if (wdc) DeleteDC(wdc);
      }
    }
  }
  {
    std::scoped_lock lk(preview_mu_);
    last_capture_rect_ = used_rect;
  }
  uint64_t h = hashSamplePixels(rgb.data(), rgb.size());
  if (h == 0) h = 1;
  if (h == last_hash) return false;
  last_hash = h;

  std::vector<uint8_t> jpg;
  jpg.reserve(64 * 1024);
  stbi_write_jpg_to_func(&jpegVecCallback, &jpg, target_w, target_h, 3, rgb.data(), std::clamp(jpeg_quality, 40, 90));
  if (jpg.empty()) return false;

  out.seq = preview_seq_.fetch_add(1, std::memory_order_relaxed);
  out.width = target_w;
  out.height = target_h;
  out.jpeg_bytes = std::move(jpg);
  out.target_title = "Sandbox Desktop";
  return true;
#else
  (void)max_width;
  (void)jpeg_quality;
  (void)out;
  (void)last_hash;
  return false;
#endif
}

}  // namespace dsh::plugin::cua
