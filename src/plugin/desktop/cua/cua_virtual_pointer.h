#pragma once

#include "plugin/services/cua_service.h"

#include <cstdint>
#include <memory>
#include <stop_token>
#include <string_view>

namespace dsh::plugin::cua {

class CuaUserYieldGuard;

enum class CuaPointerFlightOutcome : uint8_t {
  Arrived = 0,        // 虚拟指针顺利抵达目标点
  WindowChanged = 1,  // 飞行期间目标窗口失效或失焦（返回 WINDOW_CHANGED）
  UserActive = 2,     // 飞行期间检测到用户物理输入介入（返回 USER_ACTIVE）
  Cancelled = 3,
};

// Computer Use 原生虚拟指针覆层：
// - 独立 Win32 分层穿透置顶窗 + WDA_EXCLUDEFROMCAPTURE（绝不进入截屏）
// - 对齐原版 PointerMotion.cs 缓动曲线（cubic-bezier(0.2, 0, 0.2, 1)）、动态倾角与单次 ≤2.0s 时长封顶
// - 对齐 30s 稳态保持（操作即续期）、turn/end 按会话归属 1.0s 淡出，以及 block_animations / 系统减动静态落位
class CuaVirtualPointer {
public:
  CuaVirtualPointer();
  ~CuaVirtualPointer();

  CuaVirtualPointer(const CuaVirtualPointer&) = delete;
  CuaVirtualPointer& operator=(const CuaVirtualPointer&) = delete;

  // 同步 block_animations 减动偏好（即时落位且采用静态点击帧，不阻塞输入）
  void setReducedMotion(bool reduced);

  // 将虚拟指针平滑移动至屏幕坐标 (to_x, to_y)；target_hwnd 用于校验最小尺寸/遮蔽，require_foreground 控制是否校验前景
  CuaPointerFlightOutcome flyTo(std::string_view session_id,
                                uintptr_t target_hwnd,
                                bool require_foreground,
                                int to_x,
                                int to_y,
                                int drag_ms,
                                const CuaUserYieldGuard* yield_guard,
                                std::stop_token stop);

  // 在当前指针尖端播放点击视觉反馈（动画态播放按压下陷 + 扫光 + 双层涟漪/长按光环，减动态展示 200ms 静态按压帧）
  void triggerClickRipple(std::string_view session_id,
                          uintptr_t target_hwnd,
                          int at_x,
                          int at_y,
                          int click_count = 1,
                          int hold_ms = 0);

  // 非阻塞同步虚拟指针位置（用于拖拽过程逐帧贴合真实鼠标轨迹）
  void snapPose(std::string_view session_id, uintptr_t target_hwnd, int at_x, int at_y);

  // 释放指定会话的指针归属（若无其他会话持有则触发 1.0s 淡出或减动即刻隐藏）
  void clearSession(std::string_view session_id);

  // 查询投屏画布所需的虚拟指针归一化快照（若目标句柄不匹配或已淡出/隐藏则返回 visible=false）
  CuaCastPointerSnapshot queryCastPointer(uintptr_t target_hwnd) const;

  void fadeOut();
  void hideImmediate();
  void shutdown();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace dsh::plugin::cua
