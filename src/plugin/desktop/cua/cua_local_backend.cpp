#include "plugin/desktop/cua/cua_backend.h"

#include "base/time_utils.h"
#include "base/utf.h"
#include "llm/types.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#  if defined(_MSC_VER)
#    pragma warning(push, 0)
#  endif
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

namespace {

void attachMarker(CuaBackendResponse& resp, const CuaWindowInfo& win, int px, int py, std::string_view action) {
  if (!resp.ok) return;
  nlohmann::json m = (resp.meta && resp.meta->is_object()) ? *resp.meta : nlohmann::json::object();
  const double wnx = (win.width > 0) ? std::clamp(static_cast<double>(px - win.left) / win.width, 0.0, 1.0) : -1.0;
  const double wny = (win.height > 0) ? std::clamp(static_cast<double>(py - win.top) / win.height, 0.0, 1.0) : -1.0;
  double snx = -1.0;
  double sny = -1.0;
#ifdef _WIN32
  const int sw = GetSystemMetrics(SM_CXSCREEN);
  const int sh = GetSystemMetrics(SM_CYSCREEN);
  // 仅当点击点落在主屏预览区域内时输出屏幕归一化坐标，避免副屏点击被误钳位至主屏边缘
  if (sw > 0 && sh > 0 && px >= 0 && px < sw && py >= 0 && py < sh) {
    snx = static_cast<double>(px) / sw;
    sny = static_cast<double>(py) / sh;
  }
#endif
  m["marker_action"] = std::string(action);
  m["win_nx"] = wnx;
  m["win_ny"] = wny;
  m["screen_nx"] = snx;
  m["screen_ny"] = sny;
  resp.meta = std::move(m);
}

#ifdef _WIN32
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
#endif

std::vector<std::string> jsonStringVec(const nlohmann::json& j, const char* key) {
  std::vector<std::string> out;
  if (!j.is_object() || !j.contains(key) || !j[key].is_array()) return out;
  for (const auto& item : j[key]) {
    if (item.is_string()) {
      const std::string s = trimAscii(item.get_ref<const std::string&>());
      if (!s.empty()) out.push_back(s);
    }
  }
  return out;
}

nlohmann::json windowToJson(const CuaWindowInfo& w) {
  return {{"window_id", w.window_id},
          {"title", w.title},
          {"exe_name", w.exe_name},
          {"pid", w.pid},
          {"bounds", {{"left", w.left}, {"top", w.top}, {"width", w.width}, {"height", w.height}}},
          {"dpi", w.dpi},
          {"minimized", w.minimized},
          {"foreground", w.foreground},
          {"elevated", w.elevated}};
}

bool isPhysicalInputAction(std::string_view act) noexcept {
  return act == "activate" || act == "mouse_move" || act == "click" || act == "toggle_mouse" ||
         act == "drag" || act == "scroll" || act == "type_text" || act == "paste" ||
         act == "press_key" || act == "send_key_event";
}

CuaBackendResponse makeFail(const std::string& code, const std::string& msg) {
  CuaBackendResponse r;
  r.ok = false;
  r.error_code = code;
  r.error_message = msg;
  r.output = code + ": " + msg;
  return r;
}

CuaBackendResponse makeFail(const Error& err) {
  return makeFail(err.code, err.message);
}

CuaBackendResponse makeOkJson(const nlohmann::json& j, std::optional<nlohmann::json> meta = std::nullopt) {
  CuaBackendResponse r;
  r.ok = true;
  r.output = j.dump(2);
  r.program_value = j;
  r.meta = std::move(meta);
  return r;
}

}  // namespace

LocalCuaBackend::LocalCuaBackend(std::shared_ptr<CuaUserYieldGuard> yield_guard)
    : yield_(std::move(yield_guard)) {
  watcher_.setWindowEventCallback([this](uintptr_t hv, CuaTrackedWindowEvent ev) {
    if (ev == CuaTrackedWindowEvent::Closed) {
      border_.fadeOutIfTarget(hv);
      std::function<void(CuaCastTarget)> ccb;
      {
        std::scoped_lock lk(preview_mu_);
        ccb = cast_target_cb_;
      }
      if (ccb) {
        CuaCastTarget closed;
        closed.hwnd_val = hv;
        closed.last_active_ms = 0;  // last_active_ms == 0 表示该窗口已关闭
        ccb(std::move(closed));
      }
    }
  });
}

LocalCuaBackend::~LocalCuaBackend() {
  shutdownOverlays();
}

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
    const std::string out_u8 = utf::wideToUtf8(out_path.wstring());
    if (stbi_write_png(out_u8.c_str(), kSz, kSz, 4, rgba.data(), kSz * 4) != 0) {
      result_utf8 = out_u8;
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

CuaEnvStatus LocalCuaBackend::queryEnvStatus() {
  return queryNativeEnvStatus();
}

void LocalCuaBackend::clearSession(std::string_view session_id) {
  input_.releaseHeldInputs(session_id);
  uia_.clearSession(session_id);
  coords_.clearSession(session_id);
  watcher_.clearSession(session_id);
  clearSessionVisuals(session_id);
}

void LocalCuaBackend::setAnimationsReducedMotion(bool reduced) {
  border_.setReducedMotion(reduced);
  pointer_.setReducedMotion(reduced);
}

void LocalCuaBackend::clearSessionVisuals(std::string_view session_id) {
  border_.clearSession(session_id);
  pointer_.clearSession(session_id);
}

void LocalCuaBackend::releaseAllInputs() {
  input_.releaseAllSessions();
  pointer_.fadeOut();
}

std::vector<CuaWindowActivityNotice> LocalCuaBackend::takeWindowActivityNotices(std::string_view session_id) {
  return watcher_.takeNotices(session_id);
}

void LocalCuaBackend::shutdownOverlays() {
  watcher_.shutdown();
  border_.shutdown();
  pointer_.shutdown();
}

void LocalCuaBackend::setPreviewCallback(std::function<void(CuaPreviewFrame)> cb) {
  std::scoped_lock lk(preview_mu_);
  preview_cb_ = std::move(cb);
}

void LocalCuaBackend::setCastTargetCallback(std::function<void(CuaCastTarget)> cb) {
  std::scoped_lock lk(preview_mu_);
  cast_target_cb_ = std::move(cb);
}

void LocalCuaBackend::setPipAvoidBounds(int left, int top, int right, int bottom, bool visible) {
  std::scoped_lock lk(pip_mu_);
  pip_l_ = left;
  pip_t_ = top;
  pip_r_ = right;
  pip_b_ = bottom;
  pip_visible_ = visible;
}

void LocalCuaBackend::setPipNudgeCallback(std::function<void()> cb) {
  std::scoped_lock lk(pip_mu_);
  pip_nudge_cb_ = std::move(cb);
}

bool LocalCuaBackend::sendTakeoverEvent(const CuaTakeoverEvent& ev) {
#ifdef _WIN32
  if (auto desk = requireInteractiveDesktop(); !desk) return false;
  const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
  const int vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
  const int sx = vx + static_cast<int>(std::lround(std::clamp(ev.norm_x, 0.0, 1.0) * (vw - 1)));
  const int sy = vy + static_cast<int>(std::lround(std::clamp(ev.norm_y, 0.0, 1.0) * (vh - 1)));
  const LONG abs_x = static_cast<LONG>(std::lround(static_cast<double>(sx - vx) * 65535.0 / std::max(1, vw - 1)));
  const LONG abs_y = static_cast<LONG>(std::lround(static_cast<double>(sy - vy) * 65535.0 / std::max(1, vh - 1)));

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
    in.ki.wVk = static_cast<WORD>(ev.vk);
    in.ki.dwFlags = (ev.kind == "key_up") ? KEYEVENTF_KEYUP : 0;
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
  // 优先抓主屏（SM_CXSCREEN x SM_CYSCREEN）并由 CPU 快速等比降采样，避免多屏 StretchBlt 在虚拟/沙盒桌面返回失败
  const int sw = GetSystemMetrics(SM_CXSCREEN);
  const int sh = GetSystemMetrics(SM_CYSCREEN);
  if (sw <= 0 || sh <= 0) return false;

  const int target_w = std::clamp(std::min(sw, max_width), 320, 1280);
  const int target_h = std::max(180, static_cast<int>(std::lround(static_cast<double>(sh) * target_w / sw)));

  HDC hdc_screen = GetDC(nullptr);
  bool blt_ok = false;
  int rows = 0;
  const size_t src_stride = ((static_cast<size_t>(sw) * 3u + 3u) & ~3u);
  std::vector<uint8_t> bgr;

  if (hdc_screen) {
    HDC hdc_mem = CreateCompatibleDC(hdc_screen);
    HBITMAP hbm = hdc_mem ? CreateCompatibleBitmap(hdc_screen, sw, sh) : nullptr;
    if (hdc_mem && hbm) {
      HGDIOBJ old = SelectObject(hdc_mem, hbm);
      blt_ok = (BitBlt(hdc_mem, 0, 0, sw, sh, hdc_screen, 0, 0, SRCCOPY) != FALSE);
      if (blt_ok) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = sw;
        bi.bmiHeader.biHeight = -sh;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 24;
        bi.bmiHeader.biCompression = BI_RGB;
        bgr.resize(src_stride * static_cast<size_t>(sh));
        rows = GetDIBits(hdc_mem, hbm, 0, static_cast<UINT>(sh), bgr.data(), &bi, DIB_RGB_COLORS);
      }
      SelectObject(hdc_mem, old);
    }
    if (hbm) DeleteObject(hbm);
    if (hdc_mem) DeleteDC(hdc_mem);
    ReleaseDC(nullptr, hdc_screen);
  }

  std::vector<uint8_t> rgb(static_cast<size_t>(target_w) * static_cast<size_t>(target_h) * 3u);
  if (blt_ok && rows > 0) {
    for (int y = 0; y < target_h; ++y) {
      const int sy = std::min(sh - 1, (y * sh) / target_h);
      const uint8_t* src = bgr.data() + static_cast<size_t>(sy) * src_stride;
      uint8_t* dst = rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(target_w) * 3u;
      for (int x = 0; x < target_w; ++x) {
        const int sx = std::min(sw - 1, (x * sw) / target_w);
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
  uint64_t h = hashSamplePixels(rgb.data(), rgb.size());
  if (h == 0) h = 1;
  if (h == last_hash) return false;
  last_hash = h;

  std::vector<uint8_t> jpg;
  jpg.reserve(64 * 1024);
  stbi_write_jpg_to_func(&jpegVecCallback, &jpg, target_w, target_h, 3, rgb.data(), std::clamp(jpeg_quality, 40, 90));
  if (jpg.empty()) return false;

  out.seq = preview_seq_++;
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

CuaBackendResponse LocalCuaBackend::execute(const CuaBackendRequest& req, std::stop_token stop) {
  const std::string& act = req.action;
  const auto& args = req.args;
  const auto& cfg = req.config;
  const std::string& sid = req.session_id;

  // 内部只读解析：供宿主机 CuaConsentManager 先解析应用身份再做统一授权裁决
  if (act == "_resolve_app") {
    auto app = resolveDesktopApp(llm::jsonStrOr(args, "selector"), cfg.blocked_apps);
    if (!app) return makeFail(app.error());
    return makeOkJson({{"app_id", app->app_id},
                       {"display_name", app->display_name},
                       {"exe_path", app->exe_path},
                       {"aumid", app->aumid},
                       {"running", app->running},
                       {"window_count", app->window_count}});
  }

  // 内部剪贴板读写：复用统一安全剪贴板封装，供宿主机与隔离沙盒按需双向同步
  if (act == "_clipboard_get") {
    std::string utf8;
    (void)readClipboardTextUtf8(utf8);
    return makeOkJson({{"text", std::move(utf8)}});
  }
  if (act == "_clipboard_set") {
    const std::string text = llm::jsonStrOr(args, "text");
    if (!writeClipboardTextUtf8(text)) {
      return makeFail("CLIPBOARD_FAILED", "Failed to write Windows clipboard");
    }
    return makeOkJson({{"ok", true}, {"bytes", text.size()}});
  }

  // 归一化方向参数，供键鼠静默探针豁免与释放闭环共用
  const std::string dir_norm = toLowerAscii(trimAscii(llm::jsonStrOr(args, "direction")));
  const bool is_release_up =
      (act == "toggle_mouse" || act == "send_key_event") && dir_norm == "up";
  const bool is_physical_input = isPhysicalInputAction(act);

  // 本机物理键鼠礼让守卫：仅对物理输入类动作按需开启，检测到用户介入立即释放按键并暂停
  struct YieldScope {
    CuaUserYieldGuard* g = nullptr;
    ~YieldScope() { if (g) g->endInputScope(); }
  } yscope;

  // 物理输入作用域守卫：作为异常安全兜底，未显式解除时在离开作用域前自动释放本会话按住的键鼠
  struct HeldInputGuard {
    CuaInputEngine* input = nullptr;
    std::string_view sid;
    bool active = false;
    bool disarm = false;
    ~HeldInputGuard() {
      if (active && !disarm && input) {
        (void)input->releaseHeldInputs(sid);
      }
    }
  } held_guard{&input_, sid, is_physical_input, false};

  // 物理输入动作失败或任意动作被取消早退时，显式释放按住键并把自动释放计数附带给模型；普通非物理失败保持按住态
  struct {
    CuaInputEngine& input;
    std::string_view sid;
    bool is_physical;
    std::stop_token stop;
    HeldInputGuard& guard;
    CuaBackendResponse operator()(const std::string& code, const std::string& msg, int extra_released = 0) const {
      CuaBackendResponse r = makeFail(code, msg);
      if (is_physical || stop.stop_requested()) {
        guard.disarm = true;
        const int rel = extra_released + input.releaseHeldInputs(sid);
        if (rel > 0) r.output += "\n(Auto-released " + std::to_string(rel) + " held input(s).)";
      }
      return r;
    }
    CuaBackendResponse operator()(const Error& err, int extra_released = 0) const {
      return (*this)(err.code, err.message, extra_released);
    }
  } failPhysical{input_, sid, is_physical_input, stop, held_guard};

  // 记录暂停回调等前置阶段已自动释放的按键数量，确保最终回报总数完整
  int pre_released = 0;
  const bool check_yield = (yield_ && is_physical_input);
  if (check_yield) {
    const auto pre_wait = yield_->waitIfPaused(stop, [&]() { pre_released += input_.releaseHeldInputs(sid); });
    if (pre_wait == CuaUserYieldGuard::PauseOutcome::EmergencyStopped) {
      return failPhysical("USER_INTERRUPTED", "User stopped Computer Use automation", pre_released);
    }
    if (pre_wait == CuaUserYieldGuard::PauseOutcome::ResumedReobserve) {
      return failPhysical("USER_RESUMED_REOBSERVE",
                          "User paused and resumed automation; re-check window state via get_state or screenshot before acting",
                          pre_released);
    }
    // 物理键鼠静默探针（对齐原版 inputGap）：区分 USER_ACTIVE 与 INPUT_GAP_TIMEOUT，释放键动作不阻断
    if (cfg.yield_on_user_input && !is_release_up) {
      CuaInputGapPolicy gap_pol;
      gap_pol.quiet_for_ms = (act == "activate") ? 300 : 180;
      gap_pol.max_wait_ms = (act == "activate") ? 1500 : 900;
      const auto gap = waitForUserInputGap(gap_pol, yield_.get(), stop);
      if (gap == CuaInputGapOutcome::Cancelled) {
        return failPhysical("CANCELLED", "Operation cancelled while waiting for user input gap");
      }
      if (gap == CuaInputGapOutcome::UserActive) {
        return failPhysical("USER_ACTIVE",
                            "User is actively using mouse or keyboard; pause and retry when the user is idle");
      }
      if (gap == CuaInputGapOutcome::InputGapTimeout) {
        return failPhysical("INPUT_GAP_TIMEOUT",
                            "Timed out waiting for a quiet user input gap before sending system input");
      }
    }
    if (cfg.yield_on_user_input) {
      yield_->beginInputScope(true);
      yscope.g = yield_.get();
    }
  }

  auto resolveWin = [&]() -> Result<CuaWindowInfo> {
    if (!req.authorized_app) {
      return Error::make(ErrorDomain::Sandbox, "APP_ACCESS_DENIED", "Authorized application required");
    }
    auto win = resolveAppWindow(req.authorized_app->app_id, llm::jsonStrOr(args, "window_id"));
    if (!win) return win.error();
    if (auto blk = checkNotBlockedWindow(*win, cfg.blocked_apps); !blk) return blk.error();
    // 记录 30s 窗口外部活动监控并点亮目标窗口钴蓝边框（边框独立于 block_preview，由 block_animations 切换减动模式）
    watcher_.observeWindow(sid, llm::jsonStrOr(args, "app_handle"), win->window_id, win->hwnd_val, 30'000);
    if (!cfg.sandbox_enabled) {
      border_.showForWindow(win->hwnd_val, sid);
      if (!cfg.block_preview) {
        std::function<void(CuaCastTarget)> ccb;
        {
          std::scoped_lock lk(preview_mu_);
          ccb = cast_target_cb_;
        }
        if (ccb && win->hwnd_val != 0) {
          CuaCastTarget target;
          target.session_id = sid;
          target.window_id = win->window_id;
          target.hwnd_val = win->hwnd_val;
          target.app_name = req.authorized_app->display_name;
          target.title = win->title;
          target.width = win->width;
          target.height = win->height;
          target.last_active_ms = nowEpochMs();
          target.expires_at_ms = target.last_active_ms + 60'000;
          ccb(std::move(target));
        }
      }
    }
    return win;
  };

  auto resolvePt = [&](const CuaWindowInfo& win) -> Result<std::pair<int, int>> {
    const std::string eid = trimAscii(llm::jsonStrOr(args, "element_id"));
    if (!eid.empty()) {
      auto pt = uia_.locateElementCenter(sid, llm::jsonStrOr(args, "snapshot_id"), eid);
      if (!pt) return pt.error();
      return std::make_pair(pt->screen_x, pt->screen_y);
    }
    if (!args.contains("x") || !args.contains("y") || !args["x"].is_number() || !args["y"].is_number()) {
      return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                         "Provide either element_id (with snapshot_id) or numeric x and y coordinates");
    }
    return coords_.mapToDesktopPixel(sid, win, args["x"].get<double>(), args["y"].get<double>(),
                                     llm::jsonBoolOr(args, "relative", false));
  };

  auto maybeNudgePip = [&](int sx, int sy) {
    std::function<void()> nudge;
    {
      std::scoped_lock lk(pip_mu_);
      if (pip_visible_ && sx >= pip_l_ && sx <= pip_r_ && sy >= pip_t_ && sy <= pip_b_) {
        nudge = pip_nudge_cb_;
      }
    }
    if (nudge) {
      nudge();
      std::this_thread::sleep_for(std::chrono::milliseconds(45));
    }
  };

  CuaBackendResponse res;
  if (act == "get_capabilities") {
    const auto env = queryNativeEnvStatus();
    res = makeOkJson({{"platform", "windows"},
                      {"desktop_interactive", env.desktop_interactive},
                      {"wgc_available", env.wgc_available},
                      {"uia_available", env.uia_available},
                      {"systemInput", !cfg.block_system_input},
                      {"process_elevated", env.process_elevated},
                      {"sandbox_feature_available", env.sandbox_feature_available},
                      {"virtual_screen", {{"width", env.virtual_w}, {"height", env.virtual_h}, {"monitors", env.monitor_count}}},
                      {"coordinate_modes", {"screenshot-pixels", "relative-thousandths", "uia-element-id"}},
                      {"defaults", {{"max_elements", cfg.max_elements}, {"max_depth", cfg.max_depth}, {"max_click_hold_ms", cfg.max_click_hold_ms}}}});
  } else if (act == "list_apps") {
    auto apps = listDesktopApps(cfg.blocked_apps);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& a : apps) {
      arr.push_back({{"selector", !a.aumid.empty() ? a.aumid : a.exe_path},
                     {"app_id", a.app_id}, {"name", a.display_name}, {"exe_path", a.exe_path},
                     {"aumid", a.aumid}, {"running", a.running}, {"window_count", a.window_count}});
    }
    res = makeOkJson({{"count", arr.size()}, {"apps", std::move(arr)}});
  } else if (act == "launch_app") {
    if (!req.authorized_app) return makeFail("APP_ACCESS_DENIED", "Authorized application required");
    auto launched = launchDesktopApp(*req.authorized_app, cfg.timeout_ms, stop);
    if (!launched) return failPhysical(launched.error());
    auto wins = listAppWindows(req.authorized_app->app_id);
    nlohmann::json warr = nlohmann::json::array();
    for (const auto& w : wins) {
      coords_.observeWindow(sid, w);
      warr.push_back(windowToJson(w));
    }
    res = makeOkJson({{"launched", true}, {"name", launched->display_name}, {"windows", std::move(warr)}});
  } else if (act == "list_windows") {
    if (!req.authorized_app) return makeFail("APP_ACCESS_DENIED", "Authorized application required");
    auto wins = listAppWindows(req.authorized_app->app_id);
    nlohmann::json warr = nlohmann::json::array();
    for (const auto& w : wins) {
      coords_.observeWindow(sid, w);
      warr.push_back(windowToJson(w));
    }
    res = makeOkJson({{"count", warr.size()}, {"windows", std::move(warr)}});
  } else if (act == "activate" || act == "show") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    auto updated = (act == "activate") ? activateAppWindow(*win) : showAppWindow(*win);
    if (!updated) return failPhysical(updated.error());
    coords_.observeWindow(sid, *updated);
    res = makeOkJson(windowToJson(*updated));
  } else if (act == "get_state") {
    auto win = resolveWin();
    if (!win) return makeFail(win.error());
    const bool details = llm::jsonBoolOr(args, "details", false);
    const int max_el = static_cast<int>(llm::jsonIntOr(args, "max_elements", cfg.max_elements));
    const int max_d = static_cast<int>(llm::jsonIntOr(args, "max_depth", cfg.max_depth));
    auto st = uia_.getState(sid, *win, details, max_el, max_d, cfg.timeout_ms, stop);
    if (!st) return failPhysical(st.error());
    coords_.observeWindow(sid, st->window);
    std::ostringstream ss;
    ss << "Snapshot: " << st->snapshot_id << " | Window: " << st->window.window_id
       << " \"" << st->window.title << "\" (" << st->window.width << "x" << st->window.height
       << " @ " << st->window.dpi << "dpi) | Elements: " << st->element_count
       << (st->truncated ? " [truncated]" : "")
       << (st->has_unreadable_elements ? " [partial: unreadable elements]" : "") << "\n\n" << st->tree_text;
    res.ok = true;
    res.output = ss.str();
    res.program_value = {{"snapshot_id", st->snapshot_id}, {"window", windowToJson(st->window)},
                         {"element_count", st->element_count}, {"truncated", st->truncated},
                         {"hasUnreadableElements", st->has_unreadable_elements}, {"tree", st->tree_text}};
  } else if (act == "list_actions") {
    auto r = uia_.listActions(sid, llm::jsonStrOr(args, "snapshot_id"), llm::jsonStrOr(args, "element_id"));
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "perform_action") {
    const std::string snap_id = llm::jsonStrOr(args, "snapshot_id");
    if (!cfg.sandbox_enabled) {
      if (const uintptr_t hv = uia_.snapshotWindowHwnd(sid, snap_id); hv != 0) border_.showForWindow(hv, sid);
    }
    const nlohmann::json arg_val = args.contains("argument") ? args["argument"] : nlohmann::json{};
    auto r = uia_.performAction(sid, snap_id, llm::jsonStrOr(args, "element_id"),
                                llm::jsonStrOr(args, "uia_action"), arg_val);
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "invoke") {
    const std::string snap_id = llm::jsonStrOr(args, "snapshot_id");
    const std::string eid = llm::jsonStrOr(args, "element_id");
    std::optional<std::pair<int, int>> invoke_pt;
    uintptr_t invoke_hwnd = 0;
    if (!cfg.sandbox_enabled && !snap_id.empty() && !eid.empty()) {
      if (auto pt = uia_.locateElementCenter(sid, snap_id, eid)) {
        invoke_hwnd = pt->hwnd_val;
        if (invoke_hwnd != 0) border_.showForWindow(invoke_hwnd, sid);
        const auto fl = pointer_.flyTo(sid, invoke_hwnd, false, pt->screen_x, pt->screen_y, 0, yield_.get(), stop);
        if (fl == CuaPointerFlightOutcome::UserActive) {
          return failPhysical("USER_ACTIVE", "User input interrupted element invoke");
        }
        if (fl == CuaPointerFlightOutcome::Cancelled) {
          return failPhysical("CANCELLED", "Element invoke cancelled");
        }
        invoke_pt = std::make_pair(pt->screen_x, pt->screen_y);
      }
    }
    auto r = uia_.invokeElement(sid, snap_id, eid);
    if (r && invoke_pt.has_value()) {
      pointer_.triggerClickRipple(sid, invoke_hwnd, invoke_pt->first, invoke_pt->second);
    }
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "set_value") {
    const std::string snap_id = llm::jsonStrOr(args, "snapshot_id");
    if (!cfg.sandbox_enabled) {
      if (const uintptr_t hv = uia_.snapshotWindowHwnd(sid, snap_id); hv != 0) border_.showForWindow(hv, sid);
    }
    auto r = uia_.setElementValue(sid, snap_id, llm::jsonStrOr(args, "element_id"),
                                  llm::jsonStrOr(args, "value", llm::jsonStrOr(args, "text")));
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "select_text") {
    const std::string snap_id = llm::jsonStrOr(args, "snapshot_id");
    if (!cfg.sandbox_enabled) {
      if (const uintptr_t hv = uia_.snapshotWindowHwnd(sid, snap_id); hv != 0) border_.showForWindow(hv, sid);
    }
    auto r = uia_.selectElementText(sid, snap_id, llm::jsonStrOr(args, "element_id"),
                                    llm::jsonStrOr(args, "text"), llm::jsonStrOr(args, "selection_type", "text"));
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "screenshot") {
    if (!req.model_supports_images) {
      return makeFail("MODEL_DOES_NOT_SUPPORT_IMAGES",
                      "Active model does not support image input; use get_state (UI Automation) instead.");
    }
    auto win = resolveWin();
    if (!win) return makeFail(win.error());
    auto cap = capture_.captureWindow(*win, req.dsh_home, cfg.timeout_ms, stop);
    if (!cap) return failPhysical(cap.error());
    coords_.recordScreenshot(sid, cap->window, cap->width, cap->height);

    // 若绑定了悬浮窗预览回调，同步推送本次窗口截图供小窗实时刷新
    {
      std::function<void(CuaPreviewFrame)> cb;
      {
        std::scoped_lock lk(preview_mu_);
        cb = preview_cb_;
      }
      if (cb && !cfg.block_preview) {
        CuaPreviewFrame pf;
        pf.seq = preview_seq_++;
        pf.width = cap->width;
        pf.height = cap->height;
        pf.jpeg_bytes = cap->bytes;
        pf.window_id = cap->window.window_id;
        pf.app_name = req.authorized_app ? req.authorized_app->display_name : cap->window.exe_name;
        pf.target_title = cap->window.title;
        pf.captured_at_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        cb(std::move(pf));
      }
    }

    res.ok = true;
    res.image_bytes = std::move(cap->bytes);
    res.image_media_type = std::move(cap->media_type);
    res.image_width = cap->width;
    res.image_height = cap->height;
    res.meta = {{"cardType", "computer_use_screenshot"},
                {"windowId", cap->window.window_id},
                {"title", cap->window.title},
                {"exe", cap->window.exe_name},
                {"width", cap->width},
                {"height", cap->height},
                {"captureMethod", cap->capture_method}};
    nlohmann::json out = {{"window_id", cap->window.window_id},
                          {"title", cap->window.title},
                          {"width", cap->width},
                          {"height", cap->height},
                          {"raw_width", cap->raw_width},
                          {"raw_height", cap->raw_height},
                          {"dpi", cap->window.dpi},
                          {"capture_method", cap->capture_method},
                          {"coordinate_space", "screenshot-pixels"}};
    res.output = out.dump(2);
    res.program_value = std::move(out);
  } else if (act == "mouse_move") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    auto pt = resolvePt(*win);
    if (!pt) return failPhysical(pt.error());
    maybeNudgePip(pt->first, pt->second);
    if (!cfg.sandbox_enabled) {
      const auto fl = pointer_.flyTo(sid, win->hwnd_val, true, pt->first, pt->second, 0, yield_.get(), stop);
      if (fl == CuaPointerFlightOutcome::WindowChanged) {
        return failPhysical("WINDOW_CHANGED", "Target window lost focus or closed during pointer movement");
      }
      if (fl == CuaPointerFlightOutcome::UserActive) {
        return failPhysical("USER_ACTIVE", "User input interrupted pointer movement");
      }
      if (fl == CuaPointerFlightOutcome::Cancelled) {
        return failPhysical("CANCELLED", "Pointer movement cancelled");
      }
    }
    auto r = input_.mouseMove(sid, *win, pt->first, pt->second);
    res = r ? makeOkJson(*r) : makeFail(r.error());
    attachMarker(res, *win, pt->first, pt->second, "mouse_move");
  } else if (act == "click") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    auto pt = resolvePt(*win);
    if (!pt) return failPhysical(pt.error());
    maybeNudgePip(pt->first, pt->second);
    if (!cfg.sandbox_enabled) {
      const auto fl = pointer_.flyTo(sid, win->hwnd_val, true, pt->first, pt->second, 0, yield_.get(), stop);
      if (fl == CuaPointerFlightOutcome::WindowChanged) {
        return failPhysical("WINDOW_CHANGED", "Target window lost focus or closed before click");
      }
      if (fl == CuaPointerFlightOutcome::UserActive) {
        return failPhysical("USER_ACTIVE", "User input interrupted click");
      }
      if (fl == CuaPointerFlightOutcome::Cancelled) {
        return failPhysical("CANCELLED", "Click cancelled");
      }
    }
    const std::string btn = llm::jsonStrOr(args, "button", "left");
    const int clicks = static_cast<int>(llm::jsonIntOr(args, "clicks", 1));
    const int hold_ms = std::clamp(static_cast<int>(llm::jsonIntOr(args, "hold_ms", 0)), 0, cfg.max_click_hold_ms);
    auto r = input_.click(sid, *win, pt->first, pt->second, btn, clicks, jsonStringVec(args, "modifiers"), hold_ms, stop);
    if (r && !cfg.sandbox_enabled) {
      pointer_.triggerClickRipple(sid, win->hwnd_val, pt->first, pt->second, clicks, hold_ms);
    }
    res = r ? makeOkJson(*r) : makeFail(r.error());
    attachMarker(res, *win, pt->first, pt->second, "click");
  } else if (act == "toggle_mouse") {
    if (is_release_up) {
      // 释放鼠标按键不依赖目标窗口存活或前景状态，且不触发窗口监控/边框/投屏，保证按住态始终可闭合
      auto r = input_.toggleMouse(sid, CuaWindowInfo{}, llm::jsonStrOr(args, "button", "left"), dir_norm);
      res = r ? makeOkJson(*r) : makeFail(r.error());
    } else {
      auto win = resolveWin();
      if (!win) return failPhysical(win.error());
      auto r = input_.toggleMouse(sid, *win, llm::jsonStrOr(args, "button", "left"), dir_norm);
      res = r ? makeOkJson(*r) : makeFail(r.error());
    }
  } else if (act == "drag") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    const bool rel = llm::jsonBoolOr(args, "relative", false);
    if (!args.contains("from_x") || !args.contains("from_y") || !args.contains("to_x") || !args.contains("to_y") ||
        !args["from_x"].is_number() || !args["from_y"].is_number() || !args["to_x"].is_number() ||
        !args["to_y"].is_number()) {
      return failPhysical("INVALID_ARGUMENT", "drag requires numeric from_x, from_y, to_x, to_y");
    }
    auto p1 = coords_.mapToDesktopPixel(sid, *win, args["from_x"].get<double>(), args["from_y"].get<double>(), rel);
    if (!p1) return failPhysical(p1.error());
    auto p2 = coords_.mapToDesktopPixel(sid, *win, args["to_x"].get<double>(), args["to_y"].get<double>(), rel);
    if (!p2) return failPhysical(p2.error());
    maybeNudgePip(p1->first, p1->second);
    maybeNudgePip(p2->first, p2->second);
    const int drag_dur_ms = static_cast<int>(llm::jsonIntOr(args, "duration_ms", cfg.drag_duration_ms));
    const bool show_ptr = !cfg.sandbox_enabled;
    if (show_ptr) {
      const auto fl = pointer_.flyTo(sid, win->hwnd_val, true, p1->first, p1->second, 0, yield_.get(), stop);
      if (fl == CuaPointerFlightOutcome::WindowChanged) {
        return failPhysical("WINDOW_CHANGED", "Target window lost focus or closed before drag");
      }
      if (fl == CuaPointerFlightOutcome::UserActive) {
        return failPhysical("USER_ACTIVE", "User input interrupted drag");
      }
      if (fl == CuaPointerFlightOutcome::Cancelled) {
        return failPhysical("CANCELLED", "Drag cancelled");
      }
      // 拖拽起点进入长按持握态（持续 drag_dur_ms），拖动全程维持下压与呼吸光环，松手自然弹起
      pointer_.triggerClickRipple(sid, win->hwnd_val, p1->first, p1->second, 1, std::max(120, drag_dur_ms));
    }
    std::function<void(int, int)> on_drag_step;
    if (show_ptr) {
      const uintptr_t drag_hwnd = win->hwnd_val;
      on_drag_step = [this, sid, drag_hwnd](int sx, int sy) { pointer_.snapPose(sid, drag_hwnd, sx, sy); };
    }
    auto r = input_.drag(sid, *win, p1->first, p1->second, p2->first, p2->second,
                         llm::jsonStrOr(args, "button", "left"), jsonStringVec(args, "modifiers"),
                         drag_dur_ms,
                         static_cast<int>(llm::jsonIntOr(args, "steps", cfg.drag_steps)), stop,
                         std::move(on_drag_step));
    if (r && show_ptr) {
      pointer_.snapPose(sid, win->hwnd_val, p2->first, p2->second);
    }
    res = r ? makeOkJson(*r) : makeFail(r.error());
    attachMarker(res, *win, p2->first, p2->second, "drag");
  } else if (act == "scroll") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    auto pt = resolvePt(*win);
    if (!pt) return failPhysical(pt.error());
    maybeNudgePip(pt->first, pt->second);
    const bool show_ptr = !cfg.sandbox_enabled;
    if (show_ptr) {
      const auto fl = pointer_.flyTo(sid, win->hwnd_val, true, pt->first, pt->second, 0, yield_.get(), stop);
      if (fl == CuaPointerFlightOutcome::WindowChanged) {
        return failPhysical("WINDOW_CHANGED", "Target window lost focus or closed before scroll");
      }
      if (fl == CuaPointerFlightOutcome::UserActive) {
        return failPhysical("USER_ACTIVE", "User input interrupted scroll");
      }
      if (fl == CuaPointerFlightOutcome::Cancelled) {
        return failPhysical("CANCELLED", "Scroll cancelled");
      }
    }
    const double dx = args.contains("delta_x") && args["delta_x"].is_number() ? args["delta_x"].get<double>() : 0.0;
    const double dy = args.contains("delta_y") && args["delta_y"].is_number() ? args["delta_y"].get<double>() : -3.0;
    auto r = input_.scroll(sid, *win, pt->first, pt->second, dx, dy);
    if (r && show_ptr) {
      pointer_.triggerClickRipple(sid, win->hwnd_val, pt->first, pt->second);
    }
    res = r ? makeOkJson(*r) : makeFail(r.error());
    attachMarker(res, *win, pt->first, pt->second, "scroll");
  } else if (act == "type_text") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    auto r = input_.typeText(sid, *win, llm::jsonStrOr(args, "text"), stop);
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "paste") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    auto r = input_.pasteText(sid, *win, llm::jsonStrOr(args, "text"), llm::jsonStrOr(args, "format", "text"),
                              stop, cfg.preserve_clipboard);
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "press_key") {
    auto win = resolveWin();
    if (!win) return failPhysical(win.error());
    auto r = input_.pressKey(sid, *win, llm::jsonStrOr(args, "key"), jsonStringVec(args, "modifiers"));
    res = r ? makeOkJson(*r) : makeFail(r.error());
  } else if (act == "send_key_event") {
    if (is_release_up) {
      // 释放按键尽量非致命地获取目标窗口句柄以辅助键盘布局映射，窗口缺失时不点亮边框也不阻断释放
      CuaWindowInfo win_or_empty;
      if (req.authorized_app) {
        if (auto win = resolveAppWindow(req.authorized_app->app_id, llm::jsonStrOr(args, "window_id"))) {
          win_or_empty = *win;
        }
      }
      auto r = input_.sendKeyEvent(sid, win_or_empty, llm::jsonStrOr(args, "key"), dir_norm);
      res = r ? makeOkJson(*r) : makeFail(r.error());
    } else {
      auto win = resolveWin();
      if (!win) return failPhysical(win.error());
      auto r = input_.sendKeyEvent(sid, *win, llm::jsonStrOr(args, "key"), dir_norm);
      res = r ? makeOkJson(*r) : makeFail(r.error());
    }
  } else if (act == "release_held_inputs") {
    const int n = input_.releaseHeldInputs(sid);
    res = makeOkJson({{"released", n}});
  } else {
    return makeFail("INVALID_ARGUMENT", "Unknown computer_use action '" + act + "'");
  }

  // 仅物理输入动作失败或收到取消信号时自动逆序释放按住键，避免非物理 UIA 动作失败误释放键鼠；其余情况携带按住键列表供跨轮提醒
  held_guard.disarm = true;
  if ((is_physical_input && !res.ok) || stop.stop_requested()) {
    const int rel = pre_released + input_.releaseHeldInputs(sid);
    if (rel > 0) res.output += "\n(Auto-released " + std::to_string(rel) + " held input(s).)";
  } else {
    res.held_labels = input_.heldLabels(sid);
  }
  return res;
}

}  // namespace dsh::plugin::cua
