#pragma once

#include "plugin/services/cua_service.h"

#include <cstdint>
#include <memory>

namespace dsh::plugin::cua {

// 独立轻量 D3D11 + WGC 持久化多窗口流式采集器（零 d3dcompiler/HLSL 依赖）：
// - 每活跃投屏窗口维护 3 缓冲 CreateFreeThreaded 帧池，抽干积压仅取最新帧；
// - ContentSize 变化自动 Recreate，设备丢失（DXGI_ERROR_DEVICE_REMOVED/RESET）自动重建；
// - Win11 24H2+ 本地 ABI 探测开启 IncludeSecondaryWindows 与 MinUpdateInterval=66ms；
// - 优先 ID3D11VideoDevice/VideoProcessorBlt 零 Shader GPU 缩放到 <=720px，失败自动回退双线性缩放。
class CuaWgcStreamManager {
public:
  CuaWgcStreamManager();
  ~CuaWgcStreamManager();

  CuaWgcStreamManager(const CuaWgcStreamManager&) = delete;
  CuaWgcStreamManager& operator=(const CuaWgcStreamManager&) = delete;

  bool grabFrameRgba(uintptr_t target_hwnd,
                     int max_edge_px,
                     uint64_t prev_hash,
                     bool force_convert,
                     CuaCastFrameRgba& out);
  void releaseWindow(uintptr_t target_hwnd);
  // 释放当前全部 WGC 采集流（运行期切换模式或禁用预览时调用，后续仍可重新建流）
  void releaseAll();
  // 永久停机回收（应用退出时调用，后续拒绝重建 D3D11/WGC 资源）
  void shutdown();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace dsh::plugin::cua
