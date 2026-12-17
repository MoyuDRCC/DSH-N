#include "plugin/desktop/cua/cua_wgc_stream.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <d3d11.h>
#  include <d3d11_4.h>
#  include <dxgi1_2.h>
#  include <roapi.h>
#  include <winstring.h>
#  include <windows.graphics.capture.h>
#  include <windows.graphics.capture.interop.h>
#  include <windows.graphics.directx.direct3d11.h>
#  include <windows.graphics.directx.direct3d11.interop.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

constexpr size_t kMaxWgcStreams = 4;
constexpr int64_t kStreamIdleExpireMs = 15'000;
constexpr int64_t kCooldownMs = 2000;
constexpr int64_t kMinUpdateInterval100Ns = 660'000;  // 66ms (~15fps)

int64_t steadyNowMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

bool isDeviceLostHr(HRESULT hr) noexcept {
  return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
         hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

// 本地 ABI 接口声明：兼容 22H2/23H2 SDK 编译并在 Win11 24H2+ 运行时探测 MinUpdateInterval 与 IncludeSecondaryWindows
MIDL_INTERFACE("67c0ea62-1f85-5061-925a-239be0ac09cb")
IWgcSession5Abi : public IInspectable {
public:
  virtual HRESULT STDMETHODCALLTYPE get_MinUpdateInterval(ABI::Windows::Foundation::TimeSpan* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_MinUpdateInterval(ABI::Windows::Foundation::TimeSpan value) = 0;
};

MIDL_INTERFACE("d7419236-be20-5e9f-bcd6-c4e98fd6afdc")
IWgcSession6Abi : public IInspectable {
public:
  virtual HRESULT STDMETHODCALLTYPE get_IncludeSecondaryWindows(boolean* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_IncludeSecondaryWindows(boolean value) = 0;
};

template <typename T>
void safeCloseAndRelease(T*& p) noexcept {
  if (!p) return;
  ABI::Windows::Foundation::IClosable* cl = nullptr;
  if (SUCCEEDED(p->QueryInterface(IID_PPV_ARGS(&cl))) && cl) {
    cl->Close();
    cl->Release();
  }
  p->Release();
  p = nullptr;
}

template <typename T>
void safeRelease(T*& p) noexcept {
  if (!p) return;
  p->Release();
  p = nullptr;
}

uint64_t hashBgra2048(const uint8_t* data, int w, int h, size_t row_pitch) noexcept {
  const size_t total = static_cast<size_t>(w) * static_cast<size_t>(h);
  const size_t step = std::max<size_t>(1u, total / 2048u);
  uint64_t hash = 14695981039346656037ULL;
  hash ^= static_cast<uint64_t>(w) ^ (static_cast<uint64_t>(h) << 16);
  for (size_t idx = 0; idx < total; idx += step) {
    const int y = static_cast<int>(idx / static_cast<size_t>(w));
    const int x = static_cast<int>(idx % static_cast<size_t>(w));
    const uint8_t* p = data + static_cast<size_t>(y) * row_pitch + static_cast<size_t>(x) * 4u;
    const uint32_t v = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                       (static_cast<uint32_t>(p[2]) << 16);
    hash ^= v;
    hash *= 1099511628211ULL;
  }
  return hash;
}

// 轻量双线性 CPU 降采样回退（当显卡不支持 ID3D11VideoDevice 或处于 WARP 模式时无缝接管）
void downsampleBgraBilinear(const uint8_t* src,
                            int sw,
                            int sh,
                            size_t src_pitch,
                            int dw,
                            int dh,
                            std::vector<uint8_t>& dst_bgra) {
  dst_bgra.resize(static_cast<size_t>(dw) * static_cast<size_t>(dh) * 4u);
  const float scale_x = static_cast<float>(sw) / static_cast<float>(dw);
  const float scale_y = static_cast<float>(sh) / static_cast<float>(dh);
  for (int y = 0; y < dh; ++y) {
    const float fy = std::clamp((static_cast<float>(y) + 0.5f) * scale_y - 0.5f, 0.f, static_cast<float>(sh - 1));
    const int y0 = static_cast<int>(fy);
    const int y1 = std::min(sh - 1, y0 + 1);
    const uint32_t wy1 = static_cast<uint32_t>(std::lround((fy - static_cast<float>(y0)) * 256.f));
    const uint32_t wy0 = 256u - wy1;
    const uint8_t* row0 = src + static_cast<size_t>(y0) * src_pitch;
    const uint8_t* row1 = src + static_cast<size_t>(y1) * src_pitch;
    uint8_t* dst = dst_bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(dw) * 4u;
    for (int x = 0; x < dw; ++x) {
      const float fx = std::clamp((static_cast<float>(x) + 0.5f) * scale_x - 0.5f, 0.f, static_cast<float>(sw - 1));
      const int x0 = static_cast<int>(fx);
      const int x1 = std::min(sw - 1, x0 + 1);
      const uint32_t wx1 = static_cast<uint32_t>(std::lround((fx - static_cast<float>(x0)) * 256.f));
      const uint32_t wx0 = 256u - wx1;
      const uint8_t* p00 = row0 + static_cast<size_t>(x0) * 4u;
      const uint8_t* p10 = row0 + static_cast<size_t>(x1) * 4u;
      const uint8_t* p01 = row1 + static_cast<size_t>(x0) * 4u;
      const uint8_t* p11 = row1 + static_cast<size_t>(x1) * 4u;
      for (int c = 0; c < 3; ++c) {
        const uint32_t top = p00[c] * wx0 + p10[c] * wx1;
        const uint32_t bot = p01[c] * wx0 + p11[c] * wx1;
        dst[x * 4 + c] = static_cast<uint8_t>((top * wy0 + bot * wy1 + 32768u) >> 16);
      }
      dst[x * 4 + 3] = 255;
    }
  }
}

struct WindowStream {
  uintptr_t hwnd_val = 0;
  ABI::Windows::Graphics::Capture::IGraphicsCaptureItem* item = nullptr;
  ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePool* pool = nullptr;
  ABI::Windows::Graphics::Capture::IGraphicsCaptureSession* session = nullptr;
  int pool_w = 0;
  int pool_h = 0;
  int last_dst_w = 0;
  int last_dst_h = 0;
  bool has_emitted = false;
  int64_t created_ms = 0;
  int64_t last_used_ms = 0;

  ~WindowStream() { close(); }

  void close() noexcept {
    safeCloseAndRelease(session);
    safeCloseAndRelease(pool);
    safeRelease(item);
    pool_w = 0;
    pool_h = 0;
  }
};

}  // namespace

struct CuaWgcStreamManager::Impl {
  std::mutex mu;
  bool shut_down = false;
  CO_MTA_USAGE_COOKIE mta_cookie = nullptr;
  ID3D11Device* d3d_dev = nullptr;
  ID3D11DeviceContext* d3d_ctx = nullptr;
  ID3D11VideoDevice* vid_dev = nullptr;
  ID3D11VideoContext* vid_ctx = nullptr;
  ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice* winrt_dev = nullptr;
  bool device_is_warp = false;
  bool video_proc_disabled = false;

  // 复用的 VideoProcessor 与缩放输出/读回缓冲（尺寸变更时按需重建）
  ID3D11VideoProcessorEnumerator* vp_enum = nullptr;
  ID3D11VideoProcessor* vp = nullptr;
  ID3D11Texture2D* scaled_gpu_tex = nullptr;
  ID3D11VideoProcessorOutputView* vp_out_view = nullptr;
  ID3D11Texture2D* scaled_staging_tex = nullptr;
  int vp_src_w = 0, vp_src_h = 0;
  int vp_dst_w = 0, vp_dst_h = 0;

  // 回退路径复用的整帧 Staging 纹理
  ID3D11Texture2D* fallback_staging_tex = nullptr;
  int fb_w = 0, fb_h = 0;
  std::vector<uint8_t> fb_bgra_scratch;

  std::unordered_map<uintptr_t, std::unique_ptr<WindowStream>> streams;
  std::unordered_map<uintptr_t, int64_t> cooldown_until_ms;

  Impl() { (void)CoIncrementMTAUsage(&mta_cookie); }

  ~Impl() {
    releaseAllLocked();
    if (mta_cookie) {
      (void)CoDecrementMTAUsage(mta_cookie);
      mta_cookie = nullptr;
    }
  }

  void releaseVideoTargetsLocked() noexcept {
    safeRelease(vp_out_view);
    safeRelease(scaled_gpu_tex);
    safeRelease(scaled_staging_tex);
    safeRelease(vp);
    safeRelease(vp_enum);
    vp_src_w = vp_src_h = vp_dst_w = vp_dst_h = 0;
  }

  void releaseFallbackStagingLocked() noexcept {
    safeRelease(fallback_staging_tex);
    fb_w = fb_h = 0;
  }

  void releaseAllLocked() noexcept {
    streams.clear();
    releaseVideoTargetsLocked();
    releaseFallbackStagingLocked();
    safeRelease(winrt_dev);
    safeRelease(vid_ctx);
    safeRelease(vid_dev);
    safeRelease(d3d_ctx);
    safeRelease(d3d_dev);
    device_is_warp = false;
    video_proc_disabled = false;
  }

  bool ensureDeviceLocked() {
    if (d3d_dev && FAILED(d3d_dev->GetDeviceRemovedReason())) {
      releaseAllLocked();
    }
    if (d3d_dev && d3d_ctx && winrt_dev) return true;
    releaseAllLocked();

    D3D_FEATURE_LEVEL fl{};
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   nullptr, 0, D3D11_SDK_VERSION, &d3d_dev, &fl, &d3d_ctx);
    if (FAILED(hr) || !d3d_dev) {
      flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
      hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                             nullptr, 0, D3D11_SDK_VERSION, &d3d_dev, &fl, &d3d_ctx);
    }
    if (FAILED(hr) || !d3d_dev) {
      device_is_warp = true;
      hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                             nullptr, 0, D3D11_SDK_VERSION, &d3d_dev, &fl, &d3d_ctx);
    }
    if (FAILED(hr) || !d3d_dev || !d3d_ctx) {
      releaseAllLocked();
      return false;
    }

    // 启用 D3D11 多线程保护，防止 WGC 内部工作线程与采集线程并发访问设备上下文
    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(d3d_dev->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
      mt->SetMultithreadProtected(TRUE);
      mt->Release();
    }

    if (!device_is_warp) {
      if (FAILED(d3d_dev->QueryInterface(IID_PPV_ARGS(&vid_dev))) ||
          FAILED(d3d_ctx->QueryInterface(IID_PPV_ARGS(&vid_ctx)))) {
        safeRelease(vid_ctx);
        safeRelease(vid_dev);
        video_proc_disabled = true;
      }
    } else {
      video_proc_disabled = true;
    }

    IDXGIDevice* dxgi_dev = nullptr;
    if (FAILED(d3d_dev->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || !dxgi_dev) {
      releaseAllLocked();
      return false;
    }
    IInspectable* insp = nullptr;
    hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_dev, &insp);
    dxgi_dev->Release();
    if (FAILED(hr) || !insp) {
      releaseAllLocked();
      return false;
    }
    hr = insp->QueryInterface(IID_PPV_ARGS(&winrt_dev));
    insp->Release();
    if (FAILED(hr) || !winrt_dev) {
      releaseAllLocked();
      return false;
    }
    return true;
  }

  void pruneIdleStreamsLocked(int64_t now_ms) {
    for (auto it = streams.begin(); it != streams.end();) {
      HWND h = reinterpret_cast<HWND>(it->first);
      if (!IsWindow(h) || (now_ms - it->second->last_used_ms) > kStreamIdleExpireMs) {
        it = streams.erase(it);
      } else {
        ++it;
      }
    }
    while (streams.size() >= kMaxWgcStreams) {
      auto oldest = streams.begin();
      for (auto it = streams.begin(); it != streams.end(); ++it) {
        if (it->second->last_used_ms < oldest->second->last_used_ms) oldest = it;
      }
      streams.erase(oldest);
    }
  }

  WindowStream* ensureStreamLocked(uintptr_t hwnd_val, int64_t now_ms) {
    using namespace ABI::Windows::Graphics;
    using namespace ABI::Windows::Graphics::Capture;
    using namespace ABI::Windows::Graphics::DirectX;

    if (auto it = streams.find(hwnd_val); it != streams.end()) {
      it->second->last_used_ms = now_ms;
      return it->second.get();
    }
    if (auto cit = cooldown_until_ms.find(hwnd_val); cit != cooldown_until_ms.end() && now_ms < cit->second) {
      return nullptr;
    }
    pruneIdleStreamsLocked(now_ms);

    HWND hwnd = reinterpret_cast<HWND>(hwnd_val);
    HSTRING item_cls = nullptr;
    const wchar_t* const kItemCls = RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem;
    if (FAILED(WindowsCreateString(kItemCls, static_cast<UINT32>(std::wcslen(kItemCls)), &item_cls))) return nullptr;
    IGraphicsCaptureItemInterop* interop = nullptr;
    HRESULT hr = RoGetActivationFactory(item_cls, IID_PPV_ARGS(&interop));
    WindowsDeleteString(item_cls);
    if (FAILED(hr) || !interop) return nullptr;

    auto ws = std::make_unique<WindowStream>();
    ws->hwnd_val = hwnd_val;
    ws->created_ms = now_ms;
    ws->last_used_ms = now_ms;
    hr = interop->CreateForWindow(hwnd, IID_PPV_ARGS(&ws->item));
    interop->Release();
    if (FAILED(hr) || !ws->item) {
      cooldown_until_ms[hwnd_val] = now_ms + kCooldownMs;
      return nullptr;
    }

    SizeInt32 sz{};
    if (FAILED(ws->item->get_Size(&sz)) || sz.Width < 8 || sz.Height < 8) {
      cooldown_until_ms[hwnd_val] = now_ms + kCooldownMs;
      return nullptr;
    }

    HSTRING pool_cls = nullptr;
    const wchar_t* const kPoolCls = RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool;
    if (FAILED(WindowsCreateString(kPoolCls, static_cast<UINT32>(std::wcslen(kPoolCls)), &pool_cls))) return nullptr;
    IDirect3D11CaptureFramePoolStatics2* pool_statics = nullptr;
    hr = RoGetActivationFactory(pool_cls, IID_PPV_ARGS(&pool_statics));
    WindowsDeleteString(pool_cls);
    if (FAILED(hr) || !pool_statics) return nullptr;

    // 3 缓冲自由线程帧池，防止 60fps 应用在 15fps 预览下的帧阻塞
    hr = pool_statics->CreateFreeThreaded(
        winrt_dev, DirectXPixelFormat_B8G8R8A8UIntNormalized, 3, sz, &ws->pool);
    pool_statics->Release();
    if (FAILED(hr) || !ws->pool) {
      if (isDeviceLostHr(hr)) releaseAllLocked();
      cooldown_until_ms[hwnd_val] = now_ms + kCooldownMs;
      return nullptr;
    }
    ws->pool_w = sz.Width;
    ws->pool_h = sz.Height;

    hr = ws->pool->CreateCaptureSession(ws->item, &ws->session);
    if (FAILED(hr) || !ws->session) {
      cooldown_until_ms[hwnd_val] = now_ms + kCooldownMs;
      return nullptr;
    }

    IGraphicsCaptureSession2* s2 = nullptr;
    if (SUCCEEDED(ws->session->QueryInterface(IID_PPV_ARGS(&s2))) && s2) {
      (void)s2->put_IsCursorCaptureEnabled(FALSE);
      s2->Release();
    }
    IGraphicsCaptureSession3* s3 = nullptr;
    if (SUCCEEDED(ws->session->QueryInterface(IID_PPV_ARGS(&s3))) && s3) {
      (void)s3->put_IsBorderRequired(FALSE);
      s3->Release();
    }
    // Win11 24H2+ 本地 ABI 探测：开启 66ms 节流与右键菜单/下拉二级窗口采集
    IWgcSession5Abi* s5 = nullptr;
    if (SUCCEEDED(ws->session->QueryInterface(__uuidof(IWgcSession5Abi), reinterpret_cast<void**>(&s5))) && s5) {
      ABI::Windows::Foundation::TimeSpan ts{kMinUpdateInterval100Ns};
      (void)s5->put_MinUpdateInterval(ts);
      s5->Release();
    }
    IWgcSession6Abi* s6 = nullptr;
    if (SUCCEEDED(ws->session->QueryInterface(__uuidof(IWgcSession6Abi), reinterpret_cast<void**>(&s6))) && s6) {
      (void)s6->put_IncludeSecondaryWindows(TRUE);
      s6->Release();
    }

    hr = ws->session->StartCapture();
    if (FAILED(hr)) {
      if (isDeviceLostHr(hr)) releaseAllLocked();
      cooldown_until_ms[hwnd_val] = now_ms + kCooldownMs;
      return nullptr;
    }

    WindowStream* raw = ws.get();
    streams.emplace(hwnd_val, std::move(ws));
    return raw;
  }

  // 零 Shader 硬件 GPU 缩放（ID3D11VideoProcessorBlt）-> 小尺寸 Staging 纹理读回
  bool scaleWithVideoProcessorLocked(ID3D11Texture2D* src_tex,
                                     int src_w,
                                     int src_h,
                                     int dst_w,
                                     int dst_h,
                                     uint64_t prev_hash,
                                     bool force_convert,
                                     CuaCastFrameRgba& out,
                                     bool& out_device_lost) {
    if (video_proc_disabled || !vid_dev || !vid_ctx) return false;
    if (!vp || !vp_enum || !scaled_gpu_tex || !vp_out_view || !scaled_staging_tex ||
        vp_src_w != src_w || vp_src_h != src_h || vp_dst_w != dst_w || vp_dst_h != dst_h) {
      releaseVideoTargetsLocked();

      D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc{};
      cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
      cdesc.InputWidth = static_cast<UINT>(src_w);
      cdesc.InputHeight = static_cast<UINT>(src_h);
      cdesc.OutputWidth = static_cast<UINT>(dst_w);
      cdesc.OutputHeight = static_cast<UINT>(dst_h);
      cdesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

      HRESULT hr = vid_dev->CreateVideoProcessorEnumerator(&cdesc, &vp_enum);
      if (FAILED(hr) || !vp_enum) {
        if (isDeviceLostHr(hr)) out_device_lost = true;
        else video_proc_disabled = true;
        return false;
      }
      hr = vid_dev->CreateVideoProcessor(vp_enum, 0, &vp);
      if (FAILED(hr) || !vp) {
        if (isDeviceLostHr(hr)) out_device_lost = true;
        else video_proc_disabled = true;
        releaseVideoTargetsLocked();
        return false;
      }

      D3D11_TEXTURE2D_DESC td{};
      td.Width = static_cast<UINT>(dst_w);
      td.Height = static_cast<UINT>(dst_h);
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = D3D11_BIND_RENDER_TARGET;
      hr = d3d_dev->CreateTexture2D(&td, nullptr, &scaled_gpu_tex);
      if (FAILED(hr) || !scaled_gpu_tex) {
        if (isDeviceLostHr(hr)) out_device_lost = true;
        releaseVideoTargetsLocked();
        return false;
      }

      D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
      ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
      ovd.Texture2D.MipSlice = 0;
      hr = vid_dev->CreateVideoProcessorOutputView(scaled_gpu_tex, vp_enum, &ovd, &vp_out_view);
      if (FAILED(hr) || !vp_out_view) {
        if (isDeviceLostHr(hr)) out_device_lost = true;
        else video_proc_disabled = true;
        releaseVideoTargetsLocked();
        return false;
      }

      D3D11_TEXTURE2D_DESC sd = td;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.BindFlags = 0;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      hr = d3d_dev->CreateTexture2D(&sd, nullptr, &scaled_staging_tex);
      if (FAILED(hr) || !scaled_staging_tex) {
        if (isDeviceLostHr(hr)) out_device_lost = true;
        releaseVideoTargetsLocked();
        return false;
      }
      vp_src_w = src_w;
      vp_src_h = src_h;
      vp_dst_w = dst_w;
      vp_dst_h = dst_h;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.FourCC = 0;
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ivd.Texture2D.MipSlice = 0;
    ivd.Texture2D.ArraySlice = 0;
    ID3D11VideoProcessorInputView* in_view = nullptr;
    HRESULT hr = vid_dev->CreateVideoProcessorInputView(src_tex, vp_enum, &ivd, &in_view);
    if (FAILED(hr) || !in_view) {
      if (isDeviceLostHr(hr)) out_device_lost = true;
      else video_proc_disabled = true;
      return false;
    }

    RECT src_rc{0, 0, src_w, src_h};
    RECT dst_rc{0, 0, dst_w, dst_h};
    vid_ctx->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    vid_ctx->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &src_rc);
    vid_ctx->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &dst_rc);
    vid_ctx->VideoProcessorSetOutputTargetRect(vp, TRUE, &dst_rc);

    D3D11_VIDEO_PROCESSOR_STREAM st{};
    st.Enable = TRUE;
    st.pInputSurface = in_view;
    hr = vid_ctx->VideoProcessorBlt(vp, vp_out_view, 0, 1, &st);
    in_view->Release();
    if (FAILED(hr)) {
      if (isDeviceLostHr(hr)) out_device_lost = true;
      else video_proc_disabled = true;
      return false;
    }

    d3d_ctx->CopyResource(scaled_staging_tex, scaled_gpu_tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = d3d_ctx->Map(scaled_staging_tex, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
      if (isDeviceLostHr(hr)) out_device_lost = true;
      return false;
    }

    const auto* base = static_cast<const uint8_t*>(mapped.pData);
    const uint64_t h = hashBgra2048(base, dst_w, dst_h, mapped.RowPitch);
    out.width = dst_w;
    out.height = dst_h;
    out.hash = h;
    if (!force_convert && h == prev_hash) {
      out.changed = false;
      d3d_ctx->Unmap(scaled_staging_tex, 0);
      return true;
    }
    out.changed = true;
    out.rgba.resize(static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u);
    for (int y = 0; y < dst_h; ++y) {
      const uint8_t* sp = base + static_cast<size_t>(y) * mapped.RowPitch;
      uint8_t* dp = out.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_w) * 4u;
      for (int x = 0; x < dst_w; ++x) {
        dp[x * 4 + 0] = sp[x * 4 + 2];
        dp[x * 4 + 1] = sp[x * 4 + 1];
        dp[x * 4 + 2] = sp[x * 4 + 0];
        dp[x * 4 + 3] = 255;
      }
    }
    d3d_ctx->Unmap(scaled_staging_tex, 0);
    return true;
  }

  // 双线性 CPU 回退读回（当硬件 VideoProcessor 不可用时保证 WGC 仍可捕获硬件加速窗口）
  bool scaleWithStagingBilinearLocked(ID3D11Texture2D* src_tex,
                                      int src_w,
                                      int src_h,
                                      int dst_w,
                                      int dst_h,
                                      uint64_t prev_hash,
                                      bool force_convert,
                                      CuaCastFrameRgba& out,
                                      bool& out_device_lost) {
    D3D11_TEXTURE2D_DESC desc{};
    src_tex->GetDesc(&desc);
    if (!fallback_staging_tex || fb_w != static_cast<int>(desc.Width) || fb_h != static_cast<int>(desc.Height)) {
      releaseFallbackStagingLocked();
      D3D11_TEXTURE2D_DESC sd = desc;
      sd.Usage = D3D11_USAGE_STAGING;
      sd.BindFlags = 0;
      sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      sd.MiscFlags = 0;
      HRESULT hr = d3d_dev->CreateTexture2D(&sd, nullptr, &fallback_staging_tex);
      if (FAILED(hr) || !fallback_staging_tex) {
        if (isDeviceLostHr(hr)) out_device_lost = true;
        return false;
      }
      fb_w = static_cast<int>(desc.Width);
      fb_h = static_cast<int>(desc.Height);
    }

    d3d_ctx->CopyResource(fallback_staging_tex, src_tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    HRESULT hr = d3d_ctx->Map(fallback_staging_tex, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
      if (isDeviceLostHr(hr)) out_device_lost = true;
      return false;
    }

    const auto* base = static_cast<const uint8_t*>(mapped.pData);
    const int eff_sw = std::min(src_w, fb_w);
    const int eff_sh = std::min(src_h, fb_h);
    downsampleBgraBilinear(base, eff_sw, eff_sh, mapped.RowPitch, dst_w, dst_h, fb_bgra_scratch);
    d3d_ctx->Unmap(fallback_staging_tex, 0);

    const uint64_t h = hashBgra2048(fb_bgra_scratch.data(), dst_w, dst_h, static_cast<size_t>(dst_w) * 4u);
    out.width = dst_w;
    out.height = dst_h;
    out.hash = h;
    if (!force_convert && h == prev_hash) {
      out.changed = false;
      return true;
    }
    out.changed = true;
    const size_t px_count = static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h);
    out.rgba.resize(px_count * 4u);
    const uint8_t* sp = fb_bgra_scratch.data();
    uint8_t* dp = out.rgba.data();
    for (size_t i = 0; i < px_count; ++i) {
      dp[i * 4 + 0] = sp[i * 4 + 2];
      dp[i * 4 + 1] = sp[i * 4 + 1];
      dp[i * 4 + 2] = sp[i * 4 + 0];
      dp[i * 4 + 3] = 255;
    }
    return true;
  }
};

CuaWgcStreamManager::CuaWgcStreamManager() : impl_(std::make_unique<Impl>()) {}
CuaWgcStreamManager::~CuaWgcStreamManager() { shutdown(); }

bool CuaWgcStreamManager::grabFrameRgba(uintptr_t target_hwnd,
                                        int max_edge_px,
                                        uint64_t prev_hash,
                                        bool force_convert,
                                        CuaCastFrameRgba& out) {
  if (target_hwnd == 0) return false;
  HWND hwnd = reinterpret_cast<HWND>(target_hwnd);
  if (!IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return false;

  // 依赖 Impl 持有的 CoIncrementMTAUsage 保证 MTA 在整个 WGC 流生命周期内持续存活，避免跨线程释放 WinRT 对象时破坏单元
  std::scoped_lock lk(impl_->mu);
  if (impl_->shut_down) return false;
  const int64_t now_ms = steadyNowMs();
  if (!impl_->ensureDeviceLocked()) return false;

  WindowStream* ws = impl_->ensureStreamLocked(target_hwnd, now_ms);
  if (!ws || !ws->pool) return false;

  // 抽干全部积压帧，只保留最新一帧（消除高帧率应用在 15fps 预览下的延迟堆积）
  using namespace ABI::Windows::Graphics;
  using namespace ABI::Windows::Graphics::Capture;
  using namespace ABI::Windows::Graphics::DirectX;
  using namespace ABI::Windows::Graphics::DirectX::Direct3D11;

  IDirect3D11CaptureFrame* latest = nullptr;
  for (int i = 0; i < 8; ++i) {
    IDirect3D11CaptureFrame* next = nullptr;
    const HRESULT hr = ws->pool->TryGetNextFrame(&next);
    if (FAILED(hr)) {
      if (isDeviceLostHr(hr)) {
        safeCloseAndRelease(latest);
        impl_->releaseAllLocked();
        return false;
      }
      break;
    }
    if (!next) break;
    safeCloseAndRelease(latest);
    latest = next;
  }

  if (!latest) {
    if (ws->has_emitted && !force_convert) {
      // 静态窗口无新帧推送：零开销维持上一帧（若调用方强制首帧转换则回退 GDI 立即出图）
      out.width = ws->last_dst_w;
      out.height = ws->last_dst_h;
      out.hash = prev_hash;
      out.changed = false;
      return true;
    }
    // 刚建流首帧尚未到达或调用方需要强制首帧像素，交由调用方回退 GDI 立即出图
    return false;
  }

  struct FrameGuard {
    IDirect3D11CaptureFrame* p = nullptr;
    ~FrameGuard() { safeCloseAndRelease(p); }
  } fg{latest};

  SizeInt32 content_sz{};
  if (FAILED(latest->get_ContentSize(&content_sz)) || content_sz.Width < 8 || content_sz.Height < 8) {
    return false;
  }
  const bool need_recreate = (content_sz.Width != ws->pool_w || content_sz.Height != ws->pool_h);

  IDirect3DSurface* surf = nullptr;
  if (FAILED(latest->get_Surface(&surf)) || !surf) return false;
  Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess* access = nullptr;
  HRESULT hr = surf->QueryInterface(IID_PPV_ARGS(&access));
  surf->Release();
  if (FAILED(hr) || !access) return false;

  ID3D11Texture2D* tex = nullptr;
  hr = access->GetInterface(IID_PPV_ARGS(&tex));
  access->Release();
  if (FAILED(hr) || !tex) return false;
  struct TexGuard { ID3D11Texture2D* p = nullptr; ~TexGuard() { safeRelease(p); } } tg{tex};

  D3D11_TEXTURE2D_DESC tdesc{};
  tex->GetDesc(&tdesc);
  const int src_w = std::min<int>(content_sz.Width, static_cast<int>(tdesc.Width));
  const int src_h = std::min<int>(content_sz.Height, static_cast<int>(tdesc.Height));
  if (src_w < 8 || src_h < 8) return false;

  const int eff_max = std::clamp(max_edge_px, 64, 1440);
  const int max_src = std::max(src_w, src_h);
  const double scale = (max_src > eff_max) ? (static_cast<double>(eff_max) / static_cast<double>(max_src)) : 1.0;
  const int dst_w = std::max(16, static_cast<int>(std::lround(static_cast<double>(src_w) * scale)));
  const int dst_h = std::max(16, static_cast<int>(std::lround(static_cast<double>(src_h) * scale)));

  bool device_lost = false;
  bool ok = impl_->scaleWithVideoProcessorLocked(tex, src_w, src_h, dst_w, dst_h, prev_hash, force_convert, out, device_lost);
  if (!ok && !device_lost) {
    ok = impl_->scaleWithStagingBilinearLocked(tex, src_w, src_h, dst_w, dst_h, prev_hash, force_convert, out, device_lost);
  }
  if (device_lost) {
    impl_->releaseAllLocked();
    return false;
  }

  if (need_recreate && ws->pool && impl_->winrt_dev) {
    const HRESULT rhr = ws->pool->Recreate(
        impl_->winrt_dev, DirectXPixelFormat_B8G8R8A8UIntNormalized, 3, content_sz);
    if (SUCCEEDED(rhr)) {
      ws->pool_w = content_sz.Width;
      ws->pool_h = content_sz.Height;
    } else if (isDeviceLostHr(rhr)) {
      impl_->releaseAllLocked();
      return false;
    }
  }

  if (ok) {
    ws->has_emitted = true;
    ws->last_dst_w = dst_w;
    ws->last_dst_h = dst_h;
  }
  return ok;
}

void CuaWgcStreamManager::releaseWindow(uintptr_t target_hwnd) {
  if (target_hwnd == 0) return;
  std::scoped_lock lk(impl_->mu);
  impl_->streams.erase(target_hwnd);
  impl_->cooldown_until_ms.erase(target_hwnd);
}

void CuaWgcStreamManager::releaseAll() {
  std::scoped_lock lk(impl_->mu);
  impl_->releaseAllLocked();
  impl_->cooldown_until_ms.clear();
}

void CuaWgcStreamManager::shutdown() {
  std::scoped_lock lk(impl_->mu);
  impl_->shut_down = true;
  impl_->releaseAllLocked();
  impl_->cooldown_until_ms.clear();
}

#else

struct CuaWgcStreamManager::Impl {};
CuaWgcStreamManager::CuaWgcStreamManager() : impl_(std::make_unique<Impl>()) {}
CuaWgcStreamManager::~CuaWgcStreamManager() = default;
bool CuaWgcStreamManager::grabFrameRgba(uintptr_t, int, uint64_t, bool, CuaCastFrameRgba&) { return false; }
void CuaWgcStreamManager::releaseWindow(uintptr_t) {}
void CuaWgcStreamManager::releaseAll() {}
void CuaWgcStreamManager::shutdown() {}

#endif

}  // namespace dsh::plugin::cua
