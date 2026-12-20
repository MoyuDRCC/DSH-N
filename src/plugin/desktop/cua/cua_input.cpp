#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_bg_input.h"
#include "plugin/desktop/cua/cua_types.h"

#include "base/utf.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace dsh::plugin::cua {

#ifdef _WIN32

namespace {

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

struct KeySpec {
  uint16_t vk = 0;
  bool extended = false;
  uint8_t implicit_mods = 0;  // bit0=Shift, bit1=Ctrl, bit2=Alt
  std::string norm_label;
};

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

INPUT makeMouseFlagInput(DWORD flags, DWORD mouse_data = 0) {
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

}  // namespace

struct CuaInputEngine::Impl {
  mutable std::mutex mu;
  // 锁序：mu -> held_mu -> closed_mu；clearWindowState 在 WinEventHook 线程上只取叶锁 closed_mu
  mutable std::mutex closed_mu;
  // 仅保护按住键表，使急停/释放不必等待 click/drag 长按期间持有的 mu
  mutable std::mutex held_mu;
  mutable std::unordered_set<uintptr_t> closed_hwnds;
  mutable std::unordered_map<std::string, std::vector<CuaHeldInput>> held_by_session;
  CuaBgInputEngine bg;

  // 清理已关闭目标窗口遗留的 Level 4 按住状态，调用方必须已持有 held_mu
  void pruneDeadBackgroundLocked() const {
    std::unordered_set<uintptr_t> closed;
    {
      std::scoped_lock clk(closed_mu);
      closed.swap(closed_hwnds);
    }
    for (auto sit = held_by_session.begin(); sit != held_by_session.end();) {
      auto& vec = sit->second;
      vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const CuaHeldInput& h) {
                  if (!h.is_background || h.target_hwnd == 0) return false;
                  return closed.count(h.target_hwnd) > 0 ||
                         !IsWindow(reinterpret_cast<HWND>(h.target_hwnd));
                }),
                vec.end());
      if (vec.empty()) {
        sit = held_by_session.erase(sit);
      } else {
        ++sit;
      }
    }
  }

  // 判断既有按住键/鼠标是否与当前请求冲突：本会话自身、任意会话持有的全局 Level 1 键鼠，或同一目标窗口上的 Level 4 按住键
  static bool conflictsWithTarget(std::string_view owner_sid,
                                  const CuaHeldInput& h,
                                  std::string_view req_sid,
                                  uintptr_t req_hwnd) noexcept {
    return owner_sid == req_sid || !h.is_background ||
           (req_hwnd != 0 && h.target_hwnd == req_hwnd);
  }

  bool hasHeldKey(std::string_view sid, uint16_t vk, uintptr_t target_hwnd) const {
    std::scoped_lock hlk(held_mu);
    pruneDeadBackgroundLocked();
    for (const auto& [owner_sid, list] : held_by_session) {
      for (const auto& h : list) {
        if (!h.is_mouse && h.vk == vk && conflictsWithTarget(owner_sid, h, sid, target_hwnd)) {
          return true;
        }
      }
    }
    return false;
  }

  bool hasHeldMouse(std::string_view sid, std::string_view btn, uintptr_t target_hwnd) const {
    std::scoped_lock hlk(held_mu);
    pruneDeadBackgroundLocked();
    for (const auto& [owner_sid, list] : held_by_session) {
      for (const auto& h : list) {
        if (h.is_mouse && h.mouse_button == btn && conflictsWithTarget(owner_sid, h, sid, target_hwnd)) {
          return true;
        }
      }
    }
    return false;
  }

  bool hasAnyHeld(std::string_view sid, uintptr_t target_hwnd) const {
    std::scoped_lock hlk(held_mu);
    pruneDeadBackgroundLocked();
    for (const auto& [owner_sid, list] : held_by_session) {
      for (const auto& h : list) {
        if (conflictsWithTarget(owner_sid, h, sid, target_hwnd)) return true;
      }
    }
    return false;
  }

  // 严格逆序统一释放指定会话按住的 Level 1 与 Level 4 键鼠，防止粘滞键；
  // 只在摘除表项时短暂持有 held_mu，实际发送释放事件不持锁，避免阻塞其他输入操作。
  // 只有 up 发送返回成功才计入 released/返回值；发送失败的条目放回跟踪表，
  // 使 heldInputs 与后续重试仍能如实反映未松开的键鼠。
  int releaseSession(const std::string& sid, std::vector<CuaHeldInput>* released = nullptr) {
    std::vector<CuaHeldInput> list;
    {
      std::scoped_lock hlk(held_mu);
      pruneDeadBackgroundLocked();
      auto it = held_by_session.find(sid);
      if (it == held_by_session.end() || it->second.empty()) return 0;
      list = std::move(it->second);
      held_by_session.erase(it);
    }

    int released_count = 0;
    std::vector<CuaHeldInput> failed;  // 按释放顺序（新→旧）收集，放回时再恢复原按下顺序
    for (auto rit = list.rbegin(); rit != list.rend(); ++rit) {
      bool ok = false;
      if (rit->is_background) {
        if (rit->is_mouse) {
          ok = bg.bgToggleMouseUp(rit->target_hwnd, rit->recipient_hwnd, rit->mouse_button).ok();
        } else {
          ok = bg.bgSendKeyUp(rit->target_hwnd, rit->recipient_hwnd, rit->vk, rit->extended).ok();
        }
      } else if (rit->is_mouse) {
        DWORD d = 0, u = 0;
        std::string norm;
        if (mapMouseButtonFlags(rit->mouse_button, d, u, norm)) {
          std::vector<INPUT> up{makeMouseFlagInput(u)};
          ok = dispatchInputs(up).ok();
        }
      } else {
        std::vector<INPUT> up{makeKeyInput(rit->vk, rit->extended, true)};
        ok = dispatchInputs(up).ok();
      }
      if (ok) {
        if (released) released->push_back(*rit);
        ++released_count;
      } else {
        failed.push_back(*rit);
      }
    }
    if (!failed.empty()) {
      std::scoped_lock hlk(held_mu);
      auto& vec = held_by_session[sid];
      // failed 为新→旧；逐项插到最前最终恢复旧→新，且排在本轮期间新按下的条目之前。
      for (auto& item : failed) vec.insert(vec.begin(), std::move(item));
    }
    return released_count;
  }
};

CuaInputEngine::CuaInputEngine() : impl_(std::make_unique<Impl>()) {}
CuaInputEngine::~CuaInputEngine() {
  releaseAllSessions();
  if (impl_) impl_->bg.shutdown();
}

void CuaInputEngine::clearWindowState(uintptr_t hwnd_val) {
  if (!impl_) return;
  if (hwnd_val != 0) {
    std::scoped_lock clk(impl_->closed_mu);
    impl_->closed_hwnds.insert(hwnd_val);
  }
  impl_->bg.clearWindowState(hwnd_val);
}

Result<nlohmann::json> CuaInputEngine::mouseMove(std::string_view,
                                                 const CuaWindowInfo& win,
                                                 int sx,
                                                 int sy,
                                                 bool use_system_input) {
  std::scoped_lock lk(impl_->mu);
  if (!use_system_input) {
    return impl_->bg.bgMouseMove(win, sx, sy);
  }
  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  if (auto obs = requirePointUnobscured(*fg, sx, sy); !obs) return obs.error();
  POINT before{};
  const bool have_before = (GetCursorPos(&before) != FALSE);
  std::vector<INPUT> seq{makeAbsMoveInput(sx, sy)};
  if (auto r = dispatchInputs(seq); !r) return r.error();
  return nlohmann::json{{"dispatched", true},
                        {"x", sx},
                        {"y", sy},
                        {"hover_route", "system-pointer"},
                        {"system_pointer_moved", !have_before || before.x != sx || before.y != sy}};
}

Result<nlohmann::json> CuaInputEngine::click(std::string_view session_id,
                                             const CuaWindowInfo& win,
                                             int sx,
                                             int sy,
                                             std::string_view button,
                                             int clicks,
                                             const std::vector<std::string>& modifiers,
                                             int hold_ms,
                                             int max_hold_ms,
                                             bool use_system_input,
                                             std::stop_token stop) {
  std::scoped_lock lk(impl_->mu);
  if (hold_ms < 0 || hold_ms > max_hold_ms) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT",
                       "hold_ms (" + std::to_string(hold_ms) + ") exceeds max_click_hold_ms (" +
                           std::to_string(max_hold_ms) + ")");
  }
  DWORD down_f = 0, up_f = 0;
  std::string norm_btn;
  if (!mapMouseButtonFlags(button, down_f, up_f, norm_btn)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button: " + std::string(button));
  }
  if (impl_->hasHeldMouse(session_id, norm_btn, win.hwnd_val)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Mouse button '" + norm_btn + "' is currently held down");
  }

  std::vector<KeySpec> mod_specs;
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  for (const auto& m : modifiers) {
    auto sp = resolveKeyToken(m, hwnd);
    if (!sp) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unknown modifier key: " + m);
    if (impl_->hasHeldKey(session_id, sp->vk, win.hwnd_val)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Modifier key '" + m + "' is currently held down");
    }
    if (std::none_of(mod_specs.begin(), mod_specs.end(), [&](const KeySpec& k) { return k.vk == sp->vk; })) {
      mod_specs.push_back(*sp);
    }
  }

  if (!use_system_input) {
    std::vector<uint16_t> mod_vks;
    mod_vks.reserve(mod_specs.size());
    for (const auto& sp : mod_specs) mod_vks.push_back(sp.vk);
    return impl_->bg.bgClick(win, sx, sy, norm_btn, clicks, mod_vks, hold_ms, max_hold_ms, stop);
  }

  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  if (auto obs = requirePointUnobscured(*fg, sx, sy); !obs) return obs.error();

  std::vector<KeySpec> pressed_mods;
  bool btn_pressed = false;
  auto cleanup = [&]() {
    std::vector<INPUT> rel;
    if (btn_pressed) {
      rel.push_back(makeMouseFlagInput(up_f));
      btn_pressed = false;
    }
    for (auto it = pressed_mods.rbegin(); it != pressed_mods.rend(); ++it) {
      rel.push_back(makeKeyInput(it->vk, it->extended, true));
    }
    pressed_mods.clear();
    if (!rel.empty()) {
      stampExtraInfo(rel);
      if (SendInput(static_cast<UINT>(rel.size()), rel.data(), sizeof(INPUT)) > 0) {
        notifyCuaAgentSystemInput();
      }
    }
  };
  struct Guard { std::function<void()> fn; ~Guard() { fn(); } } guard{cleanup};

  std::vector<INPUT> move_seq{makeAbsMoveInput(sx, sy)};
  if (auto r = dispatchInputs(move_seq); !r) return r.error();

  for (const auto& sp : mod_specs) {
    std::vector<INPUT> kd{makeKeyInput(sp.vk, sp.extended, false)};
    if (auto r = dispatchInputs(kd); !r) return r.error();
    pressed_mods.push_back(sp);
  }

  const int eff_clicks = std::clamp(clicks, 1, 3);
  for (int i = 0; i < eff_clicks; ++i) {
    if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Click cancelled");
    std::vector<INPUT> dn_seq{makeMouseFlagInput(down_f)};
    if (auto r = dispatchInputs(dn_seq); !r) return r.error();
    btn_pressed = true;

    if (hold_ms > 0) {
      sleepCancellable(hold_ms, stop);
      if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Hold click cancelled");
    }
    std::vector<INPUT> up_seq{makeMouseFlagInput(up_f)};
    if (auto r = dispatchInputs(up_seq); !r) return r.error();
    btn_pressed = false;
    if (i + 1 < eff_clicks) sleepCancellable(35, stop);
  }
  cleanup();
  return nlohmann::json{{"dispatched", true},
                        {"button", norm_btn},
                        {"clicks", eff_clicks},
                        {"x", sx},
                        {"y", sy},
                        {"route", "system-input"}};
}

Result<nlohmann::json> CuaInputEngine::toggleMouse(std::string_view session_id,
                                                   const CuaWindowInfo& win,
                                                   std::string_view button,
                                                   std::string_view direction,
                                                   bool use_system_input,
                                                   std::string_view app_handle) {
  std::scoped_lock lk(impl_->mu);
  {
    std::scoped_lock hlk(impl_->held_mu);
    impl_->pruneDeadBackgroundLocked();
  }
  DWORD down_f = 0, up_f = 0;
  std::string norm_btn;
  if (!mapMouseButtonFlags(button, down_f, up_f, norm_btn)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button");
  }
  const std::string dir = toLowerAscii(trimAscii(direction));
  if (dir != "down" && dir != "up") {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "direction must be 'down' or 'up'");
  }

  const std::string sid(session_id);
  if (dir == "down") {
    if (impl_->hasHeldMouse(sid, norm_btn, win.hwnd_val)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Mouse button already held down");
    }
    if (!use_system_input) {
      auto bg_r = impl_->bg.bgToggleMouseDown(win, norm_btn);
      if (!bg_r) return bg_r.error();
      {
        std::scoped_lock hlk(impl_->held_mu);
        CuaHeldInput held{true, true, bg_r->target_hwnd, bg_r->recipient_hwnd, "mouse:" + norm_btn, 0, false, norm_btn};
        held.app_handle = std::string(app_handle);
        held.window_id = win.window_id;
        impl_->held_by_session[sid].push_back(std::move(held));
      }
      return nlohmann::json{{"dispatched", true}, {"button", norm_btn}, {"direction", dir}, {"route", "window-message"}};
    }
    auto fg = requireWindowForeground(win);
    if (!fg) return fg.error();
    POINT cur{};
    if (GetCursorPos(&cur)) {
      if (auto obs = requirePointUnobscured(*fg, cur.x, cur.y); !obs) return obs.error();
    }
    std::vector<INPUT> seq{makeMouseFlagInput(down_f)};
    if (auto r = dispatchInputs(seq); !r) return r.error();
    {
      std::scoped_lock hlk(impl_->held_mu);
      CuaHeldInput held{true, false, win.hwnd_val, 0, "mouse:" + norm_btn, 0, false, norm_btn};
      held.app_handle = std::string(app_handle);
      held.window_id = win.window_id;
      impl_->held_by_session[sid].push_back(std::move(held));
    }
    return nlohmann::json{{"dispatched", true}, {"button", norm_btn}, {"direction", dir}, {"route", "system-input"}};
  }

  // 释放键自动沿用按住时记录的真实路由（Level 1 或 Level 4），跳过前台窗口校验防粘滞键
  std::scoped_lock hlk(impl_->held_mu);
  auto sit = impl_->held_by_session.find(sid);
  if (sit == impl_->held_by_session.end()) {
    return Error::make(ErrorDomain::Tool, "INPUT_NOT_HELD", "Mouse button is not currently held by this session");
  }
  auto& vec = sit->second;
  auto hit = std::find_if(vec.begin(), vec.end(),
                          [&](const CuaHeldInput& h) { return h.is_mouse && h.mouse_button == norm_btn; });
  if (hit == vec.end()) {
    return Error::make(ErrorDomain::Tool, "INPUT_NOT_HELD", "Mouse button is not currently held by this session");
  }
  const CuaHeldInput held = *hit;
  if (held.is_background) {
    auto r = impl_->bg.bgToggleMouseUp(held.target_hwnd, held.recipient_hwnd, norm_btn);
    if (!r) return r.error();
  } else {
    std::vector<INPUT> seq{makeMouseFlagInput(up_f)};
    if (auto r = dispatchInputs(seq); !r) return r.error();
  }
  vec.erase(hit);
  if (vec.empty()) impl_->held_by_session.erase(sit);
  return nlohmann::json{{"dispatched", true},
                        {"button", norm_btn},
                        {"direction", dir},
                        {"route", held.is_background ? "window-message" : "system-input"}};
}

Result<nlohmann::json> CuaInputEngine::drag(std::string_view session_id,
                                            const CuaWindowInfo& win,
                                            int from_x,
                                            int from_y,
                                            int to_x,
                                            int to_y,
                                            std::string_view button,
                                            const std::vector<std::string>& modifiers,
                                            int duration_ms,
                                            int steps,
                                            bool use_system_input,
                                            std::stop_token stop,
                                            std::function<void(int, int)> on_step) {
  std::scoped_lock lk(impl_->mu);
  DWORD down_f = 0, up_f = 0;
  std::string norm_btn;
  if (!mapMouseButtonFlags(button, down_f, up_f, norm_btn)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button");
  }
  if (impl_->hasHeldMouse(session_id, norm_btn, win.hwnd_val)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Mouse button already held down");
  }

  std::vector<KeySpec> mod_specs;
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  for (const auto& m : modifiers) {
    auto sp = resolveKeyToken(m, hwnd);
    if (!sp) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unknown modifier key: " + m);
    if (impl_->hasHeldKey(session_id, sp->vk, win.hwnd_val)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Modifier key '" + m + "' is currently held down");
    }
    if (std::none_of(mod_specs.begin(), mod_specs.end(), [&](const KeySpec& k) { return k.vk == sp->vk; })) {
      mod_specs.push_back(*sp);
    }
  }

  if (!use_system_input) {
    std::vector<uint16_t> mod_vks;
    mod_vks.reserve(mod_specs.size());
    for (const auto& sp : mod_specs) mod_vks.push_back(sp.vk);
    return impl_->bg.bgDrag(win, from_x, from_y, to_x, to_y, norm_btn, mod_vks, duration_ms, steps, stop,
                            std::move(on_step));
  }

  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  if (auto obs = requirePointUnobscured(*fg, from_x, from_y); !obs) return obs.error();
  // Level 1 拖拽同时校验终点未被其他窗口遮挡
  if (auto obs2 = requirePointUnobscured(*fg, to_x, to_y); !obs2) return obs2.error();

  std::vector<KeySpec> pressed_mods;
  bool btn_down = false;
  auto cleanup = [&]() {
    std::vector<INPUT> rel;
    if (btn_down) {
      rel.push_back(makeMouseFlagInput(up_f));
      btn_down = false;
    }
    for (auto it = pressed_mods.rbegin(); it != pressed_mods.rend(); ++it) {
      rel.push_back(makeKeyInput(it->vk, it->extended, true));
    }
    pressed_mods.clear();
    if (!rel.empty()) {
      stampExtraInfo(rel);
      if (SendInput(static_cast<UINT>(rel.size()), rel.data(), sizeof(INPUT)) > 0) {
        notifyCuaAgentSystemInput();
      }
    }
  };
  struct Guard { std::function<void()> fn; ~Guard() { fn(); } } guard{cleanup};

  std::vector<INPUT> start_seq{makeAbsMoveInput(from_x, from_y)};
  if (auto r = dispatchInputs(start_seq); !r) return r.error();
  std::this_thread::sleep_for(std::chrono::milliseconds(15));

  for (const auto& sp : mod_specs) {
    std::vector<INPUT> kd{makeKeyInput(sp.vk, sp.extended, false)};
    if (auto r = dispatchInputs(kd); !r) return r.error();
    pressed_mods.push_back(sp);
  }
  std::vector<INPUT> dn_seq{makeMouseFlagInput(down_f)};
  if (auto r = dispatchInputs(dn_seq); !r) return r.error();
  btn_down = true;

  const int eff_steps = std::clamp(steps, 4, 60);
  const int step_ms = std::clamp(duration_ms / eff_steps, 5, 100);
  for (int i = 1; i <= eff_steps; ++i) {
    if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Drag cancelled");
    if (auto still_fg = requireWindowForeground(win); !still_fg) return still_fg.error();
    const double t = static_cast<double>(i) / static_cast<double>(eff_steps);
    const int cx = static_cast<int>(std::lround(from_x + (to_x - from_x) * t));
    const int cy = static_cast<int>(std::lround(from_y + (to_y - from_y) * t));
    std::vector<INPUT> mv{makeAbsMoveInput(cx, cy)};
    if (auto r = dispatchInputs(mv); !r) return r.error();
    if (on_step) on_step(cx, cy);
    sleepCancellable(step_ms, stop);
  }
  cleanup();
  return nlohmann::json{{"dispatched", true},
                        {"from", {from_x, from_y}},
                        {"to", {to_x, to_y}},
                        {"route", "system-input"}};
}

Result<nlohmann::json> CuaInputEngine::scroll(std::string_view,
                                              const CuaWindowInfo& win,
                                              int sx,
                                              int sy,
                                              double delta_lines_x,
                                              double delta_lines_y) {
  std::scoped_lock lk(impl_->mu);
  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  if (auto obs = requirePointUnobscured(*fg, sx, sy); !obs) return obs.error();

  UINT wheel_lines = 3, wheel_chars = 3;
  SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &wheel_lines, 0);
  SystemParametersInfoW(SPI_GETWHEELSCROLLCHARS, 0, &wheel_chars, 0);
  if (wheel_lines == 0 || wheel_lines > 100) wheel_lines = 3;
  if (wheel_chars == 0 || wheel_chars > 100) wheel_chars = 3;

  std::vector<INPUT> seq{makeAbsMoveInput(sx, sy)};
  const double clamped_y = std::clamp(delta_lines_y, -20.0, 20.0);
  const double clamped_x = std::clamp(delta_lines_x, -20.0, 20.0);
  if (std::abs(clamped_y) > 1e-3) {
    seq.push_back(makeMouseFlagInput(
        MOUSEEVENTF_WHEEL,
        static_cast<DWORD>(static_cast<LONG>(std::lround((clamped_y * WHEEL_DELTA) / wheel_lines)))));
  }
  if (std::abs(clamped_x) > 1e-3) {
    seq.push_back(makeMouseFlagInput(
        MOUSEEVENTF_HWHEEL,
        static_cast<DWORD>(static_cast<LONG>(std::lround((-clamped_x * WHEEL_DELTA) / wheel_chars)))));
  }
  if (auto r = dispatchInputs(seq); !r) return r.error();
  return nlohmann::json{{"dispatched", true},
                        {"delta_lines_x", clamped_x},
                        {"delta_lines_y", clamped_y},
                        {"route", "system-input"}};
}

Result<nlohmann::json> CuaInputEngine::typeText(std::string_view session_id,
                                                const CuaWindowInfo& win,
                                                std::string_view text,
                                                bool use_system_input,
                                                std::stop_token stop) {
  std::scoped_lock lk(impl_->mu);
  if (text.find('\0') != std::string_view::npos) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "NUL character is not allowed in type_text");
  }
  if (impl_->hasAnyHeld(session_id, win.hwnd_val)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Release held keys/buttons before calling type_text");
  }
  if (!use_system_input) {
    return impl_->bg.bgTypeText(win, text, stop);
  }

  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();

  // 按 64 UTF-16 码元分批投递 KEYEVENTF_UNICODE，防止超长文本溢出目标窗口消息队列
  const std::wstring wt = utf::utf8ToWide(text);
  constexpr size_t kChunk = 64;
  for (size_t i = 0; i < wt.size();) {
    if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "type_text cancelled");
    std::vector<INPUT> batch;
    size_t end = std::min(wt.size(), i + kChunk);
    if (end < wt.size() && end > i + 1 && wt[end - 1] >= 0xD800 && wt[end - 1] <= 0xDBFF) {
      --end;
    }
    for (; i < end; ++i) {
      const wchar_t ch = wt[i];
      if (ch == L'\r' || ch == L'\n') {
        if (ch == L'\r' && i + 1 < wt.size() && wt[i + 1] == L'\n') ++i;
        batch.push_back(makeKeyInput(VK_RETURN, false, false));
        batch.push_back(makeKeyInput(VK_RETURN, false, true));
      } else if (ch == L'\t') {
        batch.push_back(makeKeyInput(VK_TAB, false, false));
        batch.push_back(makeKeyInput(VK_TAB, false, true));
      } else {
        INPUT dn{}; dn.type = INPUT_KEYBOARD; dn.ki.wScan = ch; dn.ki.dwFlags = KEYEVENTF_UNICODE;
        INPUT up{}; up.type = INPUT_KEYBOARD; up.ki.wScan = ch; up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        batch.push_back(dn);
        batch.push_back(up);
      }
    }
    if (auto r = dispatchInputs(batch); !r) return r.error();
    if (i < wt.size()) std::this_thread::sleep_for(std::chrono::milliseconds(8));
  }
  return nlohmann::json{{"dispatched", true}, {"bytes", text.size()}, {"route", "system-input"}};
}

Result<nlohmann::json> CuaInputEngine::pasteText(std::string_view session_id,
                                                 const CuaWindowInfo& win,
                                                 std::string_view text,
                                                 std::string_view format,
                                                 bool use_system_input,
                                                 std::stop_token stop,
                                                 bool preserve_clipboard,
                                                 size_t max_clipboard_bytes) {
  std::scoped_lock lk(impl_->mu);
  if (impl_->hasAnyHeld(session_id, win.hwnd_val)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Release held keys/buttons before calling paste");
  }
  if (!use_system_input) {
    return impl_->bg.bgPaste(win, text, format, stop, preserve_clipboard, max_clipboard_bytes);
  }

  const std::string fmt = toLowerAscii(format.empty() ? "text" : format);
  if (fmt != "text" && fmt != "html") {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "format must be 'text' or 'html'");
  }
  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();

  ScopedClipboardPreserver clip_guard(preserve_clipboard, /*settle_ms=*/120, stop, max_clipboard_bytes);
  if (auto cw = clip_guard.writePayload(text, fmt == "html"); !cw) return cw.error();

  std::vector<INPUT> seq{
      makeKeyInput(VK_CONTROL, false, false),
      makeKeyInput('V', false, false),
      makeKeyInput('V', false, true),
      makeKeyInput(VK_CONTROL, false, true),
  };
  if (auto r = dispatchInputs(seq); !r) return r.error();
  clip_guard.markPasted();
  return nlohmann::json{{"dispatched", true}, {"format", fmt}, {"bytes", text.size()}, {"route", "system-input"}};
}

Result<nlohmann::json> CuaInputEngine::pressKey(std::string_view session_id,
                                                const CuaWindowInfo& win,
                                                std::string_view key,
                                                const std::vector<std::string>& modifiers,
                                                bool use_system_input,
                                                std::stop_token stop) {
  std::scoped_lock lk(impl_->mu);
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  auto chord = parseKeyChord(key, modifiers, hwnd);
  if (!chord) return chord.error();
  const auto& [mods, main_spec] = *chord;

  for (const auto& m : mods) {
    if (impl_->hasHeldKey(session_id, m.vk, win.hwnd_val)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Modifier key already held down");
    }
  }
  if (impl_->hasHeldKey(session_id, main_spec.vk, win.hwnd_val)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Key already held down");
  }

  if (!use_system_input) {
    std::vector<BgKeyStep> steps;
    steps.reserve(mods.size() * 2 + 2);
    for (const auto& m : mods) steps.push_back({m.vk, m.extended, true});
    steps.push_back({main_spec.vk, main_spec.extended, true});
    steps.push_back({main_spec.vk, main_spec.extended, false});
    for (auto it = mods.rbegin(); it != mods.rend(); ++it) steps.push_back({it->vk, it->extended, false});
    return impl_->bg.bgPressKey(win, key, steps, stop);
  }

  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  std::vector<INPUT> seq;
  for (const auto& m : mods) seq.push_back(makeKeyInput(m.vk, m.extended, false));
  seq.push_back(makeKeyInput(main_spec.vk, main_spec.extended, false));
  seq.push_back(makeKeyInput(main_spec.vk, main_spec.extended, true));
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) seq.push_back(makeKeyInput(it->vk, it->extended, true));

  if (auto r = dispatchInputs(seq); !r) return r.error();
  return nlohmann::json{{"dispatched", true}, {"key", std::string(key)}, {"route", "system-input"}};
}

Result<nlohmann::json> CuaInputEngine::sendKeyEvent(std::string_view session_id,
                                                    const CuaWindowInfo& win,
                                                    std::string_view key,
                                                    std::string_view direction,
                                                    bool use_system_input,
                                                    std::string_view app_handle) {
  std::scoped_lock lk(impl_->mu);
  {
    std::scoped_lock hlk(impl_->held_mu);
    impl_->pruneDeadBackgroundLocked();
  }
  const std::string dir = toLowerAscii(trimAscii(direction));
  if (dir != "down" && dir != "up") {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "direction must be 'down' or 'up'");
  }

  const std::string sid(session_id);
  if (dir == "down") {
    if (use_system_input) {
      auto fg = requireWindowForeground(win);
      if (!fg) return fg.error();
    }
    auto sp = resolveKeyToken(key, reinterpret_cast<HWND>(win.hwnd_val));
    if (!sp) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unrecognized key: " + std::string(key));
    if (sp->implicit_mods != 0) {
      return Error::make(ErrorDomain::Tool, "UNSUPPORTED",
                         "send_key_event requires an unshifted physical key; hold Shift separately or use press_key/type_text");
    }
    if (impl_->hasHeldKey(sid, sp->vk, win.hwnd_val)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Key already held down: " + sp->norm_label);
    }
    if (!use_system_input) {
      auto rec = impl_->bg.bgSendKeyDown(win, sp->vk, sp->extended);
      if (!rec) return rec.error();
      {
        std::scoped_lock hlk(impl_->held_mu);
        CuaHeldInput held{false, true, win.hwnd_val, *rec, sp->norm_label, sp->vk, sp->extended, {}};
        held.app_handle = std::string(app_handle);
        held.window_id = win.window_id;
        impl_->held_by_session[sid].push_back(std::move(held));
      }
      return nlohmann::json{{"dispatched", true}, {"key", sp->norm_label}, {"direction", dir}, {"route", "window-message"}};
    }
    std::vector<INPUT> seq{makeKeyInput(sp->vk, sp->extended, false)};
    if (auto r = dispatchInputs(seq); !r) return r.error();
    {
      std::scoped_lock hlk(impl_->held_mu);
      CuaHeldInput held{false, false, win.hwnd_val, 0, sp->norm_label, sp->vk, sp->extended, {}};
      held.app_handle = std::string(app_handle);
      held.window_id = win.window_id;
      impl_->held_by_session[sid].push_back(std::move(held));
    }
    return nlohmann::json{{"dispatched", true}, {"key", sp->norm_label}, {"direction", dir}, {"route", "system-input"}};
  }

  // 释放键自动沿用按住时记录的真实路由（Level 1 或 Level 4）及 vk/extended，防止粘滞键
  const std::string trimmed_key = trimAscii(key);
  const std::string low_key = toLowerAscii(trimmed_key);
  const auto sp = resolveKeyToken(key, reinterpret_cast<HWND>(win.hwnd_val));
  if (sp.has_value() && sp->implicit_mods != 0) {
    return Error::make(ErrorDomain::Tool, "UNSUPPORTED",
                       "send_key_event requires an unshifted physical key; hold Shift separately or use press_key/type_text");
  }
  const std::string norm_key = sp ? sp->norm_label : trimmed_key;

  std::scoped_lock hlk(impl_->held_mu);
  impl_->pruneDeadBackgroundLocked();
  auto sit = impl_->held_by_session.find(sid);
  if (sit != impl_->held_by_session.end()) {
    auto& vec = sit->second;
    auto hit = std::find_if(vec.begin(), vec.end(), [&](const CuaHeldInput& h) {
      if (h.is_mouse) return false;
      if (h.label == norm_key || toLowerAscii(h.label) == low_key) return true;
      return sp.has_value() && sp->implicit_mods == 0 && h.vk == sp->vk;
    });
    if (hit != vec.end()) {
      const CuaHeldInput held = *hit;
      if (held.is_background) {
        auto r = impl_->bg.bgSendKeyUp(held.target_hwnd, held.recipient_hwnd, held.vk, held.extended);
        if (!r) return r.error();
      } else {
        std::vector<INPUT> seq{makeKeyInput(held.vk, held.extended, true)};
        if (auto r = dispatchInputs(seq); !r) return r.error();
      }
      vec.erase(hit);
      if (vec.empty()) impl_->held_by_session.erase(sit);
      return nlohmann::json{{"dispatched", true},
                            {"key", held.label},
                            {"direction", dir},
                            {"route", held.is_background ? "window-message" : "system-input"}};
    }
  }
  if (!sp) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unrecognized key: " + std::string(key));
  }
  return Error::make(ErrorDomain::Tool, "INPUT_NOT_HELD", "Key is not currently held by this session");
}

std::vector<std::string> CuaInputEngine::heldLabels(std::string_view session_id) const {
  std::scoped_lock lk(impl_->held_mu);
  impl_->pruneDeadBackgroundLocked();
  std::vector<std::string> out;
  if (auto it = impl_->held_by_session.find(std::string(session_id)); it != impl_->held_by_session.end()) {
    for (const auto& h : it->second) out.push_back(h.label);
  }
  return out;
}

std::vector<CuaHeldInput> CuaInputEngine::heldInputs(std::string_view session_id) const {
  std::scoped_lock lk(impl_->held_mu);
  impl_->pruneDeadBackgroundLocked();
  if (auto it = impl_->held_by_session.find(std::string(session_id)); it != impl_->held_by_session.end()) {
    return it->second;
  }
  return {};
}

int CuaInputEngine::releaseHeldInputs(std::string_view session_id) {
  // 不获取 mu：click/drag 长按睡眠期间也须能立即释放已登记的按住输入
  return impl_->releaseSession(std::string(session_id));
}

std::vector<CuaHeldInput> CuaInputEngine::releaseHeldInputsDetailed(std::string_view session_id) {
  std::vector<CuaHeldInput> released;
  impl_->releaseSession(std::string(session_id), &released);
  return released;
}

void CuaInputEngine::releaseAllSessions() {
  std::vector<std::string> sids;
  {
    std::scoped_lock hlk(impl_->held_mu);
    impl_->pruneDeadBackgroundLocked();
    sids.reserve(impl_->held_by_session.size());
    for (const auto& [k, _] : impl_->held_by_session) sids.push_back(k);
  }
  for (const auto& s : sids) (void)impl_->releaseSession(s);
}

#else

struct CuaInputEngine::Impl {};
CuaInputEngine::CuaInputEngine() : impl_(std::make_unique<Impl>()) {}
CuaInputEngine::~CuaInputEngine() = default;
void CuaInputEngine::clearWindowState(uintptr_t) {}
Result<nlohmann::json> CuaInputEngine::mouseMove(std::string_view, const CuaWindowInfo&, int, int, bool) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::click(std::string_view, const CuaWindowInfo&, int, int, std::string_view, int, const std::vector<std::string>&, int, int, bool, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::toggleMouse(std::string_view, const CuaWindowInfo&, std::string_view, std::string_view, bool, std::string_view) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::drag(std::string_view, const CuaWindowInfo&, int, int, int, int, std::string_view, const std::vector<std::string>&, int, int, bool, std::stop_token, std::function<void(int, int)>) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::scroll(std::string_view, const CuaWindowInfo&, int, int, double, double) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::typeText(std::string_view, const CuaWindowInfo&, std::string_view, bool, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::pasteText(std::string_view, const CuaWindowInfo&, std::string_view, std::string_view, bool, std::stop_token, bool, size_t) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::pressKey(std::string_view, const CuaWindowInfo&, std::string_view, const std::vector<std::string>&, bool, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::sendKeyEvent(std::string_view, const CuaWindowInfo&, std::string_view, std::string_view, bool, std::string_view) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
std::vector<std::string> CuaInputEngine::heldLabels(std::string_view) const { return {}; }
int CuaInputEngine::releaseHeldInputs(std::string_view) { return 0; }
std::vector<CuaHeldInput> CuaInputEngine::heldInputs(std::string_view) const { return {}; }
std::vector<CuaHeldInput> CuaInputEngine::releaseHeldInputsDetailed(std::string_view) { return {}; }
void CuaInputEngine::releaseAllSessions() {}

#endif

}  // namespace dsh::plugin::cua
