#include "ui/views/plugins/cua_cast_window.h"

#include "base/utf.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/widgets/view_common.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <dwmapi.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dsh::ui {

namespace {

constexpr size_t kMaxCastWindows = 3;
constexpr int kCastFpsIntervalMs = 66;     // ~15fps 实时画面采集间隔
constexpr int kInitialLongEdgePx = 360;    // 对齐原版初始长边 360px
constexpr int kMinLongEdgePx = 240;        // 缩放下限长边 240px
constexpr int kMaxLongEdgePx = 720;        // 缩放上限长边 720px（同时 <= 屏幕短边 60%）
constexpr int kCaptureMaxEdgePx = 720;

int64_t epochNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

double computeClampedAspect(int w, int h) noexcept {
  if (w <= 0 || h <= 0) return 16.0 / 10.0;
  return std::clamp(static_cast<double>(w) / static_cast<double>(h), 0.4, 2.8);
}

// 按长边目标值与宽高比计算悬浮窗宽高
std::pair<int, int> sizeForLongEdge(double aspect, int long_edge) noexcept {
  if (aspect >= 1.0) {
    const int w = long_edge;
    const int h = std::max(120, static_cast<int>(std::lround(static_cast<double>(long_edge) / aspect)));
    return {w, h};
  }
  const int h = long_edge;
  const int w = std::max(160, static_cast<int>(std::lround(static_cast<double>(long_edge) * aspect)));
  return {w, h};
}

#ifdef _WIN32

struct GdiCaptureFrame {
  int width = 0;
  int height = 0;
  uint64_t hash = 0;
  std::vector<uint8_t> rgba;
};

// 安全捕获目标 HWND 并缩放至 <= 720px 长边的 RGBA8888 缓冲（全程 RAII 释放 GDI 句柄，零泄漏）
bool captureWindowRgba(HWND target_hwnd, GdiCaptureFrame& out) {
  if (!target_hwnd || !IsWindow(target_hwnd) || IsIconic(target_hwnd)) return false;

  RECT rc{};
  if (FAILED(DwmGetWindowAttribute(target_hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
    if (!GetWindowRect(target_hwnd, &rc)) return false;
  }
  const int src_w = static_cast<int>(rc.right - rc.left);
  const int src_h = static_cast<int>(rc.bottom - rc.top);
  if (src_w < 8 || src_h < 8) return false;

  const int max_src = std::max(src_w, src_h);
  const double scale = (max_src > kCaptureMaxEdgePx)
                           ? (static_cast<double>(kCaptureMaxEdgePx) / static_cast<double>(max_src))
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
  bi.bmiHeader.biHeight = -dst_h;  // top-down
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

  // 采样 FNV-1a 哈希：静态画面跳过纹理上传，显著降低 GPU 与 UI 线程开销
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

int maxLongEdgeForMonitor(HWND hwnd) noexcept {
  const RECT work = monitorWorkAreaForWindow(hwnd);
  const int mw = std::max<int>(400, work.right - work.left);
  const int mh = std::max<int>(400, work.bottom - work.top);
  const int cap_60 = static_cast<int>(std::lround(static_cast<double>(std::min(mw, mh)) * 0.60));
  return std::clamp(cap_60, kMinLongEdgePx, kMaxLongEdgePx);
}

#endif

}  // namespace

struct CuaLocalCastManager::Impl : std::enable_shared_from_this<CuaLocalCastManager::Impl> {
  struct CastSlot {
    std::string session_id;
    uintptr_t target_hwnd = 0;
    std::string window_id;
    std::string app_name;
    std::string title;
    double aspect = 16.0 / 10.0;
    int slot_index = 0;
    std::weak_ptr<plugin::CuaAccessService> bound_svc;

    // UI 线程独享状态
    el::Window* win = nullptr;
    el::ImageHandle img_handle{};
    bool hwnd_configured = false;
    uint64_t uploaded_seq = 0;

    // 4 角等比缩放状态（UI 线程）
    bool resizing = false;
    int resize_corner = -1;  // 0=NW 1=NE 2=SW 3=SE
    int resize_start_cx = 0;
    int resize_start_cy = 0;
    int resize_start_l = 0;
    int resize_start_t = 0;
    int resize_start_r = 0;
    int resize_start_b = 0;

    // 阻尼弹簧边界回弹状态（UI 线程）
    bool rebounding = false;
    double rb_x = 0.0;
    double rb_y = 0.0;
    double rb_tx = 0.0;
    double rb_ty = 0.0;
    int rb_w = 360;
    int rb_h = 225;

    // 后台 15fps 采集线程与 UI 线程共享帧缓冲
    std::mutex frame_mu;
    bool closed = false;
    int64_t last_active_ms = 0;
    int64_t expires_at_ms = 0;
    uint64_t frame_seq = 0;
    uint64_t last_hash = 0;
    int frame_w = 0;
    int frame_h = 0;
    std::vector<uint8_t> rgba_pixels;
  };

  el::App* app = nullptr;
  std::mutex slots_mu;
  std::vector<std::shared_ptr<CastSlot>> slots;

  std::mutex worker_mu;
  std::condition_variable worker_cv;
  std::thread worker_thread;
  bool worker_running = false;
  bool worker_stop = false;

  void ensureWorkerRunning() {
    std::scoped_lock lk(worker_mu);
    if (worker_running) return;
    worker_stop = false;
    worker_running = true;
    std::weak_ptr<Impl> weak_self = weak_from_this();
    worker_thread = std::thread([weak_self]() {
      if (auto self = weak_self.lock()) self->captureLoop();
    });
  }

  void stopWorker() {
    std::thread joining;
    {
      std::scoped_lock lk(worker_mu);
      if (!worker_running) return;
      worker_stop = true;
      joining = std::move(worker_thread);
      worker_running = false;
    }
    worker_cv.notify_all();
    if (joining.joinable()) joining.join();
  }

  void captureLoop() {
#ifdef _WIN32
    GdiCaptureFrame tmp;
    while (true) {
      std::vector<std::shared_ptr<CastSlot>> active_copy;
      {
        std::scoped_lock lk(slots_mu);
        active_copy = slots;
      }
      if (!active_copy.empty()) {
        const int64_t now_ms = epochNowMs();
        for (const auto& slot : active_copy) {
          int64_t exp_ms = 0;
          el::Window* target_win = nullptr;
          {
            std::scoped_lock fk(slot->frame_mu);
            if (slot->closed) continue;
            exp_ms = slot->expires_at_ms;
            target_win = slot->win;
          }
          HWND target = reinterpret_cast<HWND>(slot->target_hwnd);
          const bool expired = (exp_ms > 0 && now_ms > exp_ms);
          const bool dead = (!target || !IsWindow(target));
          if (expired || dead) {
            // 目标窗口已关闭或超过空闲时限：切回 UI 线程自动关闭该路投屏窗（weak_ptr 防析构悬空）
            if (app && target_win) {
              std::weak_ptr<Impl> weak_self = weak_from_this();
              std::weak_ptr<CastSlot> ws = slot;
              app->post(target_win, [weak_self, ws]() {
                auto self = weak_self.lock();
                auto s = ws.lock();
                if (!self || !s) return;
                bool empty = false;
                {
                  std::scoped_lock lk(self->slots_mu);
                  std::erase_if(self->slots, [&](const auto& x) { return x.get() == s.get(); });
                  empty = self->slots.empty();
                }
                self->closeSlot(s);
                if (empty) self->stopWorker();
              });
            }
            continue;
          }
          if (!captureWindowRgba(target, tmp)) continue;

          {
            std::scoped_lock fk(slot->frame_mu);
            if (slot->closed || !slot->win) continue;
            if (tmp.hash != slot->last_hash || slot->frame_seq == 0) {
              slot->last_hash = tmp.hash;
              slot->frame_w = tmp.width;
              slot->frame_h = tmp.height;
              slot->rgba_pixels = tmp.rgba;
              ++slot->frame_seq;
              if (app) app->post(slot->win, []() {});
            }
          }
        }
      }

      std::unique_lock lk(worker_mu);
      if (worker_cv.wait_for(lk, std::chrono::milliseconds(kCastFpsIntervalMs),
                             [&]() { return worker_stop; })) {
        break;
      }
    }
#endif
  }

  void closeSlot(const std::shared_ptr<CastSlot>& slot) {
    if (!slot) return;
    el::Window* w = nullptr;
    {
      std::scoped_lock fk(slot->frame_mu);
      slot->closed = true;
      w = slot->win;
      slot->win = nullptr;
    }
    if (slot->img_handle.valid()) {
      if (auto* store = el::imagesOrNull()) store->release(slot->img_handle);
      slot->img_handle = {};
    }
    if (app && w) {
      app->closeWindowDeferred(w);
    }
  }

  void closeAllSlots() {
    std::vector<std::shared_ptr<CastSlot>> old;
    {
      std::scoped_lock lk(slots_mu);
      old.swap(slots);
    }
    for (auto& s : old) closeSlot(s);
    stopWorker();
  }

  void beginSpringRebound(const std::shared_ptr<CastSlot>& slot, el::Window* cw) {
#ifdef _WIN32
    if (!slot || !cw) return;
    auto* hwnd = static_cast<HWND>(cw->nativeHandle());
    if (!hwnd) return;
    RECT wr{};
    if (!GetWindowRect(hwnd, &wr)) return;
    const RECT work = monitorWorkAreaForWindow(hwnd);
    const int cur_w = static_cast<int>(wr.right - wr.left);
    const int cur_h = static_cast<int>(wr.bottom - wr.top);
    constexpr int kPad = 12;
    const int min_x = work.left + kPad;
    const int max_x = std::max(min_x, static_cast<int>(work.right) - cur_w - kPad);
    const int min_y = work.top + kPad;
    const int max_y = std::max(min_y, static_cast<int>(work.bottom) - cur_h - kPad);
    const int tx = std::clamp(static_cast<int>(wr.left), min_x, max_x);
    const int ty = std::clamp(static_cast<int>(wr.top), min_y, max_y);
    if (tx == wr.left && ty == wr.top) {
      slot->rebounding = false;
      return;
    }
    if (el::isReducedMotion()) {
      SetWindowPos(hwnd, HWND_TOPMOST, tx, ty, cur_w, cur_h, SWP_NOACTIVATE | SWP_NOSIZE);
      slot->rebounding = false;
      return;
    }
    slot->rebounding = true;
    slot->rb_x = static_cast<double>(wr.left);
    slot->rb_y = static_cast<double>(wr.top);
    slot->rb_tx = static_cast<double>(tx);
    slot->rb_ty = static_cast<double>(ty);
    slot->rb_w = cur_w;
    slot->rb_h = cur_h;
    el::requestCompose();
#else
    (void)slot;
    (void)cw;
#endif
  }

  void stepSpringRebound(const std::shared_ptr<CastSlot>& slot, el::Window* cw) {
#ifdef _WIN32
    if (!slot || !slot->rebounding || !cw) return;
    auto* hwnd = static_cast<HWND>(cw->nativeHandle());
    if (!hwnd) {
      slot->rebounding = false;
      return;
    }
    // 阻尼弹簧平滑插值回弹至安全工作区边界
    slot->rb_x += (slot->rb_tx - slot->rb_x) * 0.28;
    slot->rb_y += (slot->rb_ty - slot->rb_y) * 0.28;
    const bool done = std::abs(slot->rb_tx - slot->rb_x) < 0.75 && std::abs(slot->rb_ty - slot->rb_y) < 0.75;
    if (done) {
      slot->rb_x = slot->rb_tx;
      slot->rb_y = slot->rb_ty;
      slot->rebounding = false;
    }
    SetWindowPos(hwnd, HWND_TOPMOST,
                 static_cast<int>(std::lround(slot->rb_x)),
                 static_cast<int>(std::lround(slot->rb_y)),
                 slot->rb_w, slot->rb_h, SWP_NOACTIVATE | SWP_NOSIZE);
    if (!done) el::requestCompose();
#else
    (void)slot;
    (void)cw;
#endif
  }

  void openSlotWindow(const std::shared_ptr<CastSlot>& slot,
                      const std::shared_ptr<AppController>& ctrl) {
    if (!app || !slot) return;
    const auto [init_w, init_h] = sizeForLongEdge(slot->aspect, kInitialLongEdgePx);

    el::WindowConfig wcfg;
    wcfg.title = utf::utf8ToWide(slot->app_name.empty() ? "CUA Cast" : slot->app_name);
    wcfg.size = el::Size{static_cast<float>(init_w), static_cast<float>(init_h)};
    wcfg.resizable = false;  // 由内置 4 角等比缩放控制，保证宽高比锁定在 240–720px
    wcfg.customChrome = true;
    wcfg.skipTaskbar = true;
    wcfg.activateOnShow = false;
    wcfg.placement = el::WindowPlacement::System;

    std::weak_ptr<Impl> weak_self = weak_from_this();
    std::weak_ptr<AppController> weak_ctrl = ctrl;
    std::weak_ptr<CastSlot> weak_slot = slot;

    el::Window* opened = app->openWindow(wcfg, [weak_self, weak_ctrl, weak_slot]() {
      auto self = weak_self.lock();
      auto c = weak_ctrl.lock();
      auto s = weak_slot.lock();
      if (!self || !c || !s) return;

      el::Window* cw = el::currentWindow();
#ifdef _WIN32
      if (cw && !s->hwnd_configured) {
        s->hwnd_configured = true;
        if (auto* hwnd = static_cast<HWND>(cw->nativeHandle())) {
          SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
          const RECT work = monitorWorkAreaForWindow(hwnd);
          const auto [iw, ih] = sizeForLongEdge(s->aspect, kInitialLongEdgePx);
          constexpr int kMargin = 20;
          constexpr int kCascadeGap = 14;
          const int x = std::max<int>(work.left + kMargin, work.right - iw - kMargin - s->slot_index * 18);
          const int y = std::max<int>(work.top + kMargin,
                                      work.bottom - ih - kMargin - s->slot_index * (ih + kCascadeGap));
          SetWindowPos(hwnd, HWND_TOPMOST, x, y, iw, ih, SWP_NOACTIVATE);
        }
      }
      if (cw && s->rebounding) {
        self->stepSpringRebound(s, cw);
      }
#endif

      // 将后台 15fps 采集的新帧直接以 RGBA8888 上传至 elcpp 纹理（零编解码）
      {
        std::vector<uint8_t> upload_buf;
        int fw = 0, fh = 0;
        uint64_t fseq = 0;
        {
          std::scoped_lock fk(s->frame_mu);
          if (s->frame_seq != s->uploaded_seq && !s->rgba_pixels.empty()) {
            upload_buf = s->rgba_pixels;
            fw = s->frame_w;
            fh = s->frame_h;
            fseq = s->frame_seq;
          }
        }
        if (fseq != 0 && fw > 0 && fh > 0) {
          if (auto* store = el::imagesOrNull()) {
            if (s->img_handle.valid()) store->release(s->img_handle);
            s->img_handle = store->createRgba(fw, fh, fw * 4, upload_buf.data());
            s->uploaded_seq = fseq;
            s->aspect = computeClampedAspect(fw, fh);
          }
        }
      }

      const DshPalette pal = dshPalette(c->isDarkTheme());
      auto hovered = el::ui::UseState(false);

      const std::wstring header_title = utf::utf8ToWide(
          !s->app_name.empty() ? (s->title.empty() ? s->app_name : (s->app_name + " · " + s->title))
                               : (s->title.empty() ? "Computer Use" : s->title));

      auto makeCornerHandle = [&](int corner) {
        return [weak_self, s, corner](el::Event& ev) -> bool {
          auto self_inner = weak_self.lock();
          if (!self_inner) return false;
#ifdef _WIN32
          el::Window* cur_w = el::currentWindow();
          HWND hwnd = cur_w ? static_cast<HWND>(cur_w->nativeHandle()) : nullptr;
          if (!hwnd) return false;
          if (ev.type == el::EventType::PointerDown && ev.button == 0) {
            POINT pt{};
            RECT wr{};
            if (GetCursorPos(&pt) && GetWindowRect(hwnd, &wr)) {
              s->resizing = true;
              s->resize_corner = corner;
              s->rebounding = false;
              s->resize_start_cx = pt.x;
              s->resize_start_cy = pt.y;
              s->resize_start_l = wr.left;
              s->resize_start_t = wr.top;
              s->resize_start_r = wr.right;
              s->resize_start_b = wr.bottom;
            }
            ev.stop();
            return true;
          }
          if (ev.type == el::EventType::PointerMove && s->resizing && s->resize_corner == corner) {
            POINT pt{};
            if (!GetCursorPos(&pt)) return false;
            const int dx = pt.x - s->resize_start_cx;
            const int dy = pt.y - s->resize_start_cy;
            const int orig_w = std::max(1, s->resize_start_r - s->resize_start_l);
            const int orig_h = std::max(1, s->resize_start_b - s->resize_start_t);
            const bool west = (corner == 0 || corner == 2);
            const bool north = (corner == 0 || corner == 1);
            const int raw_w = orig_w + (west ? -dx : dx);
            const int raw_h = orig_h + (north ? -dy : dy);
            const int max_edge = maxLongEdgeForMonitor(hwnd);
            const int target_edge =
                std::clamp(std::max(raw_w, raw_h), kMinLongEdgePx, max_edge);
            const auto [nw, nh] = sizeForLongEdge(s->aspect, target_edge);
            const int nl = west ? (s->resize_start_r - nw) : s->resize_start_l;
            const int nt = north ? (s->resize_start_b - nh) : s->resize_start_t;
            SetWindowPos(hwnd, HWND_TOPMOST, nl, nt, nw, nh, SWP_NOACTIVATE);
            ev.stop();
            return true;
          }
          if (ev.type == el::EventType::PointerUp && s->resizing && s->resize_corner == corner) {
            s->resizing = false;
            s->resize_corner = -1;
            self_inner->beginSpringRebound(s, cur_w);
            ev.stop();
            return true;
          }
#else
          (void)s;
          (void)corner;
          (void)ev;
#endif
          return false;
        };
      };

      el::ui::Stack(
          el::Mod()
              .fillMaxSize()
              .background(el::Color(0xFF0B1018u))
              .border(pal.accent.withAlpha(0.55f), 1.f)
              .radius(10.f)
              .cursorShape(el::CursorShape::Move),
          [weak_self, s, hovered](el::Event& ev) mutable -> bool {
            if (ev.type == el::EventType::PointerEnter) {
              hovered.set(true);
              return false;
            }
            if (ev.type == el::EventType::PointerLeave) {
              hovered.set(false);
              return false;
            }
            if (ev.type == el::EventType::PointerDown && ev.button == 0 && !s->resizing) {
              s->rebounding = false;
              if (auto* cur_w = el::currentWindow()) {
                cur_w->beginWindowDrag();
                return true;
              }
            }
            if (ev.type == el::EventType::PointerUp && !s->resizing) {
              if (auto self_inner = weak_self.lock()) self_inner->beginSpringRebound(s, el::currentWindow());
            }
            return false;
          },
          [&]() {
            // 1) 实时 15fps 窗口画面层
            if (s->img_handle.valid()) {
              el::ui::ImageProps ip;
              ip.handle = s->img_handle;
              ip.fit = el::ui::ImageFit::Contain;
              el::ui::Image(ip, el::Mod().fillMaxSize().radius(9.f));
            } else {
              el::ui::Box(
                  el::Mod().fillMaxSize().alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                  [&]() {
                    el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                    tf.size = 12.f;
                    el::ui::TextProps tp{c->tr(L"正在建立实时投屏…", L"Starting live preview…"),
                                         el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                    tp.fontSpec = &tf;
                    el::ui::Text(tp);
                  });
            }

            // 2) 四角 14×14px 透明等比缩放热区（NW / NE / SW / SE，位于标题栏之下以免遮挡关闭按钮）
            el::ui::Column(el::Mod().fillMaxSize(), [&]() {
              el::ui::Row(el::Mod().fillMaxWidth(), [&]() {
                el::ui::Box(el::Mod().fixedWidth(14.f).fixedHeight(14.f).cursorShape(el::CursorShape::SizeNWSE),
                            makeCornerHandle(0), []() {});
                el::ui::Box(el::Mod().growWeight(1.f).fixedHeight(1.f), []() {});
                el::ui::Box(el::Mod().fixedWidth(14.f).fixedHeight(14.f).cursorShape(el::CursorShape::SizeNESW),
                            makeCornerHandle(1), []() {});
              });
              el::ui::Box(el::Mod().growWeight(1.f).fillMaxWidth(), []() {});
              el::ui::Row(el::Mod().fillMaxWidth(), [&]() {
                el::ui::Box(el::Mod().fixedWidth(14.f).fixedHeight(14.f).cursorShape(el::CursorShape::SizeNESW),
                            makeCornerHandle(2), []() {});
                el::ui::Box(el::Mod().growWeight(1.f).fixedHeight(1.f), []() {});
                el::ui::Box(el::Mod().fixedWidth(14.f).fixedHeight(14.f).cursorShape(el::CursorShape::SizeNWSE),
                            makeCornerHandle(3), []() {});
              });
            });

            // 3) 节点级零重组悬停淡入半透明浮层标题栏（含实时绿点、窗口标题与关闭按钮）
            el::EmitSpec hdr_col;
            hdr_col.kind = el::ComponentKind::Box;
            hdr_col.layout = el::LayoutKind::Column;
            hdr_col.hitTestable = false;
            hdr_col.inert = !hovered.get();
            hdr_col.transition.mask = el::kTransOpacity;
            hdr_col.transition.durationMs = 180;
            hdr_col.transition.curve = el::Easing::EaseOut;
            el::Emit(hdr_col, el::Mod().fillMaxSize().opacity(hovered.get() ? 1.f : 0.f), [&]() {
              el::ui::Row(
                    el::Mod()
                        .fillMaxWidth()
                        .fixedHeight(30.f)
                        .background(el::Color(0xC80F172Au))
                        .padding(10.f, 0.f, 6.f, 0.f)
                        .gapSize(6.f)
                        .alignItems(el::Align::Center),
                    [&]() {
                      el::ui::Box(el::Mod().fixedWidth(7.f).fixedHeight(7.f).radius(3.5f).background(pal.success), []() {});
                      el::FontSpec hf = el::Tok::font(el::Tk::kFontBase);
                      hf.size = 11.5f;
                      hf.weight = 500;
                      el::ui::TextProps htp{header_title, el::Tk::kFontBase, el::Tk::kColorTextOnPrimary};
                      htp.fontSpec = &hf;
                      htp.maxLines = 1;
                      htp.ellipsis = true;
                      el::ui::Text(htp, el::Mod().growWeight(1.f));

                      renderHoverSurface(
                          el::LayoutKind::Row,
                          el::Mod().fixedWidth(20.f).fixedHeight(20.f)
                              .alignItems(el::Align::Center).justifyContent(el::Justify::Center)
                              .cursorShape(el::CursorShape::Hand),
                          el::Color(0x00000000u), el::Color(0x38FFFFFFu), 5.f, el::Color(0u), 0.f,
                          [weak_self, s](el::Event& ev) {
                            if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                              if (auto self_inner = weak_self.lock()) {
                                if (auto svc = s->bound_svc.lock()) {
                                  svc->dismissLocalCastTarget(s->session_id, s->window_id, s->target_hwnd);
                                }
                                bool empty = false;
                                {
                                  std::scoped_lock lk(self_inner->slots_mu);
                                  std::erase_if(self_inner->slots, [&](const auto& x) { return x.get() == s.get(); });
                                  empty = self_inner->slots.empty();
                                }
                                self_inner->closeSlot(s);
                                if (empty) self_inner->stopWorker();
                              }
                              ev.stop();
                              return true;
                            }
                            return false;
                          },
                          [&]() { renderVecIcon(L"close", 9.f, el::Color(0xE8FFFFFFu)); });
                    });
            });
          });
    });

    {
      std::scoped_lock fk(slot->frame_mu);
      slot->win = opened;
    }
    if (opened) {
      // 区分用户主动关闭（系统关闭/Alt+F4）与程序化回收：仅在 !slot->closed 时向服务端登记会话内关闭记忆
      struct CloseCtx {
        std::weak_ptr<Impl> self;
        std::weak_ptr<CastSlot> slot;
      };
      auto* ctx = new CloseCtx{weak_from_this(), slot};
      opened->setClosedHandler(ctx, [](void* u) {
        std::unique_ptr<CloseCtx> c(static_cast<CloseCtx*>(u));
        auto self = c->self.lock();
        auto s = c->slot.lock();
        if (!self || !s) return;
        bool user_closed = false;
        {
          std::scoped_lock fk(s->frame_mu);
          if (!s->closed) {
            user_closed = true;
            s->closed = true;
          }
          s->win = nullptr;
        }
        if (s->img_handle.valid()) {
          if (auto* store = el::imagesOrNull()) store->release(s->img_handle);
          s->img_handle = {};
        }
        if (user_closed) {
          if (auto svc = s->bound_svc.lock()) {
            svc->dismissLocalCastTarget(s->session_id, s->window_id, s->target_hwnd);
          }
          bool empty = false;
          {
            std::scoped_lock lk(self->slots_mu);
            std::erase_if(self->slots, [&](const auto& x) { return x.get() == s.get(); });
            empty = self->slots.empty();
          }
          if (empty) self->stopWorker();
        }
      });
    }
  }
};

CuaLocalCastManager::CuaLocalCastManager(el::App* app) : impl_(std::make_shared<Impl>()) {
  impl_->app = app;
}

CuaLocalCastManager::~CuaLocalCastManager() {
  closeAll();
}

void CuaLocalCastManager::setApp(el::App* app) {
  impl_->app = app;
}

void CuaLocalCastManager::closeAll() {
  impl_->closeAllSlots();
}

bool CuaLocalCastManager::syncWithController(const std::shared_ptr<AppController>& ctrl,
                                             const std::shared_ptr<plugin::CuaAccessService>& svc,
                                             const plugin::CuaLiveSnapshot& snap) {
  if (!impl_->app || !ctrl || !svc) {
    closeAll();
    return false;
  }

  if (snap.sandbox_enabled || snap.block_preview || !snap.show_pip_enabled) {
    closeAll();
    return false;
  }

  const int64_t now_ms = epochNowMs();
  const std::string active_sid = ctrl->activeSessionId();
  auto targets = svc->listLocalCastTargets(active_sid);
  std::vector<plugin::CuaCastTarget> live_targets;
  for (auto& t : targets) {
    if (t.hwnd_val == 0) continue;
    const int64_t exp_ms = (t.expires_at_ms > 0) ? t.expires_at_ms : (t.last_active_ms + 60'000);
    if (exp_ms > 0 && now_ms > exp_ms) continue;
#ifdef _WIN32
    if (!IsWindow(reinterpret_cast<HWND>(t.hwnd_val))) continue;
#endif
    t.expires_at_ms = exp_ms;
    live_targets.push_back(std::move(t));
    if (live_targets.size() >= kMaxCastWindows) break;
  }

  if (live_targets.empty()) {
    closeAll();
    return false;
  }

  // 关闭已不在当前会话活跃集合中的旧槽位
  std::vector<std::shared_ptr<Impl::CastSlot>> to_close;
  {
    std::scoped_lock lk(impl_->slots_mu);
    for (auto it = impl_->slots.begin(); it != impl_->slots.end();) {
      const uintptr_t hv = (*it)->target_hwnd;
      const std::string& sid = (*it)->session_id;
      const bool keep = std::any_of(live_targets.begin(), live_targets.end(),
                                    [&](const plugin::CuaCastTarget& t) {
                                      return t.hwnd_val == hv && t.session_id == sid;
                                    });
      if (!keep) {
        to_close.push_back(*it);
        it = impl_->slots.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& s : to_close) impl_->closeSlot(s);

  // 更新或创建新的悬浮投屏窗（每会话最多 3 路）
  for (size_t idx = 0; idx < live_targets.size(); ++idx) {
    const auto& t = live_targets[idx];
    std::shared_ptr<Impl::CastSlot> existing;
    {
      std::scoped_lock lk(impl_->slots_mu);
      for (const auto& s : impl_->slots) {
        if (s->target_hwnd == t.hwnd_val && s->session_id == t.session_id) {
          existing = s;
          break;
        }
      }
    }
    if (existing) {
      existing->app_name = t.app_name;
      existing->title = t.title;
      existing->slot_index = static_cast<int>(idx);
      existing->bound_svc = svc;
      {
        std::scoped_lock fk(existing->frame_mu);
        existing->last_active_ms = t.last_active_ms;
        existing->expires_at_ms = t.expires_at_ms;
      }
      continue;
    }

    auto slot = std::make_shared<Impl::CastSlot>();
    slot->session_id = t.session_id;
    slot->target_hwnd = t.hwnd_val;
    slot->window_id = t.window_id;
    slot->app_name = t.app_name;
    slot->title = t.title;
    slot->aspect = computeClampedAspect(t.width, t.height);
    slot->slot_index = static_cast<int>(idx);
    slot->bound_svc = svc;
    slot->last_active_ms = t.last_active_ms;
    slot->expires_at_ms = t.expires_at_ms;

    impl_->openSlotWindow(slot, ctrl);
    {
      std::scoped_lock lk(impl_->slots_mu);
      impl_->slots.push_back(std::move(slot));
    }
  }

  impl_->ensureWorkerRunning();
  return true;
}

}  // namespace dsh::ui
