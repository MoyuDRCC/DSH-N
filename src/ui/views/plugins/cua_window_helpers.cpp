#include "ui/views/plugins/cua_window_helpers.h"

#include "base/utf.h"

#ifdef _WIN32
#  include <dwmapi.h>
#endif

#include <algorithm>
#include <cmath>
#include <cstring>

namespace dsh::ui {

el::Rect computeContainRectForSize(int frame_w, int frame_h, float box_w, float box_h) noexcept {
  if (frame_w <= 0 || frame_h <= 0 || box_w <= 1.f || box_h <= 1.f) {
    return {0.f, 0.f, box_w, box_h};
  }
  const float sc = std::min(box_w / static_cast<float>(frame_w), box_h / static_cast<float>(frame_h));
  const float dw = static_cast<float>(frame_w) * sc;
  const float dh = static_cast<float>(frame_h) * sc;
  return {(box_w - dw) * 0.5f, (box_h - dh) * 0.5f, dw, dh};
}

el::Rect computeContainRectForAspect(double frame_aspect, float box_w, float box_h) noexcept {
  if (box_w <= 1.f || box_h <= 1.f) return {0.f, 0.f, box_w, box_h};
  const double safe_aspect = std::max(0.1, frame_aspect);
  const double box_aspect = static_cast<double>(box_w) / static_cast<double>(box_h);
  float cw = box_w;
  float ch = box_h;
  float cx = 0.f;
  float cy = 0.f;
  if (box_aspect > safe_aspect) {
    cw = static_cast<float>(static_cast<double>(box_h) * safe_aspect);
    cx = (box_w - cw) * 0.5f;
  } else {
    ch = static_cast<float>(static_cast<double>(box_w) / safe_aspect);
    cy = (box_h - ch) * 0.5f;
  }
  return {cx, cy, cw, ch};
}

bool isPrimaryMouseButtonDown() noexcept {
#ifdef _WIN32
  const int vk = (GetSystemMetrics(SM_SWAPBUTTON) != 0) ? VK_RBUTTON : VK_LBUTTON;
  return (GetAsyncKeyState(vk) & 0x8000) != 0;
#else
  return true;
#endif
}

#ifdef _WIN32

RECT monitorWorkAreaForWindow(HWND hwnd) noexcept {
  RECT work{};
  HMONITOR mon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (mon && GetMonitorInfoW(mon, &mi)) {
    return mi.rcWork;
  }
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  return work;
}

float dpiScaleForWindow(HWND hwnd) noexcept {
  const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96u;
  return (dpi > 0u) ? (static_cast<float>(dpi) / 96.f) : 1.f;
}

int scaleDipToPx(HWND hwnd, int dip) noexcept {
  return static_cast<int>(std::lround(static_cast<float>(dip) * dpiScaleForWindow(hwnd)));
}

bool captureWindowRgba(HWND target_hwnd,
                       int max_edge_px,
                       GdiCaptureFrame& out,
                       uint64_t prev_hash,
                       bool force_convert) {
  if (!target_hwnd || !IsWindow(target_hwnd) || IsIconic(target_hwnd)) return false;

  RECT rc{};
  if (FAILED(DwmGetWindowAttribute(target_hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
    if (!GetWindowRect(target_hwnd, &rc)) return false;
  }
  const int src_w = static_cast<int>(rc.right - rc.left);
  const int src_h = static_cast<int>(rc.bottom - rc.top);
  if (src_w < 8 || src_h < 8) return false;

  const int max_src = std::max(src_w, src_h);
  const double scale = (max_src > max_edge_px)
                           ? (static_cast<double>(max_edge_px) / static_cast<double>(max_src))
                           : 1.0;
  const int dst_w = std::max(16, static_cast<int>(std::lround(static_cast<double>(src_w) * scale)));
  const int dst_h = std::max(16, static_cast<int>(std::lround(static_cast<double>(src_h) * scale)));

  struct GdiGuard {
    HDC screen_dc = nullptr;
    HDC src_dc = nullptr;
    HBITMAP src_bm = nullptr;
    HGDIOBJ src_old = nullptr;
    HDC dst_dc = nullptr;
    HBITMAP dst_dib = nullptr;
    HGDIOBJ dst_old = nullptr;
    ~GdiGuard() {
      if (dst_dc && dst_old) SelectObject(dst_dc, dst_old);
      if (dst_dib) DeleteObject(dst_dib);
      if (dst_dc) DeleteDC(dst_dc);
      if (src_dc && src_old) SelectObject(src_dc, src_old);
      if (src_bm) DeleteObject(src_bm);
      if (src_dc) DeleteDC(src_dc);
      if (screen_dc) ReleaseDC(nullptr, screen_dc);
    }
  } g;

  g.screen_dc = GetDC(nullptr);
  if (!g.screen_dc) return false;
  g.src_dc = CreateCompatibleDC(g.screen_dc);
  g.src_bm = g.src_dc ? CreateCompatibleBitmap(g.screen_dc, src_w, src_h) : nullptr;
  if (!g.src_dc || !g.src_bm) return false;
  g.src_old = SelectObject(g.src_dc, g.src_bm);

  if (!PrintWindow(target_hwnd, g.src_dc, PW_RENDERFULLCONTENT)) {
    if (!BitBlt(g.src_dc, 0, 0, src_w, src_h, g.screen_dc, rc.left, rc.top, SRCCOPY)) {
      return false;
    }
  }

  g.dst_dc = CreateCompatibleDC(g.screen_dc);
  if (!g.dst_dc) return false;
  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = dst_w;
  bi.bmiHeader.biHeight = -dst_h;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  g.dst_dib = CreateDIBSection(g.dst_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!g.dst_dib || !bits) return false;
  g.dst_old = SelectObject(g.dst_dc, g.dst_dib);

  SetStretchBltMode(g.dst_dc, HALFTONE);
  SetBrushOrgEx(g.dst_dc, 0, 0, nullptr);
  if (!StretchBlt(g.dst_dc, 0, 0, dst_w, dst_h, g.src_dc, 0, 0, src_w, src_h, SRCCOPY)) {
    return false;
  }

  const size_t pixel_count = static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h);
  const auto* src_px = static_cast<const uint8_t*>(bits);

  // 采样 FNV-1a 哈希：静态画面跳过纹理上传，降低 GPU 与 UI 线程开销
  uint64_t h = 14695981039346656037ULL;
  h ^= static_cast<uint64_t>(dst_w) ^ (static_cast<uint64_t>(dst_h) << 16);
  const size_t stride_step = std::max<size_t>(1, pixel_count / 2048u);
  for (size_t i = 0; i < pixel_count; i += stride_step) {
    const uint8_t* p = src_px + i * 4u;
    const uint32_t v = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                       (static_cast<uint32_t>(p[2]) << 16);
    h ^= v;
    h *= 1099511628211ULL;
  }
  out.width = dst_w;
  out.height = dst_h;
  out.hash = h;
  if (!force_convert && h == prev_hash) {
    out.changed = false;
    return true;
  }
  out.changed = true;
  out.rgba.resize(pixel_count * 4u);
  auto* dst_px = out.rgba.data();
  for (size_t i = 0; i < pixel_count; ++i) {
    dst_px[i * 4 + 0] = src_px[i * 4 + 2];  // R
    dst_px[i * 4 + 1] = src_px[i * 4 + 1];  // G
    dst_px[i * 4 + 2] = src_px[i * 4 + 0];  // B
    dst_px[i * 4 + 3] = 255;                // A
  }
  return true;
}

void copyUtf8ToWinClipboard(std::string_view utf8) {
  const std::wstring w = utf::utf8ToWide(utf8);
  HWND ch = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
  if (OpenClipboard(ch)) {
    if (EmptyClipboard()) {
      const size_t bytes = (w.size() + 1u) * sizeof(wchar_t);
      if (HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* dst = GlobalLock(hmem)) {
          std::memcpy(dst, w.c_str(), bytes);
          GlobalUnlock(hmem);
          if (!SetClipboardData(CF_UNICODETEXT, hmem)) GlobalFree(hmem);
        } else {
          GlobalFree(hmem);
        }
      }
    }
    CloseClipboard();
  }
  if (ch) DestroyWindow(ch);
}

std::string readUtf8FromWinClipboard() {
  std::string out;
  HWND ch = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
  if (OpenClipboard(ch)) {
    if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
      if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
        const size_t raw_max = GlobalSize(h) / sizeof(wchar_t);
        const size_t limit = (raw_max > 0) ? std::min<size_t>(raw_max, 512u * 1024u) : (512u * 1024u);
        out = utf::wideToUtf8(std::wstring_view(p, wcsnlen(p, limit)));
        GlobalUnlock(h);
      }
    }
    CloseClipboard();
  }
  if (ch) DestroyWindow(ch);
  return out;
}

#endif

}  // namespace dsh::ui
