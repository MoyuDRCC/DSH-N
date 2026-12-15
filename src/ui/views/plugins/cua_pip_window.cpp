#include "ui/views/plugins/cua_pip_window.h"

#include "base/utf.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/cua_cast_window.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace dsh::ui {

namespace {

#ifdef _WIN32
void copyUtf8ToClipboard(std::string_view utf8) {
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

std::string readUtf8FromClipboard() {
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

void applyTopmostAndExcludeCapture(el::Window* win) {
  if (!win) return;
  auto* hwnd = static_cast<HWND>(win->nativeHandle());
  if (!hwnd) return;
  SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  // 排除自身被 WGC 截屏捕获，防止本机模式下悬浮窗遮挡目标窗口截图
  SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
}

void movePipToCorner(el::Window* win, bool left_corner) {
  if (!win) return;
  auto* hwnd = static_cast<HWND>(win->nativeHandle());
  if (!hwnd) return;
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  RECT wr{};
  GetWindowRect(hwnd, &wr);
  const int w = std::clamp(static_cast<int>(wr.right - wr.left), 240, 720);
  const int h = std::clamp(static_cast<int>(wr.bottom - wr.top), 160, 720);
  const int margin = 20;
  const int x = left_corner ? (work.left + margin) : std::max<int>(work.left, work.right - w - margin);
  const int y = std::max<int>(work.top, work.bottom - h - margin);
  SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
}

// 拖拽松手后柔性回弹至工作区安全边界，并将长边约束在 240–720px（对齐原版浮窗策略）
void reboundPipIntoWorkArea(el::Window* win) {
  if (!win) return;
  auto* hwnd = static_cast<HWND>(win->nativeHandle());
  if (!hwnd) return;
  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  RECT wr{};
  if (!GetWindowRect(hwnd, &wr)) return;
  const int cur_w = static_cast<int>(wr.right - wr.left);
  const int cur_h = static_cast<int>(wr.bottom - wr.top);
  const int w = std::clamp(cur_w, 240, 720);
  const int h = std::clamp(cur_h, 160, 720);
  constexpr int kPad = 12;
  const int min_x = work.left + kPad;
  const int max_x = std::max(min_x, static_cast<int>(work.right) - w - kPad);
  const int min_y = work.top + kPad;
  const int max_y = std::max(min_y, static_cast<int>(work.bottom) - h - kPad);
  const int tx = std::clamp(static_cast<int>(wr.left), min_x, max_x);
  const int ty = std::clamp(static_cast<int>(wr.top), min_y, max_y);
  if (tx != wr.left || ty != wr.top || w != cur_w || h != cur_h) {
    SetWindowPos(hwnd, HWND_TOPMOST, tx, ty, w, h, SWP_NOACTIVATE);
  }
}
#endif

void emitPipText(std::wstring_view text, float sz, int weight, el::TokenId col,
                 el::Modifier mod = {}, bool mono = false, bool single = true) {
  const el::TokenId ftok = mono ? el::Tk::kFontMono : el::Tk::kFontBase;
  el::FontSpec f = el::Tok::font(ftok);
  f.size = sz;
  f.weight = weight;
  f.lineHeight = 0.f;
  el::ui::TextProps tp{text, ftok, col};
  tp.fontSpec = &f;
  if (single) { tp.maxLines = 1; tp.ellipsis = true; }
  el::ui::Text(tp, std::move(mod));
}

void emitSmallBtn(std::wstring_view label, el::ui::ButtonType type, bool disabled, std::function<void()> on_click) {
  el::ui::ButtonProps bp;
  bp.label = label;
  bp.size = el::ControlSize::Sm;
  bp.type = type;
  bp.disabled = disabled;
  bp.onClick = std::move(on_click);
  el::ui::Button(bp);
}

}  // namespace

struct CuaPipController::Impl {
  el::App* app = nullptr;
  el::Window* win = nullptr;
  std::unique_ptr<CuaLocalCastManager> local_cast;
  bool user_pinned = false;
  bool on_left_corner = false;
  bool hwnd_configured = false;
  uint64_t uploaded_seq = 0;
  int frame_w = 0;
  int frame_h = 0;
  std::string selected_win_id;
  el::ImageHandle img_handle{};
  std::weak_ptr<plugin::CuaAccessService> bound_svc;
  std::shared_ptr<std::atomic<bool>> clip_sync_busy = std::make_shared<std::atomic<bool>>(false);
};

CuaPipController::CuaPipController(el::App* app) : impl_(std::make_unique<Impl>()) {
  impl_->app = app;
  impl_->local_cast = std::make_unique<CuaLocalCastManager>(app);
}

CuaPipController::~CuaPipController() {
  closeWindow();
}

void CuaPipController::setApp(el::App* app) {
  impl_->app = app;
  if (impl_->local_cast) impl_->local_cast->setApp(app);
}

void CuaPipController::closeWindow() {
  if (impl_->local_cast) impl_->local_cast->closeAll();
  if (auto svc = impl_->bound_svc.lock()) {
    svc->setPreviewStreamWanted(false);
    svc->setPipNudgeCallback(nullptr);
    svc->updatePipBounds(0, 0, 0, 0, false);
  }
  impl_->user_pinned = false;
  if (impl_->app && impl_->win) {
    el::Window* w = impl_->win;
    impl_->win = nullptr;
    impl_->hwnd_configured = false;
    impl_->uploaded_seq = 0;
    if (impl_->img_handle.valid()) {
      if (auto* store = el::imagesOrNull()) store->release(impl_->img_handle);
      impl_->img_handle = {};
    }
    impl_->app->closeWindowDeferred(w);
  }
}

void CuaPipController::openPinned(const std::shared_ptr<AppController>& ctrl) {
  impl_->user_pinned = true;
  syncWithController(ctrl);
}

void CuaPipController::syncWithController(const std::shared_ptr<AppController>& ctrl) {
  if (!impl_->app || !ctrl) return;
  auto svc = ctrl->pluginManager().services().get<plugin::CuaAccessService>();
  if (!svc) {
    if (impl_->win || impl_->local_cast) closeWindow();
    return;
  }

  const auto snap = svc->queryLiveSnapshot();
  // 本机模式下优先同步多窗口 15fps 实时悬浮投屏（最多 3 路）；沙盒模式或手动钉选时使用主控制画中画窗
  const bool local_cast_active =
      impl_->local_cast && impl_->local_cast->syncWithController(ctrl, svc, snap);

  const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
  // 空闲 60s 或轮次结束 10s 后自动收起悬浮预览窗；开启 block_preview 时强制静默
  const bool recent_idle =
      snap.last_action_at_ms > 0 &&
      (now_ms - snap.last_action_at_ms) < (ctrl->isAgentRunning() ? 60'000 : 10'000);
  const bool should_show_pip =
      !snap.block_preview &&
      (impl_->user_pinned ||
       (snap.show_pip_enabled && !local_cast_active &&
        (snap.sandbox_state == plugin::CuaSandboxState::Connected ||
         (snap.sandbox_enabled && (snap.run_state != plugin::CuaRunState::Idle || recent_idle)))));

  if (!should_show_pip) {
    if (impl_->win) {
      el::Window* w = impl_->win;
      impl_->win = nullptr;
      impl_->hwnd_configured = false;
      impl_->uploaded_seq = 0;
      if (impl_->img_handle.valid()) {
        if (auto* store = el::imagesOrNull()) store->release(impl_->img_handle);
        impl_->img_handle = {};
      }
      if (auto s = impl_->bound_svc.lock()) {
        s->setPreviewStreamWanted(false);
        s->updatePipBounds(0, 0, 0, 0, false);
      }
      impl_->app->closeWindowDeferred(w);
    }
    return;
  }

  if (impl_->win) {
    impl_->app->post(impl_->win, []() {});
    return;
  }

  impl_->bound_svc = svc;
  svc->setPreviewStreamWanted(true);
  svc->setPipNudgeCallback([this]() {
    if (!impl_->app || !impl_->win) return;
    impl_->app->post(impl_->win, [this]() {
#ifdef _WIN32
      impl_->on_left_corner = !impl_->on_left_corner;
      movePipToCorner(impl_->win, impl_->on_left_corner);
#endif
    });
  });

  const bool is_sandbox = snap.sandbox_enabled;
  el::WindowConfig wcfg;
  wcfg.title = std::wstring(ctrl->tr(L"自动电脑操作", L"Computer use"));
  // 对齐原版 360px 初始长边（沙盒接管模式 480x340）
  wcfg.size = is_sandbox ? el::Size{480.f, 340.f} : el::Size{360.f, 232.f};
  wcfg.resizable = true;
  wcfg.customChrome = true;
  wcfg.skipTaskbar = true;
  wcfg.activateOnShow = false;
  wcfg.placement = el::WindowPlacement::System;

  std::weak_ptr<AppController> weak_ctrl = ctrl;
  impl_->hwnd_configured = false;
  impl_->uploaded_seq = 0;
  impl_->img_handle = {};

  impl_->win = impl_->app->openWindow(wcfg, [this, weak_ctrl]() {
    auto c = weak_ctrl.lock();
    if (!c) return;
    auto s = c->pluginManager().services().get<plugin::CuaAccessService>();
    if (!s) return;

    if (auto* cw = el::currentWindow()) {
      if (!impl_->hwnd_configured) {
        impl_->hwnd_configured = true;
#ifdef _WIN32
        applyTopmostAndExcludeCapture(cw);
        movePipToCorner(cw, impl_->on_left_corner);
#endif
      }
#ifdef _WIN32
      if (auto* hwnd = static_cast<HWND>(cw->nativeHandle())) {
        RECT r{};
        if (GetWindowRect(hwnd, &r)) {
          s->updatePipBounds(r.left, r.top, r.right, r.bottom, true);
        }
      }
#endif
    }

    // 仅在 UI 线程上传最新预览帧到 elcpp 内存位图（支持最多 3 个活跃窗口切换，零磁盘 I/O）
    const auto active_wins = s->listActivePreviewWindows();
    const plugin::CuaPreviewFrame* chosen_frame = nullptr;
    if (!active_wins.empty()) {
      for (const auto& wf : active_wins) {
        if (!impl_->selected_win_id.empty() && wf.window_id == impl_->selected_win_id) {
          chosen_frame = &wf;
          break;
        }
      }
      if (!chosen_frame) {
        chosen_frame = &active_wins.front();
        impl_->selected_win_id = chosen_frame->window_id;
      }
      if (chosen_frame->seq != impl_->uploaded_seq && !chosen_frame->jpeg_bytes.empty()) {
        if (auto* store = el::imagesOrNull()) {
          if (impl_->img_handle.valid()) store->release(impl_->img_handle);
          impl_->img_handle = store->create(chosen_frame->jpeg_bytes.data(), chosen_frame->jpeg_bytes.size());
          impl_->uploaded_seq = chosen_frame->seq;
          impl_->frame_w = chosen_frame->width;
          impl_->frame_h = chosen_frame->height;
        }
      }
    } else if (auto frame = s->latestPreviewFrame(impl_->uploaded_seq)) {
      if (auto* store = el::imagesOrNull(); store && !frame->jpeg_bytes.empty()) {
        if (impl_->img_handle.valid()) store->release(impl_->img_handle);
        impl_->img_handle = store->create(frame->jpeg_bytes.data(), frame->jpeg_bytes.size());
        impl_->uploaded_seq = frame->seq;
        impl_->frame_w = frame->width;
        impl_->frame_h = frame->height;
      }
    }

    const auto st = s->queryLiveSnapshot();
    const auto pal = dshPalette(c->isDarkTheme());
    const bool paused = (st.run_state == plugin::CuaRunState::PausedByUser);
    const bool takeover = (st.run_state == plugin::CuaRunState::ManualTakeover);
    const bool running = (st.run_state == plugin::CuaRunState::Running);

    el::ui::Column(
        el::Mod().fillMaxSize().background(pal.bg_surface).border(pal.border_card, 1.f).radius(10.f).padding(10.f, 8.f).gapSize(8.f),
        [&]() {
          // 顶部拖拽标题与实时状态条
          el::ui::Row(
              el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f),
              [&](el::Event& ev) {
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  if (auto* cw = el::currentWindow()) {
                    cw->beginWindowDrag();
                    return true;
                  }
                }
                if (ev.type == el::EventType::PointerUp) {
#ifdef _WIN32
                  reboundPipIntoWorkArea(el::currentWindow());
#endif
                }
                return false;
              },
              [&]() {
                const el::Color dot_col = paused ? pal.warning : (takeover ? pal.accent : (running ? pal.success : pal.text_tertiary));
                el::ui::Box(el::Mod().fixedWidth(8.f).fixedHeight(8.f).radius(4.f).background(dot_col), []() {});
                const std::wstring mode_lbl =
                    (st.mode == plugin::CuaExecutionMode::Local)
                        ? std::wstring(c->tr(L"本机监控", L"Local CUA"))
                        : (st.mode == plugin::CuaExecutionMode::WindowsSandbox
                               ? std::wstring(c->tr(L"Windows 沙盒", L"Win Sandbox"))
                               : std::wstring(c->tr(L"远程桌面", L"Remote CUA")));
                emitPipText(mode_lbl, 12.5f, 600, el::Tk::kColorTextPrimary);

                const std::wstring state_lbl =
                    paused ? std::wstring(c->tr(L"已礼让暂停", L"Paused"))
                           : (takeover ? std::wstring(c->tr(L"人工接管中", L"Takeover"))
                                       : (running ? utf::utf8ToWide(st.active_action.empty() ? "运行中" : st.active_action)
                                                  : std::wstring(c->tr(L"待机", L"Idle"))));
                renderPluginStatusTag(state_lbl,
                                      paused ? PluginTagTone::Danger
                                             : (takeover ? PluginTagTone::Info
                                                         : (running ? PluginTagTone::Success : PluginTagTone::Neutral)),
                                      pal);

                el::ui::Box(el::Mod().growWeight(1.f), []() {});

                emitSmallBtn(c->tr(L"关闭", L"Close"), el::ui::ButtonType::Default, false, [this]() { closeWindow(); });
              });

          // 多窗口实时画面切换条（同时追踪最多 3 个被操控窗口）
          if (active_wins.size() > 1) {
            el::ui::Row(el::Mod().fillMaxWidth().gapSize(4.f).alignItems(el::Align::Center), [&]() {
              for (const auto& wf : active_wins) {
                const bool sel = (wf.window_id == impl_->selected_win_id);
                const std::wstring lbl = utf::utf8ToWide(
                    !wf.app_name.empty() ? wf.app_name : (wf.target_title.empty() ? wf.window_id : wf.target_title));
                renderHoverSurface(
                    el::LayoutKind::Row,
                    el::Mod().fixedHeight(22.f).padding(7.f, 0.f).alignItems(el::Align::Center)
                        .cursorShape(el::CursorShape::Hand),
                    sel ? pal.bg_active : pal.bg_subtle, pal.bg_hover, 6.f,
                    sel ? pal.accent.withAlpha(0.45f) : pal.border_hairline, 0.5f,
                    el::ui::makeClickHandler([this, wid = wf.window_id]() {
                      impl_->selected_win_id = wid;
                      impl_->uploaded_seq = 0;
                      el::requestCompose();
                    }),
                    [&]() {
                      emitPipText(lbl, 11.f, sel ? 600 : 400,
                                  sel ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary);
                    });
              }
            });
          }

          // 实时目标摘要行
          const std::wstring target_info =
              !st.active_app_name.empty()
                  ? (std::wstring(c->tr(L"目标：", L"Target: ")) + utf::utf8ToWide(st.active_app_name))
                  : (!st.sandbox_status_msg.empty()
                         ? utf::utf8ToWide(st.sandbox_status_msg)
                         : std::wstring(c->tr(L"双击 Esc 或点击急停可随时中断自动化", L"Double-Esc or Stop halts automation")));
          emitPipText(target_info, 11.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth());

          // 实时画面预览 / 沙盒人工接管交互画布（按 ImageFit::Contain 精确反算归一化坐标并叠加落点可视化反馈）
          const int fw = impl_->frame_w;
          const int fh = impl_->frame_h;
          auto containRect = [fw, fh](float bw, float bh) -> el::Rect {
            if (fw <= 0 || fh <= 0 || bw <= 1.f || bh <= 1.f) return {0.f, 0.f, bw, bh};
            const float sc = std::min(bw / static_cast<float>(fw), bh / static_cast<float>(fh));
            const float dw = static_cast<float>(fw) * sc;
            const float dh = static_cast<float>(fh) * sc;
            return {(bw - dw) * 0.5f, (bh - dh) * 0.5f, dw, dh};
          };
          el::ui::Box(
              el::Mod()
                  .fillMaxWidth()
                  .growWeight(1.f)
                  .background(pal.bg_subtle)
                  .border(takeover ? pal.accent : pal.border_hairline, takeover ? 1.5f : 1.f)
                  .radius(8.f)
                  .alignItems(el::Align::Center)
                  .justifyContent(el::Justify::Center)
                  .cursorShape(takeover ? el::CursorShape::Hand : el::CursorShape::Arrow),
              [s, takeover, is_sbx = st.sandbox_enabled, containRect](el::Event& ev) -> bool {
                if (!is_sbx || !takeover) return false;
                if (ev.bounds.w <= 1.f || ev.bounds.h <= 1.f) return false;
                const el::Rect ir = containRect(ev.bounds.w, ev.bounds.h);
                plugin::CuaTakeoverEvent tev;
                tev.norm_x = std::clamp(static_cast<double>((ev.pos.x - ir.x) / std::max(1.f, ir.w)), 0.0, 1.0);
                tev.norm_y = std::clamp(static_cast<double>((ev.pos.y - ir.y) / std::max(1.f, ir.h)), 0.0, 1.0);
                tev.button = ev.button;
                tev.shift = ev.shift;
                tev.ctrl = ev.ctrl;
                tev.alt = ev.alt;
                if (ev.type == el::EventType::PointerDown) tev.kind = "down";
                else if (ev.type == el::EventType::PointerUp) tev.kind = "up";
                else if (ev.type == el::EventType::PointerMove) tev.kind = "move";
                else if (ev.type == el::EventType::Wheel) {
                  tev.kind = "wheel";
                  tev.wheel_delta = static_cast<int>(std::lround(ev.wheel * 120.f));
                } else if (ev.type == el::EventType::KeyDown) {
                  tev.kind = "key_down";
                  tev.vk = static_cast<uint32_t>(ev.vk);
                } else if (ev.type == el::EventType::KeyUp) {
                  tev.kind = "key_up";
                  tev.vk = static_cast<uint32_t>(ev.vk);
                } else if (ev.type == el::EventType::Char && ev.ch != 0) {
                  tev.kind = "char";
                  tev.ch = static_cast<uint32_t>(ev.ch);
                } else {
                  return false;
                }
                s->sendTakeoverEvent(tev);
                ev.stop();
                return true;
              },
              [&]() {
                if (impl_->img_handle.valid()) {
                  const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count();
                  const int64_t age_ms = (st.last_marker_ms > 0) ? (now_ms - st.last_marker_ms) : 99999;
                  const bool show_marker = (st.last_marker_nx >= 0.0 && st.last_marker_ny >= 0.0 && age_ms >= 0 && age_ms < 1800);
                  el::ui::Stack(el::Mod().fillMaxSize(), [&]() {
                    el::ui::ImageProps ip;
                    ip.handle = impl_->img_handle;
                    ip.fit = el::ui::ImageFit::Contain;
                    el::ui::Image(ip, el::Mod().fillMaxSize().radius(7.f));
                    if (show_marker) {
                      // 1.8s 淡出期内按帧请求重绘，超时后自动停止（空闲 0% CPU）
                      el::requestCompose();
                      const float alpha = std::clamp(1.f - static_cast<float>(age_ms) / 1800.f, 0.15f, 1.f);
                      const float nx = static_cast<float>(st.last_marker_nx);
                      const float ny = static_cast<float>(st.last_marker_ny);
                      const el::Color halo = pal.accent.withAlpha(0.28f * alpha);
                      const el::Color core = pal.accent.withAlpha(0.92f * alpha);
                      el::ui::PaintBoxProps mp;
                      mp.paint = [containRect, nx, ny, halo, core](el::Canvas& cv, const el::Rect& r) {
                        const el::Rect ir = containRect(r.w, r.h);
                        const float cx = r.x + ir.x + nx * ir.w;
                        const float cy = r.y + ir.y + ny * ir.h;
                        cv.fillRoundRect({cx - 12.f, cy - 12.f, 24.f, 24.f}, 12.f, halo);
                        cv.fillRoundRect({cx - 4.5f, cy - 4.5f, 9.f, 9.f}, 4.5f, core);
                      };
                      el::ui::PaintBox(mp, el::Mod().fillMaxSize());
                    }
                  });
                } else {
                  emitPipText(
                      st.sandbox_enabled
                          ? c->tr(L"等待沙盒桌面画面流...", L"Waiting for sandbox preview stream...")
                          : c->tr(L"将在下次截屏时显示实时预览", L"Preview updates on next screenshot"),
                      12.f, 400, el::Tk::kColorTextSecondary);
                }
              });

          // 底部控制按钮条（暂停/继续、接管/交回、沙盒剪贴板同步、原版沙盒窗、急停）
          el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(6.f), [&]() {
            if (paused) {
              emitSmallBtn(c->tr(L"继续执行", L"Resume"), el::ui::ButtonType::Primary, false, [s]() { s->requestResume(); });
            } else {
              emitSmallBtn(c->tr(L"暂停", L"Pause"), el::ui::ButtonType::Default, false, [s]() { s->requestPause(); });
            }
            if (st.sandbox_enabled && st.sandbox_state == plugin::CuaSandboxState::Connected) {
              emitSmallBtn(
                  takeover ? c->tr(L"交回 Agent", L"Hand back") : c->tr(L"手动接管", L"Takeover"),
                  takeover ? el::ui::ButtonType::Primary : el::ui::ButtonType::Default,
                  false,
                  [s, takeover]() { s->setManualTakeover(!takeover); });
              emitSmallBtn(c->tr(L"推剪贴板", L"Push Clip"), el::ui::ButtonType::Default, false,
                           [weak_ctrl, weak_s = std::weak_ptr<plugin::CuaAccessService>(s), busy = impl_->clip_sync_busy,
                            ok_msg = std::wstring(c->tr(L"已同步宿主机剪贴板到沙盒", L"Pushed host clipboard to sandbox")),
                            empty_msg = std::wstring(c->tr(L"宿主机剪贴板为空或非文本", L"Host clipboard has no text")),
                            fail_msg = std::wstring(c->tr(L"同步剪贴板失败", L"Failed to push clipboard"))]() {
#ifdef _WIN32
                             std::string text = readUtf8FromClipboard();
                             if (text.empty()) {
                               if (auto c2 = weak_ctrl.lock()) c2->showBanner(empty_msg);
                               return;
                             }
                             if (busy->exchange(true, std::memory_order_acq_rel)) return;
                             std::thread([weak_ctrl, weak_s, busy, text = std::move(text), ok_msg, fail_msg]() {
                               struct ResetBusy { std::shared_ptr<std::atomic<bool>> b; ~ResetBusy() { b->store(false, std::memory_order_release); } } rb{busy};
                               std::wstring banner = fail_msg;
                               if (auto s2 = weak_s.lock()) {
                                 std::string err;
                                 if (s2->pushHostClipboardToSandbox(text, &err)) banner = ok_msg;
                                 else if (!err.empty()) banner = utf::utf8ToWide(err);
                               }
                               if (auto c2 = weak_ctrl.lock()) {
                                 static_cast<IUiHostBridge*>(c2.get())->postUi([weak_ctrl, banner = std::move(banner)]() {
                                   if (auto c3 = weak_ctrl.lock()) c3->showBanner(banner);
                                 });
                               }
                             }).detach();
#endif
                           });
              emitSmallBtn(c->tr(L"拉剪贴板", L"Pull Clip"), el::ui::ButtonType::Default, false,
                           [weak_ctrl, weak_s = std::weak_ptr<plugin::CuaAccessService>(s), busy = impl_->clip_sync_busy,
                            ok_msg = std::wstring(c->tr(L"已拉取沙盒剪贴板到宿主机", L"Pulled sandbox clipboard to host")),
                            fail_msg = std::wstring(c->tr(L"拉取剪贴板失败", L"Failed to pull clipboard"))]() {
#ifdef _WIN32
                             if (busy->exchange(true, std::memory_order_acq_rel)) return;
                             std::thread([weak_ctrl, weak_s, busy, ok_msg, fail_msg]() {
                               struct ResetBusy { std::shared_ptr<std::atomic<bool>> b; ~ResetBusy() { b->store(false, std::memory_order_release); } } rb{busy};
                               std::wstring banner = fail_msg;
                               if (auto s2 = weak_s.lock()) {
                                 std::string text, err;
                                 if (s2->pullSandboxClipboardToHost(text, &err)) {
                                   copyUtf8ToClipboard(text);
                                   banner = ok_msg;
                                 } else if (!err.empty()) {
                                   banner = utf::utf8ToWide(err);
                                 }
                               }
                               if (auto c2 = weak_ctrl.lock()) {
                                 static_cast<IUiHostBridge*>(c2.get())->postUi([weak_ctrl, banner = std::move(banner)]() {
                                   if (auto c3 = weak_ctrl.lock()) c3->showBanner(banner);
                                 });
                               }
                             }).detach();
#endif
                           });
              if (st.mode == plugin::CuaExecutionMode::WindowsSandbox) {
                emitSmallBtn(c->tr(L"原版窗", L"Native Win"), el::ui::ButtonType::Default, false,
                             [s]() { s->showNativeSandboxWindow(); });
              }
            }
            el::ui::Box(el::Mod().growWeight(1.f), []() {});
            emitSmallBtn(c->tr(L"急停", L"Stop"), el::ui::ButtonType::Danger, false, [s, c]() {
              s->requestEmergencyStop();
              c->stopActiveTurn();
            });
          });
        });
  });

  if (impl_->win) {
    impl_->win->setClosedHandler(impl_.get(), [](void* u) {
      auto* im = static_cast<Impl*>(u);
      if (auto s = im->bound_svc.lock()) {
        s->setPreviewStreamWanted(false);
        s->updatePipBounds(0, 0, 0, 0, false);
      }
      im->win = nullptr;
      im->user_pinned = false;
      im->hwnd_configured = false;
      im->uploaded_seq = 0;
      im->img_handle = {};
    });
  }
}

void renderCuaGuidanceAndPreferencesSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const plugin::CuaEnvStatus& env,
    const CuaPreferencesViewState& prefs,
    bool cua_active) {
  auto renderEnvNotice = [&](bool is_danger, std::wstring_view title, std::wstring_view body) {
    const el::Color bg = is_danger ? pal.danger.withAlpha(0.08f) : pal.warning.withAlpha(0.10f);
    const el::Color icon_col = is_danger ? pal.danger : pal.warning;
    el::ui::Row(
        el::Mod().fillMaxWidth().background(bg).radius(10.f).padding(14.f, 12.f).gapSize(8.f).alignItems(el::Align::Start),
        [&]() {
          el::ui::Box(el::Mod().padding(0.f, 2.f, 0.f, 0.f), [&]() {
            renderDshIcon(DshIcon::InfoCircle, 14.f, icon_col);
          });
          el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
            emitPipText(title, 13.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false, false);
            emitPipText(body, 13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
          });
        });
  };

  // 对齐原版 PermissionPanel.tsx WindowsGuidance：桌面异常提示 + 功能说明 + 风险强调 + 桌面/权限提示 + PTC 推荐
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(12.f), [&]() {
    if (!env.desktop_interactive) {
      renderEnvNotice(
          true,
          ctrl->tr(L"桌面已锁定", L"Desktop is locked"),
          ctrl->tr(L"请解锁桌面，以便智能体查看并操作应用。",
                   L"Unlock the desktop so the agent can view and operate apps."));
    } else if (cua_active && !env.wgc_available) {
      renderEnvNotice(
          false,
          ctrl->tr(L"窗口截图不可用", L"Window screenshots unavailable"),
          ctrl->tr(L"当前环境不支持窗口截图。请检查或更新系统版本与显卡驱动后重试。DeepSeek Harness 仍可通过辅助功能操作应用，但识别与操作能力会受限。",
                   L"Window capture is unavailable in this environment. Check or update your OS version and graphics driver, then try again. DeepSeek Harness can still operate apps through accessibility, with reduced capability."));
    }
    el::ui::Row(
        el::Mod().fillMaxWidth().wrapItems(true).alignItems(el::Align::Center).gapSize(ctrl->isEnglish() ? 4.f : 0.f),
        [&]() {
          emitPipText(ctrl->tr(L"自动化操作你选定的应用程序，且大多数情况下无需将应用切到前台。",
                               L"Automate actions in apps you choose, often in the background without bringing them to the foreground."),
                      13.f, 400, el::Tk::kColorTextSecondary, el::Mod(), false, false);
          emitPipText(ctrl->tr(L"请确保目标应用允许自动化操作，并注意操作风险。",
                               L"Make sure the app allows automation, and use caution."),
                      13.f, 500, el::Tk::kColorTextPrimary, el::Mod(), false, false);
        });
    emitPipText(ctrl->tr(L"使用时请保持桌面处于解锁状态。部分操作需要将目标应用切到前台。",
                         L"Keep the desktop unlocked while in use. Some actions require bringing the target app to the front."),
                13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
    if (!env.process_elevated) {
      emitPipText(ctrl->tr(L"当前以普通用户权限运行，以管理员等更高权限运行的应用可能无法操作。",
                           L"Currently running with standard user privileges. Apps running with higher privileges (such as administrator) may not be controllable."),
                  13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
    }
    emitPipText(ctrl->tr(L"建议配合 PTC 模式使用，让智能体在同一段代码中完成应用操作并调用其他工具。可在“设置 → Agent 预设”中将其设为默认。",
                         L"We recommend using PTC mode so the agent can operate apps and call other tools in the same program. You can set it as the default in Settings → Agent presets."),
                13.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
  });

  // 对齐原版 PreferencesSection：独立「偏好设置」卡片，3 个正向开关垂直居中、满宽分割线、即改即存
  el::ui::Column(el::Mod().fillMaxWidth().gapSize(10.f), [&]() {
    emitPipText(ctrl->tr(L"偏好设置", L"Preferences"), 14.f, 500, el::Tk::kColorTextPrimary);
    el::ui::Column(
        el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 0.5f).radius(12.f).gapSize(0.f),
        [&]() {
          auto renderPrefToggle = [&](const char* block_key, std::wstring_view title, std::wstring_view desc, bool checked) {
            el::ui::Row(
                el::Mod().fillMaxWidth().minSize(0.f, 72.f).padding(16.f, 14.f).gapSize(12.f).alignItems(el::Align::Center),
                [&]() {
                  el::ui::Column(el::Mod().growWeight(1.f).gapSize(4.f), [&]() {
                    emitPipText(title, 13.f, 500, el::Tk::kColorTextPrimary, el::Mod().fillMaxWidth(), false, false);
                    emitPipText(desc, 12.5f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
                  });
                  el::ui::SwitchProps sw;
                  sw.checked = checked;
                  sw.onChange = [ctrl, key = std::string(block_key)](bool positive_val) {
                    nlohmann::json patch = nlohmann::json::object();
                    patch[key] = !positive_val;
                    ctrl->savePluginConfig("computer-use", std::move(patch));
                  };
                  el::ui::Switch(sw);
                });
          };
          renderPrefToggle(
              "block_preview",
              ctrl->tr(L"显示实时预览", L"Show live previews"),
              ctrl->tr(L"智能体自动化操作应用时，在 DeepSeek Harness 中显示窗口实时预览。",
                       L"Show live previews of automated app windows inside DeepSeek Harness."),
              !prefs.block_preview);
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline), []() {});
          renderPrefToggle(
              "block_animations",
              ctrl->tr(L"显示操作动画", L"Show operation animations"),
              ctrl->tr(L"为虚拟指针显示动画效果。这会给指针操作增加一定延迟并占用额外性能开销，关闭可获得更快的执行速度。",
                       L"Animate the virtual cursor during actions. Adds a brief delay to pointer actions and uses extra resources; turn off for better performance."),
              !prefs.block_animations);
          el::ui::Box(el::Mod().fillMaxWidth().fixedHeight(0.5f).background(pal.border_hairline), []() {});
          renderPrefToggle(
              "block_system_input",
              ctrl->tr(L"允许请求使用系统鼠标和键盘", L"Allow requests to use the system mouse and keyboard"),
              ctrl->tr(L"允许智能体在会话中申请接管你的鼠标和键盘。每次会话仍需你手动确认后才会生效。",
                       L"Let the agent request control of your mouse and keyboard during a session. Your manual approval is still required once per session."),
              !prefs.block_system_input);
        });
  });
}

void renderCuaModeAndSandboxSection(
    const std::shared_ptr<AppController>& ctrl,
    const DshPalette& pal,
    const std::shared_ptr<plugin::CuaAccessService>& cua_svc,
    const CuaModeDraftState& snap,
    std::function<void(std::string_view key, bool val)> on_toggle,
    std::function<void(std::string_view key, std::string val)> on_select) {
  auto renderToggleRow = [&](std::string_view key, std::wstring_view title, std::wstring_view desc, bool checked) {
    el::ui::Column(el::Mod().fillMaxWidth().gapSize(4.f), [&]() {
      el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(12.f), [&]() {
        emitPipText(title, 13.f, 500, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f), false, false);
        el::ui::SwitchProps sw;
        sw.checked = checked;
        sw.onChange = [on_toggle, k = std::string(key)](bool v) { if (on_toggle) on_toggle(k, v); };
        el::ui::Switch(sw);
      });
      emitPipText(desc, 12.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
    });
  };

  // A 方案本机防抢占选项（默认启用）
  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(12.f, 10.f).gapSize(10.f),
      [&]() {
        el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
          emitPipText(ctrl->tr(L"本机防抢占与悬浮监控（默认模式）", L"Local anti-contention & PiP monitor (default)"),
                      12.5f, 600, el::Tk::kColorTextPrimary, el::Mod().growWeight(1.f));
          if (cua_svc) {
            emitSmallBtn(ctrl->tr(L"打开悬浮小窗", L"Open PiP"), el::ui::ButtonType::Default, false,
                         [ctrl]() { ctrl->openCuaPipWindow(); });
          }
        });
        renderToggleRow("yield_on_user_input",
                        ctrl->tr(L"物理键鼠自动礼让暂停", L"Auto-yield on physical mouse/keyboard"),
                        ctrl->tr(L"执行键鼠操控时监测真实物理输入，检测到你动鼠标或按键立即暂停并交还控制权（双击 Esc 急停）。",
                                 L"Pause automation immediately if physical mouse movement or keypress is detected (double-Esc to stop)."),
                        snap.yield_on_user_input);
        renderToggleRow("preserve_clipboard",
                        ctrl->tr(L"粘贴后自动无损恢复剪贴板", L"Restore clipboard after paste"),
                        ctrl->tr(L"执行 paste 前自动快照原剪贴板文本并在粘贴落定后还原。",
                                 L"Snapshot host clipboard text before paste and restore after target consumes it."),
                        snap.preserve_clipboard);
        renderToggleRow("show_floating_pip",
                        ctrl->tr(L"运行时自动显示置顶悬浮小窗", L"Show floating PiP monitor when running"),
                        ctrl->tr(L"弹出不抢焦点且对截屏隐身的置顶监控窗，随时暂停、接管或急停。",
                                 L"Show capture-excluded always-on-top PiP window for pause, takeover, and stop."),
                        snap.show_floating_pip);
      });

  // 隔离沙盒桌面配置区（默认关闭，需手动开启）
  el::ui::Column(
      el::Mod().fillMaxWidth().background(pal.bg_subtle).border(pal.border_hairline, 1.f).radius(10.f).padding(12.f, 10.f).gapSize(10.f),
      [&]() {
        renderToggleRow("sandbox_enabled",
                        ctrl->tr(L"启用隔离沙盒桌面（手动开启，100% 不抢占宿主机）", L"Enable isolated sandbox desktop (opt-in, zero host contention)"),
                        ctrl->tr(L"默认关闭（走本机模式）；开启后操控在隔离 Windows 桌面中执行并实时投射到悬浮画中画小窗，点击小窗可人工接管。",
                                 L"Off by default (local mode). When enabled, executes inside an isolated Windows desktop streamed to the PiP window."),
                        snap.sandbox_enabled);

        if (snap.sandbox_enabled) {
          static const std::vector<el::ui::SelectOption> kBackendsZh = {
              {L"Windows Sandbox（免镜像秒开 · 零端口防防火墙）", L"windows_sandbox"},
              {L"Hyper-V VM / 远程 Windows 代理（持久化保存）", L"remote_agent"},
          };
          static const std::vector<el::ui::SelectOption> kBackendsEn = {
              {L"Windows Sandbox (fast disposable, zero-port IPC)", L"windows_sandbox"},
              {L"Hyper-V VM / Remote Windows Agent (persistent)", L"remote_agent"},
          };
          el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
            emitPipText(ctrl->tr(L"隔离桌面后端", L"Isolated backend"), 12.5f, 500, el::Tk::kColorTextPrimary);
            el::ui::SelectProps sp;
            sp.options = ctrl->isEnglish() ? &kBackendsEn : &kBackendsZh;
            sp.value = utf::utf8ToWide(snap.sandbox_backend);
            sp.onChange = [on_select](std::wstring v) { if (on_select) on_select("sandbox_backend", utf::wideToUtf8(v)); };
            el::ui::Select(sp, el::Mod().fillMaxWidth());
          });

          const auto live = cua_svc ? cua_svc->queryLiveSnapshot() : plugin::CuaLiveSnapshot{};

          if (snap.sandbox_backend == "windows_sandbox") {
            el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
              emitPipText(L"Windows Sandbox", 12.f, 500, el::Tk::kColorTextSecondary);
              renderPluginStatusTag(
                  live.sandbox_available ? ctrl->tr(L"系统已就绪", L"Installed") : ctrl->tr(L"尚未启用", L"Not Enabled"),
                  live.sandbox_available ? PluginTagTone::Success : PluginTagTone::Danger, pal);
              if (!live.sandbox_available) {
                emitSmallBtn(ctrl->tr(L"复制启用命令", L"Copy Enable Cmd"), el::ui::ButtonType::Default, false, [ctrl]() {
#ifdef _WIN32
                  copyUtf8ToClipboard("Enable-WindowsOptionalFeature -Online -FeatureName Containers-DisposableClientVM -All");
#endif
                  ctrl->showBanner(std::wstring(ctrl->tr(L"已复制管理员启用命令，请在管理员 PowerShell 运行并重启",
                                                         L"Copied admin command; run in elevated PowerShell and reboot")));
                });
              }
            });

            static const std::vector<el::ui::SelectOption> kMountsZh = {
                {L"只读映射当前工作区（推荐，安全隔离）", L"readonly"},
                {L"可读写映射当前工作区", L"readwrite"},
                {L"不映射工作区目录", L"none"},
            };
            static const std::vector<el::ui::SelectOption> kMountsEn = {
                {L"Read-only workspace mount (recommended)", L"readonly"},
                {L"Read-write workspace mount", L"readwrite"},
                {L"Do not mount workspace", L"none"},
            };
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
              emitPipText(ctrl->tr(L"工作区目录映射权限", L"Workspace mount permission"), 12.5f, 500, el::Tk::kColorTextPrimary);
              el::ui::SelectProps mp;
              mp.options = ctrl->isEnglish() ? &kMountsEn : &kMountsZh;
              mp.value = utf::utf8ToWide(snap.sandbox_workspace_mount);
              mp.onChange = [on_select](std::wstring v) {
                if (on_select) on_select("sandbox_workspace_mount", utf::wideToUtf8(v));
              };
              el::ui::Select(mp, el::Mod().fillMaxWidth());
            });
          } else if (cua_svc) {
            // 3B 远程/VM 配对命令栏
            el::ui::Column(el::Mod().fillMaxWidth().gapSize(5.f), [&]() {
              emitPipText(ctrl->tr(L"在目标 Hyper-V VM 或远程 Windows 上运行以下配对命令：",
                                   L"Run this pairing command inside your Hyper-V VM or remote Windows:"),
                          12.f, 400, el::Tk::kColorTextSecondary, el::Mod().fillMaxWidth(), false, false);
              emitPipText(utf::utf8ToWide(live.remote_pair_command), 11.5f, 400, el::Tk::kColorTextPrimary,
                          el::Mod().fillMaxWidth().background(pal.bg_surface).border(pal.border_hairline, 1.f).radius(6.f).padding(8.f, 6.f),
                          true, false);
              el::ui::Row(el::Mod().gapSize(8.f), [&]() {
                emitSmallBtn(ctrl->tr(L"复制配对命令", L"Copy Command"), el::ui::ButtonType::Default, false,
                             [ctrl, cmd = live.remote_pair_command]() {
#ifdef _WIN32
                               copyUtf8ToClipboard(cmd);
#endif
                               ctrl->showBanner(std::wstring(ctrl->tr(L"已复制代理配对命令", L"Pairing command copied")));
                             });
                emitSmallBtn(ctrl->tr(L"刷新 Token", L"Rotate Token"), el::ui::ButtonType::Default, false,
                             [cua_svc]() { cua_svc->regenerateRemoteToken(); });
              });
            });
          }

          // 沙盒运行态控制行（启动 / 停止 / 打开画中画）
          if (cua_svc) {
            el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(8.f), [&]() {
              const auto sst = live.sandbox_state;
              const std::wstring_view st_txt =
                  (sst == plugin::CuaSandboxState::Connected)
                      ? ctrl->tr(L"已连接", L"Connected")
                      : (sst == plugin::CuaSandboxState::WaitingForAgent || sst == plugin::CuaSandboxState::Starting
                             ? ctrl->tr(L"等待连入...", L"Waiting...")
                             : (sst == plugin::CuaSandboxState::Error ? ctrl->tr(L"异常", L"Error")
                                                                      : ctrl->tr(L"未启动", L"Stopped")));
              renderPluginStatusTag(
                  st_txt,
                  sst == plugin::CuaSandboxState::Connected
                      ? PluginTagTone::Success
                      : (sst == plugin::CuaSandboxState::Error ? PluginTagTone::Danger : PluginTagTone::Neutral),
                  pal);
              if (!live.sandbox_status_msg.empty()) {
                emitPipText(utf::utf8ToWide(live.sandbox_status_msg), 11.5f, 400, el::Tk::kColorTextSecondary,
                            el::Mod().growWeight(1.f));
              } else {
                el::ui::Box(el::Mod().growWeight(1.f), []() {});
              }
              if (sst == plugin::CuaSandboxState::Stopped || sst == plugin::CuaSandboxState::Error) {
                emitSmallBtn(
                    snap.sandbox_backend == "remote_agent" ? ctrl->tr(L"启动监听", L"Start Listener")
                                                           : ctrl->tr(L"启动沙盒", L"Start Sandbox"),
                    el::ui::ButtonType::Primary, false, [ctrl, cua_svc]() {
                      std::string err;
                      if (!cua_svc->startSandbox(ctrl->activeWorkspaceUtf8(), &err) && !err.empty()) {
                        ctrl->showBanner(utf::utf8ToWide(err));
                      } else {
                        ctrl->openCuaPipWindow();
                      }
                    });
              } else {
                emitSmallBtn(ctrl->tr(L"打开画中画", L"Open PiP"), el::ui::ButtonType::Default, false,
                             [ctrl]() { ctrl->openCuaPipWindow(); });
                emitSmallBtn(ctrl->tr(L"停止", L"Stop"), el::ui::ButtonType::Danger, false,
                             [cua_svc]() { cua_svc->stopSandbox(); });
              }
            });
          }
        }
      });
}

}  // namespace dsh::ui
