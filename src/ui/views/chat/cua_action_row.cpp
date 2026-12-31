#include "ui/views/chat/cua_action_row.h"

#include "base/utf.h"
#include "ui/theme/dsh_icons.h"
#include "ui/theme/motion_primitives.h"
#include "ui/views/chat/tool_card_blocks.h"
#include "ui/widgets/view_common.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace dsh::ui {

namespace {

constexpr size_t kDetailMaxLength = 200;

enum class CuaKeyPlatform : uint8_t { Windows = 0, MacOs };

enum class CuaActionKind : uint8_t {
  Unknown = 0,
  GetCapabilities, ListApps, FindApps, FindAllApps, GetApp, LaunchApp, Activate, Show,
  ListWindows, GetState, GetAppState, GetStateChanges, GetAppStateChanges,
  ListActions, GetActionSchema, PerformAction,
  MouseMove, Click, DoubleClick, RightClick, MiddleClick, RightDoubleClick, MiddleDoubleClick,
  ClickAndHold, DoubleClickAndHold, RightClickAndHold, MiddleClickAndHold,
  RightDoubleClickAndHold, MiddleDoubleClickAndHold,
  MouseDown, MouseUp, RightMouseDown, RightMouseUp, MiddleMouseDown, MiddleMouseUp,
  Drag, RightDrag, MiddleDrag, Scroll,
  SetValue, SelectText, PlaceCursorBefore, PlaceCursorAfter,
  TypeText, Paste, PressKey, KeyDown, KeyUp, ReleaseHeldInputs,
  Screenshot,
};

enum class CuaDetailType : uint8_t { None = 0, Text, Plain, Keys, Scroll };

struct CuaActionDetail {
  CuaDetailType type = CuaDetailType::None;
  std::string text;
  std::vector<std::string> modifiers;
  std::string key;
  double scroll_x = 0.0;
  double scroll_y = 0.0;
};

struct CuaActionModel {
  CuaActionKind kind = CuaActionKind::Unknown;
  std::vector<std::string> modifiers;
  CuaActionDetail detail;
};

std::string toLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

std::string capitalizeFirstAscii(std::string_view s) {
  if (s.empty()) return {};
  std::string out(s);
  const unsigned char c = static_cast<unsigned char>(out[0]);
  if (c >= 'a' && c <= 'z') out[0] = static_cast<char>(std::toupper(c));
  return out;
}

std::string trimAscii(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return std::string(s.substr(b, e - b));
}

// 截取首行且不超过 200 字符，超长或跨行补省略号
std::string excerptFirstLine(std::string_view text) {
  size_t nl = text.find('\n');
  if (nl != std::string_view::npos && nl > 0 && text[nl - 1] == '\r') --nl;
  const std::string_view line = (nl == std::string_view::npos) ? text : text.substr(0, nl);
  std::wstring w = utf::utf8ToWide(line);
  const bool cut_len = w.size() > kDetailMaxLength;
  if (cut_len) w.resize(kDetailMaxLength);
  std::string out = utf::wideToUtf8(w);
  if (cut_len || nl != std::string_view::npos) out += "…";
  return out;
}

std::vector<std::string> readStringList(const nlohmann::json& j, const char* key) {
  std::vector<std::string> out;
  if (j.is_object() && j.contains(key) && j[key].is_array()) {
    for (const auto& item : j[key]) {
      if (item.is_string() && !item.get<std::string>().empty()) {
        out.push_back(item.get<std::string>());
      }
    }
  }
  return out;
}

std::string readStrField(const nlohmann::json& j, const char* k1, const char* k2 = nullptr) {
  if (j.is_object()) {
    if (k1 && j.contains(k1) && j[k1].is_string()) return j[k1].get<std::string>();
    if (k2 && j.contains(k2) && j[k2].is_string()) return j[k2].get<std::string>();
  }
  return {};
}

double readNumField(const nlohmann::json& j, const char* k1, const char* k2 = nullptr, double fallback = 0.0) {
  if (j.is_object()) {
    if (k1 && j.contains(k1) && j[k1].is_number()) return j[k1].get<double>();
    if (k2 && j.contains(k2) && j[k2].is_number()) return j[k2].get<double>();
  }
  return fallback;
}

// 统一归并 DSH-N snake_case 与 camelCase 动作名
std::string canonicalMethod(std::string_view raw) {
  if (raw == "get_capabilities") return "getCapabilities";
  if (raw == "list_apps") return "listApps";
  if (raw == "find_apps") return "findApps";
  if (raw == "get_app") return "getApp";
  if (raw == "launch_app") return "launchApp";
  if (raw == "list_windows") return "listWindows";
  if (raw == "get_state") return "getState";
  if (raw == "list_actions") return "listActions";
  if (raw == "get_action_schema") return "getActionSchema";
  if (raw == "perform_action") return "performAction";
  if (raw == "mouse_move") return "mouseMove";
  if (raw == "toggle_mouse") return "toggleMouse";
  if (raw == "set_value") return "setValue";
  if (raw == "select_text") return "selectText";
  if (raw == "type_text") return "typeText";
  if (raw == "press_key") return "pressKey";
  if (raw == "send_key_event") return "sendKeyEvent";
  if (raw == "release_held_inputs") return "releaseHeldInputs";
  return std::string(raw);
}

// 键盘记法规范化
std::string_view canonicalModifier(std::string_view raw) {
  const std::string l = toLowerAscii(raw);
  if (l == "fn") return "fn";
  if (l == "win" || l == "super" || l == "meta") return "win";
  if (l == "control" || l == "ctrl") return "control";
  if (l == "option" || l == "alt") return "option";
  if (l == "shift") return "shift";
  if (l == "command" || l == "cmd") return "command";
  return {};
}

CuaKeyPlatform detectKeyPlatform(const std::vector<std::string>& names) {
  for (const auto& n : names) {
    const std::string l = toLowerAscii(n);
    if (l == "command" || l == "cmd" || l == "option" || l == "fn") return CuaKeyPlatform::MacOs;
    if (l == "win") return CuaKeyPlatform::Windows;
  }
  return CuaKeyPlatform::Windows;
}

std::string modifierDisplay(std::string_view mod, CuaKeyPlatform plat) {
  if (plat == CuaKeyPlatform::MacOs) {
    if (mod == "fn") return "Fn";
    if (mod == "control") return "⌃";
    if (mod == "option") return "⌥";
    if (mod == "shift") return "⇧";
    if (mod == "command") return "⌘";
    if (mod == "win") return "Win";
  } else {
    if (mod == "fn") return "Fn";
    if (mod == "win") return "Win";
    if (mod == "control") return "Ctrl";
    if (mod == "option") return "Alt";
    if (mod == "shift") return "Shift";
    if (mod == "command") return "Cmd";
  }
  return std::string(mod);
}

std::string keyDisplayName(std::string_view raw, CuaKeyPlatform plat) {
  const std::string l = toLowerAscii(raw);
  if (const auto mod = canonicalModifier(l); !mod.empty()) {
    return modifierDisplay(mod, plat);
  }
  if (l.size() >= 2 && l.size() <= 3 && l[0] == 'f' &&
      std::all_of(l.begin() + 1, l.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
    std::string up = l;
    up[0] = 'F';
    return up;
  }
  if (l.starts_with("kp_")) {
    const std::string_view kp = std::string_view(l).substr(3);
    if (kp == "enter") return "Numpad Enter";
    if (kp == "add" || kp == "plus") return "Numpad +";
    if (kp == "subtract" || kp == "minus") return "Numpad -";
    if (kp == "multiply") return "Numpad *";
    if (kp == "divide") return "Numpad /";
    if (kp == "decimal" || kp == "period") return "Numpad .";
    if (kp == "separator") return "Numpad ,";
    if (kp == "equal") return "Numpad =";
    if (kp == "clear") return "Numpad Clear";
    return "Numpad " + capitalizeFirstAscii(kp);
  }
  if (plat == CuaKeyPlatform::MacOs) {
    if (l == "return" || l == "enter") return "Return";
    if (l == "delete" || l == "backspace") return "Delete";
    if (l == "del" || l == "forward_delete" || l == "forwarddelete") return "Forward Delete";
  } else {
    if (l == "return" || l == "enter") return "Enter";
    if (l == "delete" || l == "forwarddelete" || l == "forward_delete") return "Delete";
    if (l == "backspace") return "Backspace";
  }
  if (l == "tab") return "Tab";
  if (l == "space") return "Space";
  if (l == "escape" || l == "esc") return "Esc";
  if (l == "capslock") return "Caps Lock";
  if (l == "home") return "Home";
  if (l == "end") return "End";
  if (l == "pageup") return "Page Up";
  if (l == "pagedown") return "Page Down";
  if (l == "insert") return "Insert";
  if (l == "numlock") return "Num Lock";
  if (l == "scrolllock") return "Scroll Lock";
  if (l == "printscreen") return "Print Screen";
  if (l == "plus") return "+";
  if (l == "left" || l == "left_arrow" || l == "arrowleft") return "←";
  if (l == "right" || l == "right_arrow" || l == "arrowright") return "→";
  if (l == "up" || l == "up_arrow" || l == "arrowup") return "↑";
  if (l == "down" || l == "down_arrow" || l == "arrowdown") return "↓";
  return capitalizeFirstAscii(raw);
}

std::vector<std::string> orderedModifierParts(const std::vector<std::string>& mods, CuaKeyPlatform plat) {
  static constexpr std::array<std::string_view, 6> kWinOrder = {"fn", "win", "control", "option", "shift", "command"};
  static constexpr std::array<std::string_view, 6> kMacOrder = {"fn", "control", "option", "shift", "command", "win"};
  std::unordered_set<std::string> held;
  std::vector<std::string> unknown;
  for (const auto& m : mods) {
    const auto cm = canonicalModifier(m);
    if (!cm.empty()) held.emplace(cm);
    else if (!m.empty()) unknown.push_back(capitalizeFirstAscii(m));
  }
  std::vector<std::string> out;
  const auto& order = (plat == CuaKeyPlatform::MacOs) ? kMacOrder : kWinOrder;
  for (const auto k : order) {
    if (held.contains(std::string(k))) out.push_back(modifierDisplay(k, plat));
  }
  for (const auto& u : unknown) {
    if (std::find(out.begin(), out.end(), u) == out.end()) out.push_back(u);
  }
  return out;
}

std::string joinParts(const std::vector<std::string>& parts, CuaKeyPlatform plat) {
  std::string out;
  if (plat == CuaKeyPlatform::Windows) {
    for (size_t i = 0; i < parts.size(); ++i) {
      if (i > 0) out.push_back('+');
      out += parts[i];
    }
    return out;
  }
  for (size_t i = 0; i < parts.size(); ++i) {
    out += parts[i];
    if (i + 1 < parts.size() && !parts[i].empty() && std::isalnum(static_cast<unsigned char>(parts[i].front()))) {
      out.push_back(' ');
    }
  }
  return out;
}

// 统一拆分组合键字符串（兼容 "Ctrl+Shift+S"、"Cmd+S"、"Ctrl++"）与显式 modifiers 数组
void splitKeyCombo(const std::vector<std::string>& mods,
                   std::string_view key,
                   std::vector<std::string>& out_mods,
                   std::string& out_key) {
  out_mods = mods;
  out_key = std::string(key);
  if (key.find('+') != std::string_view::npos && key.size() > 1) {
    const bool ends_with_plus = key.ends_with("++");
    const std::string_view parse_view = ends_with_plus ? key.substr(0, key.size() - 1) : key;
    std::vector<std::string> toks;
    size_t pos = 0;
    while (pos <= parse_view.size()) {
      const size_t plus = parse_view.find('+', pos);
      std::string seg =
          trimAscii(plus == std::string_view::npos ? parse_view.substr(pos) : parse_view.substr(pos, plus - pos));
      if (!seg.empty()) toks.push_back(std::move(seg));
      if (plus == std::string_view::npos) break;
      pos = plus + 1;
    }
    if (ends_with_plus) toks.emplace_back("+");
    if (toks.size() >= 2) {
      out_key = std::move(toks.back());
      toks.pop_back();
      for (auto& t : toks) out_mods.push_back(std::move(t));
    }
  }
}

std::string formatKeyChord(const std::vector<std::string>& mods, std::string_view key, CuaKeyPlatform plat) {
  std::vector<std::string> all_mods;
  std::string final_key;
  splitKeyCombo(mods, key, all_mods, final_key);
  auto parts = orderedModifierParts(all_mods, plat);
  parts.push_back(keyDisplayName(final_key, plat));
  return joinParts(parts, plat);
}

std::wstring formatModifiedLabel(const std::vector<std::string>& mods, std::wstring_view label, CuaKeyPlatform plat) {
  auto parts = orderedModifierParts(mods, plat);
  if (parts.empty()) return std::wstring(label);
  const std::wstring prefix = utf::utf8ToWide(joinParts(parts, plat));
  return (plat == CuaKeyPlatform::Windows) ? (prefix + L"+" + std::wstring(label))
                                           : (prefix + L" " + std::wstring(label));
}

CuaActionModel deriveCuaActionModel(std::string_view args_utf8) {
  CuaActionModel model;
  if (args_utf8.empty()) return model;
  nlohmann::json root;
  try {
    root = nlohmann::json::parse(args_utf8);
  } catch (...) {
    return model;
  }
  if (!root.is_object()) return model;

  // 兼容 DSH-N 扁平参数 { "action": "...", ... } 与嵌套 { "method": "...", "params": { ... } }
  std::string raw_method = readStrField(root, "action", "method");
  if (raw_method.empty()) return model;
  const nlohmann::json& params =
      (root.contains("params") && root["params"].is_object()) ? root["params"] : root;
  const std::string method = canonicalMethod(raw_method);

  const std::string btn = readStrField(params, "button", "mouseButton");
  const int btn_idx = (btn == "right") ? 1 : (btn == "middle" ? 2 : 0);

  if (method == "click") {
    const int clicks = static_cast<int>(readNumField(params, "clicks", "clickCount", 1.0));
    const bool held = readNumField(params, "hold_ms", "holdMs", 0.0) > 0.0;
    if (clicks >= 2) {
      static constexpr CuaActionKind kDbl[3] = {
          CuaActionKind::DoubleClick, CuaActionKind::RightDoubleClick, CuaActionKind::MiddleDoubleClick};
      static constexpr CuaActionKind kDblHold[3] = {
          CuaActionKind::DoubleClickAndHold, CuaActionKind::RightDoubleClickAndHold, CuaActionKind::MiddleDoubleClickAndHold};
      model.kind = held ? kDblHold[btn_idx] : kDbl[btn_idx];
    } else {
      static constexpr CuaActionKind kClk[3] = {
          CuaActionKind::Click, CuaActionKind::RightClick, CuaActionKind::MiddleClick};
      static constexpr CuaActionKind kHold[3] = {
          CuaActionKind::ClickAndHold, CuaActionKind::RightClickAndHold, CuaActionKind::MiddleClickAndHold};
      model.kind = held ? kHold[btn_idx] : kClk[btn_idx];
    }
  } else if (method == "drag") {
    static constexpr CuaActionKind kDrag[3] = {CuaActionKind::Drag, CuaActionKind::RightDrag, CuaActionKind::MiddleDrag};
    model.kind = kDrag[btn_idx];
  } else if (method == "toggleMouse") {
    const std::string dir = readStrField(params, "direction");
    if (dir == "down") {
      static constexpr CuaActionKind kDn[3] = {
          CuaActionKind::MouseDown, CuaActionKind::RightMouseDown, CuaActionKind::MiddleMouseDown};
      model.kind = kDn[btn_idx];
    } else if (dir == "up") {
      static constexpr CuaActionKind kUp[3] = {
          CuaActionKind::MouseUp, CuaActionKind::RightMouseUp, CuaActionKind::MiddleMouseUp};
      model.kind = kUp[btn_idx];
    }
  } else if (method == "sendKeyEvent") {
    const std::string dir = readStrField(params, "direction");
    if (dir == "down") model.kind = CuaActionKind::KeyDown;
    else if (dir == "up") model.kind = CuaActionKind::KeyUp;
  } else if (method == "invoke" || method == "performAction") {
    model.kind = CuaActionKind::PerformAction;
  } else if (method == "findApps") {
    const bool all = !params.contains("query") || params["query"].is_null() ||
                     (params["query"].is_string() && params["query"].get<std::string>().empty());
    model.kind = all ? CuaActionKind::FindAllApps : CuaActionKind::FindApps;
  } else if (method == "getState") {
    const bool app_scoped = readStrField(params, "window_id", "windowId").empty();
    const bool diff = (params.contains("show_diff") && params["show_diff"].is_boolean() && params["show_diff"].get<bool>()) ||
                      (params.contains("showDiff") && params["showDiff"].is_boolean() && params["showDiff"].get<bool>());
    if (diff) model.kind = app_scoped ? CuaActionKind::GetAppStateChanges : CuaActionKind::GetStateChanges;
    else model.kind = app_scoped ? CuaActionKind::GetAppState : CuaActionKind::GetState;
  } else if (method == "selectText") {
    const std::string st = readStrField(params, "selection_type", "selectionType");
    if (st == "cursor_before") model.kind = CuaActionKind::PlaceCursorBefore;
    else if (st == "cursor_after") model.kind = CuaActionKind::PlaceCursorAfter;
    else model.kind = CuaActionKind::SelectText;
  } else if (method == "getCapabilities") model.kind = CuaActionKind::GetCapabilities;
  else if (method == "listApps") model.kind = CuaActionKind::ListApps;
  else if (method == "getApp") model.kind = CuaActionKind::GetApp;
  else if (method == "launchApp") model.kind = CuaActionKind::LaunchApp;
  else if (method == "activate") model.kind = CuaActionKind::Activate;
  else if (method == "show") model.kind = CuaActionKind::Show;
  else if (method == "listWindows") model.kind = CuaActionKind::ListWindows;
  else if (method == "listActions") model.kind = CuaActionKind::ListActions;
  else if (method == "getActionSchema") model.kind = CuaActionKind::GetActionSchema;
  else if (method == "mouseMove") model.kind = CuaActionKind::MouseMove;
  else if (method == "setValue") model.kind = CuaActionKind::SetValue;
  else if (method == "typeText") model.kind = CuaActionKind::TypeText;
  else if (method == "paste") model.kind = CuaActionKind::Paste;
  else if (method == "pressKey") model.kind = CuaActionKind::PressKey;
  else if (method == "scroll") model.kind = CuaActionKind::Scroll;
  else if (method == "screenshot") model.kind = CuaActionKind::Screenshot;
  else if (method == "releaseHeldInputs") model.kind = CuaActionKind::ReleaseHeldInputs;

  if (model.kind == CuaActionKind::Unknown) {
    model.detail.type = CuaDetailType::Plain;
    model.detail.text = raw_method;
    return model;
  }

  // 仅点击与拖动携带前置修饰键（按键动作的修饰键归属 detail）
  if (method == "click" || method == "drag") {
    model.modifiers = readStringList(params, "modifiers");
  }

  if (method == "pressKey" || method == "sendKeyEvent") {
    const std::string k = readStrField(params, "key");
    if (!k.empty()) {
      model.detail.type = CuaDetailType::Keys;
      model.detail.modifiers = readStringList(params, "modifiers");
      model.detail.key = k;
    }
  } else if (method == "scroll") {
    const double dx = readNumField(params, "delta_x", "deltaLinesX", 0.0);
    const double dy = readNumField(params, "delta_y", "deltaLinesY", 0.0);
    if (dx != 0.0 || dy != 0.0) {
      model.detail.type = CuaDetailType::Scroll;
      model.detail.scroll_x = dx;
      model.detail.scroll_y = dy;
    }
  } else if (method == "findApps") {
    const std::string q = readStrField(params, "query");
    if (!q.empty()) {
      model.detail.type = CuaDetailType::Text;
      model.detail.text = excerptFirstLine(q);
    }
  } else if (method == "setValue") {
    if (params.contains("value") && !params["value"].is_null()) {
      if (params["value"].is_string()) {
        model.detail.type = CuaDetailType::Text;
        model.detail.text = excerptFirstLine(params["value"].get<std::string>());
      } else {
        model.detail.type = CuaDetailType::Plain;
        model.detail.text = excerptFirstLine(params["value"].dump());
      }
    }
  } else if (method == "typeText" || method == "paste" || method == "selectText") {
    const std::string t = readStrField(params, "text");
    if (!t.empty()) {
      model.detail.type = CuaDetailType::Text;
      model.detail.text = excerptFirstLine(t);
    }
  } else if (method == "getApp") {
    const std::string sel = readStrField(params, "selector");
    if (!sel.empty()) {
      model.detail.type = CuaDetailType::Plain;
      model.detail.text = excerptFirstLine(sel);
    }
  }
  return model;
}

// 4 类动作图标 + 未知兜底 Sparkle
DshIcon actionIconOf(CuaActionKind kind) noexcept {
  switch (kind) {
    case CuaActionKind::Unknown:
      return DshIcon::Sparkle;
    case CuaActionKind::Screenshot:
      return DshIcon::ScreenshotOutline;
    case CuaActionKind::TypeText:
    case CuaActionKind::Paste:
    case CuaActionKind::PressKey:
    case CuaActionKind::KeyDown:
    case CuaActionKind::KeyUp:
    case CuaActionKind::SetValue:
    case CuaActionKind::ReleaseHeldInputs:
      return DshIcon::KeyboardOutline;
    case CuaActionKind::GetCapabilities:
    case CuaActionKind::ListApps:
    case CuaActionKind::FindApps:
    case CuaActionKind::FindAllApps:
    case CuaActionKind::GetApp:
    case CuaActionKind::LaunchApp:
    case CuaActionKind::Activate:
    case CuaActionKind::Show:
    case CuaActionKind::ListWindows:
    case CuaActionKind::GetState:
    case CuaActionKind::GetAppState:
    case CuaActionKind::GetStateChanges:
    case CuaActionKind::GetAppStateChanges:
    case CuaActionKind::ListActions:
    case CuaActionKind::GetActionSchema:
      return DshIcon::WindowOutline;
    default:
      return DshIcon::CursorPointer;
  }
}

// 动作标签中英双语字典
std::wstring localizeCuaAction(CuaActionKind kind, bool en, const TrFn& tr) {
  switch (kind) {
    case CuaActionKind::Unknown: return trText(tr, en, L"电脑操作", L"Computer use");
    case CuaActionKind::GetCapabilities: return trText(tr, en, L"检查电脑访问状态", L"Check computer access");
    case CuaActionKind::ListApps: return trText(tr, en, L"列出应用", L"List apps");
    case CuaActionKind::FindApps: return trText(tr, en, L"搜索应用", L"Search apps");
    case CuaActionKind::FindAllApps: return trText(tr, en, L"列出所有应用", L"List all apps");
    case CuaActionKind::GetApp: return trText(tr, en, L"选择应用", L"Select app");
    case CuaActionKind::LaunchApp: return trText(tr, en, L"启动应用", L"Launch app");
    case CuaActionKind::Activate: return trText(tr, en, L"激活应用", L"Activate app");
    case CuaActionKind::Show: return trText(tr, en, L"显示窗口", L"Show window");
    case CuaActionKind::ListWindows: return trText(tr, en, L"列出窗口", L"List windows");
    case CuaActionKind::GetState: return trText(tr, en, L"读取窗口内容", L"Read window content");
    case CuaActionKind::GetAppState: return trText(tr, en, L"读取应用内容", L"Read app content");
    case CuaActionKind::GetStateChanges: return trText(tr, en, L"读取窗口变化", L"Read window changes");
    case CuaActionKind::GetAppStateChanges: return trText(tr, en, L"读取应用变化", L"Read app changes");
    case CuaActionKind::ListActions: return trText(tr, en, L"列出元素操作", L"List element actions");
    case CuaActionKind::GetActionSchema: return trText(tr, en, L"查看操作参数", L"Check action parameters");
    case CuaActionKind::PerformAction: return trText(tr, en, L"执行操作", L"Perform action");
    case CuaActionKind::MouseMove: return trText(tr, en, L"移动指针", L"Move pointer");
    case CuaActionKind::Click: return trText(tr, en, L"点击", L"Click");
    case CuaActionKind::DoubleClick: return trText(tr, en, L"双击", L"Double-click");
    case CuaActionKind::RightClick: return trText(tr, en, L"右键点击", L"Right-click");
    case CuaActionKind::MiddleClick: return trText(tr, en, L"中键点击", L"Middle-click");
    case CuaActionKind::RightDoubleClick: return trText(tr, en, L"右键双击", L"Right double-click");
    case CuaActionKind::MiddleDoubleClick: return trText(tr, en, L"中键双击", L"Middle double-click");
    case CuaActionKind::ClickAndHold: return trText(tr, en, L"点击并按住", L"Click and hold");
    case CuaActionKind::DoubleClickAndHold: return trText(tr, en, L"双击并按住", L"Double-click and hold");
    case CuaActionKind::RightClickAndHold: return trText(tr, en, L"右键点击并按住", L"Right-click and hold");
    case CuaActionKind::MiddleClickAndHold: return trText(tr, en, L"中键点击并按住", L"Middle-click and hold");
    case CuaActionKind::RightDoubleClickAndHold: return trText(tr, en, L"右键双击并按住", L"Right double-click and hold");
    case CuaActionKind::MiddleDoubleClickAndHold: return trText(tr, en, L"中键双击并按住", L"Middle double-click and hold");
    case CuaActionKind::MouseDown: return trText(tr, en, L"按下鼠标按键", L"Press mouse button");
    case CuaActionKind::MouseUp: return trText(tr, en, L"松开鼠标按键", L"Release mouse button");
    case CuaActionKind::RightMouseDown: return trText(tr, en, L"按下鼠标右键", L"Press right mouse button");
    case CuaActionKind::RightMouseUp: return trText(tr, en, L"松开鼠标右键", L"Release right mouse button");
    case CuaActionKind::MiddleMouseDown: return trText(tr, en, L"按下鼠标中键", L"Press middle mouse button");
    case CuaActionKind::MiddleMouseUp: return trText(tr, en, L"松开鼠标中键", L"Release middle mouse button");
    case CuaActionKind::Drag: return trText(tr, en, L"拖动", L"Drag");
    case CuaActionKind::RightDrag: return trText(tr, en, L"右键拖动", L"Drag with right button");
    case CuaActionKind::MiddleDrag: return trText(tr, en, L"中键拖动", L"Drag with middle button");
    case CuaActionKind::Scroll: return trText(tr, en, L"滚动", L"Scroll");
    case CuaActionKind::SetValue: return trText(tr, en, L"设置值", L"Set value");
    case CuaActionKind::SelectText: return trText(tr, en, L"选中文本", L"Select text");
    case CuaActionKind::PlaceCursorBefore: return trText(tr, en, L"将光标移到文本前", L"Place cursor before");
    case CuaActionKind::PlaceCursorAfter: return trText(tr, en, L"将光标移到文本后", L"Place cursor after");
    case CuaActionKind::TypeText: return trText(tr, en, L"输入文本", L"Type text");
    case CuaActionKind::Paste: return trText(tr, en, L"粘贴文本", L"Paste text");
    case CuaActionKind::PressKey: return trText(tr, en, L"按键", L"Press key");
    case CuaActionKind::KeyDown: return trText(tr, en, L"按住按键", L"Hold key down");
    case CuaActionKind::KeyUp: return trText(tr, en, L"松开按键", L"Release key");
    case CuaActionKind::ReleaseHeldInputs: return trText(tr, en, L"释放按住的输入", L"Release held inputs");
    case CuaActionKind::Screenshot: return trText(tr, en, L"截图", L"Take screenshot");
  }
  return trText(tr, en, L"电脑操作", L"Computer use");
}

std::wstring formatScrollAxis(double lines, bool vertical, bool en, const TrFn& tr) {
  if (lines == 0.0) return {};
  const double abs_v = std::abs(lines);
  std::wstring count;
  if (std::floor(abs_v) == abs_v) {
    count = std::to_wstring(static_cast<int64_t>(abs_v));
  } else {
    std::string s = std::to_string(abs_v);
    while (!s.empty() && s.back() == '0') s.pop_back();
    if (!s.empty() && s.back() == '.') s.pop_back();
    count = utf::utf8ToWide(s);
  }
  const bool singular = (abs_v == 1.0);
  if (vertical) {
    if (lines > 0.0) {
      return trTextSub(tr, en, L"向上 {count} 行",
                       singular ? L"Up {count} line" : L"Up {count} lines", L"{count}", count);
    }
    return trTextSub(tr, en, L"向下 {count} 行",
                     singular ? L"Down {count} line" : L"Down {count} lines", L"{count}", count);
  }
  if (lines > 0.0) {
    return trTextSub(tr, en, L"向左 {count} 行",
                     singular ? L"Left {count} line" : L"Left {count} lines", L"{count}", count);
  }
  return trTextSub(tr, en, L"向右 {count} 行",
                   singular ? L"Right {count} line" : L"Right {count} lines", L"{count}", count);
}

std::wstring formatDetailText(const CuaActionDetail& detail, CuaKeyPlatform plat, bool en, const TrFn& tr) {
  switch (detail.type) {
    case CuaDetailType::None:
      return {};
    case CuaDetailType::Plain:
      return utf::utf8ToWide(detail.text);
    case CuaDetailType::Text:
      return L"\u201c" + utf::utf8ToWide(detail.text) + L"\u201d";
    case CuaDetailType::Keys:
      return utf::utf8ToWide(formatKeyChord(detail.modifiers, detail.key, plat));
    case CuaDetailType::Scroll: {
      const std::wstring v = formatScrollAxis(detail.scroll_y, true, en, tr);
      const std::wstring h = formatScrollAxis(detail.scroll_x, false, en, tr);
      if (v.empty()) return h;
      if (h.empty()) return v;
      std::wstring pair = trText(tr, en, L"{first}，{second}", L"{first}, {second}");
      pair = replaceWideToken(std::move(pair), L"{first}", v);
      return replaceWideToken(std::move(pair), L"{second}", h);
    }
  }
  return {};
}

std::wstring formatPrettyArgs(std::string_view raw) {
  if (raw.empty()) return {};
  try {
    return utf::utf8ToWide(nlohmann::json::parse(raw).dump(2));
  } catch (...) {
    return utf::utf8ToWide(raw);
  }
}

std::wstring firstLineW(std::wstring_view text) {
  const size_t nl = text.find(L'\n');
  std::wstring_view s = (nl == std::wstring_view::npos) ? text : text.substr(0, nl);
  if (!s.empty() && s.back() == L'\r') s.remove_suffix(1);
  return std::wstring(s);
}

void renderSepDot(const DshPalette& pal) {
  el::ui::Box(el::Mod().fixedWidth(6.f).alignItems(el::Align::Center).justifyContent(el::Justify::Center), [&]() {
    el::ui::Box(el::Mod().fixedWidth(2.f).fixedHeight(2.f).background(pal.text_muted).radius(1.f));
  });
}

}  // namespace

void renderCuaActionItem(const std::shared_ptr<AppController>& ctrl,
                        const ChatDisplayItem& item,
                        const DshPalette& pal,
                        float body_fs,
                        float secondary_fs,
                        std::function<void()> on_toggle_collapse) {
  const bool en = ctrl->isEnglish();
  const TrFn tr = [&ctrl](const wchar_t* zh, const wchar_t* en_s) { return std::wstring(ctrl->tr(zh, en_s)); };
  const float delta = body_fs - 14.f;
  const float row_lh = 24.f + delta;
  auto scope_hover = el::ui::UseState(false);
  auto row_hover = el::ui::UseState(false);
  auto img_preview_urls = el::ui::UseState(std::vector<std::wstring>{});
  const bool hot = row_hover.get();
  const bool is_open = !item.collapsed;

  struct CuaRowCache {
    bool initialized = false;
    std::string args_utf8;
    CuaActionModel model;
    std::wstring pretty_args_w;
    bool args_formatted = false;
  };
  auto row_cache = el::ui::UseState(std::make_shared<CuaRowCache>());
  auto cache_ptr = row_cache.peek();
  if (!cache_ptr->initialized || cache_ptr->args_utf8 != item.tool_args_utf8) {
    cache_ptr->initialized = true;
    cache_ptr->args_utf8 = item.tool_args_utf8;
    cache_ptr->model = deriveCuaActionModel(item.tool_args_utf8);
    cache_ptr->pretty_args_w.clear();
    cache_ptr->args_formatted = false;
  }
  const CuaActionModel& model = cache_ptr->model;
  std::vector<std::string> plat_names;
  if (model.detail.type == CuaDetailType::Keys) {
    std::string split_key;
    splitKeyCombo(model.detail.modifiers, model.detail.key, plat_names, split_key);
    plat_names.push_back(std::move(split_key));
  } else {
    plat_names = model.modifiers;
  }
  const CuaKeyPlatform plat = detectKeyPlatform(plat_names);

  const DshIcon icon = actionIconOf(model.kind);
  const std::wstring title =
      (model.kind == CuaActionKind::Unknown)
          ? localizeCuaAction(CuaActionKind::Unknown, en, tr)
          : formatModifiedLabel(model.modifiers, localizeCuaAction(model.kind, en, tr), plat);

  const bool running = !item.tool_done && !item.interrupted && ctrl->isAgentRunning();
  const bool preparing = running && item.tool_args_utf8.empty() && item.tool_output_utf8.empty();
  const bool has_inspect = ctrl->config().show_code_work_view && !item.call_id.empty();
  const bool has_body = !item.tool_args_utf8.empty() || !item.tool_output_utf8.empty() || !item.image_attachment_id.empty();
  const bool expandable = !preparing && (has_body || has_inspect);
  const bool open = is_open && expandable;

  // 失败/中断态仅替换摘要文本与色阶，图标与标题保持不变
  std::wstring summary = formatDetailText(model.detail, plat, en, tr);
  el::TokenId summary_tok = (hot && expandable) ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;
  if (item.interrupted) {
    summary = trText(tr, en, L"已停止", L"Stopped");
    summary_tok = warnLabelToken();
  } else if (item.is_error) {
    const std::wstring reason = !item.tool_error_summary.empty()
                                    ? item.tool_error_summary
                                    : firstLineW(utf::utf8ToWide(item.tool_output_utf8));
    summary = reason.empty() ? trText(tr, en, L"失败", L"Failed")
                             : trTextSub(tr, en, L"失败：{message}", L"Failed: {message}",
                                         L"{message}", reason);
    summary_tok = el::Tk::kColorDanger;
  }

  const el::Color fg = (hot && expandable) ? pal.text_secondary : pal.text_tertiary;
  const el::TokenId title_tok = (hot && expandable) ? el::Tk::kColorTextSecondary : el::Tk::kColorTextPlaceholder;

  el::ui::Column(
      el::Mod().fillMaxWidth(),
      [scope_hover](el::Event& ev) mutable {
        if (ev.type == el::EventType::PointerEnter) scope_hover.set(true);
        else if (ev.type == el::EventType::PointerLeave) scope_hover.set(false);
        return false;
      },
      [&]() {
        el::ui::Row(
            el::Mod()
                .fillMaxWidth()
                .fixedHeight(row_lh)
                .gapSize(6.f)
                .alignItems(el::Align::Center)
                .cursorShape(expandable ? el::CursorShape::Hand : el::CursorShape::Arrow),
            makeHoverClickHandler(row_hover, expandable, [ctrl, id = item.stable_id, cb = std::move(on_toggle_collapse)]() {
              if (cb) cb();
              else ctrl->toggleItemCollapsed(id);
            }),
            [&]() {
              const float ic_sz = 14.f + delta;
              renderCrossFadeSlotChevron(
                  expandable && (hot || open), open, ic_sz,
                  [icon, ic_sz, fg]() { renderDshIcon(icon, ic_sz, fg); },
                  fg, false);

              if (running || preparing) {
                const std::wstring live_row = summary.empty() ? title : (title + L" · " + summary);
                el::ui::TextShimmerProps sh;
                sh.text = live_row;
                sh.active = true;
                sh.fontSize = secondary_fs;
                sh.weight = 400;
                sh.baseColor = fg;
                sh.highlightColor = subtleShimmerHighlight(fg, ctrl->isDarkTheme());
                el::ui::TextShimmer(sh, el::Mod().growWeight(1.f));
              } else {
                el::FontSpec tf = el::Tok::font(el::Tk::kFontBase);
                tf.size = secondary_fs;
                tf.weight = 400;
                tf.lineHeight = row_lh;
                const float title_w = std::ceil(el::measureText(title, tf, 1000.f, false).w) + 1.f;
                el::ui::TextProps tp{title, el::Tk::kFontBase, title_tok};
                tp.fontSpec = &tf;
                tp.wrap = false;
                el::ui::Text(tp, el::Mod().fixedWidth(title_w));

                if (!summary.empty()) {
                  renderSepDot(pal);
                  el::FontSpec sf = el::Tok::font(el::Tk::kFontBase);
                  sf.size = secondary_fs;
                  sf.weight = 400;
                  sf.lineHeight = row_lh;
                  el::ui::TextProps sp{summary, el::Tk::kFontBase, summary_tok};
                  sp.fontSpec = &sf;
                  sp.maxLines = 1;
                  sp.ellipsis = true;
                  el::ui::Text(sp, el::Mod().growWeight(1.f));
                }
              }
            });

        if (open) {
          // 成功的 screenshot 展开直接展示捕获图像，仅图像不可用或其它动作展示 IoCard
          std::wstring screenshot_path;
          const bool is_screenshot_card =
              (model.kind == CuaActionKind::Screenshot || item.tool_card_type == "computer_use_screenshot");
          if (!item.is_error && !item.interrupted && is_screenshot_card &&
              !item.image_attachment_id.empty()) {
            screenshot_path = ctrl->resolveAttachmentImagePath(item.image_attachment_id);
          }

          el::ui::Box(el::Mod().fillMaxWidth().padding(20.f, 4.f, 0.f, 4.f), [&]() {
            el::ui::Stack(el::Mod().fillMaxWidth(), [&]() {
              if (!screenshot_path.empty()) {
                el::ui::Key(0x43554153484F54ULL, [&]() {
                  std::vector<std::wstring> urls = {screenshot_path};
                  if (img_preview_urls.peek() != urls) img_preview_urls.mutate() = urls;
                  el::ui::ImageProps ip;
                  ip.src = screenshot_path;
                  ip.fit = el::ui::ImageFit::Contain;
                  ip.previewList = &img_preview_urls.peek();
                  ip.initialIndex = 0;
                  ip.hideOnClickModal = true;
                  el::ui::Image(ip, el::Mod().maxSize(480.f, 280.f).radius(12.f).border(pal.border_l1, 1.f)
                                        .cursorShape(el::CursorShape::Hand));
                });
              } else {
                if (!cache_ptr->args_formatted) {
                  cache_ptr->pretty_args_w = formatPrettyArgs(item.tool_args_utf8);
                  cache_ptr->args_formatted = true;
                }
                std::wstring out_w = utf::utf8ToWide(item.tool_output_utf8);
                if (out_w.empty() && !item.image_attachment_id.empty() && item.hasToolMeta()) {
                  const nlohmann::json mj = item.parseToolMeta();
                  const int w = (mj.contains("width") && mj["width"].is_number()) ? mj["width"].get<int>() : 0;
                  const int h = (mj.contains("height") && mj["height"].is_number()) ? mj["height"].get<int>() : 0;
                  out_w = utf::utf8ToWide(item.image_attachment_id);
                  if (w > 0 && h > 0) {
                    out_w += L" (" + std::to_wstring(w) + L"x" + std::to_wstring(h) + L"px)";
                  }
                }
                renderIoCardBlock(ctrl, cache_ptr->pretty_args_w, out_w, item.is_error,
                                  item.tool_done && !item.interrupted, pal);
              }

              if (has_inspect && scope_hover.get()) {
                el::EmitSpec overlay;
                overlay.kind = el::ComponentKind::Box;
                overlay.layout = el::LayoutKind::Row;
                overlay.hitTestable = false;
                el::Emit(overlay,
                         el::Mod().fillMaxWidth().padding(0.f, 12.f, 12.f, 0.f)
                             .justifyContent(el::Justify::End).alignItems(el::Align::Start),
                         [&]() {
                           renderInspectPill(ctrl, pal, [ctrl, cid = item.call_id, seq = item.seq]() {
                             ctrl->inspectToolCallInTrajectory(cid, seq);
                           });
                         });
              }
            });
          });
        }
      });
}

}  // namespace dsh::ui
