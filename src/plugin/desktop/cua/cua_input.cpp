#include "plugin/desktop/cua/cua_backend.h"
#include "plugin/desktop/cua/cua_types.h"

#include "base/utf.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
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

  // "plus" 对应 '+'；单 ASCII 大写字母统一转小写（对齐原版 Input.cs），避免 Ctrl+S 等快捷键被 VkKeyScanExW 附加隐式 Shift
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
  return in;
}

Result<void> dispatchInputs(std::vector<INPUT>& inputs) {
  if (inputs.empty()) return Result<void>::success();
  const UINT sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
  if (sent != static_cast<UINT>(inputs.size())) {
    const DWORD err = GetLastError();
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

// 按 Windows CF_HTML 规范组装带精确 10 位字节偏移头的剪贴板 HTML 载荷
std::string buildCfHtmlPayload(std::string_view html_fragment) {
  const std::string pre = "<html><body><!--StartFragment-->";
  const std::string post = "<!--EndFragment--></body></html>";
  const std::string header_tmpl =
      "Version:0.9\r\n"
      "StartHTML:0000000000\r\n"
      "EndHTML:0000000000\r\n"
      "StartFragment:0000000000\r\n"
      "EndFragment:0000000000\r\n";
  const size_t start_html = header_tmpl.size();
  const size_t start_frag = start_html + pre.size();
  const size_t end_frag = start_frag + html_fragment.size();
  const size_t end_html = end_frag + post.size();
  char hdr[256]{};
  std::snprintf(hdr, sizeof(hdr),
                "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
                start_html, end_html, start_frag, end_frag);
  return std::string(hdr) + pre + std::string(html_fragment) + post;
}

Result<void> writeClipboardTextOrHtml(std::string_view text, bool is_html) {
  HWND clip_hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
  struct WinGuard {
    HWND h = nullptr;
    ~WinGuard() { if (h) DestroyWindow(h); }
  } wg{clip_hwnd};
  bool opened = false;
  for (int i = 0; i < 8; ++i) {
    if (OpenClipboard(clip_hwnd)) { opened = true; break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  if (!opened) {
    return Error::make(ErrorDomain::Tool, "CLIPBOARD_BUSY", "Failed to open Windows clipboard");
  }
  struct ClipGuard { ~ClipGuard() { CloseClipboard(); } } cg;
  if (!EmptyClipboard()) {
    return Error::make(ErrorDomain::Tool, "CLIPBOARD_FAILED", "EmptyClipboard failed");
  }

  auto setMem = [](UINT fmt, const void* src, size_t bytes) -> bool {
    HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hg) return false;
    void* dst = GlobalLock(hg);
    if (!dst) { GlobalFree(hg); return false; }
    std::memcpy(dst, src, bytes);
    GlobalUnlock(hg);
    if (!SetClipboardData(fmt, hg)) {
      GlobalFree(hg);
      return false;
    }
    return true;
  };

  if (is_html) {
    const UINT cf_html = RegisterClipboardFormatW(L"HTML Format");
    const std::string cf_payload = buildCfHtmlPayload(text);
    if (cf_html == 0 || !setMem(cf_html, cf_payload.c_str(), cf_payload.size() + 1)) {
      return Error::make(ErrorDomain::Tool, "CLIPBOARD_FAILED", "Failed to write HTML Format to clipboard");
    }
  }
  // 始终附带 CF_UNICODETEXT 兼容纯文本输入框
  const std::wstring wt = utf::utf8ToWide(text);
  if (!setMem(CF_UNICODETEXT, wt.c_str(), (wt.size() + 1) * sizeof(wchar_t))) {
    return Error::make(ErrorDomain::Tool, "CLIPBOARD_FAILED", "Failed to write CF_UNICODETEXT to clipboard");
  }
  return Result<void>::success();
}

}  // namespace

struct CuaInputEngine::Impl {
  mutable std::mutex mu;
  std::unordered_map<std::string, std::vector<CuaHeldInput>> held_by_session;

  bool hasHeldKey(std::string_view sid, uint16_t vk) const {
    auto it = held_by_session.find(std::string(sid));
    if (it == held_by_session.end()) return false;
    return std::any_of(it->second.begin(), it->second.end(),
                       [vk](const CuaHeldInput& h) { return !h.is_mouse && h.vk == vk; });
  }

  bool hasHeldMouse(std::string_view sid, std::string_view btn) const {
    auto it = held_by_session.find(std::string(sid));
    if (it == held_by_session.end()) return false;
    return std::any_of(it->second.begin(), it->second.end(),
                       [btn](const CuaHeldInput& h) { return h.is_mouse && h.mouse_button == btn; });
  }

  bool hasAnyHeld(std::string_view sid) const {
    auto it = held_by_session.find(std::string(sid));
    return it != held_by_session.end() && !it->second.empty();
  }

  // 严格逆序释放指定会话按住的全部键与鼠标键，防止粘滞键
  int releaseSessionLocked(const std::string& sid) {
    auto it = held_by_session.find(sid);
    if (it == held_by_session.end() || it->second.empty()) return 0;
    auto list = std::move(it->second);
    held_by_session.erase(it);
    std::vector<INPUT> ups;
    ups.reserve(list.size());
    for (auto rit = list.rbegin(); rit != list.rend(); ++rit) {
      if (rit->is_mouse) {
        DWORD d = 0, u = 0;
        std::string norm;
        if (mapMouseButtonFlags(rit->mouse_button, d, u, norm)) {
          INPUT in{};
          in.type = INPUT_MOUSE;
          in.mi.dwFlags = u;
          ups.push_back(in);
        }
      } else {
        ups.push_back(makeKeyInput(rit->vk, rit->extended, true));
      }
    }
    if (!ups.empty()) {
      (void)SendInput(static_cast<UINT>(ups.size()), ups.data(), sizeof(INPUT));
    }
    return static_cast<int>(list.size());
  }
};

CuaInputEngine::CuaInputEngine() : impl_(std::make_unique<Impl>()) {}
CuaInputEngine::~CuaInputEngine() { releaseAllSessions(); }

Result<nlohmann::json> CuaInputEngine::mouseMove(std::string_view, const CuaWindowInfo& win, int sx, int sy) {
  std::scoped_lock lk(impl_->mu);
  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  if (auto obs = requirePointUnobscured(*fg, sx, sy); !obs) return obs.error();
  std::vector<INPUT> seq{makeAbsMoveInput(sx, sy)};
  if (auto r = dispatchInputs(seq); !r) return r.error();
  return nlohmann::json{{"dispatched", true}, {"x", sx}, {"y", sy}};
}

Result<nlohmann::json> CuaInputEngine::click(std::string_view session_id,
                                             const CuaWindowInfo& win,
                                             int sx,
                                             int sy,
                                             std::string_view button,
                                             int clicks,
                                             const std::vector<std::string>& modifiers,
                                             int hold_ms,
                                             std::stop_token stop) {
  std::scoped_lock lk(impl_->mu);
  DWORD down_f = 0, up_f = 0;
  std::string norm_btn;
  if (!mapMouseButtonFlags(button, down_f, up_f, norm_btn)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button: " + std::string(button));
  }
  if (impl_->hasHeldMouse(session_id, norm_btn)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Mouse button '" + norm_btn + "' is currently held down");
  }
  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  if (auto obs = requirePointUnobscured(*fg, sx, sy); !obs) return obs.error();

  std::vector<KeySpec> mod_specs;
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  for (const auto& m : modifiers) {
    auto sp = resolveKeyToken(m, hwnd);
    if (!sp) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unknown modifier key: " + m);
    if (impl_->hasHeldKey(session_id, sp->vk)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Modifier key '" + m + "' is currently held down");
    }
    // 按虚拟键码去重，避免别名重复（如 ["ctrl", "control"]）重复下发按压
    if (std::none_of(mod_specs.begin(), mod_specs.end(), [&](const KeySpec& k) { return k.vk == sp->vk; })) {
      mod_specs.push_back(*sp);
    }
  }

  std::vector<KeySpec> pressed_mods;
  bool btn_pressed = false;
  auto cleanup = [&]() {
    std::vector<INPUT> rel;
    if (btn_pressed) {
      INPUT in{};
      in.type = INPUT_MOUSE;
      in.mi.dwFlags = up_f;
      rel.push_back(in);
      btn_pressed = false;
    }
    for (auto it = pressed_mods.rbegin(); it != pressed_mods.rend(); ++it) {
      rel.push_back(makeKeyInput(it->vk, it->extended, true));
    }
    pressed_mods.clear();
    if (!rel.empty()) (void)SendInput(static_cast<UINT>(rel.size()), rel.data(), sizeof(INPUT));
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
  const int eff_hold = std::clamp(hold_ms, 0, 5000);
  for (int i = 0; i < eff_clicks; ++i) {
    if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Click cancelled");
    INPUT dn{}; dn.type = INPUT_MOUSE; dn.mi.dwFlags = down_f;
    std::vector<INPUT> dn_seq{dn};
    if (auto r = dispatchInputs(dn_seq); !r) return r.error();
    btn_pressed = true;

    if (eff_hold > 0) {
      const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(eff_hold);
      while (std::chrono::steady_clock::now() < end) {
        if (stop.stop_requested()) return Error::make(ErrorDomain::Cancelled, "CANCELLED", "Hold click cancelled");
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    }
    INPUT up{}; up.type = INPUT_MOUSE; up.mi.dwFlags = up_f;
    std::vector<INPUT> up_seq{up};
    if (auto r = dispatchInputs(up_seq); !r) return r.error();
    btn_pressed = false;
    if (i + 1 < eff_clicks) std::this_thread::sleep_for(std::chrono::milliseconds(35));
  }
  cleanup();
  return nlohmann::json{{"dispatched", true}, {"button", norm_btn}, {"clicks", eff_clicks}, {"x", sx}, {"y", sy}};
}

Result<nlohmann::json> CuaInputEngine::toggleMouse(std::string_view session_id,
                                                   const CuaWindowInfo& win,
                                                   std::string_view button,
                                                   std::string_view direction) {
  std::scoped_lock lk(impl_->mu);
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
    if (impl_->hasHeldMouse(sid, norm_btn)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Mouse button already held down");
    }
    auto fg = requireWindowForeground(win);
    if (!fg) return fg.error();
    POINT cur{};
    if (GetCursorPos(&cur)) {
      if (auto obs = requirePointUnobscured(*fg, cur.x, cur.y); !obs) return obs.error();
    }
    INPUT dn{}; dn.type = INPUT_MOUSE; dn.mi.dwFlags = down_f;
    std::vector<INPUT> seq{dn};
    if (auto r = dispatchInputs(seq); !r) return r.error();
    impl_->held_by_session[sid].push_back(CuaHeldInput{true, "mouse:" + norm_btn, 0, false, norm_btn});
  } else {
    // 仅允许释放当前会话持有的按键；确认持有后跳过前台窗口校验，避免切出后台导致粘滞按键
    if (!impl_->hasHeldMouse(sid, norm_btn)) {
      return Error::make(ErrorDomain::Tool, "INPUT_NOT_HELD", "Mouse button is not currently held by this session");
    }
    INPUT up{}; up.type = INPUT_MOUSE; up.mi.dwFlags = up_f;
    std::vector<INPUT> seq{up};
    if (auto r = dispatchInputs(seq); !r) return r.error();
    if (auto it = impl_->held_by_session.find(sid); it != impl_->held_by_session.end()) {
      auto& vec = it->second;
      vec.erase(std::remove_if(vec.begin(), vec.end(),
                               [&](const CuaHeldInput& h) { return h.is_mouse && h.mouse_button == norm_btn; }),
                vec.end());
      if (vec.empty()) impl_->held_by_session.erase(it);
    }
  }
  return nlohmann::json{{"dispatched", true}, {"button", norm_btn}, {"direction", dir}};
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
                                            std::stop_token stop,
                                            std::function<void(int, int)> on_step) {
  std::scoped_lock lk(impl_->mu);
  DWORD down_f = 0, up_f = 0;
  std::string norm_btn;
  if (!mapMouseButtonFlags(button, down_f, up_f, norm_btn)) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unsupported mouse button");
  }
  if (impl_->hasHeldMouse(session_id, norm_btn)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Mouse button already held down");
  }
  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  if (auto obs = requirePointUnobscured(*fg, from_x, from_y); !obs) return obs.error();

  std::vector<KeySpec> mod_specs;
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);
  for (const auto& m : modifiers) {
    auto sp = resolveKeyToken(m, hwnd);
    if (!sp) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unknown modifier key: " + m);
    if (impl_->hasHeldKey(session_id, sp->vk)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Modifier key '" + m + "' is currently held down");
    }
    // 按虚拟键码去重，避免别名重复（如 ["ctrl", "control"]）重复下发按压
    if (std::none_of(mod_specs.begin(), mod_specs.end(), [&](const KeySpec& k) { return k.vk == sp->vk; })) {
      mod_specs.push_back(*sp);
    }
  }

  std::vector<KeySpec> pressed_mods;
  bool btn_down = false;
  auto cleanup = [&]() {
    std::vector<INPUT> rel;
    if (btn_down) {
      INPUT up{}; up.type = INPUT_MOUSE; up.mi.dwFlags = up_f;
      rel.push_back(up);
      btn_down = false;
    }
    for (auto it = pressed_mods.rbegin(); it != pressed_mods.rend(); ++it) {
      rel.push_back(makeKeyInput(it->vk, it->extended, true));
    }
    pressed_mods.clear();
    if (!rel.empty()) (void)SendInput(static_cast<UINT>(rel.size()), rel.data(), sizeof(INPUT));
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
  INPUT dn{}; dn.type = INPUT_MOUSE; dn.mi.dwFlags = down_f;
  std::vector<INPUT> dn_seq{dn};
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
    std::this_thread::sleep_for(std::chrono::milliseconds(step_ms));
  }
  cleanup();
  return nlohmann::json{{"dispatched", true}, {"from", {from_x, from_y}}, {"to", {to_x, to_y}}};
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
    INPUT w{};
    w.type = INPUT_MOUSE;
    w.mi.dwFlags = MOUSEEVENTF_WHEEL;
    w.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(std::lround((clamped_y * WHEEL_DELTA) / wheel_lines)));
    seq.push_back(w);
  }
  if (std::abs(clamped_x) > 1e-3) {
    // 对齐原版 cua-windows Input.cs：delta_lines_x > 0 向左滚动（揭示左侧内容），Win32 HWHEEL 正值向右故取反
    INPUT w{};
    w.type = INPUT_MOUSE;
    w.mi.dwFlags = MOUSEEVENTF_HWHEEL;
    w.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(std::lround((-clamped_x * WHEEL_DELTA) / wheel_chars)));
    seq.push_back(w);
  }
  if (auto r = dispatchInputs(seq); !r) return r.error();
  return nlohmann::json{{"dispatched", true}, {"delta_lines_x", clamped_x}, {"delta_lines_y", clamped_y}};
}

Result<nlohmann::json> CuaInputEngine::typeText(std::string_view session_id,
                                                const CuaWindowInfo& win,
                                                std::string_view text,
                                                std::stop_token stop) {
  std::scoped_lock lk(impl_->mu);
  if (text.find('\0') != std::string_view::npos) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "NUL character is not allowed in type_text");
  }
  if (impl_->hasAnyHeld(session_id)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Release held keys/buttons before calling type_text");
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
    // 禁止在 UTF-16 代理对高代理与低代理之间切分批次，保证辅助平面字符（如 Emoji）完整投递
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
  return nlohmann::json{{"dispatched", true}, {"bytes", text.size()}};
}

Result<nlohmann::json> CuaInputEngine::pasteText(std::string_view session_id,
                                                 const CuaWindowInfo& win,
                                                 std::string_view text,
                                                 std::string_view format,
                                                 std::stop_token,
                                                 bool preserve_clipboard) {
  std::scoped_lock lk(impl_->mu);
  if (impl_->hasAnyHeld(session_id)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Release held keys/buttons before calling paste");
  }
  const std::string fmt = toLowerAscii(format.empty() ? "text" : format);
  if (fmt != "text" && fmt != "html") {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "format must be 'text' or 'html'");
  }
  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  ScopedClipboardPreserver clip_guard(preserve_clipboard);
  if (auto cw = writeClipboardTextOrHtml(text, fmt == "html"); !cw) return cw.error();
  clip_guard.markWrittenAfterPaste();

  std::vector<INPUT> seq{
      makeKeyInput(VK_CONTROL, false, false),
      makeKeyInput('V', false, false),
      makeKeyInput('V', false, true),
      makeKeyInput(VK_CONTROL, false, true),
  };
  if (auto r = dispatchInputs(seq); !r) return r.error();
  return nlohmann::json{{"dispatched", true}, {"format", fmt}, {"bytes", text.size()}};
}

Result<nlohmann::json> CuaInputEngine::pressKey(std::string_view session_id,
                                                const CuaWindowInfo& win,
                                                std::string_view key,
                                                const std::vector<std::string>& modifiers) {
  std::scoped_lock lk(impl_->mu);
  auto fg = requireWindowForeground(win);
  if (!fg) return fg.error();
  HWND hwnd = reinterpret_cast<HWND>(win.hwnd_val);

  std::vector<KeySpec> mods;
  // 按虚拟键码去重，避免修饰键别名重复（如 ["ctrl", "control"] 或 "Ctrl+Control+C"）重复压栈与下发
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
      size_t plus = key_sv.find('+', pos);
      const bool trailing_plus = (plus == pos && plus + 1 == key_sv.size());
      std::string_view part = (plus == std::string_view::npos) ? key_sv.substr(pos)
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
  // 补齐 VkKeyScanExW 解析出的隐式修饰位（如 '!' 或 '+' 需要 Shift）
  if (main_spec->implicit_mods & 1) appendModUnique(KeySpec{VK_SHIFT, false, 0, ""});
  if (main_spec->implicit_mods & 2) appendModUnique(KeySpec{VK_CONTROL, false, 0, ""});
  if (main_spec->implicit_mods & 4) appendModUnique(KeySpec{VK_MENU, false, 0, ""});

  for (const auto& m : mods) {
    if (impl_->hasHeldKey(session_id, m.vk)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Modifier key already held down");
    }
  }
  if (impl_->hasHeldKey(session_id, main_spec->vk)) {
    return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Key already held down");
  }

  std::vector<INPUT> seq;
  for (const auto& m : mods) seq.push_back(makeKeyInput(m.vk, m.extended, false));
  seq.push_back(makeKeyInput(main_spec->vk, main_spec->extended, false));
  seq.push_back(makeKeyInput(main_spec->vk, main_spec->extended, true));
  for (auto it = mods.rbegin(); it != mods.rend(); ++it) seq.push_back(makeKeyInput(it->vk, it->extended, true));

  if (auto r = dispatchInputs(seq); !r) return r.error();
  return nlohmann::json{{"dispatched", true}, {"key", std::string(key)}};
}

Result<nlohmann::json> CuaInputEngine::sendKeyEvent(std::string_view session_id,
                                                    const CuaWindowInfo& win,
                                                    std::string_view key,
                                                    std::string_view direction) {
  std::scoped_lock lk(impl_->mu);
  const std::string dir = toLowerAscii(trimAscii(direction));
  if (dir != "down" && dir != "up") {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "direction must be 'down' or 'up'");
  }

  const std::string sid(session_id);
  if (dir == "down") {
    auto fg = requireWindowForeground(win);
    if (!fg) return fg.error();
    auto sp = resolveKeyToken(key, reinterpret_cast<HWND>(win.hwnd_val));
    if (!sp) return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unrecognized key: " + std::string(key));
    if (sp->implicit_mods != 0) {
      return Error::make(ErrorDomain::Tool, "UNSUPPORTED",
                         "send_key_event requires an unshifted physical key; hold Shift separately or use press_key/type_text");
    }
    if (impl_->hasHeldKey(sid, sp->vk)) {
      return Error::make(ErrorDomain::Tool, "INPUT_BUSY", "Key already held down: " + sp->norm_label);
    }
    std::vector<INPUT> seq{makeKeyInput(sp->vk, sp->extended, false)};
    if (auto r = dispatchInputs(seq); !r) return r.error();
    impl_->held_by_session[sid].push_back(CuaHeldInput{false, sp->norm_label, sp->vk, sp->extended, {}});
    return nlohmann::json{{"dispatched", true}, {"key", sp->norm_label}, {"direction", dir}};
  }

  // 释放键仅针对当前会话已按住的键，跳过前台窗口校验并沿用按下时记录的 vk/extended 防止粘滞键
  const std::string trimmed_key = trimAscii(key);
  const std::string low_key = toLowerAscii(trimmed_key);
  const auto sp = resolveKeyToken(key, reinterpret_cast<HWND>(win.hwnd_val));
  if (sp.has_value() && sp->implicit_mods != 0) {
    return Error::make(ErrorDomain::Tool, "UNSUPPORTED",
                       "send_key_event requires an unshifted physical key; hold Shift separately or use press_key/type_text");
  }
  const std::string norm_key = sp ? sp->norm_label : trimmed_key;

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
      std::vector<INPUT> seq{makeKeyInput(held.vk, held.extended, true)};
      if (auto r = dispatchInputs(seq); !r) return r.error();
      vec.erase(hit);
      if (vec.empty()) impl_->held_by_session.erase(sit);
      return nlohmann::json{{"dispatched", true}, {"key", held.label}, {"direction", dir}};
    }
  }
  if (!sp) {
    return Error::make(ErrorDomain::Tool, "INVALID_ARGUMENT", "Unrecognized key: " + std::string(key));
  }
  return Error::make(ErrorDomain::Tool, "INPUT_NOT_HELD", "Key is not currently held by this session");
}

std::vector<std::string> CuaInputEngine::heldLabels(std::string_view session_id) const {
  std::scoped_lock lk(impl_->mu);
  std::vector<std::string> out;
  if (auto it = impl_->held_by_session.find(std::string(session_id)); it != impl_->held_by_session.end()) {
    for (const auto& h : it->second) out.push_back(h.label);
  }
  return out;
}

int CuaInputEngine::releaseHeldInputs(std::string_view session_id) {
  std::scoped_lock lk(impl_->mu);
  return impl_->releaseSessionLocked(std::string(session_id));
}

void CuaInputEngine::releaseAllSessions() {
  std::scoped_lock lk(impl_->mu);
  std::vector<std::string> sids;
  for (const auto& [k, _] : impl_->held_by_session) sids.push_back(k);
  for (const auto& s : sids) (void)impl_->releaseSessionLocked(s);
}

#else

struct CuaInputEngine::Impl {};
CuaInputEngine::CuaInputEngine() : impl_(std::make_unique<Impl>()) {}
CuaInputEngine::~CuaInputEngine() = default;
Result<nlohmann::json> CuaInputEngine::mouseMove(std::string_view, const CuaWindowInfo&, int, int) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::click(std::string_view, const CuaWindowInfo&, int, int, std::string_view, int, const std::vector<std::string>&, int, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::toggleMouse(std::string_view, const CuaWindowInfo&, std::string_view, std::string_view) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::drag(std::string_view, const CuaWindowInfo&, int, int, int, int, std::string_view, const std::vector<std::string>&, int, int, std::stop_token, std::function<void(int, int)>) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::scroll(std::string_view, const CuaWindowInfo&, int, int, double, double) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::typeText(std::string_view, const CuaWindowInfo&, std::string_view, std::stop_token) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::pasteText(std::string_view, const CuaWindowInfo&, std::string_view, std::string_view, std::stop_token, bool) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::pressKey(std::string_view, const CuaWindowInfo&, std::string_view, const std::vector<std::string>&) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
Result<nlohmann::json> CuaInputEngine::sendKeyEvent(std::string_view, const CuaWindowInfo&, std::string_view, std::string_view) { return Error::make(ErrorDomain::Tool, "UNSUPPORTED", "Windows host required"); }
std::vector<std::string> CuaInputEngine::heldLabels(std::string_view) const { return {}; }
int CuaInputEngine::releaseHeldInputs(std::string_view) { return 0; }
void CuaInputEngine::releaseAllSessions() {}

#endif

}  // namespace dsh::plugin::cua
