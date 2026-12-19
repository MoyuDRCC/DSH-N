#pragma once

#include "plugin/desktop/cua/cua_types.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace dsh::plugin::cua {

// 后台窗口消息按键项（与 Level 1 共用键名解析结果）
struct BgKeyStep {
  uint16_t vk = 0;
  bool extended = false;
  bool down = true;
};

// 后台按住鼠标键结果（用于接入统一 CuaHeldInput 追踪）
struct BgHeldMouseResult {
  uintptr_t target_hwnd = 0;
  uintptr_t recipient_hwnd = 0;
  std::string norm_button;
};

// Level 4 后台无侵入窗口消息输入引擎（独立 Win32 消息队列线程执行 AttachThreadInput / PostMessageW）
class CuaBgInputEngine {
public:
  CuaBgInputEngine();
  ~CuaBgInputEngine();

  CuaBgInputEngine(const CuaBgInputEngine&) = delete;
  CuaBgInputEngine& operator=(const CuaBgInputEngine&) = delete;

  Result<nlohmann::json> bgMouseMove(const CuaWindowInfo& win, int sx, int sy);
  Result<nlohmann::json> bgClick(const CuaWindowInfo& win,
                                 int sx,
                                 int sy,
                                 std::string_view button,
                                 int clicks,
                                 const std::vector<uint16_t>& mod_vks,
                                 int hold_ms,
                                 int max_hold_ms,
                                 std::stop_token stop);
  Result<BgHeldMouseResult> bgToggleMouseDown(const CuaWindowInfo& win, std::string_view button);
  Result<void> bgToggleMouseUp(uintptr_t target_hwnd, uintptr_t recipient_hwnd, std::string_view button);
  Result<nlohmann::json> bgDrag(const CuaWindowInfo& win,
                                int from_x,
                                int from_y,
                                int to_x,
                                int to_y,
                                std::string_view button,
                                const std::vector<uint16_t>& mod_vks,
                                int duration_ms,
                                int steps,
                                std::stop_token stop,
                                std::function<void(int, int)> on_step = nullptr);
  Result<nlohmann::json> bgTypeText(const CuaWindowInfo& win, std::string_view text, std::stop_token stop);
  Result<nlohmann::json> bgPressKey(const CuaWindowInfo& win,
                                    std::string_view display_key,
                                    const std::vector<BgKeyStep>& steps,
                                    std::stop_token stop);
  Result<uintptr_t> bgSendKeyDown(const CuaWindowInfo& win, uint16_t vk, bool extended);
  Result<void> bgSendKeyUp(uintptr_t target_hwnd, uintptr_t recipient_hwnd, uint16_t vk, bool extended);
  Result<nlohmann::json> bgPaste(const CuaWindowInfo& win,
                                 std::string_view text,
                                 std::string_view format,
                                 std::stop_token stop,
                                 bool preserve_clipboard,
                                 size_t max_clipboard_bytes = 32u * 1024u * 1024u);

  void clearWindowState(uintptr_t hwnd_val);
  void shutdown();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace dsh::plugin::cua
