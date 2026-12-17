#pragma once

#include "base/result.h"
#include "base/utf.h"
#include "plugin/desktop/cua/cua_types.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>
#include <string_view>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <objbase.h>
#  include <oleauto.h>
#  include <uiautomation.h>
#endif

namespace dsh::plugin::cua::detail {

#ifdef _WIN32

template <typename T>
struct ComPtr {
  T* p = nullptr;
  ComPtr() = default;
  explicit ComPtr(T* ptr) : p(ptr) { if (p) p->AddRef(); }
  ~ComPtr() { reset(); }
  ComPtr(const ComPtr& o) : p(o.p) { if (p) p->AddRef(); }
  ComPtr& operator=(const ComPtr& o) {
    if (this != &o) { reset(); p = o.p; if (p) p->AddRef(); }
    return *this;
  }
  ComPtr(ComPtr&& o) noexcept : p(o.p) { o.p = nullptr; }
  ComPtr& operator=(ComPtr&& o) noexcept {
    if (this != &o) { reset(); p = o.p; o.p = nullptr; }
    return *this;
  }
  void reset(T* next = nullptr) { if (p) p->Release(); p = next; }
  T** put() { reset(); return &p; }
  T* operator->() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};

struct ScopedBstr {
  BSTR v = nullptr;
  ScopedBstr() = default;
  explicit ScopedBstr(std::string_view utf8) {
    const std::wstring w = utf::utf8ToWide(utf8);
    v = SysAllocStringLen(w.c_str(), static_cast<UINT>(w.size()));
  }
  ~ScopedBstr() { if (v) SysFreeString(v); }
  ScopedBstr(const ScopedBstr&) = delete;
  ScopedBstr& operator=(const ScopedBstr&) = delete;
  std::string toUtf8() const {
    return v ? utf::wideToUtf8(std::wstring_view(v, SysStringLen(v))) : std::string{};
  }
};

inline std::string cleanOneLine(std::string_view raw, size_t cap = 120) {
  std::string out;
  out.reserve(std::min(raw.size(), cap + 4));
  bool prev_sp = false;
  for (unsigned char c : raw) {
    if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
      if (!out.empty() && !prev_sp) out.push_back(' ');
      prev_sp = true;
    } else {
      out.push_back(static_cast<char>(c));
      prev_sp = false;
    }
    // 预留 4 字节完整 UTF-8 码点余量，随后按码点边界收口，杜绝截断半个多字节汉字
    if (out.size() >= cap + 4) break;
  }
  if (out.size() > cap) {
    out = utf::capUtf8Prefix(out, cap);
  }
  while (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

inline const char* controlTypeName(CONTROLTYPEID ct) noexcept {
  switch (ct) {
    case UIA_ButtonControlTypeId: return "Button";
    case UIA_CalendarControlTypeId: return "Calendar";
    case UIA_CheckBoxControlTypeId: return "CheckBox";
    case UIA_ComboBoxControlTypeId: return "ComboBox";
    case UIA_EditControlTypeId: return "Edit";
    case UIA_HyperlinkControlTypeId: return "Link";
    case UIA_ImageControlTypeId: return "Image";
    case UIA_ListItemControlTypeId: return "ListItem";
    case UIA_ListControlTypeId: return "List";
    case UIA_MenuControlTypeId: return "Menu";
    case UIA_MenuBarControlTypeId: return "MenuBar";
    case UIA_MenuItemControlTypeId: return "MenuItem";
    case UIA_ProgressBarControlTypeId: return "ProgressBar";
    case UIA_RadioButtonControlTypeId: return "RadioButton";
    case UIA_ScrollBarControlTypeId: return "ScrollBar";
    case UIA_SliderControlTypeId: return "Slider";
    case UIA_SpinnerControlTypeId: return "Spinner";
    case UIA_StatusBarControlTypeId: return "StatusBar";
    case UIA_TabControlTypeId: return "Tab";
    case UIA_TabItemControlTypeId: return "TabItem";
    case UIA_TextControlTypeId: return "Text";
    case UIA_ToolBarControlTypeId: return "ToolBar";
    case UIA_ToolTipControlTypeId: return "ToolTip";
    case UIA_TreeControlTypeId: return "Tree";
    case UIA_TreeItemControlTypeId: return "TreeItem";
    case UIA_CustomControlTypeId: return "Custom";
    case UIA_GroupControlTypeId: return "Group";
    case UIA_DataGridControlTypeId: return "DataGrid";
    case UIA_DataItemControlTypeId: return "DataItem";
    case UIA_DocumentControlTypeId: return "Document";
    case UIA_SplitButtonControlTypeId: return "SplitButton";
    case UIA_WindowControlTypeId: return "Window";
    case UIA_PaneControlTypeId: return "Pane";
    case UIA_HeaderControlTypeId: return "Header";
    case UIA_HeaderItemControlTypeId: return "HeaderItem";
    case UIA_TableControlTypeId: return "Table";
    case UIA_TitleBarControlTypeId: return "TitleBar";
    case UIA_SeparatorControlTypeId: return "Separator";
    default: return "Element";
  }
}

// 将 UIA SAFEARRAY(VT_I4) RuntimeId 格式化为稳定规范键（如 "42/1234/5"）
inline std::string formatRuntimeIdSafeArray(SAFEARRAY* sa) {
  if (!sa) return {};
  LONG lbound = 0;
  LONG ubound = -1;
  if (FAILED(SafeArrayGetLBound(sa, 1, &lbound)) || FAILED(SafeArrayGetUBound(sa, 1, &ubound)) || ubound < lbound) {
    return {};
  }
  const LONG count = ubound - lbound + 1;
  if (count <= 0 || count > 64) return {};
  void* raw = nullptr;
  if (FAILED(SafeArrayAccessData(sa, &raw)) || !raw) return {};
  const auto* vals = static_cast<const int*>(raw);
  std::string out;
  out.reserve(static_cast<size_t>(count) * 6u);
  for (LONG i = 0; i < count; ++i) {
    if (i > 0) out.push_back('/');
    out += std::to_string(vals[i]);
  }
  SafeArrayUnaccessData(sa);
  return out;
}

inline std::string readCachedRuntimeId(IUIAutomationElement* el) {
  if (!el) return {};
  VARIANT v;
  VariantInit(&v);
  std::string out;
  if (SUCCEEDED(el->GetCachedPropertyValue(UIA_RuntimeIdPropertyId, &v)) &&
      (v.vt == (VT_ARRAY | VT_I4)) && v.parray) {
    out = formatRuntimeIdSafeArray(v.parray);
  }
  VariantClear(&v);
  if (!out.empty()) return out;
  SAFEARRAY* sa = nullptr;
  if (SUCCEEDED(el->GetRuntimeId(&sa)) && sa) {
    out = formatRuntimeIdSafeArray(sa);
    SafeArrayDestroy(sa);
  }
  return out;
}

// 从已缓存元素列出可用 Pattern 动作（优先单次缓存读取，避免 N 次跨进程 COM GetCurrentPattern）
nlohmann::json listUiaElementActions(IUIAutomationElement* el, std::string_view element_id);

// 执行指定 UIA Pattern 动作（含 Scroll / Window / Transform 扩展）
Result<nlohmann::json> performUiaElementAction(IUIAutomationElement* el,
                                               std::string_view element_id,
                                               std::string_view action,
                                               const nlohmann::json& argument);

// 在文本控件中选择或定位光标（支持 prefix/suffix 上下文消歧与密码框阻断）
Result<nlohmann::json> selectUiaElementText(IUIAutomationElement* el,
                                            std::string_view element_id,
                                            std::string_view text,
                                            std::string_view selection_type,
                                            std::string_view prefix,
                                            std::string_view suffix);

#endif

}  // namespace dsh::plugin::cua::detail
