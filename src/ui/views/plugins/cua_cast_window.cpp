#include "ui/views/plugins/cua_cast_window.h"

#include "base/utf.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/dsh_theme.h"
#include "ui/views/plugins/cua_window_helpers.h"
#include "ui/widgets/view_common.h"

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
constexpr int kInitialLongEdgeDip = 360;   // 对齐原版初始长边 360 DIP
constexpr int kMinLongEdgeDip = 240;       // 缩放下限长边 240 DIP
constexpr int kMaxLongEdgeDip = 720;       // 缩放上限长边 720 DIP（同时 <= 屏幕短边 60%）
constexpr int kCaptureMaxEdgePx = 720;
constexpr int64_t kPreviewIdleTimeoutMs = 60'000;

int64_t epochNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

double computeClampedAspect(int w, int h) noexcept {
  if (w <= 0 || h <= 0) return 16.0 / 10.0;
  return std::clamp(static_cast<double>(w) / static_cast<double>(h), 0.4, 2.8);
}

// 按长边目标值、宽高比与 Per-Monitor DPI 缩放比计算悬浮窗宽高（保证最小短边随 DPI 缩放）
std::pair<int, int> sizeForLongEdge(double aspect, int long_edge, float dpi_scale = 1.f) noexcept {
  const float s = std::max(1.f, dpi_scale);
  if (aspect >= 1.0) {
    const int min_h = static_cast<int>(std::lround(120.f * s));
    const int h = std::max(min_h, static_cast<int>(std::lround(static_cast<double>(long_edge) / aspect)));
    return {long_edge, h};
  }
  const int min_w = static_cast<int>(std::lround(160.f * s));
  const int w = std::max(min_w, static_cast<int>(std::lround(static_cast<double>(long_edge) * aspect)));
  return {w, long_edge};
}

#ifdef _WIN32

int maxLongEdgeForMonitor(HWND hwnd) noexcept {
  const RECT work = monitorWorkAreaForWindow(hwnd);
  const int mw = std::max<int>(400, work.right - work.left);
  const int mh = std::max<int>(400, work.bottom - work.top);
  const int min_dim = std::min(mw, mh);
  int cap = static_cast<int>(std::lround(static_cast<double>(min_dim) * 0.60));
  // 竖屏/窄屏上留出两侧 20px 边距后，窗口长边不能超过半区，否则避让左右移动仍会覆盖点击点
  if (mw < mh) {
    const int margin = scaleDipToPx(hwnd, 20);
    cap = std::min(cap, std::max(120, (mw - 2 * margin) / 2));
  }
  const int min_edge = std::min(scaleDipToPx(hwnd, kMinLongEdgeDip), cap);
  return std::clamp(cap, min_edge, scaleDipToPx(hwnd, kMaxLongEdgeDip));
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
    double aspect = 16.0 / 10.0;      // 窗口缩放用夹紧宽高比 [0.4, 2.8]
    double raw_aspect = 16.0 / 10.0;  // 图像真实未夹紧宽高比（供指针叠加层精确对齐 ImageFit::Contain 内容框）
    int slot_index = 0;
    std::weak_ptr<plugin::CuaAccessService> bound_svc;

    // UI 线程独享状态
    el::Window* win = nullptr;
    el::ImageHandle img_handle{};
    bool hwnd_configured = false;
    uint64_t uploaded_seq = 0;

    // 无激活拖拽位移状态（UI 线程，避免 beginWindowDrag 触发系统激活抢焦点）
    bool dragging = false;
    int drag_start_cx = 0;
    int drag_start_cy = 0;
    int drag_start_l = 0;
    int drag_start_t = 0;

    // 4 角等比缩放状态（UI 线程）
    bool resizing = false;
    int resize_corner = -1;  // 0=NW 1=NE 2=SW 3=SE
    int resize_start_cx = 0;
    int resize_start_cy = 0;
    int resize_start_l = 0;
    int resize_start_t = 0;
    int resize_start_r = 0;
    int resize_start_b = 0;

    // 刷新率无关的阻尼指数回弹状态（UI 线程定时推进，零重组/零重绘）
    bool rebounding = false;
    uint64_t rb_gen = 0;
    int64_t rb_last_ms = 0;
    double rb_x = 0.0;
    double rb_y = 0.0;
    double rb_tx = 0.0;
    double rb_ty = 0.0;
    int rb_w = 360;
    int rb_h = 225;

    // 后台 15fps 采集线程与 UI 线程共享帧缓冲、虚拟指针快照及弱引用投递令牌
    std::mutex frame_mu;
    bool closed = false;
    bool capture_failed = false;       // WGC 与 GDI 均失败后停采，UI 显示错误与 Retry
    uint64_t capture_epoch = 0;        // 每次 Retry 递增，丢弃重试前仍在途的采集结果
    bool retry_extended = false;       // Retry 的本地空闲时限，服务端给出新时限后让位
    bool retry_timer_pending = false;  // Retry 后首帧成功时，从画面就绪重新计时
    int64_t service_expires_at_ms = 0; // 最近一次由 CUA 服务同步来的到期时间
    el::WindowPostToken post_token{};
    int64_t last_active_ms = 0;
    int64_t expires_at_ms = 0;
    uint64_t frame_seq = 0;
    uint64_t last_hash = 0;
    int frame_w = 0;
    int frame_h = 0;
    std::vector<uint8_t> rgba_pixels;
    plugin::CuaCastPointerSnapshot pointer_snap;
    int64_t pointer_snap_steady_ms = 0;
    uint64_t last_pointer_pose_seq = 0;
    uint64_t last_pointer_click_seq = 0;
    double last_pointer_nx = -1.0;
    double last_pointer_ny = -1.0;
    bool last_pointer_visible = false;
    bool last_pointer_clicking = false;
  };

  el::App* app = nullptr;
  std::mutex slots_mu;
  std::vector<std::shared_ptr<CastSlot>> slots;

  struct AvoidTarget {
    uintptr_t id = 0;
    el::WindowPostToken token{};
  };
  // 自动投屏窗避让：UI 线程报告当前矩形，CUA 后端命中任一行时按 id 回调 UI 挪窗
  std::weak_ptr<plugin::CuaAccessService> avoid_svc;
  std::mutex avoid_targets_mu;
  std::vector<AvoidTarget> avoid_targets;

  // 常驻按需休眠的采集线程：无活跃槽位时 0% CPU 挂起，交互关窗绝不在 UI 线程同步 join() 阻塞
  std::mutex worker_mu;
  std::condition_variable worker_cv;
  std::thread worker_thread;
  bool worker_started = false;
  bool worker_stop = false;
  bool worker_has_work = false;
  uint64_t worker_gen = 0;

  void wakeWorker(bool has_work) {
    {
      std::scoped_lock lk(worker_mu);
      ++worker_gen;
      worker_has_work = has_work;
      if (has_work && !worker_started && !worker_stop) {
        worker_started = true;
        std::weak_ptr<Impl> weak_self = weak_from_this();
        worker_thread = std::thread([weak_self]() {
          if (auto self = weak_self.lock()) self->captureLoop();
        });
      }
    }
    worker_cv.notify_all();
  }

  static uintptr_t previewId(el::Window* win) noexcept {
#ifdef _WIN32
    auto* hwnd = win ? static_cast<HWND>(win->nativeHandle()) : nullptr;
    return reinterpret_cast<uintptr_t>(hwnd);
#else
    (void)win;
    return 0;
#endif
  }

  // 把当前全部可见自动投屏窗的屏幕矩形合并成一次快照交给 CUA 后端；移动/缩放/关闭均走此入口
  void reportAvoidBounds() {
    auto svc = avoid_svc.lock();
    if (!svc) return;
    std::vector<plugin::CuaPreviewAvoidRect> rects;
    std::vector<AvoidTarget> targets;
    std::vector<std::shared_ptr<CastSlot>> snapshot;
    {
      std::scoped_lock lk(slots_mu);
      snapshot = slots;
    }
    for (const auto& slot : snapshot) {
      if (!slot || slot->closed || !slot->win) continue;
#ifdef _WIN32
      HWND hwnd = reinterpret_cast<HWND>(previewId(slot->win));
      RECT rc{};
      if (!hwnd || !IsWindowVisible(hwnd) || !GetWindowRect(hwnd, &rc) ||
          rc.right <= rc.left || rc.bottom <= rc.top) {
        continue;
      }
      const uintptr_t id = reinterpret_cast<uintptr_t>(hwnd);
      rects.push_back({id, rc.left, rc.top, rc.right, rc.bottom});
      el::WindowPostToken token{};
      {
        std::scoped_lock fk(slot->frame_mu);
        token = slot->post_token;
      }
      if (token.valid()) targets.push_back({id, token});
#endif
    }
    {
      std::scoped_lock lk(avoid_targets_mu);
      avoid_targets = std::move(targets);
    }
    svc->updateCastPreviewBounds(rects);
  }

  // 通过窗口投递令牌回到 UI 线程再移动；UI 销毁后 weak_from_this 自动失效
  void bindAvoidService(const std::shared_ptr<plugin::CuaAccessService>& svc) {
    if (!svc) return;
    auto previous = avoid_svc.lock();
    if (previous == svc) return;
    if (previous) {
      previous->setCastPreviewNudgeCallback(nullptr);
      previous->updateCastPreviewBounds({});
    }
    avoid_svc = svc;
    std::weak_ptr<Impl> weak_self = weak_from_this();
    svc->setCastPreviewNudgeCallback([weak_self](const std::vector<uintptr_t>& hit_ids, int target_x, int target_y) {
      auto self = weak_self.lock();
      if (!self) return;
      std::vector<AvoidTarget> hit_targets;
      {
        std::scoped_lock lk(self->avoid_targets_mu);
        for (const auto& target : self->avoid_targets) {
          if (std::find(hit_ids.begin(), hit_ids.end(), target.id) != hit_ids.end()) hit_targets.push_back(target);
        }
      }
      for (const auto& target : hit_targets) {
        el::postToWindow(target.token, [weak_self, id = target.id, target_x, target_y]() {
          if (auto owner = weak_self.lock()) owner->nudgeSlotByOwner(id, target_x, target_y);
        }, el::PostScope::Recompose);
      }
    });
  }

  void unbindAvoidService() {
    if (auto svc = avoid_svc.lock()) {
      svc->setCastPreviewNudgeCallback(nullptr);
      svc->updateCastPreviewBounds({});
    }
    avoid_svc.reset();
    {
      std::scoped_lock lk(avoid_targets_mu);
      avoid_targets.clear();
    }
  }

  // 系统鼠标将落入自动投屏窗时，把命中窗移到所在显示器的另一侧；保留当前纵向位置
  void nudgeSlotByOwner(uintptr_t id, int target_x, int target_y) {
#ifdef _WIN32
    std::shared_ptr<CastSlot> target;
    {
      std::scoped_lock lk(slots_mu);
      for (const auto& slot : slots) {
        if (!slot->closed && slot->win && previewId(slot->win) == id) {
          target = slot;
          break;
        }
      }
    }
    if (!target || target->closed || !target->win) return;
    HWND hwnd = reinterpret_cast<HWND>(previewId(target->win));
    RECT wr{}, work{};
    if (!hwnd || !GetWindowRect(hwnd, &wr)) return;
    work = monitorWorkAreaForWindow(hwnd);
    const bool on_left = (wr.left + wr.right) < (work.left + work.right);
    const int w = wr.right - wr.left;
    const int h = wr.bottom - wr.top;
    const int margin = scaleDipToPx(hwnd, 20);
    auto fitX = [&](int x) { return std::max<int>(work.left + margin, std::min<int>(x, work.right - w - margin)); };
    auto fitY = [&](int y) { return std::max<int>(work.top + margin, std::min<int>(y, work.bottom - h - margin)); };
    POINT pt{};
    const bool have_pt = GetCursorPos(&pt) != 0;
    auto covers = [&](int x, int y, int px, int py) {
      return px >= x && px < x + w && py >= y && py < y + h;
    };
    auto overlaps = [&](int x, int y) {
      return covers(x, y, target_x, target_y) || (have_pt && covers(x, y, pt.x, pt.y));
    };
    const int left_x = fitX(work.left + margin);
    const int right_x = fitX(work.right - w - margin);
    std::vector<std::pair<int, int>> candidates;
    if (on_left) {
      candidates.emplace_back(right_x, fitY(wr.top));
      candidates.emplace_back(left_x, fitY(wr.top));
    } else {
      candidates.emplace_back(left_x, fitY(wr.top));
      candidates.emplace_back(right_x, fitY(wr.top));
    }
    candidates.emplace_back(fitX(wr.left), fitY(work.top + margin));
    candidates.emplace_back(fitX(wr.left), fitY(work.bottom - h - margin));
    int x = candidates.front().first;
    int y = candidates.front().second;
    bool found = false;
    for (const auto& c : candidates) {
      if (!overlaps(c.first, c.second)) {
        x = c.first;
        y = c.second;
        found = true;
        break;
      }
    }
    if (!found) {
      // 极端布局下所有候选都覆盖旧光标：优先保证不覆盖本次真实目标点
      for (const auto& c : candidates) {
        if (!covers(c.first, c.second, target_x, target_y)) {
          x = c.first;
          y = c.second;
          break;
        }
      }
    }
    target->dragging = false;
    target->resizing = false;
    target->rebounding = false;
    ++target->rb_gen;
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, 0, 0, SWP_NOACTIVATE | SWP_NOSIZE);
    reportAvoidBounds();
#else
    (void)id;
    (void)target_x;
    (void)target_y;
#endif
  }

  void shutdownWorker() {
    std::thread joining;
    {
      std::scoped_lock lk(worker_mu);
      // 无条件置位 worker_stop，即使从未启动过采集线程也可阻断退出期迟到的 wakeWorker 再次建线程
      ++worker_gen;
      worker_stop = true;
      worker_has_work = false;
      if (!worker_started) return;
      joining = std::move(worker_thread);
      worker_started = false;
    }
    worker_cv.notify_all();
    if (joining.joinable()) joining.join();
  }

  // 仅重建命中的自动投屏窗：释放该窗流、清空本槽缓存与失败态，并重新开始空闲计时
  void retrySlot(const std::shared_ptr<CastSlot>& slot) {
    if (!slot || slot->closed || !slot->win) return;
    std::weak_ptr<plugin::CuaAccessService> svc_weak;
    el::WindowPostToken notify_tok{};
    const int64_t now_ms = epochNowMs();
    {
      std::scoped_lock fk(slot->frame_mu);
      if (slot->closed) return;
      svc_weak = slot->bound_svc;
      ++slot->capture_epoch;
      slot->capture_failed = false;
      slot->retry_extended = true;
      slot->retry_timer_pending = true;
      slot->expires_at_ms = now_ms + kPreviewIdleTimeoutMs;
      slot->last_hash = 0;
      slot->frame_seq = 0;
      slot->frame_w = 0;
      slot->frame_h = 0;
      slot->rgba_pixels.clear();
      slot->pointer_snap = {};
      slot->pointer_snap_steady_ms = 0;
      slot->last_pointer_visible = false;
      slot->last_pointer_clicking = false;
      slot->last_pointer_nx = -1.0;
      slot->last_pointer_ny = -1.0;
      notify_tok = slot->post_token;
    }
    if (auto svc = svc_weak.lock()) svc->releaseLocalCastStream(slot->target_hwnd);
    if (slot->img_handle.valid()) {
      if (el::currentWindow() == slot->win) {
        if (auto* store = el::imagesOrNull()) store->release(slot->img_handle);
      }
      slot->img_handle = {};
    }
    slot->uploaded_seq = 0;
    wakeWorker(true);
    if (notify_tok.valid()) el::postToWindow(notify_tok, []() {}, el::PostScope::Recompose);
  }

  void captureLoop() {
#ifdef _WIN32
    GdiCaptureFrame tmp;
    while (true) {
      uint64_t snap_gen = 0;
      {
        std::unique_lock lk(worker_mu);
        worker_cv.wait(lk, [&]() { return worker_stop || worker_has_work; });
        if (worker_stop) break;
        snap_gen = worker_gen;
      }

      std::vector<std::shared_ptr<CastSlot>> active_copy;
      {
        std::scoped_lock lk(slots_mu);
        active_copy = slots;
      }
      if (active_copy.empty()) {
        // 仅当期间未收到新的 wakeWorker 递增代次时才进入休眠，彻底消除 lost-wakeup 竞态
        std::scoped_lock lk(worker_mu);
        if (worker_gen == snap_gen) {
          worker_has_work = false;
        }
        continue;
      }

      const int64_t now_ms = epochNowMs();
      for (const auto& slot : active_copy) {
        int64_t exp_ms = 0;
        el::WindowPostToken tok{};
        uint64_t prev_hash = 0;
        uint64_t prev_seq = 0;
        bool failed = false;
        uint64_t capture_epoch = 0;
        std::weak_ptr<plugin::CuaAccessService> svc_weak;
        {
          std::scoped_lock fk(slot->frame_mu);
          if (slot->closed) continue;
          exp_ms = slot->expires_at_ms;
          tok = slot->post_token;
          prev_hash = slot->last_hash;
          prev_seq = slot->frame_seq;
          failed = slot->capture_failed;
          capture_epoch = slot->capture_epoch;
          svc_weak = slot->bound_svc;
        }
        HWND target = reinterpret_cast<HWND>(slot->target_hwnd);
        const bool expired = (exp_ms > 0 && now_ms > exp_ms);
        const bool dead = (!target || !IsWindow(target) || svc_weak.expired());
        if (expired || dead) {
          if (auto svc = svc_weak.lock()) {
            svc->releaseLocalCastStream(slot->target_hwnd);
          }
          // 目标窗口已关闭或超过空闲时限：通过弱引用 WindowPostToken 切回 UI 线程自动关闭该路投屏窗
          if (tok.valid()) {
            std::weak_ptr<Impl> weak_self = weak_from_this();
            std::weak_ptr<CastSlot> ws = slot;
            el::postToWindow(tok, [weak_self, ws, capture_epoch, exp_ms, expired]() {
              auto self = weak_self.lock();
              auto s = ws.lock();
              if (!self || !s) return;
              {
                std::scoped_lock fk(s->frame_mu);
                // Retry 会递增 epoch 并重置期限；旧投递不得关闭已经重试或续期的窗口
                if (s->closed || s->capture_epoch != capture_epoch || s->expires_at_ms != exp_ms) return;
                if (expired && (s->expires_at_ms <= 0 || epochNowMs() <= s->expires_at_ms)) return;
              }
              bool empty = false;
              {
                std::scoped_lock lk(self->slots_mu);
                std::erase_if(self->slots, [&](const auto& x) { return x.get() == s.get(); });
                empty = self->slots.empty();
              }
              self->closeSlot(s);
              if (empty) self->wakeWorker(false);
            }, el::PostScope::Recompose);
          }
          continue;
        }
        // 失败后等待该槽的 Retry；其他投屏窗继续正常采集
        if (failed) continue;

        // 优先走独立 WGC 零 Shader GPU 硬件流式采集，首帧未就绪或像素为空时无缝回退 GDI 捕获
        bool captured_ok = false;
        bool attempted_wgc = false;
        if (auto svc = svc_weak.lock()) {
          attempted_wgc = true;
          plugin::CuaCastFrameRgba wgc_frame;
          if (svc->grabLocalCastFrameRgba(slot->target_hwnd, kCaptureMaxEdgePx, prev_hash, prev_seq == 0, wgc_frame)) {
            if (prev_seq > 0 || !wgc_frame.rgba.empty()) {
              tmp.width = wgc_frame.width;
              tmp.height = wgc_frame.height;
              tmp.hash = wgc_frame.hash;
              tmp.changed = wgc_frame.changed;
              tmp.rgba.swap(wgc_frame.rgba);
              captured_ok = true;
            }
          }
        }
        if (!captured_ok) {
          captured_ok = captureWindowRgba(target, kCaptureMaxEdgePx, tmp, prev_hash, prev_seq == 0);
        }
        if (!captured_ok) {
          // 目标窗口最小化或暂时不可捕获时清除活跃指针/涟漪快照；若期间槽位已关闭则立即释放刚刚新建的 WGC 流
          el::WindowPostToken notify_tok{};
          bool closed_mid_grab = false;
          bool retry_superseded = false;
          {
            std::scoped_lock fk(slot->frame_mu);
            if (slot->closed) {
              closed_mid_grab = true;
            } else if (slot->capture_epoch != capture_epoch) {
              // 重试已在本轮采集途中发生：旧结果作废，由新一轮按正常路径继续
              retry_superseded = true;
            } else {
              // 双路均失败才进入失败态；此后停采，直到用户点 Retry
              slot->capture_failed = true;
              // 本次 Retry 未产出首帧，待下一次 Retry 再重新计时
              slot->retry_timer_pending = false;
              notify_tok = slot->post_token;
              if (slot->pointer_snap.visible) {
                slot->pointer_snap.visible = false;
                slot->pointer_snap.click_age_ms = -1;
                slot->last_pointer_visible = false;
                slot->last_pointer_clicking = false;
              }
            }
          }
          if (closed_mid_grab || retry_superseded) {
            if (attempted_wgc) {
              if (auto svc = svc_weak.lock()) svc->releaseLocalCastStream(slot->target_hwnd);
            }
            continue;
          }
          if (notify_tok.valid()) {
            el::postToWindow(notify_tok, []() {}, el::PostScope::Recompose);
          }
          continue;
        }

        plugin::CuaCastPointerSnapshot ptr_snap;
        if (auto svc = svc_weak.lock()) {
          ptr_snap = svc->queryCastPointer(slot->target_hwnd);
        }

        el::WindowPostToken redraw_tok{};
        bool slot_closed_mid_grab = false;
        bool retry_superseded = false;
        {
          std::scoped_lock fk(slot->frame_mu);
          if (slot->closed) {
            slot_closed_mid_grab = true;
          } else if (slot->capture_epoch != capture_epoch) {
            retry_superseded = true;
          } else {
            // 画面恢复即退出失败态；若这是一次 Retry，则从首帧就绪时重新计算空闲时限
            slot->capture_failed = false;
            if (slot->retry_timer_pending) {
              slot->expires_at_ms = now_ms + kPreviewIdleTimeoutMs;
              slot->retry_extended = true;
              slot->retry_timer_pending = false;
            }
            bool need_redraw = false;
            if ((tmp.changed || slot->frame_seq == 0) && !tmp.rgba.empty()) {
              slot->last_hash = tmp.hash;
              slot->frame_w = tmp.width;
              slot->frame_h = tmp.height;
              slot->rgba_pixels.swap(tmp.rgba);
              ++slot->frame_seq;
              need_redraw = true;
            }
            const bool ptr_moved =
                ptr_snap.visible &&
                (std::abs(ptr_snap.norm_x - slot->last_pointer_nx) > 1e-4 ||
                 std::abs(ptr_snap.norm_y - slot->last_pointer_ny) > 1e-4);
            const bool ptr_clicking = (ptr_snap.visible && ptr_snap.click_age_ms >= 0);
            const bool ptr_changed =
                (ptr_snap.visible != slot->last_pointer_visible) ||
                (ptr_clicking != slot->last_pointer_clicking) ||
                ptr_moved ||
                (ptr_snap.visible && (ptr_snap.pose_seq != slot->last_pointer_pose_seq ||
                                      ptr_snap.click_seq != slot->last_pointer_click_seq ||
                                      ptr_clicking));
            slot->pointer_snap = ptr_snap;
            slot->pointer_snap_steady_ms = steadyNowMs();
            slot->last_pointer_visible = ptr_snap.visible;
            slot->last_pointer_clicking = ptr_clicking;
            slot->last_pointer_pose_seq = ptr_snap.pose_seq;
            slot->last_pointer_click_seq = ptr_snap.click_seq;
            slot->last_pointer_nx = ptr_snap.norm_x;
            slot->last_pointer_ny = ptr_snap.norm_y;
            if (ptr_changed) need_redraw = true;
            if (need_redraw) redraw_tok = slot->post_token;
          }
        }
        if (slot_closed_mid_grab || retry_superseded) {
          if (attempted_wgc) {
            if (auto svc = svc_weak.lock()) svc->releaseLocalCastStream(slot->target_hwnd);
          }
          continue;
        }
        if (redraw_tok.valid()) {
          el::postToWindow(redraw_tok, []() {}, el::PostScope::Recompose);
        }
      }

      std::unique_lock lk(worker_mu);
      if (worker_cv.wait_for(lk, std::chrono::milliseconds(kCastFpsIntervalMs),
                             [&]() { return worker_stop || !worker_has_work; })) {
        if (worker_stop) break;
      }
    }
#endif
  }

  void closeSlot(const std::shared_ptr<CastSlot>& slot) {
    if (!slot) return;
    slot->rebounding = false;
    ++slot->rb_gen;
    std::weak_ptr<plugin::CuaAccessService> svc_weak;
    {
      std::scoped_lock fk(slot->frame_mu);
      slot->closed = true;
      slot->post_token = {};
      svc_weak = slot->bound_svc;
    }
    if (auto svc = svc_weak.lock()) {
      svc->releaseLocalCastStream(slot->target_hwnd);
    }
    el::Window* w = slot->win;
    slot->win = nullptr;
    // 立即从避让集合中移除，不等延迟销毁完成
    reportAvoidBounds();
    if (slot->img_handle.valid()) {
      // 仅当当前作用域正好是该投屏窗时释放纹理，严禁误用主窗口的 ImageStore 释放跨窗句柄 ID
      if (w && el::currentWindow() == w) {
        if (auto* store = el::imagesOrNull()) store->release(slot->img_handle);
      }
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
    reportAvoidBounds();
    wakeWorker(false);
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
    const int pad = scaleDipToPx(hwnd, 12);
    const int min_x = work.left + pad;
    const int max_x = std::max(min_x, static_cast<int>(work.right) - cur_w - pad);
    const int min_y = work.top + pad;
    const int max_y = std::max(min_y, static_cast<int>(work.bottom) - cur_h - pad);
    const int tx = std::clamp(static_cast<int>(wr.left), min_x, max_x);
    const int ty = std::clamp(static_cast<int>(wr.top), min_y, max_y);
    if (tx == wr.left && ty == wr.top) {
      slot->rebounding = false;
      return;
    }
    if (el::isReducedMotion()) {
      SetWindowPos(hwnd, HWND_TOPMOST, tx, ty, cur_w, cur_h, SWP_NOACTIVATE | SWP_NOSIZE);
      reportAvoidBounds();
      slot->rebounding = false;
      return;
    }
    slot->rebounding = true;
    const uint64_t gen = ++slot->rb_gen;
    slot->rb_last_ms = steadyNowMs();
    slot->rb_x = static_cast<double>(wr.left);
    slot->rb_y = static_cast<double>(wr.top);
    slot->rb_tx = static_cast<double>(tx);
    slot->rb_ty = static_cast<double>(ty);
    slot->rb_w = cur_w;
    slot->rb_h = cur_h;
    scheduleSpringTick(slot, gen);
#else
    (void)slot;
    (void)cw;
#endif
  }

  void scheduleSpringTick(const std::shared_ptr<CastSlot>& slot, uint64_t gen) {
#ifdef _WIN32
    std::weak_ptr<Impl> weak_self = weak_from_this();
    std::weak_ptr<CastSlot> weak_slot = slot;
    el::postDelayed(1.0 / 60.0, [weak_self, weak_slot, gen]() {
      auto self = weak_self.lock();
      auto s = weak_slot.lock();
      if (!self || !s || !s->rebounding || s->rb_gen != gen || !s->win) return;
      if (self->stepSpringRebound(s, s->win)) {
        self->scheduleSpringTick(s, gen);
      }
    });
#else
    (void)slot;
    (void)gen;
#endif
  }

  // 返回 true 表示仍需下一帧定时器继续推进（仅移动 HWND，不触发组件树重组与 D2D 重绘）
  bool stepSpringRebound(const std::shared_ptr<CastSlot>& slot, el::Window* cw) {
#ifdef _WIN32
    if (!slot || !slot->rebounding || !cw) return false;
    auto* hwnd = static_cast<HWND>(cw->nativeHandle());
    if (!hwnd) {
      slot->rebounding = false;
      return false;
    }
    // 刷新率无关的阻尼指数衰减，保证 60Hz/120Hz/240Hz 显示器回弹时长一致
    const int64_t now_ms = steadyNowMs();
    const double dt_sec = std::clamp(
        (slot->rb_last_ms > 0 ? static_cast<double>(now_ms - slot->rb_last_ms) : 16.0) * 0.001,
        0.001, 0.05);
    slot->rb_last_ms = now_ms;
    const double alpha = 1.0 - std::exp(-dt_sec * 20.0);
    slot->rb_x += (slot->rb_tx - slot->rb_x) * alpha;
    slot->rb_y += (slot->rb_ty - slot->rb_y) * alpha;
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
    reportAvoidBounds();
    return !done;
#else
    (void)slot;
    (void)cw;
    return false;
#endif
  }

  void openSlotWindow(const std::shared_ptr<CastSlot>& slot,
                      const std::shared_ptr<AppController>& ctrl) {
    if (!app || !slot) return;
    const auto [init_w, init_h] = sizeForLongEdge(slot->aspect, kInitialLongEdgeDip);

    el::WindowConfig wcfg;
    wcfg.title = utf::utf8ToWide(slot->app_name.empty() ? "CUA Cast" : slot->app_name);
    wcfg.size = el::Size{static_cast<float>(init_w), static_cast<float>(init_h)};
    wcfg.resizable = false;  // 由内置 4 角等比缩放控制，保证宽高比锁定在 240–720 DIP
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
      el::Window* cw = el::currentWindow();
      // 防止 closeWindowDeferred() 后同帧 tick 在待销毁投屏窗上继续上传 RGBA 纹理或回写 token
      if (!self || !c || !s || !cw || s->closed || s->win != cw) return;

      {
        std::scoped_lock fk(s->frame_mu);
        if (!s->closed && !s->post_token.valid()) {
          s->post_token = el::currentWindowPostToken();
        }
      }
#ifdef _WIN32
      if (cw && !s->hwnd_configured) {
        s->hwnd_configured = true;
        if (auto* hwnd = static_cast<HWND>(cw->nativeHandle())) {
          // 附加 WS_EX_NOACTIVATE 确保本机只读投屏窗在点击、拖拽和缩放时绝不抢占宿主机前台焦点
          const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
          if ((ex & WS_EX_NOACTIVATE) == 0) {
            SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE);
          }
          SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
          const RECT work = monitorWorkAreaForWindow(hwnd);
          const float dpi = dpiScaleForWindow(hwnd);
          // 按目标显示器 Per-Monitor DPI 将 DIP 常量换算为物理像素，防止高分屏浮窗缩半
          const auto [iw, ih] = sizeForLongEdge(s->aspect, scaleDipToPx(hwnd, kInitialLongEdgeDip), dpi);
          const int margin = scaleDipToPx(hwnd, 20);
          const int cascade_gap = scaleDipToPx(hwnd, 14);
          const int cascade_x = scaleDipToPx(hwnd, 18);
          const int x = std::max<int>(work.left + margin, work.right - iw - margin - s->slot_index * cascade_x);
          const int y = std::max<int>(work.top + margin,
                                      work.bottom - ih - margin - s->slot_index * (ih + cascade_gap));
          SetWindowPos(hwnd, HWND_TOPMOST, x, y, iw, ih, SWP_NOACTIVATE | SWP_FRAMECHANGED);
          self->reportAvoidBounds();
        }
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
            upload_buf.swap(s->rgba_pixels);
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
            s->raw_aspect = (fh > 0) ? (static_cast<double>(fw) / static_cast<double>(fh)) : s->aspect;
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
              s->dragging = false;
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
            if (!isPrimaryMouseButtonDown()) {
              s->resizing = false;
              s->resize_corner = -1;
              self_inner->beginSpringRebound(s, cur_w);
              ev.stop();
              return true;
            }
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
            const int min_edge = scaleDipToPx(hwnd, kMinLongEdgeDip);
            const int target_edge =
                std::clamp(std::max(raw_w, raw_h), min_edge, std::max(min_edge, max_edge));
            const auto [nw, nh] = sizeForLongEdge(s->aspect, target_edge, dpiScaleForWindow(hwnd));
            const int nl = west ? (s->resize_start_r - nw) : s->resize_start_l;
            const int nt = north ? (s->resize_start_b - nh) : s->resize_start_t;
            SetWindowPos(hwnd, nullptr, nl, nt, nw, nh, SWP_NOACTIVATE | SWP_NOZORDER);
            self_inner->reportAvoidBounds();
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
              .clipContent()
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
#ifdef _WIN32
              auto* cur_w = el::currentWindow();
              HWND hwnd = cur_w ? static_cast<HWND>(cur_w->nativeHandle()) : nullptr;
              POINT pt{};
              RECT wr{};
              if (hwnd && GetCursorPos(&pt) && GetWindowRect(hwnd, &wr)) {
                s->dragging = true;
                s->rebounding = false;
                s->drag_start_cx = pt.x;
                s->drag_start_cy = pt.y;
                s->drag_start_l = wr.left;
                s->drag_start_t = wr.top;
                return true;
              }
#endif
            }
            if (ev.type == el::EventType::PointerMove && s->dragging && !s->resizing) {
#ifdef _WIN32
              auto* cur_w = el::currentWindow();
              HWND hwnd = cur_w ? static_cast<HWND>(cur_w->nativeHandle()) : nullptr;
              if (!hwnd) { s->dragging = false; return false; }
              if (!isPrimaryMouseButtonDown()) {
                s->dragging = false;
                if (auto self_inner = weak_self.lock(); self_inner && !s->closed && s->win == cur_w) {
                  self_inner->beginSpringRebound(s, cur_w);
                }
                return true;
              }
              POINT pt{};
              if (GetCursorPos(&pt)) {
                SetWindowPos(hwnd, nullptr, s->drag_start_l + (pt.x - s->drag_start_cx),
                             s->drag_start_t + (pt.y - s->drag_start_cy), 0, 0,
                             SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER);
                if (auto self_inner = weak_self.lock();
                    self_inner && !s->closed && s->win == cur_w) {
                  self_inner->reportAvoidBounds();
                }
                return true;
              }
#endif
            }
            if (ev.type == el::EventType::PointerUp && s->dragging && !s->resizing) {
              s->dragging = false;
              if (auto* live_w = el::currentWindow()) {
                if (auto self_inner = weak_self.lock(); self_inner && !s->closed && s->win == live_w) {
                  self_inner->beginSpringRebound(s, live_w);
                }
              }
              return true;
            }
            return false;
          },
          [&]() {
            // 1) 实时 15fps 窗口画面层 / 双路采集失败的错误卡
            bool capture_failed = false;
            {
              std::scoped_lock fk(s->frame_mu);
              capture_failed = s->capture_failed;
            }
            if (capture_failed) {
              el::ui::Box(
                  el::Mod().fillMaxSize().padding(24.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center),
                  [&]() {
                    el::ui::Column(el::Mod().fillMaxWidth().gapSize(8.f).alignItems(el::Align::Center), [&]() {
                      el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                      tf.size = 13.f;
                      tf.weight = 600;
                      el::ui::TextProps tp{c->tr(L"实时预览不可用", L"Live preview unavailable"),
                                           el::Tk::kFontBase, el::Tk::kColorTextPrimary};
                      tp.fontSpec = &tf;
                      el::ui::Text(tp);
                      el::FontSpec bf = el::Tok::font(el::Tk::kFontBase);
                      bf.size = 11.5f;
                      el::ui::TextProps body{
                          c->tr(L"无法采集此窗口的画面。请确认窗口未最小化，然后重试。",
                                L"Could not capture this window. Make sure it is not minimized, then try again."),
                          el::Tk::kFontBase, el::Tk::kColorTextSecondary};
                      body.fontSpec = &bf;
                      body.maxLines = 2;
                      body.ellipsis = true;
                      el::ui::Text(body, el::Mod().fillMaxWidth());
                      el::ui::ButtonProps retry;
                      retry.label = c->tr(L"重试", L"Retry");
                      retry.size = el::ControlSize::Sm;
                      retry.type = el::ui::ButtonType::Default;
                      retry.onClick = [weak_self, s]() {
                        if (auto self = weak_self.lock()) self->retrySlot(s);
                      };
                      el::ui::Button(retry);
                    });
                  });
            } else if (s->img_handle.valid()) {
              el::ui::Key(0x43415354494D47ULL, [&]() {
                el::ui::ImageProps ip;
                ip.handle = s->img_handle;
                ip.fit = el::ui::ImageFit::Contain;
                el::ui::Image(ip, el::Mod().fillMaxSize().radius(9.f));
              });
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

            // 1.5) 客户端虚拟指针与点击涟漪叠加层（独立绘制于投屏画布之上，不受 WDA_EXCLUDEFROMCAPTURE 隐身影响）
            plugin::CuaCastPointerSnapshot ptr_draw;
            int64_t ptr_snap_ms = 0;
            {
              std::scoped_lock fk(s->frame_mu);
              ptr_draw = s->pointer_snap;
              ptr_snap_ms = s->pointer_snap_steady_ms;
            }
            if (!capture_failed && s->img_handle.valid() && ptr_draw.visible) {
              el::ui::Key(0x43505452u, [&]() {
                const double frame_aspect = s->raw_aspect;
                const el::Color accent = pal.accent;
                el::ui::PaintBoxProps pb;
                pb.paint = [ptr_draw, ptr_snap_ms, frame_aspect, accent](el::Canvas& cv, const el::Rect& r) {
                  if (r.w <= 4.f || r.h <= 4.f) return;
                  const el::Rect ir = computeContainRectForAspect(frame_aspect, r.w, r.h);
                  const float cx = r.x + ir.x;
                  const float cy = r.y + ir.y;
                  const float tip_x = cx + static_cast<float>(std::clamp(ptr_draw.norm_x, 0.0, 1.0)) * ir.w;
                  const float tip_y = cy + static_cast<float>(std::clamp(ptr_draw.norm_y, 0.0, 1.0)) * ir.h;

                  cv.pushClip({cx, cy, ir.w, ir.h});

                  if (ptr_draw.click_age_ms >= 0) {
                    const int64_t live_age_ms =
                        ptr_draw.click_age_ms +
                        (ptr_snap_ms > 0 ? std::max<int64_t>(0, steadyNowMs() - ptr_snap_ms) : 0);
                    if (ptr_draw.reduced_motion) {
                      if (live_age_ms <= 220) {
                        const float rr = 11.f;
                        cv.fillEllipse({tip_x - rr, tip_y - rr, rr * 2.f, rr * 2.f}, accent.withAlpha(0.24f));
                        cv.strokeRoundRect({tip_x - rr, tip_y - rr, rr * 2.f, rr * 2.f}, rr,
                                           accent.withAlpha(0.85f), 1.6f);
                        el::requestPaintFrame();
                      }
                    } else {
                      const float dur = static_cast<float>(std::max(450, ptr_draw.hold_ms + 360));
                      const float age = static_cast<float>(live_age_ms);
                      if (age < dur) {
                        const float t = std::clamp(age / dur, 0.f, 1.f);
                        const float ease = 1.f - (1.f - t) * (1.f - t);
                        const float r1 = 5.f + 16.f * ease;
                        const float a1 = (1.f - t) * 0.85f;
                        cv.strokeRoundRect({tip_x - r1, tip_y - r1, r1 * 2.f, r1 * 2.f}, r1,
                                           accent.withAlpha(a1), 1.8f);
                        constexpr float kSecondRingDelayMs = 180.f;
                        if (ptr_draw.click_count >= 2 && age > kSecondRingDelayMs) {
                          const float t2 = std::clamp(
                              (age - kSecondRingDelayMs) / std::max(1.f, dur - kSecondRingDelayMs), 0.f, 1.f);
                          const float r2 = 4.f + 19.f * (1.f - (1.f - t2) * (1.f - t2));
                          cv.strokeRoundRect({tip_x - r2, tip_y - r2, r2 * 2.f, r2 * 2.f}, r2,
                                             accent.withAlpha((1.f - t2) * 0.65f), 1.4f);
                        }
                        el::requestPaintFrame();
                      }
                    }
                  }

                  const float cs = std::cos(ptr_draw.angle_rad);
                  const float sn = std::sin(ptr_draw.angle_rad);
                  auto buildArrow = [&](float ox, float oy) {
                    auto xf = [&](float lx, float ly) -> el::Point {
                      return {tip_x + ox + lx * cs - ly * sn, tip_y + oy + lx * sn + ly * cs};
                    };
                    static constexpr float kPts[][2] = {
                        {0.f, 0.f}, {0.f, 15.f}, {3.8f, 11.4f}, {6.8f, 16.8f},
                        {9.0f, 15.6f}, {6.1f, 10.3f}, {11.2f, 10.3f},
                    };
                    el::Path p;
                    const el::Point p0 = xf(kPts[0][0], kPts[0][1]);
                    p.moveTo(p0.x, p0.y);
                    for (size_t i = 1; i < std::size(kPts); ++i) {
                      const el::Point pi = xf(kPts[i][0], kPts[i][1]);
                      p.lineTo(pi.x, pi.y);
                    }
                    p.close();
                    return p;
                  };
                  cv.fillPath(buildArrow(1.0f, 1.6f), el::Color(0x55000000u));
                  const el::Path arrow = buildArrow(0.f, 0.f);
                  cv.fillPath(arrow, el::Color(0xFF3B82F6u));
                  cv.strokePath(arrow, el::Color(0xFFF0F6FFu), 1.8f);
                  cv.popClip();
                };
                el::ui::PaintBox(pb, el::Mod().fillMaxSize());
              });
            }

            // 2) 四角 14×14px 透明等比缩放热区（NW / NE / SW / SE，位于标题栏之下以免遮挡关闭按钮）
            el::ui::Key(0x4348444Cu, [&]() {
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
            });

            // 3) 节点级零重组悬停淡入半透明浮层标题栏（含实时绿点、窗口标题与关闭按钮）
            el::ui::Key(0x43484452u, [&]() {
              el::EmitSpec hdr_col;
              hdr_col.kind = el::ComponentKind::Box;
              hdr_col.layout = el::LayoutKind::Column;
              hdr_col.hitTestable = false;
              hdr_col.inert = !hovered.get();
              hdr_col.transition.mask = el::kTransOpacity;
              hdr_col.transition.durationMs = 180;
              hdr_col.transition.curve = el::Easing::EaseOut;
              el::Emit(hdr_col, el::Mod().fillMaxSize().opacity(hovered.get() ? 1.f : 0.f), [&]() {
                el::EmitSpec hdr_row;
                hdr_row.kind = el::ComponentKind::Box;
                hdr_row.layout = el::LayoutKind::Row;
                hdr_row.hitTestable = false;
                el::Emit(
                    hdr_row,
                    el::Mod()
                        .fillMaxWidth()
                        .fixedHeight(30.f)
                        .background(el::Color(0xC80F172Au))
                        .padding(16.f, 0.f, 16.f, 0.f)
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
                          el::ui::makeActivatableHandler([weak_self, s]() {
                            if (auto self_inner = weak_self.lock()) {
                              std::weak_ptr<plugin::CuaAccessService> svc_weak;
                              {
                                std::scoped_lock fk(s->frame_mu);
                                svc_weak = s->bound_svc;
                              }
                              if (auto svc = svc_weak.lock()) {
                                svc->dismissLocalCastTarget(s->session_id, s->window_id, s->target_hwnd);
                              }
                              bool empty = false;
                              {
                                std::scoped_lock lk(self_inner->slots_mu);
                                std::erase_if(self_inner->slots, [&](const auto& x) { return x.get() == s.get(); });
                                empty = self_inner->slots.empty();
                              }
                              self_inner->closeSlot(s);
                              if (empty) self_inner->wakeWorker(false);
                            }
                          }),
                          [&]() { renderVecIcon(L"close", 9.f, el::Color(0xE8FFFFFFu)); },
                          el::Color(0x52FFFFFFu), true);
                    });
              });
            });
          });
    });

    slot->win = opened;
    if (opened) {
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
          s->post_token = {};
        }
        s->win = nullptr;
        s->img_handle = {};
        self->reportAvoidBounds();
        if (user_closed) {
          std::weak_ptr<plugin::CuaAccessService> svc_weak;
          {
            std::scoped_lock fk(s->frame_mu);
            svc_weak = s->bound_svc;
          }
          if (auto svc = svc_weak.lock()) {
            svc->releaseLocalCastStream(s->target_hwnd);
            svc->dismissLocalCastTarget(s->session_id, s->window_id, s->target_hwnd);
          }
          bool empty = false;
          {
            std::scoped_lock lk(self->slots_mu);
            std::erase_if(self->slots, [&](const auto& x) { return x.get() == s.get(); });
            empty = self->slots.empty();
          }
          if (empty) self->wakeWorker(false);
        }
      });
    }
    reportAvoidBounds();
  }
};

CuaLocalCastManager::CuaLocalCastManager(el::App* app) : impl_(std::make_shared<Impl>()) {
  impl_->app = app;
}

CuaLocalCastManager::~CuaLocalCastManager() {
  shutdown();
}

void CuaLocalCastManager::setApp(el::App* app) {
  impl_->app = app;
}

void CuaLocalCastManager::closeAll() {
  impl_->closeAllSlots();
}

void CuaLocalCastManager::shutdown() {
  // 先停止并等待采集线程退出，再关闭槽位并释放 WGC 硬件捕获流，最后解绑 el::App* 防止退出期悬空指针
  impl_->unbindAvoidService();
  impl_->shutdownWorker();
  impl_->closeAllSlots();
  impl_->app = nullptr;
}

bool CuaLocalCastManager::syncWithController(const std::shared_ptr<AppController>& ctrl,
                                             const std::shared_ptr<plugin::CuaAccessService>& svc,
                                             const plugin::CuaLiveSnapshot& snap) {
  if (!impl_->app || !ctrl || !svc) {
    impl_->unbindAvoidService();
    closeAll();
    return false;
  }
  // 每次同步确认当前服务实例；插件重载换实例时解绑旧回调并重报现有窗口矩形
  impl_->bindAvoidService(svc);

  if (snap.block_preview || !snap.show_pip_enabled) {
    closeAll();
    return false;
  }

  const int64_t now_ms = epochNowMs();
  const std::string active_sid = ctrl->activeSessionId();
  if (active_sid.empty()) {
    // 空白新会话页严禁展示其他历史会话的本地投屏窗（空串传入 listLocalCastTargets 会关闭会话过滤）
    closeAll();
    return false;
  }
  auto targets = svc->listLocalCastTargets(active_sid);
  std::vector<plugin::CuaCastTarget> live_targets;
  for (auto& t : targets) {
    if (t.hwnd_val == 0) continue;
    const int64_t exp_ms = (t.expires_at_ms > 0) ? t.expires_at_ms : (t.last_active_ms + kPreviewIdleTimeoutMs);
    if (exp_ms > 0 && now_ms > exp_ms) continue;
#ifdef _WIN32
    if (!IsWindow(reinterpret_cast<HWND>(t.hwnd_val))) continue;
#endif
    t.expires_at_ms = exp_ms;
    live_targets.push_back(std::move(t));
    if (live_targets.size() >= kMaxCastWindows) break;
  }

  // Retry 后由本槽独立延续空闲时限；服务端目标已滑出活跃列表时，仍在本地时限内保留错误恢复机会
  auto locallyRetained = [&](const std::shared_ptr<Impl::CastSlot>& s) {
    if (!s || s->session_id != active_sid) return false;
    bool retained = false;
    {
      std::scoped_lock fk(s->frame_mu);
      retained = !s->closed && s->retry_extended && s->expires_at_ms > now_ms;
    }
    if (!retained) return false;
#ifdef _WIN32
    return IsWindow(reinterpret_cast<HWND>(s->target_hwnd)) != 0;
#else
    return true;
#endif
  };
  if (live_targets.empty()) {
    bool has_local = false;
    {
      std::scoped_lock lk(impl_->slots_mu);
      for (const auto& s : impl_->slots) {
        if (locallyRetained(s)) {
          has_local = true;
          break;
        }
      }
    }
    if (!has_local) {
      closeAll();
      return false;
    }
  }

  std::vector<std::shared_ptr<Impl::CastSlot>> to_close;
  {
    std::scoped_lock lk(impl_->slots_mu);
    for (auto it = impl_->slots.begin(); it != impl_->slots.end();) {
      const uintptr_t hv = (*it)->target_hwnd;
      const std::string& sid = (*it)->session_id;
      const bool keep_live = std::any_of(live_targets.begin(), live_targets.end(),
                                         [&](const plugin::CuaCastTarget& t) {
                                           return t.hwnd_val == hv && t.session_id == sid;
                                         });
      const bool keep = keep_live || locallyRetained(*it);
      if (!keep) {
        to_close.push_back(*it);
        it = impl_->slots.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& s : to_close) impl_->closeSlot(s);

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
      {
        std::scoped_lock fk(existing->frame_mu);
        existing->bound_svc = svc;
        existing->last_active_ms = t.last_active_ms;
        // 服务端时限只在发生变化时覆盖本地倒计时；Retry 延长的计时不被普通同步回滚
        const bool deadline_changed = t.expires_at_ms != existing->service_expires_at_ms;
        existing->service_expires_at_ms = t.expires_at_ms;
        if (deadline_changed || !existing->retry_extended) {
          existing->expires_at_ms = t.expires_at_ms;
          existing->retry_extended = false;
          existing->retry_timer_pending = false;
        }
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
    slot->service_expires_at_ms = t.expires_at_ms;

    impl_->openSlotWindow(slot, ctrl);
    if (!slot->win) continue;
    {
      std::scoped_lock lk(impl_->slots_mu);
      impl_->slots.push_back(std::move(slot));
    }
    impl_->reportAvoidBounds();
  }

  impl_->reportAvoidBounds();
  bool has_slots = false;
  {
    std::scoped_lock lk(impl_->slots_mu);
    has_slots = !impl_->slots.empty();
  }
  impl_->wakeWorker(has_slots);
  return has_slots;
}

}  // namespace dsh::ui
