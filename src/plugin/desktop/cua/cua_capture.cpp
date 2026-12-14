#include "plugin/desktop/cua/cua_types.h"

#include "base/crypto.h"
#include "llm/deepseek/image_normalizer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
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
#  include <d3d11.h>
#  include <dwmapi.h>
#  include <dxgi1_2.h>
#  include <roapi.h>
#  include <winstring.h>
#  include <windows.graphics.capture.h>
#  include <windows.graphics.capture.interop.h>
#  include <windows.graphics.directx.direct3d11.h>
#  include <windows.graphics.directx.direct3d11.interop.h>
#endif

namespace dsh::plugin::cua {

namespace {

#ifdef _WIN32

void stbWriteVecCallback(void* context, void* data, int size) {
  if (!context || !data || size <= 0) return;
  auto* vec = static_cast<std::vector<uint8_t>*>(context);
  const auto* bytes = static_cast<const uint8_t*>(data);
  vec->insert(vec->end(), bytes, bytes + size);
}

std::vector<uint8_t> encodeRgbToPng(const uint8_t* rgb, int w, int h) {
  std::vector<uint8_t> out;
  if (!rgb || w <= 0 || h <= 0) return out;
  // 使用快速 zlib 级别与无预测滤波，将单窗口 PNG 编码从 ~45ms 降至 ~8ms（后续由图像归一化统一控体积）
  stbi_write_png_compression_level = 1;
  stbi_write_force_png_filter = 0;
  out.reserve(static_cast<size_t>(w) * static_cast<size_t>(h) / 2u + 1024u);
  stbi_write_png_to_func(&stbWriteVecCallback, &out, w, h, 3, rgb, w * 3);
  return out;
}

struct WinMetrics {
  int left = 0, top = 0, width = 0, height = 0;
  uint32_t dpi = 96;
};

bool readWindowMetrics(HWND hwnd, WinMetrics& m) {
  if (!hwnd || !IsWindow(hwnd)) return false;
  RECT rc{};
  if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
    if (!GetWindowRect(hwnd, &rc)) return false;
  }
  m.left = rc.left;
  m.top = rc.top;
  m.width = std::max<int>(0, rc.right - rc.left);
  m.height = std::max<int>(0, rc.bottom - rc.top);
  m.dpi = GetDpiForWindow(hwnd);
  if (m.dpi == 0) m.dpi = 96;
  return m.width > 0 && m.height > 0;
}

// 轻量 WinRT ITypedEventHandler 实现，接收 WGC FrameArrived 通知（零 C++/WinRT 头文件依赖）
class WgcFrameHandler final
    : public ABI::Windows::Foundation::ITypedEventHandler<
          ABI::Windows::Graphics::Capture::Direct3D11CaptureFramePool*,
          IInspectable*> {
public:
  struct Signal {
    std::mutex mu;
    std::condition_variable cv;
    bool arrived = false;
  };

  explicit WgcFrameHandler(std::shared_ptr<Signal> sig) : sig_(std::move(sig)) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IAgileObject) ||
        riid == __uuidof(ABI::Windows::Foundation::ITypedEventHandler<
                         ABI::Windows::Graphics::Capture::Direct3D11CaptureFramePool*, IInspectable*>)) {
      *ppv = this;
      AddRef();
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }

  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG n = --ref_;
    if (n == 0) delete this;
    return n;
  }

  HRESULT STDMETHODCALLTYPE Invoke(ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool*,
                                   IInspectable*) override {
    if (sig_) {
      std::scoped_lock lk(sig_->mu);
      sig_->arrived = true;
      sig_->cv.notify_all();
    }
    return S_OK;
  }

private:
  std::atomic<ULONG> ref_{1};
  std::shared_ptr<Signal> sig_;
};

// PrintWindow / BitBlt 兜底截屏（仅当 WGC 不可用或受限时触发）
Result<std::vector<uint8_t>> captureViaPrintWindow(HWND hwnd, int w, int h, std::string& out_method) {
  HDC hdc_screen = GetDC(nullptr);
  if (!hdc_screen) return Error::make(ErrorDomain::Internal, "CAPTURE_FAILED", "GetDC failed");
  HDC hdc_mem = CreateCompatibleDC(hdc_screen);
  HBITMAP hbm = hdc_mem ? CreateCompatibleBitmap(hdc_screen, w, h) : nullptr;
  if (!hdc_mem || !hbm) {
    if (hbm) DeleteObject(hbm);
    if (hdc_mem) DeleteDC(hdc_mem);
    ReleaseDC(nullptr, hdc_screen);
    return Error::make(ErrorDomain::Internal, "CAPTURE_FAILED", "Failed to create GDI capture surface");
  }
  HGDIOBJ old = SelectObject(hdc_mem, hbm);
  bool captured = (PrintWindow(hwnd, hdc_mem, PW_RENDERFULLCONTENT) != FALSE);
  out_method = "print_window";
  if (!captured) {
    RECT rc{};
    GetWindowRect(hwnd, &rc);
    captured = (BitBlt(hdc_mem, 0, 0, w, h, hdc_screen, rc.left, rc.top, SRCCOPY) != FALSE);
    out_method = "bitblt";
  }

  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = w;
  bi.bmiHeader.biHeight = -h;  // top-down
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 24;
  bi.bmiHeader.biCompression = BI_RGB;
  const size_t stride = ((static_cast<size_t>(w) * 3u + 3u) & ~3u);
  std::vector<uint8_t> bgr(stride * static_cast<size_t>(h));
  const int rows = captured ? GetDIBits(hdc_mem, hbm, 0, static_cast<UINT>(h), bgr.data(), &bi, DIB_RGB_COLORS) : 0;

  SelectObject(hdc_mem, old);
  DeleteObject(hbm);
  DeleteDC(hdc_mem);
  ReleaseDC(nullptr, hdc_screen);

  if (rows <= 0) {
    return Error::make(ErrorDomain::Tool, "CAPTURE_FAILED", "PrintWindow/BitBlt failed to read window pixels");
  }
  std::vector<uint8_t> rgb(static_cast<size_t>(w) * static_cast<size_t>(h) * 3u);
  for (int y = 0; y < h; ++y) {
    const uint8_t* src = bgr.data() + static_cast<size_t>(y) * stride;
    uint8_t* dst = rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 3u;
    for (int x = 0; x < w; ++x) {
      dst[x * 3 + 0] = src[x * 3 + 2];
      dst[x * 3 + 1] = src[x * 3 + 1];
      dst[x * 3 + 2] = src[x * 3 + 0];
    }
  }
  auto png = encodeRgbToPng(rgb.data(), w, h);
  if (png.empty()) return Error::make(ErrorDomain::Internal, "CAPTURE_FAILED", "PNG encoding failed");
  return png;
}

#endif

}  // namespace

struct CuaCaptureEngine::Impl {
#ifdef _WIN32
  std::mutex mu;
  ID3D11Device* d3d_dev = nullptr;
  ID3D11DeviceContext* d3d_ctx = nullptr;
  ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice* winrt_dev = nullptr;
  std::chrono::steady_clock::time_point wgc_cooldown_until{};

  ~Impl() { releaseDevice(); }

  void releaseDevice() {
    if (winrt_dev) { winrt_dev->Release(); winrt_dev = nullptr; }
    if (d3d_ctx) { d3d_ctx->Release(); d3d_ctx = nullptr; }
    if (d3d_dev) { d3d_dev->Release(); d3d_dev = nullptr; }
  }

  bool ensureD3dDevice() {
    if (d3d_dev && FAILED(d3d_dev->GetDeviceRemovedReason())) {
      releaseDevice();
    }
    if (d3d_dev && d3d_ctx && winrt_dev) return true;
    releaseDevice();

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   nullptr, 0, D3D11_SDK_VERSION, &d3d_dev, &fl, &d3d_ctx);
    if (FAILED(hr) || !d3d_dev) {
      hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags,
                             nullptr, 0, D3D11_SDK_VERSION, &d3d_dev, &fl, &d3d_ctx);
    }
    if (FAILED(hr) || !d3d_dev || !d3d_ctx) {
      releaseDevice();
      return false;
    }

    IDXGIDevice* dxgi_dev = nullptr;
    if (FAILED(d3d_dev->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || !dxgi_dev) {
      releaseDevice();
      return false;
    }
    IInspectable* insp = nullptr;
    hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_dev, &insp);
    dxgi_dev->Release();
    if (FAILED(hr) || !insp) {
      releaseDevice();
      return false;
    }
    hr = insp->QueryInterface(IID_PPV_ARGS(&winrt_dev));
    insp->Release();
    if (FAILED(hr) || !winrt_dev) {
      releaseDevice();
      return false;
    }
    return true;
  }

  // 原生 WinRT WGC 单窗口采集（CreateFreeThreaded，无需 DispatcherQueue，自动隐藏鼠标光标）
  Result<std::vector<uint8_t>> captureViaWgc(HWND hwnd, int& out_w, int& out_h, int64_t timeout_ms, std::stop_token stop) {
    using namespace ABI::Windows::Graphics;
    using namespace ABI::Windows::Graphics::Capture;
    using namespace ABI::Windows::Graphics::DirectX;
    using namespace ABI::Windows::Graphics::DirectX::Direct3D11;

    const HRESULT ro_hr = RoInitialize(RO_INIT_MULTITHREADED);
    const bool ro_owned = (ro_hr == S_OK || ro_hr == S_FALSE);
    struct RoGuard { bool own; ~RoGuard() { if (own) RoUninitialize(); } } ro_guard{ro_owned};

    if (!ensureD3dDevice()) {
      return Error::make(ErrorDomain::Internal, "WGC_UNAVAILABLE", "Failed to create D3D11/WinRT capture device");
    }

    // 1) 通过 IGraphicsCaptureItemInterop 为目标 HWND 创建捕获项
    HSTRING item_cls = nullptr;
    const wchar_t* const kItemCls = RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem;
    if (FAILED(WindowsCreateString(kItemCls, static_cast<UINT32>(std::wcslen(kItemCls)), &item_cls))) {
      return Error::make(ErrorDomain::Internal, "WGC_UNAVAILABLE", "WindowsCreateString failed");
    }
    IGraphicsCaptureItemInterop* interop = nullptr;
    HRESULT hr = RoGetActivationFactory(item_cls, IID_PPV_ARGS(&interop));
    WindowsDeleteString(item_cls);
    if (FAILED(hr) || !interop) {
      return Error::make(ErrorDomain::Internal, "WGC_UNAVAILABLE", "WGC interop factory unavailable");
    }
    IGraphicsCaptureItem* item = nullptr;
    hr = interop->CreateForWindow(hwnd, IID_PPV_ARGS(&item));
    interop->Release();
    if (FAILED(hr) || !item) {
      return Error::make(ErrorDomain::Tool, "WGC_ITEM_FAILED", "CreateForWindow failed");
    }
    struct ItemGuard { IGraphicsCaptureItem* p; ~ItemGuard() { if (p) p->Release(); } } item_g{item};

    SizeInt32 sz{};
    if (FAILED(item->get_Size(&sz)) || sz.Width <= 0 || sz.Height <= 0) {
      return Error::make(ErrorDomain::Tool, "WGC_EMPTY_SIZE", "WGC capture item size is empty");
    }

    // 2) 创建 CreateFreeThreaded 帧池与捕获会话
    HSTRING pool_cls = nullptr;
    const wchar_t* const kPoolCls = RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool;
    if (FAILED(WindowsCreateString(kPoolCls, static_cast<UINT32>(std::wcslen(kPoolCls)), &pool_cls))) {
      return Error::make(ErrorDomain::Internal, "WGC_UNAVAILABLE", "WindowsCreateString failed");
    }
    IDirect3D11CaptureFramePoolStatics2* pool_statics = nullptr;
    hr = RoGetActivationFactory(pool_cls, IID_PPV_ARGS(&pool_statics));
    WindowsDeleteString(pool_cls);
    if (FAILED(hr) || !pool_statics) {
      return Error::make(ErrorDomain::Internal, "WGC_UNAVAILABLE", "WGC CreateFreeThreaded unavailable");
    }
    IDirect3D11CaptureFramePool* pool = nullptr;
    hr = pool_statics->CreateFreeThreaded(
        winrt_dev, DirectXPixelFormat_B8G8R8A8UIntNormalized, 1, sz, &pool);
    pool_statics->Release();
    if (FAILED(hr) || !pool) {
      return Error::make(ErrorDomain::Internal, "WGC_POOL_FAILED", "Failed to create WGC frame pool");
    }
    struct PoolGuard {
      IDirect3D11CaptureFramePool* p;
      ~PoolGuard() {
        if (p) {
          ABI::Windows::Foundation::IClosable* cl = nullptr;
          if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&cl))) && cl) { cl->Close(); cl->Release(); }
          p->Release();
        }
      }
    } pool_g{pool};

    IGraphicsCaptureSession* session = nullptr;
    if (FAILED(pool->CreateCaptureSession(item, &session)) || !session) {
      return Error::make(ErrorDomain::Internal, "WGC_SESSION_FAILED", "Failed to create WGC session");
    }
    struct SessionGuard {
      IGraphicsCaptureSession* p;
      ~SessionGuard() {
        if (p) {
          ABI::Windows::Foundation::IClosable* cl = nullptr;
          if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&cl))) && cl) { cl->Close(); cl->Release(); }
          p->Release();
        }
      }
    } sess_g{session};

    // 关闭鼠标指针与边框高亮（若当前 Win10/11 版本支持）
    IGraphicsCaptureSession2* sess2 = nullptr;
    if (SUCCEEDED(session->QueryInterface(IID_PPV_ARGS(&sess2))) && sess2) {
      sess2->put_IsCursorCaptureEnabled(FALSE);
      sess2->Release();
    }
    IGraphicsCaptureSession3* sess3 = nullptr;
    if (SUCCEEDED(session->QueryInterface(IID_PPV_ARGS(&sess3))) && sess3) {
      sess3->put_IsBorderRequired(FALSE);
      sess3->Release();
    }

    auto sig = std::make_shared<WgcFrameHandler::Signal>();
    auto* handler = new WgcFrameHandler(sig);
    EventRegistrationToken tok{};
    hr = pool->add_FrameArrived(handler, &tok);
    handler->Release();
    if (FAILED(hr)) {
      return Error::make(ErrorDomain::Internal, "WGC_EVENT_FAILED", "add_FrameArrived failed");
    }
    if (FAILED(session->StartCapture())) {
      pool->remove_FrameArrived(tok);
      return Error::make(ErrorDomain::Tool, "WGC_START_FAILED", "StartCapture failed");
    }

    // 3) 等待首帧到达（支持 stop_token 立即中断）
    {
      std::stop_callback scb(stop, [sig]() {
        std::scoped_lock lk(sig->mu);
        sig->cv.notify_all();
      });
      const auto deadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(std::clamp<int64_t>(timeout_ms, 500, 10'000));
      std::unique_lock lk(sig->mu);
      while (!sig->arrived && !stop.stop_requested()) {
        if (sig->cv.wait_until(lk, deadline) == std::cv_status::timeout) break;
      }
    }
    pool->remove_FrameArrived(tok);
    if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Screenshot cancelled");

    IDirect3D11CaptureFrame* frame = nullptr;
    if (FAILED(pool->TryGetNextFrame(&frame)) || !frame) {
      return Error::make(ErrorDomain::Tool, "WGC_TIMEOUT", "Timed out waiting for WGC frame");
    }
    struct FrameGuard {
      IDirect3D11CaptureFrame* p;
      ~FrameGuard() {
        if (p) {
          ABI::Windows::Foundation::IClosable* cl = nullptr;
          if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&cl))) && cl) { cl->Close(); cl->Release(); }
          p->Release();
        }
      }
    } frame_g{frame};

    IDirect3DSurface* surf = nullptr;
    if (FAILED(frame->get_Surface(&surf)) || !surf) {
      return Error::make(ErrorDomain::Internal, "WGC_SURFACE_FAILED", "get_Surface failed");
    }
    Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess* access = nullptr;
    hr = surf->QueryInterface(IID_PPV_ARGS(&access));
    surf->Release();
    if (FAILED(hr) || !access) {
      return Error::make(ErrorDomain::Internal, "WGC_ACCESS_FAILED", "IDirect3DDxgiInterfaceAccess unavailable");
    }
    ID3D11Texture2D* tex = nullptr;
    hr = access->GetInterface(IID_PPV_ARGS(&tex));
    access->Release();
    if (FAILED(hr) || !tex) {
      return Error::make(ErrorDomain::Internal, "WGC_TEX_FAILED", "GetInterface(ID3D11Texture2D) failed");
    }

    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    D3D11_TEXTURE2D_DESC stage_desc = desc;
    stage_desc.Usage = D3D11_USAGE_STAGING;
    stage_desc.BindFlags = 0;
    stage_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    stage_desc.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    hr = d3d_dev->CreateTexture2D(&stage_desc, nullptr, &staging);
    if (FAILED(hr) || !staging) {
      tex->Release();
      return Error::make(ErrorDomain::Internal, "WGC_STAGING_FAILED", "CreateTexture2D staging failed");
    }
    d3d_ctx->CopyResource(staging, tex);
    tex->Release();

    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = d3d_ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
      staging->Release();
      return Error::make(ErrorDomain::Internal, "WGC_MAP_FAILED", "D3D11 Map failed");
    }

    const int fw = static_cast<int>(desc.Width);
    const int fh = static_cast<int>(desc.Height);
    std::vector<uint8_t> rgb(static_cast<size_t>(fw) * static_cast<size_t>(fh) * 3u);
    const auto* base = static_cast<const uint8_t*>(mapped.pData);
    for (int y = 0; y < fh; ++y) {
      const uint8_t* src = base + static_cast<size_t>(y) * mapped.RowPitch;
      uint8_t* dst = rgb.data() + static_cast<size_t>(y) * static_cast<size_t>(fw) * 3u;
      for (int x = 0; x < fw; ++x) {
        dst[x * 3 + 0] = src[x * 4 + 2];
        dst[x * 3 + 1] = src[x * 4 + 1];
        dst[x * 3 + 2] = src[x * 4 + 0];
      }
    }
    d3d_ctx->Unmap(staging, 0);
    staging->Release();

    out_w = fw;
    out_h = fh;
    auto png = encodeRgbToPng(rgb.data(), fw, fh);
    if (d3d_ctx) d3d_ctx->Flush();
    if (png.empty()) return Error::make(ErrorDomain::Internal, "CAPTURE_FAILED", "PNG encoding failed");
    return png;
  }
#endif
};

CuaCaptureEngine::CuaCaptureEngine() : impl_(std::make_unique<Impl>()) {}
CuaCaptureEngine::~CuaCaptureEngine() = default;

Result<CuaCapturedImage> CuaCaptureEngine::captureWindow(const CuaWindowInfo& win,
                                                         const std::filesystem::path& dsh_home,
                                                         int64_t timeout_ms,
                                                         std::stop_token stop) {
#ifdef _WIN32
  if (auto desk = requireInteractiveDesktop(); !desk) return desk.error();
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  if (!IsWindow(hwnd) || !IsWindowVisible(hwnd)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_NOT_FOUND", "Target window no longer exists or is hidden");
  }
  if (IsIconic(hwnd)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_MINIMIZED",
                       "Target window is minimized; call show or activate before screenshot");
  }

  WinMetrics before{};
  if (!readWindowMetrics(hwnd, before)) {
    return Error::make(ErrorDomain::Tool, "WINDOW_MINIMIZED", "Target window has empty bounds");
  }

  std::vector<uint8_t> raw_png;
  int raw_w = before.width;
  int raw_h = before.height;
  std::string method = "wgc";

  {
    std::scoped_lock lk(impl_->mu);
    const auto now = std::chrono::steady_clock::now();
    bool got_wgc = false;
    if (now >= impl_->wgc_cooldown_until) {
      // 活跃桌面下 WGC 首帧通常 16~40ms 返回；上限收敛至 800ms，避免非合成场景长时间阻塞回退
      auto wgc_res = impl_->captureViaWgc(hwnd, raw_w, raw_h, std::min<int64_t>(timeout_ms, 800), stop);
      if (wgc_res) {
        raw_png = std::move(*wgc_res);
        got_wgc = true;
      } else if (stop.stop_requested()) {
        return wgc_res.error();
      } else if (wgc_res.error().code != "WINDOW_MINIMIZED") {
        // WGC 无法在当前桌面/窗口合成时进入 10 秒冷却期，直接走 PrintWindow 避免重复创建失败帧池及内核句柄开销
        impl_->wgc_cooldown_until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      }
    }
    if (!got_wgc) {
      auto pw_res = captureViaPrintWindow(hwnd, before.width, before.height, method);
      if (!pw_res) return pw_res.error();
      raw_png = std::move(*pw_res);
      raw_w = before.width;
      raw_h = before.height;
    }
  }

  // 采集后复核窗口尺寸与 DPI，防止拖拽缩放瞬间产生失真坐标帧
  WinMetrics after{};
  if (!readWindowMetrics(hwnd, after) || after.width != before.width || after.height != before.height ||
      after.dpi != before.dpi) {
    return Error::make(ErrorDomain::Tool, "WINDOW_CHANGED",
                       "Window size or DPI changed during capture; retry screenshot");
  }

  // 按模型视觉预算立即归一化，保证回传给模型的最终像素宽高与坐标映射帧 1:1 对齐
  const std::string raw_hash = crypto::sha256Hex(
      std::string_view(reinterpret_cast<const char*>(raw_png.data()), raw_png.size()));
  auto norm = llm::normalizeDeepSeekRequestImage(raw_hash, raw_png, dsh_home);
  if (!norm) return norm.error();

  CuaCapturedImage out;
  out.bytes = std::move(norm->bytes);
  out.media_type = std::move(norm->media_type);
  out.width = norm->width;
  out.height = norm->height;
  out.raw_width = raw_w;
  out.raw_height = raw_h;
  out.capture_method = std::move(method);
  out.window = win;
  out.window.left = after.left;
  out.window.top = after.top;
  out.window.width = after.width;
  out.window.height = after.height;
  out.window.dpi = after.dpi;
  return out;
#else
  (void)win; (void)dsh_home; (void)timeout_ms; (void)stop;
  return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required");
#endif
}

}  // namespace dsh::plugin::cua
