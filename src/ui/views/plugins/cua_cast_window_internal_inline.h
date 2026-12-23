#pragma once

// 由 cua_cast_window_internal.h 在 CuaLocalCastManager::Impl 类体内包含的成员实现片段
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

