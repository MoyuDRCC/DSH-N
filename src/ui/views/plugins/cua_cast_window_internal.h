#pragma once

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

#include "ui/views/plugins/cua_cast_window_internal_inline.h"
};

}  // namespace dsh::ui
