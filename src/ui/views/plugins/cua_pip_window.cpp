#include "ui/views/plugins/cua_pip_window.h"

#include "base/utf.h"
#include "ui/state/app_controller.h"
#include "ui/theme/dsh_icons.h"
#include "ui/views/plugins/cua_cast_window.h"
#include "ui/views/plugins/cua_window_helpers.h"
#include "ui/plugin_ui/plugin_ui_icons.h"
#include "ui/views/plugins/plugins_views.h"
#include "ui/widgets/view_common.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace dsh::ui {

namespace {

#ifdef _WIN32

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
  const RECT work = monitorWorkAreaForWindow(hwnd);
  RECT wr{};
  GetWindowRect(hwnd, &wr);
  const int w = std::clamp(static_cast<int>(wr.right - wr.left), scaleDipToPx(hwnd, 240), scaleDipToPx(hwnd, 720));
  const int h = std::clamp(static_cast<int>(wr.bottom - wr.top), scaleDipToPx(hwnd, 160), scaleDipToPx(hwnd, 720));
  const int margin = scaleDipToPx(hwnd, 20);
  const int x = left_corner ? (work.left + margin) : std::max<int>(work.left, work.right - w - margin);
  const int y = std::max<int>(work.top, work.bottom - h - margin);
  SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
}

// 拖拽松手后柔性回弹至当前所在显示器工作区安全边界（多屏安全），并将尺寸约束在 240–720 DIP
void reboundPipIntoWorkArea(el::Window* win) {
  if (!win) return;
  auto* hwnd = static_cast<HWND>(win->nativeHandle());
  if (!hwnd) return;
  const RECT work = monitorWorkAreaForWindow(hwnd);
  RECT wr{};
  if (!GetWindowRect(hwnd, &wr)) return;
  const int cur_w = static_cast<int>(wr.right - wr.left);
  const int cur_h = static_cast<int>(wr.bottom - wr.top);
  const int w = std::clamp(cur_w, scaleDipToPx(hwnd, 240), scaleDipToPx(hwnd, 720));
  const int h = std::clamp(cur_h, scaleDipToPx(hwnd, 160), scaleDipToPx(hwnd, 720));
  const int pad = scaleDipToPx(hwnd, 12);
  const int min_x = work.left + pad;
  const int max_x = std::max(min_x, static_cast<int>(work.right) - w - pad);
  const int min_y = work.top + pad;
  const int max_y = std::max(min_y, static_cast<int>(work.bottom) - h - pad);
  const int tx = std::clamp(static_cast<int>(wr.left), min_x, max_x);
  const int ty = std::clamp(static_cast<int>(wr.top), min_y, max_y);
  if (tx != wr.left || ty != wr.top || w != cur_w || h != cur_h) {
    SetWindowPos(hwnd, HWND_TOPMOST, tx, ty, w, h, SWP_NOACTIVATE);
  }
}

void syncPipBoundsNow(el::Window* win, const std::shared_ptr<plugin::CuaAccessService>& svc) {
  if (!win || !svc) return;
  if (auto* hwnd = static_cast<HWND>(win->nativeHandle())) {
    RECT r{};
    if (GetWindowRect(hwnd, &r)) {
      svc->updatePipBounds(r.left, r.top, r.right, r.bottom, true);
    }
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

struct CuaPipController::Impl : std::enable_shared_from_this<CuaPipController::Impl> {
  el::App* app = nullptr;
  el::Window* win = nullptr;
  std::mutex token_mu;
  el::WindowPostToken post_token{};
  std::unique_ptr<CuaLocalCastManager> local_cast;
  bool user_pinned = false;
  bool user_dismissed = false;
  bool prev_auto_eligible = false;
  bool on_left_corner = false;
  bool hwnd_configured = false;
  uint64_t uploaded_seq = 0;
  int frame_w = 0;
  int frame_h = 0;
  std::string selected_win_id;
  el::ImageHandle img_handle{};
  std::weak_ptr<plugin::CuaAccessService> bound_svc;
  std::shared_ptr<std::atomic<bool>> clip_sync_busy = std::make_shared<std::atomic<bool>>(false);

  void closePipOnly() {
    el::Window* w = win;
    win = nullptr;
    {
      std::scoped_lock lk(token_mu);
      post_token = {};
    }
    hwnd_configured = false;
    uploaded_seq = 0;
    if (img_handle.valid()) {
      // 仅当当前作用域正好是 PiP 窗时释放，避免误用主窗口 ImageStore 破坏同号活跃位图
      if (w && el::currentWindow() == w) {
        if (auto* store = el::imagesOrNull()) store->release(img_handle);
      }
      img_handle = {};
    }
    if (app && w) {
      app->closeWindowDeferred(w);
    }
  }

  void detachServicePipHooks() {
    if (auto svc = bound_svc.lock()) {
      svc->setPreviewStreamWanted(false);
      svc->setPipNudgeCallback(nullptr);
      svc->updatePipBounds(0, 0, 0, 0, false);
    }
    bound_svc.reset();
  }

  void bindServicePipHooks(const std::shared_ptr<plugin::CuaAccessService>& svc) {
    if (!svc) return;
    if (bound_svc.lock() == svc) return;
    detachServicePipHooks();
    bound_svc = svc;
    svc->setPreviewStreamWanted(true);
    // 通过 weak_ptr<Impl> + WindowPostToken 跨线程推角，彻底消除 CuaPipController 析构后的悬空指针风险
    std::weak_ptr<Impl> weak_impl = shared_from_this();
    svc->setPipNudgeCallback([weak_impl]() {
      auto im = weak_impl.lock();
      if (!im) return;
      el::WindowPostToken tok{};
      {
        std::scoped_lock lk(im->token_mu);
        tok = im->post_token;
      }
      if (!tok.valid()) return;
      el::postToWindow(tok, [weak_impl]() {
        auto im2 = weak_impl.lock();
        if (!im2 || !im2->win) return;
#ifdef _WIN32
        im2->on_left_corner = !im2->on_left_corner;
        movePipToCorner(im2->win, im2->on_left_corner);
        syncPipBoundsNow(im2->win, im2->bound_svc.lock());
#endif
      }, el::PostScope::Recompose);
    });
#ifdef _WIN32
    if (win) syncPipBoundsNow(win, svc);
#endif
  }

  void closeAll() {
    if (local_cast) local_cast->closeAll();
    detachServicePipHooks();
    user_pinned = false;
    user_dismissed = false;
    prev_auto_eligible = false;
    closePipOnly();
  }
};

CuaPipController::CuaPipController(el::App* app) : impl_(std::make_shared<Impl>()) {
  impl_->app = app;
  impl_->local_cast = std::make_unique<CuaLocalCastManager>(app);
}

CuaPipController::~CuaPipController() {
  shutdown();
}

void CuaPipController::setApp(el::App* app) {
  impl_->app = app;
  if (impl_->local_cast) impl_->local_cast->setApp(app);
}

void CuaPipController::closeWindow() {
  impl_->closeAll();
}

void CuaPipController::shutdown() {
  if (impl_->local_cast) impl_->local_cast->shutdown();
  impl_->detachServicePipHooks();
  impl_->user_pinned = false;
  impl_->user_dismissed = false;
  impl_->prev_auto_eligible = false;
  impl_->closePipOnly();
  impl_->app = nullptr;
}

void CuaPipController::openPinned(const std::shared_ptr<AppController>& ctrl) {
  impl_->user_dismissed = false;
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
  const bool recent_idle =
      snap.last_action_at_ms > 0 &&
      (now_ms - snap.last_action_at_ms) < (ctrl->isAgentRunning() ? 60'000 : 10'000);
  const bool auto_eligible =
      !snap.block_preview && snap.show_pip_enabled && !local_cast_active &&
      (snap.sandbox_state == plugin::CuaSandboxState::Connected ||
       (snap.sandbox_enabled && (snap.run_state != plugin::CuaRunState::Idle || recent_idle)));
  if (auto_eligible && !impl_->prev_auto_eligible) {
    // 沙盒重新连入或空闲后开启新操控轮次时，解除上一轮手动关闭的静默锁定
    impl_->user_dismissed = false;
  }
  impl_->prev_auto_eligible = auto_eligible;

  const bool should_show_pip =
      !snap.block_preview && (impl_->user_pinned || (!impl_->user_dismissed && auto_eligible));

  if (snap.block_preview) {
    // 关闭实时预览时同步重置用户钉选与静默关闭标记，避免后续重新开启预览时意外弹出旧钉选窗
    impl_->user_pinned = false;
    impl_->user_dismissed = false;
  }
  if (!should_show_pip) {
    if (impl_->win) {
      impl_->detachServicePipHooks();
      impl_->closePipOnly();
    }
    return;
  }

  if (impl_->win) {
    // 插件重载替换 CuaAccessService 实例时同步重绑预览流与推角回调
    impl_->bindServicePipHooks(svc);
    impl_->app->post(impl_->win, []() {});
    return;
  }

  const bool is_sandbox = snap.sandbox_enabled;
  el::WindowConfig wcfg;
  wcfg.title = std::wstring(ctrl->tr(L"自动电脑操作", L"Computer use"));
  wcfg.size = is_sandbox ? el::Size{480.f, 340.f} : el::Size{360.f, 232.f};
  wcfg.resizable = true;
  wcfg.customChrome = true;
  wcfg.skipTaskbar = true;
  wcfg.activateOnShow = false;
  wcfg.placement = el::WindowPlacement::System;

  std::weak_ptr<Impl> weak_impl = impl_;
  std::weak_ptr<AppController> weak_ctrl = ctrl;
  impl_->hwnd_configured = false;
  impl_->uploaded_seq = 0;
  impl_->img_handle = {};

  impl_->win = impl_->app->openWindow(wcfg, [weak_impl, weak_ctrl]() {
    auto im = weak_impl.lock();
    auto c = weak_ctrl.lock();
    auto* cw = el::currentWindow();
    // 严格校验当前帧属于活跃 PiP 窗：closeWindowDeferred() 后同帧 tick 不得回写 post_token、边界或 ImageHandle
    if (!im || !c || !cw || im->win != cw) return;
    auto s = c->pluginManager().services().get<plugin::CuaAccessService>();
    if (!s) return;

    {
      std::scoped_lock lk(im->token_mu);
      if (!im->post_token.valid()) im->post_token = el::currentWindowPostToken();
    }

    if (!im->hwnd_configured) {
      im->hwnd_configured = true;
#ifdef _WIN32
      applyTopmostAndExcludeCapture(cw);
      movePipToCorner(cw, im->on_left_corner);
#endif
    }
#ifdef _WIN32
    syncPipBoundsNow(cw, s);
#endif

    const auto active_wins = s->listActivePreviewWindows();
    auto previewKeyOf = [](const plugin::CuaPreviewFrame& wf) -> const std::string& {
      return !wf.window_id.empty() ? wf.window_id : wf.target_title;
    };
    const plugin::CuaPreviewFrame* chosen_frame = nullptr;
    if (!active_wins.empty()) {
      for (const auto& wf : active_wins) {
        const std::string& fk = previewKeyOf(wf);
        if (!im->selected_win_id.empty() && fk == im->selected_win_id) {
          chosen_frame = &wf;
          break;
        }
      }
      if (!chosen_frame) {
        chosen_frame = &active_wins.front();
        im->selected_win_id = previewKeyOf(*chosen_frame);
      }
      if (chosen_frame->seq != im->uploaded_seq && !chosen_frame->jpeg_bytes.empty()) {
        if (auto* store = el::imagesOrNull()) {
          if (im->img_handle.valid()) store->release(im->img_handle);
          im->img_handle = store->create(chosen_frame->jpeg_bytes.data(), chosen_frame->jpeg_bytes.size());
          im->uploaded_seq = chosen_frame->seq;
          im->frame_w = chosen_frame->width;
          im->frame_h = chosen_frame->height;
        }
      }
    } else if (auto frame = s->latestPreviewFrame(im->uploaded_seq)) {
      if (auto* store = el::imagesOrNull(); store && !frame->jpeg_bytes.empty()) {
        if (im->img_handle.valid()) store->release(im->img_handle);
        im->img_handle = store->create(frame->jpeg_bytes.data(), frame->jpeg_bytes.size());
        im->uploaded_seq = frame->seq;
        im->frame_w = frame->width;
        im->frame_h = frame->height;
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
              [weak_impl](el::Event& ev) {
                auto reboundAndSync = [&weak_impl]() {
#ifdef _WIN32
                  if (auto* live_w = el::currentWindow()) {
                    reboundPipIntoWorkArea(live_w);
                    // WM_MOVE/WM_EXITSIZEMOVE 不触发重组，拖拽落位后立即刷新避让矩形防止 CUA 误点 PiP 窗
                    if (auto im2 = weak_impl.lock(); im2 && im2->win == live_w) {
                      syncPipBoundsNow(live_w, im2->bound_svc.lock());
                    }
                  }
#else
                  (void)weak_impl;
#endif
                };
                if (ev.type == el::EventType::PointerDown && ev.button == 0) {
                  if (auto* cw = el::currentWindow()) {
                    cw->beginWindowDrag();
                    // Win32 模态拖拽循环期间窗口可能已关闭并销毁，返回后重新查询当前存活窗口再回弹并同步避让矩形
                    reboundAndSync();
                    return true;
                  }
                }
                if (ev.type == el::EventType::PointerUp) {
                  reboundAndSync();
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
                                       : (running ? (st.active_action.empty()
                                                         ? std::wstring(c->tr(L"运行中", L"Running"))
                                                         : utf::utf8ToWide(st.active_action))
                                                  : std::wstring(c->tr(L"待机", L"Idle"))));
                renderPluginStatusTag(state_lbl,
                                      paused ? PluginTagTone::Danger
                                             : (takeover ? PluginTagTone::Info
                                                         : (running ? PluginTagTone::Success : PluginTagTone::Neutral)),
                                      pal);

                el::ui::Box(el::Mod().growWeight(1.f), []() {});

                emitSmallBtn(c->tr(L"关闭", L"Close"), el::ui::ButtonType::Default, false,
                             [weak_impl, cw]() {
                               if (auto im2 = weak_impl.lock(); im2 && im2->win == cw) {
                                 // 仅关闭悬浮 PiP 窗并置静默锁定，防止沙盒持续状态推送立即重弹，同时保留独立本地投屏窗
                                 im2->detachServicePipHooks();
                                 im2->user_pinned = false;
                                 im2->user_dismissed = true;
                                 im2->closePipOnly();
                               }
                             });
              });

          // 多窗口实时画面切换条（同时追踪最多 3 个被操控窗口；独立 Key 避免显隐变化挤压后续画布节点序）
          if (active_wins.size() > 1) {
            el::ui::Key(0x5049504D57ULL, [&]() {
              el::ui::Row(el::Mod().fillMaxWidth().gapSize(4.f).alignItems(el::Align::Center), [&]() {
                for (size_t idx = 0; idx < active_wins.size(); ++idx) {
                  const auto& wf = active_wins[idx];
                  const std::string& fk = previewKeyOf(wf);
                  el::ui::Key(fnv1a64Str(fk) ^ (static_cast<uint64_t>(idx + 1u) * 0x9E3779B97F4A7C15ULL), [&]() {
                    const bool sel = (fk == im->selected_win_id);
                    const std::wstring lbl = utf::utf8ToWide(
                        !wf.app_name.empty() ? wf.app_name : (wf.target_title.empty() ? wf.window_id : wf.target_title));
                    renderHoverSurface(
                        el::LayoutKind::Row,
                        el::Mod().fixedHeight(22.f).padding(7.f, 0.f).alignItems(el::Align::Center)
                            .cursorShape(el::CursorShape::Hand),
                        sel ? pal.bg_active : pal.bg_subtle, pal.bg_hover, 6.f,
                        sel ? pal.accent.withAlpha(0.45f) : pal.border_hairline, 0.5f,
                        el::ui::makeClickHandler([weak_impl, wid = fk]() {
                          if (auto im2 = weak_impl.lock()) {
                            im2->selected_win_id = wid;
                            im2->uploaded_seq = 0;
                            el::requestCompose();
                          }
                        }),
                        [&]() {
                          emitPipText(lbl, 11.f, sel ? 600 : 400,
                                      sel ? el::Tk::kColorTextPrimary : el::Tk::kColorTextSecondary);
                        });
                  });
                }
              });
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

          // 实时画面预览 / 沙盒人工接管交互画布（接管态启用焦点、键盘独占与 IME 文本输入，标记淡出走 PaintBox 零重组续帧）
          const int fw = im->frame_w;
          const int fh = im->frame_h;
          const bool takeover_active = st.sandbox_enabled && takeover;
          el::EmitSpec canvas_spec;
          canvas_spec.kind = el::ComponentKind::Box;
          canvas_spec.layout = el::LayoutKind::Stack;
          canvas_spec.hitTestable = true;
          canvas_spec.focusable = takeover_active;
          canvas_spec.captureKeys = takeover_active;
          canvas_spec.textInput = takeover_active;
          canvas_spec.autoCaretBlink = false;
          canvas_spec.customFocusRing = true;
          canvas_spec.onEvent = [s, takeover_active, fw, fh](el::Event& ev) -> bool {
            if (!takeover_active) return false;
            if (ev.bounds.w <= 1.f || ev.bounds.h <= 1.f) return false;
            const el::Rect ir = computeContainRectForSize(fw, fh, ev.bounds.w, ev.bounds.h);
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
            } else if (ev.type == el::EventType::KeyDown || ev.type == el::EventType::KeyUp) {
              const uint32_t vk = static_cast<uint32_t>(ev.vk);
              // 过滤 IME 合成占位键与 Packet 合成键，避免向沙盒注入无效虚拟键码
              if (vk == 0xE5u || vk == 0xE7u) {
                ev.stop();
                return true;
              }
              tev.kind = (ev.type == el::EventType::KeyDown) ? "key_down" : "key_up";
              tev.vk = vk;
            } else if (ev.type == el::EventType::CompositionUpdate) {
              ev.stop();
              return true;
            } else if (ev.type == el::EventType::CompositionCommit) {
              if (ev.text != nullptr && ev.textLength > 0) {
                tev.kind = "char";
                for (int i = 0; i < ev.textLength; ++i) {
                  tev.ch = static_cast<uint32_t>(static_cast<uint16_t>(ev.text[i]));
                  if (tev.ch != 0) s->sendTakeoverEvent(tev);
                }
              }
              ev.stop();
              return true;
            } else if (ev.type == el::EventType::Char) {
              // ASCII 字符与控制键已由 key_down/key_up 注入；此处仅转发非 ASCII 字符与 UTF-16 代理对，避免重复输入
              wchar_t scratch = 0;
              const std::wstring_view txt = ev.charText(scratch);
              if (txt.size() > 1 || (txt.size() == 1 && static_cast<uint16_t>(txt[0]) >= 0x80u)) {
                tev.kind = "char";
                for (wchar_t wc : txt) {
                  tev.ch = static_cast<uint32_t>(static_cast<uint16_t>(wc));
                  if (tev.ch != 0) s->sendTakeoverEvent(tev);
                }
              }
              ev.stop();
              return true;
            } else {
              return false;
            }
            s->sendTakeoverEvent(tev);
            ev.stop();
            return true;
          };
          el::ui::Key(0x5049504356ULL, [&]() {
            el::Emit(
                canvas_spec,
                el::Mod()
                    .fillMaxWidth()
                    .growWeight(1.f)
                    .background(pal.bg_subtle)
                    .border(takeover ? pal.accent : pal.border_hairline, takeover ? 1.5f : 1.f)
                    .radius(8.f)
                    .alignItems(el::Align::Center)
                    .justifyContent(el::Justify::Center)
                    .cursorShape(takeover ? el::CursorShape::Hand : el::CursorShape::Arrow),
                [&]() {
                  if (im->img_handle.valid()) {
                    // el::ui::Image 内部占用 5 个 hook 槽位，独立 Key 隔离防止首帧到达时挤移底部按钮槽位
                    el::ui::Key(0x504950494DULL, [&]() {
                      const int64_t marker_ms = st.last_marker_ms;
                      const bool has_marker = (st.last_marker_nx >= 0.0 && st.last_marker_ny >= 0.0 &&
                                               marker_ms > 0 && (steadyNowMs() - marker_ms) < 1800);
                      el::ui::Stack(el::Mod().fillMaxSize(), [&]() {
                        el::ui::ImageProps ip;
                        ip.handle = im->img_handle;
                        ip.fit = el::ui::ImageFit::Contain;
                        el::ui::Image(ip, el::Mod().fillMaxSize().radius(7.f));
                        if (has_marker) {
                          const float nx = static_cast<float>(st.last_marker_nx);
                          const float ny = static_cast<float>(st.last_marker_ny);
                          const el::Color accent = pal.accent;
                          el::ui::PaintBoxProps mp;
                          mp.paint = [fw, fh, nx, ny, marker_ms, accent](el::Canvas& cv, const el::Rect& r) {
                            const int64_t age_ms = steadyNowMs() - marker_ms;
                            if (age_ms < 0 || age_ms >= 1800) return;
                            // 1.8s 淡出期内使用 requestPaintFrame 零重组续帧，超时后自动停止（空闲 0% CPU）
                            el::requestPaintFrame();
                            const float alpha = std::clamp(1.f - static_cast<float>(age_ms) / 1800.f, 0.15f, 1.f);
                            const el::Rect ir = computeContainRectForSize(fw, fh, r.w, r.h);
                            const float cx = r.x + ir.x + nx * ir.w;
                            const float cy = r.y + ir.y + ny * ir.h;
                            cv.fillRoundRect({cx - 12.f, cy - 12.f, 24.f, 24.f}, 12.f, accent.withAlpha(0.28f * alpha));
                            cv.fillRoundRect({cx - 4.5f, cy - 4.5f, 9.f, 9.f}, 4.5f, accent.withAlpha(0.92f * alpha));
                          };
                          el::ui::PaintBox(mp, el::Mod().fillMaxSize());
                        }
                      });
                    });
                  } else {
                    el::ui::Key(0x5049505048ULL, [&]() {
                      emitPipText(
                          st.sandbox_enabled
                              ? c->tr(L"等待沙盒桌面画面流...", L"Waiting for sandbox preview stream...")
                              : c->tr(L"将在下次截屏时显示实时预览", L"Preview updates on next screenshot"),
                          12.f, 400, el::Tk::kColorTextSecondary);
                    });
                  }
                });
          });

          // 底部控制按钮条（暂停/继续、接管/交回、沙盒剪贴板同步、原版沙盒窗、急停）
          el::ui::Row(el::Mod().fillMaxWidth().alignItems(el::Align::Center).gapSize(6.f), [&]() {
            el::ui::Key(0x5049505042ULL, [&]() {
              if (paused) {
                emitSmallBtn(c->tr(L"继续执行", L"Resume"), el::ui::ButtonType::Primary, false,
                             [s]() { s->requestResume(); });
              } else {
                emitSmallBtn(c->tr(L"暂停", L"Pause"), el::ui::ButtonType::Default, false,
                             [s]() { s->requestPause(); });
              }
            });
            if (st.sandbox_enabled && st.sandbox_state == plugin::CuaSandboxState::Connected) {
              el::ui::Key(0x5049505342ULL, [&]() {
                // 单一根 Row 承接 Key，防止多兄弟按钮窃取 pendingKey 并挤压后续弹性占位 Box 的位置序
                el::ui::Row(el::Mod().alignItems(el::Align::Center).gapSize(6.f), [&]() {
                  emitSmallBtn(
                      takeover ? c->tr(L"交回 Agent", L"Hand back") : c->tr(L"手动接管", L"Takeover"),
                      takeover ? el::ui::ButtonType::Primary : el::ui::ButtonType::Default,
                      false,
                      [s, takeover]() { s->setManualTakeover(!takeover); });
                  emitSmallBtn(c->tr(L"推剪贴板", L"Push Clip"), el::ui::ButtonType::Default, false,
                               [weak_ctrl, weak_s = std::weak_ptr<plugin::CuaAccessService>(s), busy = im->clip_sync_busy,
                                ok_msg = std::wstring(c->tr(L"已同步宿主机剪贴板到沙盒", L"Pushed host clipboard to sandbox")),
                                empty_msg = std::wstring(c->tr(L"宿主机剪贴板为空或非文本", L"Host clipboard has no text")),
                                fail_msg = std::wstring(c->tr(L"同步剪贴板失败", L"Failed to push clipboard"))]() {
#ifdef _WIN32
                                 auto c_now = weak_ctrl.lock();
                                 if (!c_now) return;
                                 std::string text = readUtf8FromWinClipboard();
                                 if (text.empty()) {
                                   c_now->showBanner(empty_msg);
                                   return;
                                 }
                                 if (busy->exchange(true, std::memory_order_acq_rel)) return;
                                 // 投递至受管线程池执行剪贴板 RPC，确保应用退出时 pool_.shutdown() 确定性回收
                                 c_now->workerPool().post([weak_ctrl, weak_s, busy, text = std::move(text), ok_msg, fail_msg]() {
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
                                 });
#endif
                               });
                  emitSmallBtn(c->tr(L"拉剪贴板", L"Pull Clip"), el::ui::ButtonType::Default, false,
                               [weak_ctrl, weak_s = std::weak_ptr<plugin::CuaAccessService>(s), busy = im->clip_sync_busy,
                                ok_msg = std::wstring(c->tr(L"已拉取沙盒剪贴板到宿主机", L"Pulled sandbox clipboard to host")),
                                fail_msg = std::wstring(c->tr(L"拉取剪贴板失败", L"Failed to pull clipboard"))]() {
#ifdef _WIN32
                                 auto c_now = weak_ctrl.lock();
                                 if (!c_now) return;
                                 if (busy->exchange(true, std::memory_order_acq_rel)) return;
                                 c_now->workerPool().post([weak_ctrl, weak_s, busy, ok_msg, fail_msg]() {
                                   struct ResetBusy { std::shared_ptr<std::atomic<bool>> b; ~ResetBusy() { b->store(false, std::memory_order_release); } } rb{busy};
                                   bool pulled = false;
                                   std::string text;
                                   std::wstring banner = fail_msg;
                                   if (auto s2 = weak_s.lock()) {
                                     std::string err;
                                     if (s2->pullSandboxClipboardToHost(text, &err)) {
                                       pulled = true;
                                       banner = ok_msg;
                                     } else if (!err.empty()) {
                                       banner = utf::utf8ToWide(err);
                                     }
                                   }
                                   if (auto c2 = weak_ctrl.lock()) {
                                     static_cast<IUiHostBridge*>(c2.get())->postUi(
                                         [weak_ctrl, pulled, text = std::move(text), banner = std::move(banner)]() {
                                           if (auto c3 = weak_ctrl.lock()) {
                                             if (pulled) copyUtf8ToWinClipboard(text);
                                             c3->showBanner(banner);
                                           }
                                         });
                                   }
                                 });
#endif
                               });
                  if (st.mode == plugin::CuaExecutionMode::WindowsSandbox) {
                    el::ui::Key(0x5049505753ULL, [&]() {
                      emitSmallBtn(c->tr(L"原版窗", L"Native Win"), el::ui::ButtonType::Default, false,
                                   [s]() { s->showNativeSandboxWindow(); });
                    });
                  }
                });
              });
            }
            el::ui::Box(el::Mod().growWeight(1.f), []() {});
            el::ui::Key(0x5049505354ULL, [&]() {
              emitSmallBtn(c->tr(L"急停", L"Stop"), el::ui::ButtonType::Danger, false, [s, c]() {
                s->requestEmergencyStop();
                c->stopActiveTurn();
              });
            });
          });
        });
  });

  if (impl_->win) {
    // 窗口确认创建成功后再绑定预览流与推角回调，防止 openWindow 返回空指针时泄漏钩子
    impl_->bindServicePipHooks(svc);
    struct PipCloseCtx {
      std::weak_ptr<Impl> im;
      el::Window* target_win = nullptr;
    };
    auto* ctx = new PipCloseCtx{impl_, impl_->win};
    impl_->win->setClosedHandler(ctx, [](void* u) {
      std::unique_ptr<PipCloseCtx> c(static_cast<PipCloseCtx*>(u));
      auto im = c->im.lock();
      // 仅当关闭回调属于当前活跃窗口时才清理状态，防止延迟关闭旧窗误清已重开的新 PiP 窗
      if (!im || im->win != c->target_win) return;
      im->detachServicePipHooks();
      {
        std::scoped_lock lk(im->token_mu);
        im->post_token = {};
      }
      im->win = nullptr;
      im->user_pinned = false;
      im->user_dismissed = true;
      im->hwnd_configured = false;
      im->uploaded_seq = 0;
      im->img_handle = {};
    });
  }
}

}  // namespace dsh::ui
