#pragma once

#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_bg_input.h"
#include "plugin/desktop/cua/cua_types.h"

#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace dsh::plugin::cua::input_detail {

#ifdef _WIN32

struct KeySpec {
  uint16_t vk = 0;
  bool extended = false;
  uint8_t implicit_mods = 0;  // bit0=Shift, bit1=Ctrl, bit2=Alt
  std::string norm_label;
};

void sleepCancellable(int ms, std::stop_token stop);
std::optional<KeySpec> resolveKeyToken(std::string_view raw, HWND target_hwnd);
INPUT makeKeyInput(uint16_t vk, bool extended, bool key_up);
INPUT makeMouseFlagInput(DWORD flags, DWORD mouse_data = 0);
bool mapMouseButtonFlags(std::string_view raw, DWORD& down_flag, DWORD& up_flag, std::string& norm);
INPUT makeAbsMoveInput(int sx, int sy);
void stampExtraInfo(std::vector<INPUT>& inputs) noexcept;
Result<void> dispatchInputs(std::vector<INPUT>& inputs);
Result<std::pair<std::vector<KeySpec>, KeySpec>> parseKeyChord(
    std::string_view key, const std::vector<std::string>& modifiers, HWND hwnd);

#endif

}  // namespace dsh::plugin::cua::input_detail
