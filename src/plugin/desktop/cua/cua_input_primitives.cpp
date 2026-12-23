#include "plugin/desktop/cua/cua_input_internal.h"

#include "base/utf.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cmath>
#include <thread>
#include <utility>

namespace dsh::plugin::cua::input_detail {

// 自身合成输入标签（"DSHC"），供 Raw Input 礼让守卫精确过滤 Agent 自身事件
constexpr ULONG_PTR kCuaAgentExtraInfo = 0x44534843u;

void sleepCancellable(int ms, std::stop_token stop) {
  if (ms <= 0) return;
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < end) {
    if (stop.stop_requested()) return;
    const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                         end - std::chrono::steady_clock::now())
                         .count();
    std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp<int64_t>(rem, 1, 20)));
  }
}


bool isExtendedVk(uint16_t vk) noexcept {
  switch (vk) {
    case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END:
    case VK_PRIOR: case VK_NEXT: case VK_LEFT: case VK_RIGHT:
    case VK_UP: case VK_DOWN: case VK_RCONTROL: case VK_RMENU:
    case VK_LWIN: case VK_RWIN: case VK_APPS: case VK_DIVIDE:
    case VK_NUMLOCK:
      return true;
    default:
      return false;
  }
}

std::optional<KeySpec> resolveKeyToken(std::string_view raw, HWND target_hwnd) {
  const std::string t = trimAscii(raw);
  const std::string low = toLowerAscii(t);
  if (low.empty()) return std::nullopt;

  struct Named { const char* alias; uint16_t vk; };
  static constexpr Named kNamed[] = {
      {"ctrl", VK_CONTROL},      {"control", VK_CONTROL},    {"lctrl", VK_LCONTROL},   {"rctrl", VK_RCONTROL},
      {"alt", VK_MENU},          {"option", VK_MENU},        {"lalt", VK_LMENU},       {"ralt", VK_RMENU},
      {"shift", VK_SHIFT},       {"lshift", VK_LSHIFT},      {"rshift", VK_RSHIFT},
      {"win", VK_LWIN},          {"meta", VK_LWIN},          {"cmd", VK_LWIN},         {"super", VK_LWIN},
      {"enter", VK_RETURN},      {"return", VK_RETURN},      {"tab", VK_TAB},          {"space", VK_SPACE},
      {"esc", VK_ESCAPE},        {"escape", VK_ESCAPE},      {"backspace", VK_BACK},   {"bs", VK_BACK},
      {"delete", VK_DELETE},     {"del", VK_DELETE},         {"forwarddelete", VK_DELETE},
      {"insert", VK_INSERT},     {"ins", VK_INSERT},
      {"home", VK_HOME},         {"end", VK_END},            {"pageup", VK_PRIOR},     {"pgup", VK_PRIOR},
      {"pagedown", VK_NEXT},     {"pgdn", VK_NEXT},          {"up", VK_UP},            {"arrowup", VK_UP},
      {"down", VK_DOWN},         {"arrowdown", VK_DOWN},     {"left", VK_LEFT},        {"arrowleft", VK_LEFT},
      {"right", VK_RIGHT},       {"arrowright", VK_RIGHT},   {"capslock", VK_CAPITAL}, {"numlock", VK_NUMLOCK},
      {"scrolllock", VK_SCROLL}, {"printscreen", VK_SNAPSHOT},
      {"apps", VK_APPS},         {"contextmenu", VK_APPS},   {"minus", VK_OEM_MINUS},
  };
  for (const auto& n : kNamed) {
    if (low == n.alias) return KeySpec{n.vk, isExtendedVk(n.vk), 0, low};
  }
  if (low.size() >= 2 && low.size() <= 3 && low[0] == 'f' &&
      std::all_of(low.begin() + 1, low.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
    const int fn = std::stoi(low.substr(1));
    if (fn >= 1 && fn <= 24) return KeySpec{static_cast<uint16_t>(VK_F1 + fn - 1), false, 0, low};
  }
  if (low.starts_with("kp_")) {
    if (low.size() == 4 && std::isdigit(static_cast<unsigned char>(low[3]))) {
      return KeySpec{static_cast<uint16_t>(VK_NUMPAD0 + (low[3] - '0')), false, 0, low};
    }
    if (low == "kp_enter") return KeySpec{VK_RETURN, true, 0, low};
    if (low == "kp_add" || low == "kp_plus") return KeySpec{VK_ADD, false, 0, low};
    if (low == "kp_subtract" || low == "kp_minus") return KeySpec{VK_SUBTRACT, false, 0, low};
    if (low == "kp_multiply") return KeySpec{VK_MULTIPLY, false, 0, low};
    if (low == "kp_divide") return KeySpec{VK_DIVIDE, true, 0, low};
    if (low == "kp_decimal" || low == "kp_period") return KeySpec{VK_DECIMAL, false, 0, low};
  }

  // "plus" 对应 '+'；单 ASCII 大写字母统一转小写，避免 Ctrl+S 等快捷键被 VkKeyScanExW 附加隐式 Shift
  std::string char_tok;
  if (low == "plus") {
    char_tok = "+";
  } else if (t.size() == 1 && t[0] >= 'A' && t[0] <= 'Z') {
    char_tok.push_back(static_cast<char>(t[0] - 'A' + 'a'));
  } else {
    char_tok = t;
  }
  const std::wstring wt = utf::utf8ToWide(char_tok);
  if (wt.size() == 1) {
    const wchar_t ch = wt[0];
    const DWORD tid = target_hwnd ? GetWindowThreadProcessId(target_hwnd, nullptr) : 0;
    HKL hkl = GetKeyboardLayout(tid);
    const SHORT scanned = VkKeyScanExW(ch, hkl);
    if (scanned != -1) {
      const uint16_t vk = static_cast<uint16_t>(scanned & 0xFF);
      const uint8_t mods = static_cast<uint8_t>((scanned >> 8) & 0x07);
      return KeySpec{vk, isExtendedVk(vk), mods, char_tok};
    }
  }
  return std::nullopt;
}

INPUT makeKeyInput(uint16_t vk, bool extended, bool key_up) {
  INPUT in{};
  in.type = INPUT_KEYBOARD;
  in.ki.wVk = vk;
  in.ki.dwFlags = (extended ? KEYEVENTF_EXTENDEDKEY : 0u) | (key_up ? KEYEVENTF_KEYUP : 0u);
  in.ki.dwExtraInfo = kCuaAgentExtraInfo;
  return in;
}

INPUT makeMouseFlagInput(DWORD flags, DWORD mouse_data) {
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = flags;
  in.mi.mouseData = mouse_data;
  in.mi.dwExtraInfo = kCuaAgentExtraInfo;
  return in;
}

bool mapMouseButtonFlags(std::string_view raw, DWORD& down_flag, DWORD& up_flag, std::string& norm) {
  const std::string low = toLowerAscii(raw.empty() ? "left" : raw);
  if (low == "left") { down_flag = MOUSEEVENTF_LEFTDOWN; up_flag = MOUSEEVENTF_LEFTUP; norm = "left"; return true; }
  if (low == "right") { down_flag = MOUSEEVENTF_RIGHTDOWN; up_flag = MOUSEEVENTF_RIGHTUP; norm = "right"; return true; }
  if (low == "middle") { down_flag = MOUSEEVENTF_MIDDLEDOWN; up_flag = MOUSEEVENTF_MIDDLEUP; norm = "middle"; return true; }
  return false;
}

// 映射到多显示器虚拟桌面 [0..65535] 绝对坐标（支持负坐标副屏与 PerMonitorV2 高分屏）
INPUT makeAbsMoveInput(int sx, int sy) {
  const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
  const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
  const int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
  const int vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
  const LONG nx = static_cast<LONG>(std::lround((static_cast<double>(sx - vx) * 65535.0) / std::max(1, vw - 1)));
  const LONG ny = static_cast<LONG>(std::lround((static_cast<double>(sy - vy) * 65535.0) / std::max(1, vh - 1)));
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dx = std::clamp<LONG>(nx, 0, 65535);
  in.mi.dy = std::clamp<LONG>(ny, 0, 65535);
  in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
  in.mi.dwExtraInfo = kCuaAgentExtraInfo;
  return in;
}

void stampExtraInfo(std::vector<INPUT>& inputs) noexcept {
  for (auto& in : inputs) {
    if (in.type == INPUT_MOUSE) in.mi.dwExtraInfo = kCuaAgentExtraInfo;
    else if (in.type == INPUT_KEYBOARD) in.ki.dwExtraInfo = kCuaAgentExtraInfo;
  }
}

// 针对 SendInput 实际发送的前缀，模拟按放状态并生成剩余按下项的逆序释放事件
std::vector<INPUT> buildReleaseInputsForSentPrefix(const std::vector<INPUT>& inputs, UINT sent) {
  std::vector<INPUT> pending_downs;
  bool left = false, right = false, middle = false;
  auto sameKey = [](const INPUT& down, const INPUT& up) {
    const bool d_unicode = (down.ki.dwFlags & KEYEVENTF_UNICODE) != 0;
    const bool u_unicode = (up.ki.dwFlags & KEYEVENTF_UNICODE) != 0;
    if (d_unicode != u_unicode) return false;
    if (d_unicode) return down.ki.wScan == up.ki.wScan;
    return down.ki.wVk == up.ki.wVk &&
           ((down.ki.dwFlags & KEYEVENTF_EXTENDEDKEY) == (up.ki.dwFlags & KEYEVENTF_EXTENDEDKEY));
  };
  for (UINT i = 0; i < sent && i < inputs.size(); ++i) {
    const INPUT& in = inputs[i];
    if (in.type == INPUT_KEYBOARD) {
      if ((in.ki.dwFlags & KEYEVENTF_KEYUP) == 0) {
        pending_downs.push_back(in);
        continue;
      }
      for (size_t j = pending_downs.size(); j-- > 0;) {
        if (sameKey(pending_downs[j], in)) {
          pending_downs.erase(pending_downs.begin() + static_cast<ptrdiff_t>(j));
          break;
        }
      }
    } else if (in.type == INPUT_MOUSE) {
      if (in.mi.dwFlags & MOUSEEVENTF_LEFTDOWN) left = true;
      if (in.mi.dwFlags & MOUSEEVENTF_LEFTUP) left = false;
      if (in.mi.dwFlags & MOUSEEVENTF_RIGHTDOWN) right = true;
      if (in.mi.dwFlags & MOUSEEVENTF_RIGHTUP) right = false;
      if (in.mi.dwFlags & MOUSEEVENTF_MIDDLEDOWN) middle = true;
      if (in.mi.dwFlags & MOUSEEVENTF_MIDDLEUP) middle = false;
    }
  }
  std::vector<INPUT> releases;
  if (left) releases.push_back(makeMouseFlagInput(MOUSEEVENTF_LEFTUP));
  if (right) releases.push_back(makeMouseFlagInput(MOUSEEVENTF_RIGHTUP));
  if (middle) releases.push_back(makeMouseFlagInput(MOUSEEVENTF_MIDDLEUP));
  for (auto it = pending_downs.rbegin(); it != pending_downs.rend(); ++it) {
    INPUT up = *it;
    up.ki.dwFlags |= KEYEVENTF_KEYUP;
    releases.push_back(up);
  }
  return releases;
}

Result<void> dispatchInputs(std::vector<INPUT>& inputs) {
  if (inputs.empty()) return Result<void>::success();
  stampExtraInfo(inputs);
  const UINT sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
  if (sent > 0) notifyCuaAgentSystemInput();
  if (sent != static_cast<UINT>(inputs.size())) {
    const DWORD err = GetLastError();
    if (sent > 0) {
      // 部分成功：按已发送前缀补齐抬起事件，防止按下未抬起的键鼠粘滞
      std::vector<INPUT> rollback = buildReleaseInputsForSentPrefix(inputs, sent);
      if (!rollback.empty()) {
        stampExtraInfo(rollback);
        if (SendInput(static_cast<UINT>(rollback.size()), rollback.data(), sizeof(INPUT)) > 0) {
          notifyCuaAgentSystemInput();
        }
      }
    }
    if (sent == 0) {
      return Error::make(ErrorDomain::Sandbox, "ELEVATION_REQUIRED",
                         "SendInput was blocked (likely UIPI elevated target window, err=" + std::to_string(err) + ")");
    }
    return Error::make(ErrorDomain::Tool, "INPUT_FAILED",
                       "SendInput partially failed (" + std::to_string(sent) + "/" +
                           std::to_string(inputs.size()) + ")");
  }
  return Result<void>::success();
}

Result<std::pair<std::vector<KeySpec>, KeySpec>> parseKeyChord(
    std::string_view key,
    const std::vector<std::string>& modifiers,
    HWND hwnd) {
  std::vector<KeySpec> mods;
  auto appendModUnique = [&](const KeySpec& sp) {
    if (std::none_of(mods.begin(), mods.end(), [&](const KeySpec& k) { return k.vk == sp.vk; })) {
      mods.push_back(sp);
    }
  };
  for (const auto& m : modifiers) {
    auto sp = resolveKeyToken(m, hwnd);
    if (!sp) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unknown modifier key: " + m);
    appendModUnique(*sp);
  }
  // 同时兼容把组合键写在 key 字符串内（如 "Ctrl+Shift+S"、"Ctrl + +"）
  const std::string trimmed_key = trimAscii(key);
  std::string_view key_sv(trimmed_key);
  std::string main_tok(key_sv);
  if (modifiers.empty() && key_sv.find('+') != std::string_view::npos && key_sv.size() > 1) {
    size_t pos = 0;
    while (pos <= key_sv.size()) {
      while (pos < key_sv.size() && std::isspace(static_cast<unsigned char>(key_sv[pos]))) ++pos;
      const size_t plus = key_sv.find('+', pos);
      const bool trailing_plus = (plus == pos && plus + 1 == key_sv.size());
      const std::string_view part = (plus == std::string_view::npos)
                                        ? key_sv.substr(pos)
                                        : (trailing_plus ? std::string_view("+")
                                                         : key_sv.substr(pos, plus - pos));
      if (plus == std::string_view::npos || trailing_plus) {
        main_tok = std::string(part);
        break;
      }
      auto sp = resolveKeyToken(part, hwnd);
      if (!sp) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unknown key token: " + std::string(part));
      appendModUnique(*sp);
      pos = plus + 1;
    }
  }
  auto main_spec = resolveKeyToken(main_tok, hwnd);
  if (!main_spec) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unrecognized key: " + std::string(key));
  }
  if (main_spec->implicit_mods & 1) appendModUnique(KeySpec{VK_SHIFT, false, 0, ""});
  if (main_spec->implicit_mods & 2) appendModUnique(KeySpec{VK_CONTROL, false, 0, ""});
  if (main_spec->implicit_mods & 4) appendModUnique(KeySpec{VK_MENU, false, 0, ""});
  return std::make_pair(std::move(mods), std::move(*main_spec));
}

}  // namespace dsh::plugin::cua::input_detail
